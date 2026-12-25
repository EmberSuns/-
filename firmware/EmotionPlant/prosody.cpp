// =====================================================================
// prosody.cpp —— 语气/韵律特征提取 + 个人基线 + 情绪分映射
// ---------------------------------------------------------------------
// 全部算法与 tools/prosody_lab.py 的 numpy 版本逐公式对应（改参数请两边一起改）。
//
// 帧参数（8kHz）：
//   帧长 25ms = 200 样本，帧移 10ms = 80 样本 → 2.4s 录音约 240 帧
// 基频估计：归一化自相关，滞后 18..100 样本（对应 444..80Hz），
//           峰值 ≥ PROSODY_VOICED_CONF 判为有声帧
// 语速：    10ms 能量包络平滑后数局部极大值（音节核），最小间隔 120ms
// 削波：    ADC 12 位码打到轨上（≤12 或 ≥4083）占比超阈值 → 麦克风前置放大饱和
// =====================================================================
#include "prosody.h"
#include <math.h>
#include <string.h>

// ---------------- 可调参数（集中在这里） ----------------
#define PR_FRAME          200      // 帧长（样本）= 25ms
#define PR_HOP            80       // 帧移（样本）= 10ms
#define PR_MAX_FRAMES     256      // 最多分析帧数（2.4s 录音 = 240 帧）
#define PR_WIN            100      // 自相关窗口长度（帧长 - 最大滞后）
#define PR_LAG_MIN        18       // 最小滞后 → 8000/18 ≈ 444Hz
#define PR_LAG_MAX        100      // 最大滞后 → 8000/100 = 80Hz
#define PR_VOICED_CONF    0.50f    // 归一化自相关峰值 ≥ 此值才算有声（浊音）
#define PR_OCTAVE_TOL     0.88f    // 八度纠错：第一个 ≥ 0.88×最大峰的滞后视为基频周期
#define PR_ABS_GATE       60.0f    // 有效帧 RMS 绝对下限（ADC 码），与 KWS 的 90 一致取更宽松值
#define PR_NOISE_MUL      2.2f     // 噪声底 × 系数
#define PR_NOISE_ADD      30.0f    // 噪声底 + 偏置
#define PR_SYL_MIN_GAP    12       // 音节峰最小间隔（帧）= 120ms
#define PR_SYL_REL        0.30f    // 音节峰至少要达到包络最大值的 30%
#define PR_CLIP_LO        12       // ADC 码 ≤ 此值视为打到下轨（实测削波全发生在下轨）
#define PR_CLIP_HI        4083     // ADC 码 ≥ 此值视为打到上轨
#define PR_CLIP_RATIO     0.004f   // 削波样本占比超过 0.4% 判定为削波
#define PR_MIN_ACTIVE     8        // 有效帧少于 8 帧（80ms）判为无效语音
#define PR_MAX_GAP        12       // 聚类：活跃帧间隔超过 12 帧（120ms）就断开成新的一段
#define PR_MIN_OVER_GATE  1.25f    // 语音段平均 RMS 必须 ≥ 门限 × 1.25（明显高于噪声底才算说话）

// 情绪分权重（z 分数线性组合）
// 设计依据（语音情感研究里四种典型语气相对「平静」的偏移）：
//   开心/兴奋：音高 +15~25%、起伏 +40%、语速 +15%、响度 +20%
//   愤怒/吼叫：音高 +10%、起伏 -30%（平直）、语速 +10%、响度 +80%
//   难过/低落：音高 -10%、起伏 -40%、语速 -25%、响度 -40%
//   冷漠/敷衍：音高 -3%、起伏 -50%、语速 -10%、响度 -20%
// 关键洞察：单看音高无法区分「开心」和「愤怒」（都会升高），必须用
// 「响 + 语调平」=吼叫、「响 + 语调起伏大」=热情 这条组合规则把它们分开。
// 权重经过两轮真机修正：
//   · 第一版响度权重很大（0.20/0.30/吼叫 0.45），结果「越开心越响」被当成吼叫判成负面——
//     因为这块板子的麦克风前置放大会削波，削波会把语调起伏压平，正好踩中「响而平=吼叫」。
//   · 现在响度整体降权（削波时直接归零），判定主要靠音高与语调起伏。
#define W_F0              0.45f    // 音高（最可靠）
#define W_VAR             0.32f    // 语调起伏
#define W_RATE            0.10f    // 语速（音节计数噪声大，只给小权重）
#define W_LOUD_POS        0.10f    // 响且有起伏 = 热情
#define W_LOUD_NEG        0.15f    // 声音太小 = 低落
#define PEN_SHOUT         0.25f    // 响而平 = 吼叫（阈值也提高到 z>1.0，避免普通大声被误判）
#define SHOUT_Z_OFFSET    1.0f     // 吼叫惩罚的响度起点（原来 0.6 太敏感）
#define PEN_PAUSE         0.20f    // 停顿拖沓 = 消极
#define PROSODY_GAIN      0.90f    // 整体增益（防止轻易打满 ±1）
#define BASE_LOUD_MIN     150.0f   // 基线响度钳位下限：防止用一句大声的话校准后，正常说话全被判「低落」
#define BASE_LOUD_MAX     900.0f   // 基线响度钳位上限（原 400 过低：实测真人正常音量 ~600 被顶死，导致正常平淡说话反复触发吼叫惩罚）

