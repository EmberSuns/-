// =====================================================================
// sentiment.cpp —— 中文词典法情感判定实现
// ---------------------------------------------------------------------
// 词典条目均为 UTF-8 字面量；字库 zh_charset.txt 已覆盖这些字，
// 因此识别结果/测试句都可以正常显示在屏幕上。
// =====================================================================
#include "sentiment.h"
#include "config.h"

// 情感词条目：text=UTF-8 词，weight=基础权重（正数正向、负数负向、0 为占位中性词）
struct DictEntry {
  const char *text;
  float weight;
};

// 词典按「最长优先」在匹配时自动选择；无需手动排序（匹配函数比较字节长度取最长）
static const DictEntry EMOTION_WORDS[] = {
  // ---------- 正向词 ----------
  {"真棒", 1.10f}, {"漂亮", 1.00f}, {"好看", 1.00f}, {"可爱", 1.00f}, {"喜欢", 1.00f},
  {"开心", 1.00f}, {"爱你", 1.00f}, {"谢谢", 1.00f}, {"加油", 1.00f}, {"厉害", 1.00f},
  {"聪明", 1.00f}, {"温柔", 1.00f}, {"棒", 1.00f}, {"爱", 0.90f}, {"乖", 0.90f},
  {"美", 0.90f}, {"帅", 0.90f}, {"甜", 0.90f}, {"赞", 0.90f}, {"强", 0.80f},
  {"香", 0.80f}, {"酷", 0.80f},
  // 正向短语（覆盖「很好/真好/好开心」等，避免单字「好」与「好难过」互相抵消）
  {"好开心", 1.20f}, {"好可爱", 1.20f}, {"好喜欢", 1.20f}, {"很好看", 1.20f},
  {"很好", 1.00f}, {"真好", 1.00f}, {"好棒", 1.00f}, {"好", 0.70f},
  // 亲昵表达（轻度正向，让“陪陪我/抱抱”也能喂养）
  {"想你", 0.60f}, {"抱抱", 0.60f}, {"陪陪", 0.50f}, {"摸摸头", 0.50f},
  // ---------- 负向词 ----------
  {"讨厌", -1.00f}, {"闭嘴", -1.00f}, {"笨蛋", -1.00f}, {"坏蛋", -1.00f}, {"走开", -1.00f},
  {"滚开", -1.00f}, {"垃圾", -1.00f}, {"恨", -1.00f}, {"难看", -0.95f},
  {"别吵", -0.90f}, {"别闹", -0.90f}, {"不要吵", -0.90f}, {"不要闹", -0.90f},
  {"好难过", -1.00f}, {"好烦", -1.00f}, {"好吵", -0.90f},
  {"难过", -0.90f}, {"伤心", -0.90f}, {"生气", -0.90f}, {"丑", -0.90f}, {"蠢", -0.90f},
  {"笨", -0.90f}, {"烦", -0.90f}, {"吵", -0.90f}, {"闹", -0.85f}, {"坏", -0.85f},
  {"滚", -0.90f}, {"傻", -0.85f},
  // ---------- 中性占位词（权重 0，消耗词组避免拆字误判） ----------
  {"你好", 0.0f}, {"晚安", 0.0f}, {"再见", 0.0f}, {"安静", 0.0f}
};

// 否定词（长词优先匹配，如「不要」先于「不」）
static const char *const NEGATION_WORDS[] = {
  "不是", "没有", "不要", "并不", "毫不", "从不", "不太", "不", "没", "别", "未", "无"
};

// 程度副词及倍率
struct DegreeEntry {
  const char *text;
  float mul;
};
static const DegreeEntry DEGREE_WORDS[] = {
  {"非常", 1.50f}, {"特别", 1.50f}, {"超级", 1.80f}, {"十分", 1.50f}, {"极其", 1.80f},
  {"有点儿", 0.65f}, {"有点", 0.65f}, {"有些", 0.65f}, {"稍微", 0.70f}, {"一点儿", 0.65f},
  {"一点", 0.65f}, {"最", 1.80f}, {"太", 1.50f}, {"真", 1.40f}, {"很", 1.40f},
  {"好", 1.40f}, {"超", 1.60f}
};

// 取 UTF-8 首字节对应的字符字节数（非法字节按 1 处理，保证不会死循环）
static int utf8CharLen(uint8_t c) {
  if (c < 0x80) return 1;
  if ((c & 0xE0) == 0xC0) return 2;
  if ((c & 0xF0) == 0xE0) return 3;
  if ((c & 0xF8) == 0xF0) return 4;
  return 1;
}

// 在字典中查找从 s+pos 开始、且不超过 remainBytes 的最长匹配条目；返回条目下标或 -1
static int longestMatch(const char *s, int pos, int remainBytes, const DictEntry *arr, int count) {
  int best = -1;
  int bestLen = 0;
  for (int k = 0; k < count; k++) {
    int len = (int)strlen(arr[k].text);
    if (len <= bestLen || len > remainBytes) continue;
    if (strncmp(s + pos, arr[k].text, len) == 0) {
      best = k;
      bestLen = len;
    }
  }
  return best;
}

// 否定词匹配：返回匹配到的字节数，0 表示未匹配
static int matchNegation(const char *s, int pos, int remainBytes) {
  int bestLen = 0;
  int n = (int)(sizeof(NEGATION_WORDS) / sizeof(NEGATION_WORDS[0]));
  for (int k = 0; k < n; k++) {
    int len = (int)strlen(NEGATION_WORDS[k]);
    if (len <= bestLen || len > remainBytes) continue;
    if (strncmp(s + pos, NEGATION_WORDS[k], len) == 0) bestLen = len;
  }
  return bestLen;
}

