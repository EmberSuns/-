// =====================================================================
// speech_recognizer.cpp —— 离线 KWS（MFCC + DTW）固件端实现
// ---------------------------------------------------------------------
// 与 tools/make_kws_templates.py 的常量/步骤一一对应：
//   8kHz · 25ms 帧(200) · 10ms 帧移(80) · FFT 256 · 20 Mel 滤波器(100~3800Hz)
//   预加重 0.97 · 帧内去均值 · Hamming · 功率谱 /FFT_N · log(max(e,1e-6))
//   DCT-II C1..C12 · 句级 CMN · Q4 量化 int8
// VAD：
//   80 样本小帧 RMS → 20 分位噪声底 → gate=max(120, noise*2.2+30)
//   活跃小帧按间隔 ≤150ms 聚类，取总能量最大的聚类（避免偶发噪声拉长跨度）
//   聚类跨度 ≥12 帧才算有效语音；首尾各留 12 帧余量；输入最多 120 帧（1.2s）
// 性能：
//   DTW 用 int32 动态规划 + Cortex-M4 DSP 指令 USAD8 一次算 4 维 L1 距离，
//   超阈值/超当前最优的模板提前剪枝（branch-and-bound），真机单次识别 <0.6s
// =====================================================================
#include "speech_recognizer.h"
#include "generated/kws_templates.h"
#include "nvm_util.h"

// ---------------- 前端常量（与 Python 脚本严格一致） ----------------
static const float SR = 8000.0f;
static const uint16_t FRAME_LEN_S = 200;          // 25ms 分析窗采样数
static const uint16_t FRAME_SHIFT_S = 80;         // 10ms 帧移采样数
static const uint16_t FFT_N_S = 256;
static const uint8_t N_MEL_S = 20;
static const uint8_t DIM_S = 12;
static const float PREEMPH_S = 0.97f;
static const float FMIN_S = 100.0f;
static const float FMAX_S = 3800.0f;
static const float QUANT_Q = 4.0f;
static const uint16_t VAD_PAD_FRAMES = 12;
static const uint16_t VAD_MIN_ACTIVE = 12;
static const float VAD_ABS_GATE = 90.0f;   // 绝对门限下限（原 120）：实测安静环境自适应门限≈100，
                                          // 轻声/远距离说话会被 120 挡在门外，放宽到 90 留出余量
static const uint16_t MAX_INPUT_FRAMES = 120;   // 关键词最长 1.2s（原 240 帧会让 DTW 慢 2 倍且易受噪声拖尾影响）
static const int16_t VAD_MAX_GAP = 15;           // 同一句内允许的静音间隙（小帧数，15×10ms=150ms）

// ---------------- 词表（顺序必须与 kws_templates.h 的 wordId 一致） ----------------
static const char *const KWS_WORDS[KWS_WORD_COUNT] = {
  "你好", "真棒", "喜欢你", "谢谢", "开心", "漂亮", "可爱", "加油",
  "讨厌", "闭嘴", "笨蛋", "坏蛋", "走开", "晚安", "再见", "安静"
};

// ---------------- 前端查表（kwsInit 时生成一次，常驻 RAM） ----------------
// 稀疏 Mel 滤波器组：每个三角滤波器仅在少数相邻 FFT 频点非零（其余 >90% 为 0）。
// 全部 20 带的非零权重总计不超过 2×129 = 258 个（留 288 浮点余量，约 1.2KB），
// 相比 20×129 稠密矩阵（10,320B）省下约 9KB RAM，同时点积速度提升约 9 倍。
static const uint16_t MEL_NNZ_MAX = 288;
struct MelBandSparse {
  uint8_t startBin;    // 该带首个非零 FFT 频点下标
  uint8_t len;         // 连续非零频点数量
  uint16_t offset;     // 在 gMelWeights 中的起始偏移
};
static MelBandSparse gMelBands[N_MEL_S];
static float gMelWeights[MEL_NNZ_MAX];
static float gDct[DIM_S][N_MEL_S];               // 12×20
static float gHamming[FRAME_LEN_S];              // 200
static uint8_t gBitRev[FFT_N_S];                 // 256 点 FFT 位反转表
static float gCos[FFT_N_S / 2];                  // 旋转因子 cos
static float gSin[FFT_N_S / 2];                  // 旋转因子 sin

// ---------------- 复用工作区（静态分配，避免占栈） ----------------
static float gCep[MAX_INPUT_FRAMES][DIM_S];      // 原倒谱（未 CMN/未量化）
alignas(4) static int8_t gInFrames[MAX_INPUT_FRAMES][DIM_S]; // CMN+量化后的输入帧（12 字节对齐，便于 USAD8 读取）
static int32_t gDpPrev[MAX_INPUT_FRAMES + 2];
static int32_t gDpCur[MAX_INPUT_FRAMES + 2];
static float gRmsSmall[MIC_MAX_SAMPLES / FRAME_SHIFT_S + 2];
static float gRmsSorted[MIC_MAX_SAMPLES / FRAME_SHIFT_S + 2];