// 基线学习
#define BASE_ALPHA_FAST   0.35f    // 前 5 句用较快学习率（尽快建立基线）
#define BASE_ALPHA_SLOW   0.10f    // 之后慢速跟随
#define BASE_FAST_N       5

// ---------------- 内部缓冲（静态，约 4KB RAM） ----------------
static float gRms[PR_MAX_FRAMES];      // 每帧 RMS（去直流）
static float gSm[PR_MAX_FRAMES];       // 3 点平滑后的能量包络
static float gSt[PR_MAX_FRAMES];       // 有声帧的半音值
static float gTmp[PR_MAX_FRAMES];      // 排序/分位数用的临时数组
static uint16_t gLastVoiced = 0;       // 上一次分析后 gSt 里的有效帧数（供 prosodyContour 用）

// 个人基线：说话人「平常」的音高/起伏/语速/响度
struct ProsodyBase {
  float f0, var, rate, loud;
  bool ready;
  uint16_t n;
};
static ProsodyBase gBase = {0, 0, 0, 0, false, 0};

static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

// 插入排序（帧数 ≤256，开销可忽略）
static void sortFloats(float *a, uint16_t n) {
  for (uint16_t i = 1; i < n; i++) {
    float v = a[i];
    int16_t j = (int16_t)i - 1;
    while (j >= 0 && a[j] > v) { a[j + 1] = a[j]; j--; }
    a[j + 1] = v;
  }
}

// 单帧基频：归一化自相关，返回 Hz；conf 输出峰值（0..1），conf 不足即非浊音
static float framePitch(const int16_t *frame, float dc, float &conf) {
  float buf[PR_FRAME];
  for (uint16_t i = 0; i < PR_FRAME; i++) buf[i] = (float)frame[i] - dc;

  // 平方前缀和：E1(lag) = ps[lag+WIN] - ps[lag]，省掉一半乘法
  float ps[PR_FRAME + 1];
  ps[0] = 0.0f;
  for (uint16_t i = 0; i < PR_FRAME; i++) ps[i + 1] = ps[i] + buf[i] * buf[i];
  float e0 = ps[PR_WIN];
  if (e0 < 1.0f) { conf = 0.0f; return 0.0f; }   // 几乎静音

  // 单遍自相关：缓存所有滞后相关系数 rBuf[]，避免八度纠错时重算一遍 83×100 次乘加与 sqrtf
  float rBuf[PR_LAG_MAX - PR_LAG_MIN + 1];
  float best = 0.0f;
  for (uint16_t lag = PR_LAG_MIN; lag <= PR_LAG_MAX; lag++) {
    float acc = 0.0f;
    for (uint16_t i = 0; i < PR_WIN; i++) acc += buf[i] * buf[i + lag];
    float e1 = ps[lag + PR_WIN] - ps[lag];
    float r = acc / sqrtf(e0 * e1 + 1e-6f);
    rBuf[lag - PR_LAG_MIN] = r;
    if (r > best) best = r;
  }
  conf = best;
  if (best < PR_VOICED_CONF) return 0.0f;

  // 八度纠错：从缓存里从短滞后往上找第一个「接近最大值」的峰（零额外乘加）。
  // 真正的基频周期 T 与其整数倍 2T/3T 的相关峰几乎一样高，直接取最大峰会
  // 落到 2T 上（音高低一个八度），把语调起伏算成 18 个半音这种离谱值。
  // 取「第一个达到 0.88×最大值的峰」= 最短的合理周期 = 最高的那条基频候选。
  float thr = best * PR_OCTAVE_TOL;
  uint16_t pick = 0;
  for (uint16_t lag = PR_LAG_MIN; lag <= PR_LAG_MAX; lag++) {
    if (rBuf[lag - PR_LAG_MIN] >= thr) { pick = lag; break; }
  }
  return pick ? ((float)MIC_SAMPLE_RATE / (float)pick) : 0.0f;
}

