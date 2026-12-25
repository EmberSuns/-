// =====================================================================
// prosody.h —— 语气/韵律分析（完全离线，不识别文字，只听「怎么说」）
// ---------------------------------------------------------------------
// 路线 3 的核心：手机翻译 App 靠几十 MB 的声学模型 + 语言模型才能听懂整句，
// 这块板子（512KB Flash / 192KB RAM）做不到。但「情绪喂养」真正需要的不是
// 「你说了哪几个字」，而是「这句话是夸我还是骂我」——这可以纯离线做到：
//   · 音高（基频 F0）：夸奖时语调上扬、骂人时语调下压
//   · 语调起伏（半音域）：兴奋时起伏大，压抑/冷漠时平直
//   · 语速（每秒音节数）：开心时快，难过时慢
//   · 响度：偏响=热情；过响 + 语调平 = 吼叫
//   · 句内停顿：拖沓、停顿多 = 消极
// 所有特征都是「相对个人基线」的 z 分数，所以跨说话人天然鲁棒
// （不像 DTW 模板那样依赖声线相似度）。
//
// 使用流程：
//   prosodyInit();
//   prosodyAnalyze(gMicBuf, samples, feat);   // 录音 → 特征
//   float v = prosodyValence(feat);           // 特征 → 情绪分 -1..+1（需先有基线）
//   prosodyLearn(feat, false);                // 用平静的句子慢慢更新个人基线
// =====================================================================
#ifndef PROSODY_H
#define PROSODY_H

#include <Arduino.h>
#include "config.h"

// 一句话的韵律特征（全部由 prosodyAnalyze 一次算出）
struct ProsodyFeat {
  float f0Mean;        // 有声帧基频均值（Hz，去掉最高/最低 20% 后的稳健均值）
  float f0Range;       // 基频半音域 p90-p10（半音）——语调起伏，越大越「有表情」
  float rmsMean;       // 有效帧平均 RMS（ADC 码）——响度
  float rmsPeak;       // 峰值 RMS
  float rate;          // 语速：音节数 / 有效时长（每秒音节）
  float voicedRatio;   // 有效帧中有声帧占比（气声/清辅音多则低）
  float pauseRatio;    // 语句跨度内停顿占比（0 = 连贯，1 = 全是停顿）
  float spanSec;       // 语句跨度（首个有效帧到末个有效帧，秒）
  float clipRatio;     // 削波样本占比（ADC 打到轨上 = 麦克风前置放大饱和）
  uint16_t syllables;  // 检出的音节数
  uint16_t frames;     // 参与分析的帧数
  uint16_t voiced;     // 有声帧数
  bool clipped;        // 是否判定为削波（特征失真，仅作提示）
  bool valid;          // 是否有足够语音（否则其余字段无意义）
};

// 语气类型：决定宠物台词与音效（比单纯的情绪分更「具体」）
enum ToneKind : uint8_t {
  TONE_FLAT = 0,   // 平静/中性
  TONE_UP = 1,     // 上扬、兴奋（夸奖语气）
  TONE_SHOUT = 2,  // 又响又平直（吼叫/凶）
  TONE_SAD = 3,    // 低沉、缓慢、小声（难过/疲惫）
  TONE_NEG = 4     // 其他负面语气
};

void prosodyInit();                                        // 清空个人基线
void prosodyAnalyze(const int16_t *pcm, uint32_t samples, ProsodyFeat &out);  // 提取特征（约 15~30ms）
float prosodyValence(const ProsodyFeat &f);                // 特征 → 情绪分 -1..+1；无基线/无效返回 0
void prosodyLearn(const ProsodyFeat &f, bool strong);      // 更新个人基线（strong=语气强烈时不更新，避免基线被带偏）
void prosodyResetBaseline();                               // 忘掉基线，下一句重新建立
bool prosodyBaselineReady();
uint16_t prosodyBaselineCount();                           // 已学习的句子数
void prosodyGetBaseline(float &f0, float &var, float &rate, float &loud);
void prosodySetBaseline(float f0, float var, float rate, float loud, uint16_t n = 1);   // 设定/恢复基线
ToneKind prosodyToneKind(const ProsodyFeat &f, float valence);          // 特征 + 情绪分 → 语气类型
// 语气回声 / 学舌回话用：把上一次 prosodyAnalyze 的音高轮廓压成 n 段（半音，相对整句均值）。
// 返回实际填了多少段；轮廓太短（没听清）返回 0。
uint8_t prosodyContour(float *outSemi, uint8_t n);
// 植物语学舌回话：根据说话人实际句长与语调，提取 4..maxSegs 个可变段音高轮廓，
// 并输出尾音走势 tailRiseSemi（正=明显疑问上扬调，负=句末降调）
uint8_t prosodyMimicContour(float *outSemi, uint8_t maxSegs, float &tailRiseSemi);

#endif // PROSODY_H