// ---------------- 个人教学模板库（RAM，掉电丢失） ----------------
static const uint8_t USER_MAX_FRAMES = 96;
static float gLastPeakRms = 0.0f;   // 最近一次 VAD 的最大小帧 RMS（调试用）

struct UserTemplateSlot {
  uint8_t valid;                         // 1=该词已有个人模板
  uint8_t frames;                        // 帧数
  int8_t data[USER_MAX_FRAMES * DIM_S];  // 与内置模板同为 Q4 int8
};
static UserTemplateSlot gUserSlots[KWS_WORD_COUNT];

// ---------------- 小工具 ----------------
static inline float hzToMel(float hz) {
  return 2595.0f * log10f(1.0f + hz / 700.0f);
}
static inline float melToHz(float mel) {
  return 700.0f * (powf(10.0f, mel / 2595.0f) - 1.0f);
}

// 初始化所有前端查表（只在 setup 调用一次）
void kwsInit() {
  memset(gUserSlots, 0, sizeof(gUserSlots));

  // 1) 稀疏 Mel 三角滤波器：Hz 域等间隔，按行归一化，仅保存非零区间（与 Python build_mel_fb 数值一致）
  float fminMel = hzToMel(FMIN_S);
  float fmaxMel = hzToMel(FMAX_S);
  uint16_t melCursor = 0;
  float rowTmp[FFT_N_S / 2 + 1];
  for (uint8_t m = 0; m < N_MEL_S; m++) {
    float lo = melToHz(fminMel + (fmaxMel - fminMel) * (float)m / (float)(N_MEL_S + 1));
    float ce = melToHz(fminMel + (fmaxMel - fminMel) * (float)(m + 1) / (float)(N_MEL_S + 1));
    float hi = melToHz(fminMel + (fmaxMel - fminMel) * (float)(m + 2) / (float)(N_MEL_S + 1));
    float sum = 0.0f;
    int16_t firstBin = -1, lastBin = -1;
    for (uint16_t b = 0; b <= FFT_N_S / 2; b++) {
      float f = (float)b * (SR / (float)FFT_N_S);
      float up = (f - lo) / fmaxf(1e-6f, ce - lo);
      float dn = (hi - f) / fmaxf(1e-6f, hi - ce);
      float v = fminf(up, dn);
      if (v < 0.0f) v = 0.0f;
      rowTmp[b] = v;
      if (v > 0.0f) {
        if (firstBin < 0) firstBin = (int16_t)b;
        lastBin = (int16_t)b;
        sum += v;
      }
    }
    if (sum < 1e-6f) sum = 1e-6f;
    gMelBands[m].offset = melCursor;
    if (firstBin >= 0 && lastBin >= firstBin) {
      gMelBands[m].startBin = (uint8_t)firstBin;
      uint8_t len = (uint8_t)(lastBin - firstBin + 1);
      if ((uint16_t)(melCursor + len) > MEL_NNZ_MAX) len = (uint8_t)(MEL_NNZ_MAX - melCursor);
      gMelBands[m].len = len;
      for (uint8_t k = 0; k < len; k++) {
        gMelWeights[melCursor++] = rowTmp[firstBin + k] / sum;
      }
    } else {
      gMelBands[m].startBin = 0;
      gMelBands[m].len = 0;
    }
  }

  // 2) DCT-II 矩阵：gDct[d][m] = cos(pi*(d+1)*(m+0.5)/M) * sqrt(2/M)
  for (uint8_t d = 0; d < DIM_S; d++) {
    for (uint8_t m = 0; m < N_MEL_S; m++) {
      gDct[d][m] = cosf(PI * (float)(d + 1) * ((float)m + 0.5f) / (float)N_MEL_S)
                   * sqrtf(2.0f / (float)N_MEL_S);
    }
  }

  // 3) Hamming 窗（与 numpy.hamming 同公式）
  for (uint16_t i = 0; i < FRAME_LEN_S; i++) {
    gHamming[i] = 0.54f - 0.46f * cosf(2.0f * PI * (float)i / (float)(FRAME_LEN_S - 1));
  }

  // 4) 8 位位反转表与 FFT 旋转因子
  for (uint16_t i = 0; i < FFT_N_S; i++) {
    uint8_t v = (uint8_t)i, r = 0;
    for (uint8_t b = 0; b < 8; b++) { r = (uint8_t)((r << 1) | (v & 1)); v >>= 1; }
    gBitRev[i] = r;
  }
  for (uint16_t k = 0; k < FFT_N_S / 2; k++) {
    float ang = 2.0f * PI * (float)k / (float)FFT_N_S;
    gCos[k] = cosf(ang);
    gSin[k] = sinf(ang);
  }
}