void prosodyInit() { prosodyResetBaseline(); }

void prosodyResetBaseline() {
  gBase.f0 = gBase.var = gBase.rate = gBase.loud = 0.0f;
  gBase.ready = false;
  gBase.n = 0;
}

bool prosodyBaselineReady() { return gBase.ready; }
uint16_t prosodyBaselineCount() { return gBase.n; }

void prosodyGetBaseline(float &f0, float &var, float &rate, float &loud) {
  f0 = gBase.f0; var = gBase.var; rate = gBase.rate; loud = gBase.loud;
}

void prosodySetBaseline(float f0, float var, float rate, float loud, uint16_t n) {
  gBase.f0 = f0; gBase.var = var; gBase.rate = rate; gBase.loud = loud;
  gBase.ready = true;
  gBase.n = (n > 0) ? n : 1;
}

void prosodyAnalyze(const int16_t *pcm, uint32_t samples, ProsodyFeat &out) {
  memset(&out, 0, sizeof(out));
  if (!pcm || samples < (uint32_t)(PR_FRAME * 2)) return;

  // ---- 1) 直流偏置（麦克风模拟输出带 ~900 的直流） ----
  int64_t sum = 0;
  for (uint32_t i = 0; i < samples; i++) sum += pcm[i];
  float dc = (float)sum / (float)samples;

  // ---- 2) 削波统计：ADC 打到轨上说明离麦克风太近/声音太大 ----
  uint32_t clip = 0;
  for (uint32_t i = 0; i < samples; i++) {
    int16_t v = pcm[i];
    if (v <= PR_CLIP_LO || v >= PR_CLIP_HI) clip++;
  }
  out.clipRatio = (float)clip / (float)samples;
  out.clipped = out.clipRatio > PR_CLIP_RATIO;

  // ---- 3) 逐帧 RMS ----
  uint16_t nFrames = 0;
  for (uint32_t off = 0; off + PR_FRAME <= samples && nFrames < PR_MAX_FRAMES; off += PR_HOP) {
    float acc = 0.0f;
    for (uint16_t i = 0; i < PR_FRAME; i++) {
      float v = (float)pcm[off + i] - dc;
      acc += v * v;
    }
    gRms[nFrames++] = sqrtf(acc / (float)PR_FRAME);
  }
  out.frames = nFrames;

  // ---- 4) 噪声底（20 分位）+ 门限 ----
  memcpy(gTmp, gRms, sizeof(float) * nFrames);
  sortFloats(gTmp, nFrames);
  float noise = gTmp[(uint16_t)(nFrames * 0.2f)];
  float gate = noise * PR_NOISE_MUL + PR_NOISE_ADD;
  if (gate < PR_ABS_GATE) gate = PR_ABS_GATE;
  // 兜底：整段录音都是连续说话（没有静音帧）时，20 分位「噪声底」会等于语音本身，
  // 门限被抬到比所有帧都高 → 一帧都过不了（实测踩坑）。门限不允许超过峰值 RMS 的一半。
  float peakAll = gRms[0];
  for (uint16_t f = 1; f < nFrames; f++) if (gRms[f] > peakAll) peakAll = gRms[f];
  if (gate > peakAll * 0.5f) gate = peakAll * 0.5f;
  if (gate < PR_ABS_GATE) gate = PR_ABS_GATE;

  // ---- 5) 语音段聚类：把间隔 ≤ PR_MAX_GAP 的活跃帧归为一句，取能量最大的那一段 ----
  // 与 KWS 的 VAD 保持一致：环境里偶发的「咔哒」声（单帧尖峰）不能算说话。
  // 实测踩坑：只数活跃帧时，安静环境里一次键盘声就能让 valid=1，
  // 特征全是垃圾（f0=444Hz、起伏=0），还会把个人基线带偏。
  float bestEnergy = -1.0f;
  int16_t bestFirst = -1, bestLast = -1;
  int16_t cStart = -1, cLast = -1;
  float cEnergy = 0.0f;
  // 注意：只有「间隔超过 PR_MAX_GAP」才断开成新的一段；
  // 若一遇到不活跃帧就断开，一句话会被切成几十个音节簇（实测踩过这个坑）。
  for (uint16_t f = 0; f <= nFrames; f++) {
    bool act = (f < nFrames) && (gRms[f] > gate);
    if (act) {
      if (cStart < 0) {
        cStart = (int16_t)f;
        cEnergy = 0.0f;
      } else if ((int16_t)f - cLast > PR_MAX_GAP) {
        // 间隔太大 → 上一段结束（长度够且能量最大才采用），开始新的一段
        if ((uint16_t)(cLast - cStart + 1) >= PR_MIN_ACTIVE && cEnergy > bestEnergy) {
          bestEnergy = cEnergy;
          bestFirst = cStart;
          bestLast = cLast;
        }
        cStart = (int16_t)f;
        cEnergy = 0.0f;
      }
      cLast = (int16_t)f;
      cEnergy += gRms[f] * gRms[f];
    }
    if (f == nFrames && cStart >= 0) {
      // 录音结束，收尾最后一段
      if ((uint16_t)(cLast - cStart + 1) >= PR_MIN_ACTIVE && cEnergy > bestEnergy) {
        bestEnergy = cEnergy;
        bestFirst = cStart;
        bestLast = cLast;
      }
    }
  }
  if (bestFirst < 0) { out.valid = false; return; }   // 没有成段的语音 → 判为没说话
  int16_t first = bestFirst, last = bestLast;

  // 段内活跃帧统计
  uint16_t active = 0;
  float rmsSum = 0.0f, rmsPeak = 0.0f;
  for (int16_t f = first; f <= last; f++) {
    if (gRms[f] > gate) {
      active++;
      rmsSum += gRms[f];
      if (gRms[f] > rmsPeak) rmsPeak = gRms[f];
    }
  }
  // 语音必须明显高于噪声底，否则宁可判「没说话」
  if (active < PR_MIN_ACTIVE || (rmsSum / (float)active) < gate * PR_MIN_OVER_GATE) {
    out.valid = false;
    return;
  }

  out.valid = true;
  out.rmsMean = rmsSum / (float)active;
  out.rmsPeak = rmsPeak;
  out.spanSec = (float)(last - first + 1) * (float)PR_HOP / (float)MIC_SAMPLE_RATE;
  out.pauseRatio = 1.0f - (float)active / (float)(last - first + 1);

  // ---- 6) 基频：只对有效帧做（且隔帧做，省一半算力） ----
  uint16_t nVoiced = 0;
  uint16_t pitchBudget = 0;
  for (int16_t f = first; f <= last; f++) {
    if (gRms[f] <= gate) continue;
    if ((pitchBudget++ & 1) != 0) continue;      // 隔帧分析
    float conf = 0.0f;
    float hz = framePitch(pcm + (uint32_t)f * PR_HOP, dc, conf);
    if (conf >= PR_VOICED_CONF && hz >= 70.0f && hz <= 460.0f && nVoiced < PR_MAX_FRAMES) {
      gSt[nVoiced++] = 12.0f * log2f(hz / 100.0f);   // 转半音，便于算起伏
    }
  }
  // 3 点中值滤波：抹掉个别帧的倍频/半频跳变，避免把起伏量算大
  if (nVoiced >= 5) {
    for (uint16_t i = 1; i + 1 < nVoiced; i++) {
      float a = gSt[i - 1], b = gSt[i], c = gSt[i + 1];
      float m = (a > b) ? ((b > c) ? b : ((a > c) ? c : a)) : ((a > c) ? a : ((b > c) ? c : b));
      gTmp[i] = m;
    }
    for (uint16_t i = 1; i + 1 < nVoiced; i++) gSt[i] = gTmp[i];
  }
  out.voiced = nVoiced;
  gLastVoiced = nVoiced;                        // 记住轮廓长度，回声要读 gSt
  out.voicedRatio = (float)nVoiced / (float)((pitchBudget + 1) / 2 > 0 ? (pitchBudget + 1) / 2 : 1);
  if (nVoiced >= 3) {
    memcpy(gTmp, gSt, sizeof(float) * nVoiced);
    sortFloats(gTmp, nVoiced);
    uint16_t lo = (uint16_t)(nVoiced * 0.2f);
    uint16_t hi = (uint16_t)(nVoiced * 0.8f);
    if (hi <= lo) { lo = 0; hi = nVoiced - 1; }
    float acc = 0.0f;
    for (uint16_t i = lo; i <= hi; i++) acc += gTmp[i];
    float stMean = acc / (float)(hi - lo + 1);
    out.f0Mean = 100.0f * powf(2.0f, stMean / 12.0f);            // 稳健均值（去掉两端 20%）
    out.f0Range = gTmp[(uint16_t)(nVoiced * 0.9f)] - gTmp[(uint16_t)(nVoiced * 0.1f)];  // 半音域
  } else {
    // 有声帧太少（气声/耳语）：给中性值，避免噪声把打分带偏
    out.f0Mean = gBase.ready ? gBase.f0 : 180.0f;
    out.f0Range = gBase.ready ? gBase.var : 4.0f;
  }

  // ---- 7) 语速：平滑能量包络上的局部极大值 = 音节核 ----
  for (uint16_t f = 0; f < nFrames; f++) {
    float a = (f > 0) ? gRms[f - 1] : gRms[f];
    float c = (f + 1 < nFrames) ? gRms[f + 1] : gRms[f];
    gSm[f] = (a + 2.0f * gRms[f] + c) * 0.25f;
  }
  float envMax = 0.0f;
  for (int16_t f = first; f <= last; f++) if (gSm[f] > envMax) envMax = gSm[f];
  uint16_t syl = 0;
  int16_t lastPeak = -1000;
  for (int16_t f = first + 1; f < last; f++) {
    if (gSm[f] > envMax * PR_SYL_REL && gSm[f] > gSm[f - 1] && gSm[f] >= gSm[f + 1] &&
        (f - lastPeak) >= PR_SYL_MIN_GAP) {
      syl++;
      lastPeak = f;
    }
  }
  out.syllables = syl;
  float activeSec = (float)active * (float)PR_HOP / (float)MIC_SAMPLE_RATE;
  out.rate = activeSec > 0.05f ? (float)syl / activeSec : 0.0f;
}