// 程度副词匹配：返回倍率（1.0 表示未匹配），matchedLen 输出匹配字节数
static float matchDegree(const char *s, int pos, int remainBytes, int &matchedLen) {
  int n = (int)(sizeof(DEGREE_WORDS) / sizeof(DEGREE_WORDS[0]));
  float mul = 1.0f;
  int bestLen = 0;
  for (int k = 0; k < n; k++) {
    int len = (int)strlen(DEGREE_WORDS[k].text);
    if (len <= bestLen || len > remainBytes) continue;
    if (strncmp(s + pos, DEGREE_WORDS[k].text, len) == 0) {
      bestLen = len;
      mul = DEGREE_WORDS[k].mul;
    }
  }
  matchedLen = bestLen;
  return mul;
}

void sentimentAnalyze(const char *utf8, SentimentResult &out) {
  memset(&out, 0, sizeof(out));
  if (!utf8) return;

  // 1) 预处理：最多分析 64 个字符（够一句短句），记录每个字符的字节起点 offs[0..n]
  const int MAX_CHARS = 64;
  int offs[MAX_CHARS + 1];
  int n = 0;
  int totalLen = (int)strlen(utf8);
  int p = 0;
  offs[0] = 0;
  while (p < totalLen && n < MAX_CHARS) {
    int cl = utf8CharLen((uint8_t)utf8[p]);
    if (p + cl > totalLen) cl = totalLen - p;
    p += cl;
    n++;
    offs[n] = p;
  }
  int usedLen = offs[n];
  if (n == 0) return;

  // 2) 贪心扫描：每次取最长匹配的情感词；未命中则前进一个字符
  float totalWeight = 0.0f;
  int wordCount = (int)(sizeof(EMOTION_WORDS) / sizeof(EMOTION_WORDS[0]));
  int prevEndChar = 0;  // 上一个命中词结束后的字符下标，避免否定词跨词误伤

  for (int i = 0; i < n;) {
    int bytePos = offs[i];
    int remain = usedLen - bytePos;
    int idx = longestMatch(utf8, bytePos, remain, EMOTION_WORDS, wordCount);
    if (idx < 0) {
      i++;
      continue;
    }
    const DictEntry &e = EMOTION_WORDS[idx];
    int wordLen = (int)strlen(e.text);
    // 计算该词占用的字符数，用于跳过
    int wordChars = 0;
    for (int b = 0; b < wordLen; b += utf8CharLen((uint8_t)e.text[b])) wordChars++;
    if (wordChars <= 0) wordChars = 1;

    // 权重 0 的是中性占位词（你好/晚安/再见/安静），直接跳过不参与打分
    if (e.weight == 0.0f) {
      i += wordChars;
      prevEndChar = i;
      continue;
    }

    // 3) 在前 5 个字符的窗口内查找否定词与程度副词
    //    窗口不跨越上一个命中词，防止「我不漂亮但很可爱」里的「不」误伤「可爱」
    int windowStartChar = i - 5;
    if (windowStartChar < prevEndChar) windowStartChar = prevEndChar;
    if (windowStartChar < 0) windowStartChar = 0;
    int winStartByte = offs[windowStartChar];
    int winBytes = bytePos - winStartByte;

    bool negated = false;
    float degree = 1.0f;
    int degreeCount = 0;
    int j = windowStartChar;
    while (j < i) {
      int jb = offs[j];
      int jr = bytePos - jb;  // 保证不读进当前情感词
      int nlen = matchNegation(utf8, jb, jr);
      if (nlen > 0) {
        negated = !negated;  // 双重否定（如「不得不」）会抵消
        j += 1 + (nlen - 1) / 3;  // 粗略按字符推进：3 字节汉字步进，1 字节按 1 字符
        continue;
      }
      int dlen = 0;
      float dm = matchDegree(utf8, jb, jr, dlen);
      if (dlen > 0) {
        degree *= dm;
        degreeCount++;
        j += 1;
        // 多字节程度副词（非常/一点…）跨过 2 个字符，单字副词跳 1 个字符
        if (dlen >= 4) j += 1;
        if (j > i) j = i;
        continue;
      }
      j++;
    }
    (void)winBytes;
    // 程度倍率封顶/保底，防止「非常非常非常」无限放大
    if (degree > 2.0f) degree = 2.0f;
    if (degree < 0.3f) degree = 0.3f;

    // 4) 计算加权权重：否定反转极性
    float w = e.weight * degree;
    if (negated) w = -w;

    totalWeight += w;
    out.hits++;
    if (e.weight > 0) out.posHits++; else out.negHits++;
    if (negated) out.negations++;
    out.degrees += (uint8_t)degreeCount;
    if (out.firstHit[0] == 0) {
      int copyLen = wordLen;
      if (copyLen > (int)sizeof(out.firstHit) - 1) copyLen = sizeof(out.firstHit) - 1;
      memcpy(out.firstHit, e.text, copyLen);
      out.firstHit[copyLen] = 0;
    }
    // 跳过本词已成立的否定/程度计数后，前进到下一个字符重新扫描
    i += wordChars;
    prevEndChar = i;
  }

  // 5) 归一化：命中越多，单句影响越平缓；最后饱和到 [-1, 1]
  if (out.hits > 0) {
    float s = totalWeight / (1.0f + 0.5f * (float)out.hits);
    if (s > 1.0f) s = 1.0f;
    if (s < -1.0f) s = -1.0f;
    out.score = s;
  } else {
    out.score = 0.0f;
  }
}