const char *kwsWordText(uint8_t wordId) {
  if (wordId >= KWS_WORD_COUNT) return "";
  return KWS_WORDS[wordId];
}
uint8_t kwsWordCount() { return KWS_WORD_COUNT; }
uint16_t kwsBuiltinTemplateCount() { return (uint16_t)KWS_TEMPLATE_COUNT; }

uint8_t kwsUserTemplateCount() {
  uint8_t c = 0;
  for (uint8_t i = 0; i < KWS_WORD_COUNT; i++) {
    if (gUserSlots[i].valid) c++;
  }
  return c;
}

bool kwsHasUserTemplate(uint8_t wordId) {
  return (wordId < KWS_WORD_COUNT) && (gUserSlots[wordId].valid != 0);
}

void kwsClearUserTemplates() {
  memset(gUserSlots, 0, sizeof(gUserSlots));
}

// 256 点原地基 2 FFT（输入实部/虚部，输出同数组）
static void fft256(float *re, float *im) {
  // 位反转置换
  for (uint16_t i = 0; i < FFT_N_S; i++) {
    uint16_t j = gBitRev[i];
    if (i < j) {
      float t = re[i]; re[i] = re[j]; re[j] = t;
      t = im[i]; im[i] = im[j]; im[j] = t;
    }
  }
  // 蝶形运算
  for (uint16_t len = 2; len <= FFT_N_S; len <<= 1) {
    uint16_t half = len >> 1;
    uint16_t step = FFT_N_S / len;
    for (uint16_t i = 0; i < FFT_N_S; i += len) {
      for (uint16_t k = 0; k < half; k++) {
        float wr = gCos[k * step];
        float wi = -gSin[k * step];
        uint16_t a = i + k;
        uint16_t b = i + k + half;
        float tr = re[b] * wr - im[b] * wi;
        float ti = re[b] * wi + im[b] * wr;
        re[b] = re[a] - tr;
        im[b] = im[a] - ti;
        re[a] += tr;
        im[a] += ti;
      }
    }
  }
}

// 在纯计算帧上执行「帧内去均值 → Hamming → 补零 FFT → Mel → log → DCT」得到一帧 12 维倒谱
static void frameToCepstrum(float *frame, float *outCep) {
  // 帧内去均值（对预加重后的 200 点）
  float mean = 0.0f;
  for (uint16_t i = 0; i < FRAME_LEN_S; i++) mean += frame[i];
  mean /= (float)FRAME_LEN_S;

  // Hamming 窗 + 补零到 256 点（复用 frame 数组，调用方每次会重新填 200 点）
  static float re[FFT_N_S], im[FFT_N_S];
  for (uint16_t i = 0; i < FRAME_LEN_S; i++) {
    re[i] = (frame[i] - mean) * gHamming[i];
    im[i] = 0.0f;
  }
  for (uint16_t i = FRAME_LEN_S; i < FFT_N_S; i++) {
    re[i] = 0.0f;
    im[i] = 0.0f;
  }
  fft256(re, im);

  // 功率谱 / FFT_N，经 Mel 滤波器组取 log 能量
  static float power[FFT_N_S / 2 + 1];
  for (uint16_t b = 0; b <= FFT_N_S / 2; b++) {
    power[b] = (re[b] * re[b] + im[b] * im[b]) / (float)FFT_N_S;
  }
  float logMel[N_MEL_S];
  for (uint8_t m = 0; m < N_MEL_S; m++) {
    const MelBandSparse &mb = gMelBands[m];
    const float *w = &gMelWeights[mb.offset];
    const float *p = &power[mb.startBin];
    float e = 0.0f;
    for (uint8_t k = 0; k < mb.len; k++) e += p[k] * w[k];
    if (e < 1e-6f) e = 1e-6f;
    logMel[m] = logf(e);
  }
  // DCT-II 取 C1..C12
  for (uint8_t d = 0; d < DIM_S; d++) {
    float c = 0.0f;
    for (uint8_t m = 0; m < N_MEL_S; m++) c += logMel[m] * gDct[d][m];
    outCep[d] = c;
  }
}