// 语气回声：把上一次分析的音高轮廓（gSt，单位半音）平均压成 n 段。
// 每段减去整句均值 → 得到「相对起伏」；轮廓太短就返回 0（不哼）。
uint8_t prosodyContour(float *outSemi, uint8_t n) {
  if (!outSemi || n == 0) return 0;
  for (uint8_t i = 0; i < n; i++) outSemi[i] = 0.0f;
  if (gLastVoiced < 3) return 0;
  float acc = 0.0f;
  for (uint16_t i = 0; i < gLastVoiced; i++) acc += gSt[i];
  float mean = acc / (float)gLastVoiced;
  for (uint8_t k = 0; k < n; k++) {
    uint16_t a = (uint16_t)((uint32_t)k * gLastVoiced / n);
    uint16_t b = (uint16_t)((uint32_t)(k + 1) * gLastVoiced / n);
    if (b <= a) b = (uint16_t)(a + 1);
    if (b > gLastVoiced) b = gLastVoiced;
    float s = 0.0f;
    for (uint16_t i = a; i < b; i++) s += gSt[i];
    outSemi[k] = s / (float)(b - a) - mean;
  }
  return n;
}

// 植物语学舌回话：根据实际有声帧数自适应输出 4..maxSegs 个「植物音节」（短句短回、长句长回），
// 并计算句末相对句首的半音走势 tailRiseSemi（> +2.2 半音通常为疑问上扬语调）。
uint8_t prosodyMimicContour(float *outSemi, uint8_t maxSegs, float &tailRiseSemi) {
  tailRiseSemi = 0.0f;
  if (!outSemi || maxSegs < 4 || gLastVoiced < 3) return 0;
  // 按有声帧数映射音节数：3..8 帧→4 音节，9..16 帧→5..6 音节，17..32 帧→7..8 音节，更长→最多 maxSegs(10)
  uint8_t n = (uint8_t)(3 + (gLastVoiced + 3) / 5);
  if (n < 4) n = 4;
  if (n > maxSegs) n = maxSegs;
  if (n > gLastVoiced) n = (uint8_t)gLastVoiced;
  uint8_t got = prosodyContour(outSemi, n);
  if (got >= 4) {
    float head = 0.5f * (outSemi[0] + outSemi[1]);
    float tail = 0.5f * (outSemi[got - 2] + outSemi[got - 1]);
    tailRiseSemi = tail - head;
  }
  return got;
}