// VAD + MFCC 统一入口：
//   输入 pcm[0..samples)；输出 res 中 VAD/帧数状态，以及 gInFrames/outFrames
//   返回 KWS_OK 表示成功提取到至少 3 帧；否则返回具体失败原因
static KwsStatus vadAndMfcc(const int16_t *pcm, uint32_t samples, uint16_t &outFrames,
                            uint16_t &outActiveFrames, float &outNoise, float &outGate) {
  outFrames = 0;
  outActiveFrames = 0;
  outNoise = 0.0f;
  outGate = 0.0f;
  if (samples > MIC_MAX_SAMPLES) samples = MIC_MAX_SAMPLES;
  if (samples < FRAME_LEN_S + FRAME_SHIFT_S * VAD_MIN_ACTIVE) return KWS_TOO_SHORT;

  // ---------- 1) 10ms 小帧 RMS（80 点，去均值） ----------
  uint16_t smallCount = (uint16_t)(samples / FRAME_SHIFT_S);
  if (smallCount > (MIC_MAX_SAMPLES / FRAME_SHIFT_S)) smallCount = MIC_MAX_SAMPLES / FRAME_SHIFT_S;
  for (uint16_t f = 0; f < smallCount; f++) {
    const int16_t *seg = pcm + (uint32_t)f * FRAME_SHIFT_S;
    float sum = 0.0f;
    for (uint16_t i = 0; i < FRAME_SHIFT_S; i++) sum += (float)seg[i];
    float mean = sum / (float)FRAME_SHIFT_S;
    float sq = 0.0f;
    for (uint16_t i = 0; i < FRAME_SHIFT_S; i++) {
      float d = (float)seg[i] - mean;
      sq += d * d;
    }
    float r = sqrtf(sq / (float)FRAME_SHIFT_S);
    gRmsSmall[f] = r;
    gRmsSorted[f] = r;
  }

  // ---------- 2) 20 分位噪声底（线性插值，与 numpy.percentile 默认行为一致） ----------
  for (uint16_t i = 1; i < smallCount; i++) {  // 插入排序（最多 240 个元素，耗时可忽略）
    float key = gRmsSorted[i];
    int j = (int)i - 1;
    while (j >= 0 && gRmsSorted[j] > key) {
      gRmsSorted[j + 1] = gRmsSorted[j];
      j--;
    }
    gRmsSorted[j + 1] = key;
  }
  float rank = 0.2f * (float)(smallCount - 1);
  uint16_t lo = (uint16_t)rank;
  float frac = rank - (float)lo;
  float noise = gRmsSorted[lo];
  if (lo + 1 < smallCount) noise = gRmsSorted[lo] + (gRmsSorted[lo + 1] - gRmsSorted[lo]) * frac;
  float gate = noise * 2.2f + 30.0f;
  if (gate < VAD_ABS_GATE) gate = VAD_ABS_GATE;
  // 记录整段录音的最大小帧 RMS（调试用：判断「音量够不够」）
  gLastPeakRms = 0.0f;
  for (uint16_t f = 0; f < smallCount; f++) if (gRmsSmall[f] > gLastPeakRms) gLastPeakRms = gRmsSmall[f];
  outNoise = noise;
  outGate = gate;

  // ---------- 3) 活跃小帧聚类：取总能量最大的语音段 ----------
  // 旧实现用“第一帧活跃到最后帧活跃”的跨度，环境里偶发的噪声尖峰会把 0.5s 的词
  // 拉成 2.3s，导致 DTW 既慢又失配。这里把间隔 ≤ VAD_MAX_GAP 的活跃帧归为同一句，
  // 按 RMS 平方和（能量）挑出真正的说话段，再取它的首尾作为裁剪边界。
  float bestEnergy = -1.0f;
  int firstActive = -1, lastActive = -1;
  int clusterStart = -1, clusterLast = -1;
  float clusterEnergy = 0.0f;
  bool anyActive = false;
  for (uint16_t f = 0; f < smallCount; f++) {
    if (gRmsSmall[f] > gate) {
      anyActive = true;
      if (clusterStart < 0 || (int)f - clusterLast > VAD_MAX_GAP) {
        clusterStart = (int)f;        // 新聚类开始
        clusterEnergy = 0.0f;
      }
      clusterLast = (int)f;
      clusterEnergy += gRmsSmall[f] * gRmsSmall[f];
      if ((int)f - clusterStart + 1 >= (int)VAD_MIN_ACTIVE && clusterEnergy > bestEnergy) {
        bestEnergy = clusterEnergy;
        firstActive = clusterStart;
        lastActive = clusterLast;
      }
    }
  }
  if (!anyActive) return KWS_NO_VOICE;
  if (firstActive < 0) return KWS_TOO_SHORT;   // 有声音但持续太短
  int span = lastActive - firstActive + 1;
  outActiveFrames = (uint16_t)span;

  // ---------- 4) 裁剪：首尾各留 12 个小帧余量 ----------
  int32_t sSub = (int32_t)(firstActive - (int)VAD_PAD_FRAMES);
  if (sSub < 0) sSub = 0;
  int32_t eSub = (int32_t)(lastActive + 1 + (int)VAD_PAD_FRAMES);
  if (eSub > (int32_t)smallCount) eSub = (int32_t)smallCount;
  uint32_t start = (uint32_t)sSub * FRAME_SHIFT_S;
  uint32_t end = (uint32_t)eSub * FRAME_SHIFT_S;
  if (end > samples) end = samples;
  if (end - start < FRAME_LEN_S + 2 * FRAME_SHIFT_S) return KWS_TOO_SHORT;

  // ---------- 5) 预加重 + 分帧 + 每帧倒谱 ----------
  uint16_t nf = 0;
  static float frameBuf[FRAME_LEN_S];
  for (uint32_t s0 = start; s0 + FRAME_LEN_S <= end && nf < MAX_INPUT_FRAMES; s0 += FRAME_SHIFT_S) {
    for (uint16_t i = 0; i < FRAME_LEN_S; i++) {
      uint32_t idx = s0 + i;
      float cur = (float)pcm[idx];
      float prev = (idx > start) ? (float)pcm[idx - 1] : cur;
      frameBuf[i] = cur - PREEMPH_S * prev;
    }
    frameToCepstrum(frameBuf, gCep[nf]);
    nf++;
  }
  if (nf < 3) return KWS_TOO_SHORT;

  // ---------- 6) 句级倒谱均值归一化（CMN）+ Q4 量化 ----------
  float meanCep[DIM_S];
  for (uint8_t d = 0; d < DIM_S; d++) {
    float s = 0.0f;
    for (uint16_t f = 0; f < nf; f++) s += gCep[f][d];
    meanCep[d] = s / (float)nf;
  }
  for (uint16_t f = 0; f < nf; f++) {
    for (uint8_t d = 0; d < DIM_S; d++) {
      long q = lroundf((gCep[f][d] - meanCep[d]) * QUANT_Q);
      if (q > 127) q = 127;
      if (q < -127) q = -127;
      gInFrames[f][d] = (int8_t)q;   // Q4 int8，与模板同格式
    }
  }
  outFrames = nf;
  return KWS_OK;
}

// Cortex-M4 DSP 扩展指令 USAD8：一次算出 4 对无符号字节的 |a-b| 之和。
// 把 int8 有符号值 XOR 0x80 映射成保持大小顺序的无符号字节后，差值绝对值不变，
// 这样 12 维 L1 帧间距离只需 3 条 USAD8 + 3 次字读取，比逐维循环快一个数量级。
static inline uint32_t usad8(uint32_t a, uint32_t b) {
  uint32_t r;
  __asm__("usad8 %0, %1, %2" : "=r"(r) : "r"(a), "r"(b));
  return r;
}

// 取 4 字节并按有符号 int8 的顺序映射成无符号字节（XOR 0x80）
static inline uint32_t load4Signed(const int8_t *p) {
  uint32_t w;
  memcpy(&w, p, 4);   // Cortex-M4 支持非对齐 LDR；memcpy 在 -Os 下编译成单条 ldr
  return w ^ 0x80808080UL;
}

// L1-DTW：输入 int8 帧(帧数 n, 每帧 12 字节)，模板 int8 帧(帧数 m)，返回累计代价 / (n+m)
// 相比全矩阵优化两处：
//   1) Sakoe-Chiba 带宽限制：仅计算对角线附近 ±band 列，减少 ~40% 无意义极端拉伸对齐；
//   2) 上界剪枝（branch-and-bound）：每行最小累计代价单调不减，一旦 > cutoff*(n+m) 立即放弃。
static float dtwDistance(const int8_t *a, uint16_t n, const int8_t *b, uint16_t m, float cutoff) {
  if (n == 0 || m == 0 || n > MAX_INPUT_FRAMES) return 99.0f;
  const int32_t INF = 0x3FFFFFFF;
  const int32_t limit = (int32_t)(cutoff * (float)(n + m));  // 归一化阈值换算成总代价上限
  // 带宽半宽：覆盖两序列长度差 + 12 帧弹性（最少 16 帧），确保起点 (1,1) 与终点 (n,m) 恒在带内
  int16_t diff = (n > m) ? (int16_t)(n - m) : (int16_t)(m - n);
  int16_t band = (int16_t)(diff + 12);
  if (band < 16) band = 16;
  int16_t minBand = (int16_t)(m / n + 2);
  if (band < minBand) band = minBand;

  int32_t *prev = gDpPrev;
  int32_t *cur = gDpCur;
  for (uint16_t j = 0; j <= m; j++) prev[j] = INF;
  prev[0] = 0;
  uint16_t prevHi = 0;

  for (uint16_t i = 1; i <= n; i++) {
    int32_t center = (int32_t)i * (int32_t)m / (int32_t)n;
    int32_t lo = center - band;
    int32_t hi = center + band;
    if (lo < 1) lo = 1;
    if (hi > (int32_t)m) hi = (int32_t)m;
    uint16_t jLo = (uint16_t)lo;
    uint16_t jHi = (uint16_t)hi;

    // 补齐 prev 在本行右扩区间的新边界为 INF，避免读到更早行的残留值
    for (uint16_t j = (uint16_t)(prevHi + 1); j <= jHi; j++) prev[j] = INF;
    cur[jLo - 1] = INF;

    int32_t rowMin = INF;
    const int8_t *ai = a + (uint32_t)(i - 1) * DIM_S;
    // 输入帧 3 个 32 位字（12 字节）先读出来，内层循环复用
    uint32_t a0 = load4Signed(ai + 0);
    uint32_t a1 = load4Signed(ai + 4);
    uint32_t a2 = load4Signed(ai + 8);
    for (uint16_t j = jLo; j <= jHi; j++) {
      const int8_t *bj = b + (uint32_t)(j - 1) * DIM_S;
      // 12 维 L1 距离：3 条 USAD8 搞定
      int32_t cost = (int32_t)(usad8(a0, load4Signed(bj + 0)) +
                               usad8(a1, load4Signed(bj + 4)) +
                               usad8(a2, load4Signed(bj + 8)));
      int32_t best = prev[j];
      if (cur[j - 1] < best) best = cur[j - 1];
      if (prev[j - 1] < best) best = prev[j - 1];
      int32_t v = best + cost;
      cur[j] = v;
      if (v < rowMin) rowMin = v;
    }
    if (rowMin > limit) return 99.0f;   // 该模板已不可能低于阈值：剪枝提前退出
    prevHi = jHi;
    int32_t *tmp = prev;
    prev = cur;
    cur = tmp;
  }
  return (float)prev[m] / (float)(n + m);
}