// 各特征相对个人基线的 z 分数（分母带固定下限，避免基线很小时被放大）
struct ProsodyZ {
  float f0, var, rate, loud;
  float express;   // 语调起伏程度 0..1（zVar=0 → 0.5；zVar≥0.5 → 1；zVar≤-0.5 → 0）
};

static bool prosodyZ(const ProsodyFeat &f, ProsodyZ &z) {
  if (!f.valid || !gBase.ready) return false;
  z.f0   = clampf((f.f0Mean - gBase.f0) / (0.12f * gBase.f0 + 5.0f), -2.0f, 2.0f);
  z.var  = clampf((f.f0Range - gBase.var) / (0.45f * gBase.var + 1.0f), -2.0f, 2.0f);
  z.rate = clampf((f.rate - gBase.rate) / (0.30f * gBase.rate + 0.8f), -2.0f, 2.0f);
  z.loud = clampf((f.rmsMean - gBase.loud) / (0.35f * gBase.loud + 15.0f), -2.0f, 2.0f);
  // 削波时响度完全不可信（前置放大饱和，音量不再反映说话力度），直接归零，
  // 否则「开心=大声」会被当成吼叫判成负面（真机踩过这个坑）
  if (f.clipped) z.loud = 0.0f;
  z.express = clampf(z.var + 0.5f, 0.0f, 1.0f);
  return true;
}