// 完整离线识别：VAD+MFCC → 遍历 16 词 × (内置模板 + 可选个人模板) → 全局最小
void kwsRecognize(const int16_t *pcm, uint32_t samples, KwsResult &res) {
  memset(&res, 0, sizeof(res));
  res.wordId = 0xFF;
  res.nearWordId = 0xFF;
  // 必须先初始化 top3：静音/过短早退时若留为 0，日志会打出「你好:0.0」，且上层可能误读第 0 词
  for (uint8_t k = 0; k < 3; k++) { res.top3Word[k] = 0xFF; res.top3Dist[k] = 99.0f; }
  res.recSamples = (uint16_t)((samples > 0xFFFF) ? 0xFFFF : samples);
  uint32_t t0 = micros();

  uint16_t inFrames = 0, activeFrames = 0;
  float noise = 0.0f, gate = 0.0f;
  KwsStatus st = vadAndMfcc(pcm, samples, inFrames, activeFrames, noise, gate);
  res.inFrames = inFrames;
  res.activeFrames = activeFrames;
  res.peakRms = gLastPeakRms;      // 早退（NO_VOICE/TOO_SHORT）时也要带上峰值音量，便于排查
  res.noiseFloor = noise;
  res.gate = gate;
  res.mfccUs = micros() - t0;
  if (st != KWS_OK) {
    res.status = st;
    res.totalUs = micros() - t0;
    return;
  }

  // DTW 阶段：逐词统计最佳距离，并记录该词最佳匹配是否来自个人教学模板
  uint32_t t1 = micros();
  float wordBest[KWS_WORD_COUNT];
  bool wordFromUser[KWS_WORD_COUNT];
  for (uint8_t w = 0; w < KWS_WORD_COUNT; w++) { wordBest[w] = 99.0f; wordFromUser[w] = false; }

  // 剪枝上限必须覆盖「语气放宽区间 + 次优余量」，否则 33~37 之间的模板会被提前剪成 99，
  // 导致 decideWordWithTone 的 PROSODY_RELAX_DIST 失效且 margin 失真
  const float dtwCutoff = KWS_ACCEPT_DIST + (PROSODY_ENABLE ? PROSODY_RELAX_DIST : 0.0f) + 1.0f;

  // 读取内置模板元数据（PROGMEM）并逐条 DTW；SAMD51 的 Flash 可直接寻址
  for (uint16_t ti = 0; ti < KWS_TEMPLATE_COUNT; ti++) {
    uint32_t off = pgm_read_dword(&KWS_TEMPLATES[ti].offset);
    uint16_t fr = pgm_read_word(&KWS_TEMPLATES[ti].frames);
    uint8_t wid = pgm_read_byte(&KWS_TEMPLATES[ti].wordId);
    const int8_t *tpl = (const int8_t *)&KWS_TEMPLATE_DATA[off];
    float d = dtwDistance(&gInFrames[0][0], inFrames, tpl, fr, dtwCutoff);
    if (d < wordBest[wid]) { wordBest[wid] = d; wordFromUser[wid] = false; }
  }
  // 个人教学模板（与内置模板一起取最小）
  for (uint8_t w = 0; w < KWS_WORD_COUNT; w++) {
    if (!gUserSlots[w].valid) continue;
    float d = dtwDistance(&gInFrames[0][0], inFrames,
                          (const int8_t *)gUserSlots[w].data, gUserSlots[w].frames, dtwCutoff);
    if (d < wordBest[w]) { wordBest[w] = d; wordFromUser[w] = true; }
  }

  // 找全局最优词与次优词
  float best = 99.0f, second = 99.0f;
  int bestWord = -1;
  for (uint8_t w = 0; w < KWS_WORD_COUNT; w++) {
    float d = wordBest[w];
    if (d < best) {
      second = best;
      best = d;
      bestWord = (int)w;
    } else if (d < second) {
      second = d;
    }
  }
  // 前 3 个候选词（调试用）：即使判 UNKNOWN，也能从日志看出「最像哪个词、差多少」
  for (uint8_t k = 0; k < 3; k++) { res.top3Word[k] = 0xFF; res.top3Dist[k] = 99.0f; }
  for (uint8_t w = 0; w < KWS_WORD_COUNT; w++) {
    float d = wordBest[w];
    for (uint8_t k = 0; k < 3; k++) {
      if (d < res.top3Dist[k]) {
        for (uint8_t j = 2; j > k; j--) { res.top3Dist[j] = res.top3Dist[j - 1]; res.top3Word[j] = res.top3Word[j - 1]; }
        res.top3Dist[k] = d;
        res.top3Word[k] = w;
        break;
      }
    }
  }
  res.peakRms = gLastPeakRms;

  res.dtwUs = micros() - t1;
  res.totalUs = micros() - t0;
  res.bestDist = best;
  res.secondDist = second;
  res.margin = second - best;

  // 命中判定：距离≤阈值 且 与次优词差距≥margin。
  // margin 门限用于拒绝“两个词都差不多像”的模糊录音（实测噪声音节会出现 0.3~0.4 的
  // 极小 margin，此时即使低于阈值也多为误识别，判 UNKNOWN 让用户重说更安全）。
  if (bestWord >= 0 && best <= KWS_ACCEPT_DIST && (second - best) >= KWS_MIN_MARGIN) {
    res.status = KWS_OK;
    res.wordId = (uint8_t)bestWord;
    res.fromUserTpl = wordFromUser[bestWord];
    strncpy(res.text, KWS_WORDS[bestWord], sizeof(res.text) - 1);
    res.text[sizeof(res.text) - 1] = 0;
  } else {
    res.status = KWS_UNKNOWN;
    res.wordId = 0xFF;
    res.fromUserTpl = false;
    res.nearWordId = (bestWord >= 0) ? (uint8_t)bestWord : 0xFF;   // 调试用：最近词（不参与喂养）
  }
}

// 现场教学：从录音提取 MFCC，存入对应词位的个人模板槽
KwsStatus kwsTeachFromAudio(const int16_t *pcm, uint32_t samples, uint8_t wordId, uint16_t &outFrames) {
  outFrames = 0;
  if (wordId >= KWS_WORD_COUNT) return KWS_ERROR;
  uint16_t nf = 0, active = 0;
  float noise = 0, gate = 0;
  KwsStatus st = vadAndMfcc(pcm, samples, nf, active, noise, gate);
  if (st != KWS_OK) return st;
  if (nf > USER_MAX_FRAMES) {
    // 个人模板槽固定 96 帧（约 1 秒语音）；超长录音不接收，提示重录短一点的词
    outFrames = nf;
    return KWS_ERROR;
  }
  UserTemplateSlot &slot = gUserSlots[wordId];
  memset(&slot, 0, sizeof(slot));
  slot.valid = 1;
  slot.frames = (uint8_t)nf;
  for (uint16_t f = 0; f < nf; f++) {
    for (uint8_t d = 0; d < DIM_S; d++) slot.data[f * DIM_S + d] = (int8_t)gInFrames[f][d];
  }
  outFrames = nf;
  return KWS_OK;
}

// =====================================================================
// 个人模板掉电保存（内部 Flash 独立区域）
// ---------------------------------------------------------------------
// 区域：0x68000 起 3 个 8KB 擦除块（24KB，0x68000..0x6DFFF）。
// 从原 0x60000 后移 32KB，给固件代码腾出充裕空间；上电若新地址无数据会自动尝试从旧址
// 0x60000 无损迁移到 0x68000，保留用户已录的个人声纹。
// =====================================================================
#define KWS_TPL_FLASH_ADDR       0x00068000UL
#define KWS_TPL_LEGACY_ADDR      0x00060000UL
#define KWS_TPL_BLOCK_BYTES      8192UL
#define KWS_TPL_BLOCKS           3
#define KWS_TPL_PAGE_BYTES       512UL
#define KWS_TPL_MAGIC            0x4B545031UL   // 'KTP1'
#define KWS_TPL_VERSION          1