float prosodyValence(const ProsodyFeat &f) {
  ProsodyZ z;
  if (!prosodyZ(f, z)) return 0.0f;

  // 起伏门控：语调平直时，音高再高也不算「开心」（单调的高音是压着嗓子凶，不是兴奋）。
  // 有了它，即使这块板子的响度不可信（削波），也能靠「平直」识别出凶。
  float flatGate = clampf((z.var + 0.3f) / 0.8f, 0.0f, 1.0f);
  float pitchGate = 0.25f + 0.75f * flatGate;
  float s = W_F0 * z.f0 * pitchGate + W_VAR * z.var + W_RATE * z.rate;

  // 响度三分：响且有起伏 = 热情（正）；明显小声（z<-0.45 留平淡舒适带）= 低落（负）；响而平直 = 吼叫（负）
  float loudPos = W_LOUD_POS * clampf(z.loud, 0.0f, 1.5f) * z.express;
  float loudNeg = W_LOUD_NEG * clampf(-z.loud - 0.45f, 0.0f, 1.5f);
  float shout   = PEN_SHOUT * clampf(z.loud - SHOUT_Z_OFFSET, 0.0f, 1.4f) * (1.0f - z.express);
  s += loudPos - loudNeg - shout;

  // 拖沓：句内停顿多
  if (f.pauseRatio > 0.40f) {
    float pz = (f.pauseRatio - 0.40f) / 0.40f;
    s -= PEN_PAUSE * (pz > 1.0f ? 1.0f : pz);
  }

  s *= PROSODY_GAIN;
  return clampf(s, -1.0f, 1.0f);
}

void prosodyLearn(const ProsodyFeat &f, bool strong) {
  if (!f.valid) return;
  // 语气强烈（|情绪分| 大）的句子不参与基线学习，否则基线会被「一直很开心」带偏
  if (strong && gBase.ready) return;

  // 削波的句子不参与基线学习（音量与起伏都失真）
  if (f.clipped) return;

  if (!gBase.ready) {
    gBase.f0 = f.f0Mean;
    gBase.var = f.f0Range;
    gBase.rate = f.rate;
    gBase.loud = clampf(f.rmsMean, BASE_LOUD_MIN, BASE_LOUD_MAX);
    gBase.ready = true;
    gBase.n = 1;
    return;
  }
  float a = (gBase.n < BASE_FAST_N) ? BASE_ALPHA_FAST : BASE_ALPHA_SLOW;
  gBase.f0   += a * (f.f0Mean - gBase.f0);
  gBase.var  += a * (f.f0Range - gBase.var);
  gBase.rate += a * (f.rate - gBase.rate);
  gBase.loud += a * (f.rmsMean - gBase.loud);
  gBase.loud = clampf(gBase.loud, BASE_LOUD_MIN, BASE_LOUD_MAX);
  if (gBase.n < 60000) gBase.n++;
}

ToneKind prosodyToneKind(const ProsodyFeat &f, float valence) {
  ProsodyZ z;
  if (!prosodyZ(f, z)) return TONE_FLAT;
  // 又响又平直 → 吼叫（优先判；阈值与 prosodyValence 里的吼叫惩罚保持一致）
  if (!f.clipped && z.loud > SHOUT_Z_OFFSET && z.express < 0.5f) return TONE_SHOUT;
  if (valence > 0.15f) return TONE_UP;
  if (valence < -0.15f) return (z.loud < -0.2f || z.rate < -0.3f) ? TONE_SAD : TONE_NEG;
  return TONE_FLAT;
}