extern "C" char __etext;   // 链接脚本提供的代码段末尾，用于安全检查旧址是否已被固件占用

struct TplHeader {
  uint32_t magic;
  uint16_t version;
  uint16_t validCount;     // 有效模板数（仅用于日志/校验）
  uint32_t payloadBytes;   // 必须等于 sizeof(gUserSlots)
  uint32_t checksum;       // 载荷的 FNV-1a
};

static uint32_t tplChecksum(const uint8_t *p, uint32_t n) {
  uint32_t h = 2166136261UL;
  for (uint32_t i = 0; i < n; i++) { h ^= p[i]; h *= 16777619UL; }
  return h;
}

bool kwsSaveUserTemplates() {
  uint8_t page[KWS_TPL_PAGE_BYTES];   // 栈缓冲，不再常驻 512B BSS
  TplHeader h;
  memset(&h, 0, sizeof(h));
  h.magic = KWS_TPL_MAGIC;
  h.version = KWS_TPL_VERSION;
  h.payloadBytes = (uint32_t)sizeof(gUserSlots);
  h.checksum = tplChecksum((const uint8_t *)gUserSlots, h.payloadBytes);
  uint8_t cnt = 0;
  for (uint8_t w = 0; w < KWS_WORD_COUNT; w++) if (gUserSlots[w].valid) cnt++;
  h.validCount = cnt;

  const uint8_t *payload = (const uint8_t *)gUserSlots;
  const uint32_t total = (uint32_t)sizeof(h) + h.payloadBytes;
  const uint32_t pages = (total + KWS_TPL_PAGE_BYTES - 1) / KWS_TPL_PAGE_BYTES;
  if (pages > (KWS_TPL_BLOCKS * KWS_TPL_BLOCK_BYTES) / KWS_TPL_PAGE_BYTES) return false;   // 区域不够

  // 复用 nvm_util.h 的 NVMCTRL 底层操作，避免重复维护多套擦写驱动
  uint16_t ctrlaSave = nvmuBegin();
  bool ok = true;
  // 1) 擦除 3 个 8KB 块
  for (uint8_t b = 0; b < KWS_TPL_BLOCKS && ok; b++) {
    ok = nvmuEraseBlock(KWS_TPL_FLASH_ADDR + b * KWS_TPL_BLOCK_BYTES);
  }
  // 2) 逐页写入（页缓冲填满 0xFF，尾部保持擦除态）
  for (uint32_t pg = 0; pg < pages && ok; pg++) {
    uint32_t off = pg * KWS_TPL_PAGE_BYTES;
    memset(page, 0xFF, sizeof(page));
    for (uint32_t i = 0; i < KWS_TPL_PAGE_BYTES; i++) {
      uint32_t idx = off + i;
      if (idx < sizeof(h)) page[i] = ((const uint8_t *)&h)[idx];
      else if (idx < total) page[i] = payload[idx - sizeof(h)];
    }
    ok = nvmuWritePage(KWS_TPL_FLASH_ADDR + off, page, KWS_TPL_PAGE_BYTES);
  }
  nvmuEnd(ctrlaSave);
  return ok;
}

static uint8_t loadTemplatesFromAddr(uint32_t baseAddr) {
  const TplHeader *h = (const TplHeader *)baseAddr;
  if (h->magic != KWS_TPL_MAGIC || h->version != KWS_TPL_VERSION) return 0;
  if (h->payloadBytes != (uint32_t)sizeof(gUserSlots)) return 0;
  const uint8_t *payload = (const uint8_t *)(baseAddr + sizeof(TplHeader));
  if (tplChecksum(payload, h->payloadBytes) != h->checksum) return 0;
  memcpy(gUserSlots, payload, sizeof(gUserSlots));
  uint8_t cnt = 0;
  for (uint8_t w = 0; w < KWS_WORD_COUNT; w++) {
    // 合法性兜底：帧数超界或未标记有效的模板一律丢弃，避免用坏数据做 DTW
    if (gUserSlots[w].valid && gUserSlots[w].frames > 0 && gUserSlots[w].frames <= USER_MAX_FRAMES) cnt++;
    else memset(&gUserSlots[w], 0, sizeof(gUserSlots[w]));
  }
  return cnt;
}

uint8_t kwsLoadUserTemplates() {
  uint8_t cnt = loadTemplatesFromAddr(KWS_TPL_FLASH_ADDR);
  if (cnt > 0) return cnt;
  // 首次升级迁移：若旧址 0x60000 未被代码覆盖且存有有效模板，自动搬迁至 0x68000
  if ((uintptr_t)&__etext < KWS_TPL_LEGACY_ADDR) {
    cnt = loadTemplatesFromAddr(KWS_TPL_LEGACY_ADDR);
    if (cnt > 0) kwsSaveUserTemplates();
  }
  return cnt;
}
