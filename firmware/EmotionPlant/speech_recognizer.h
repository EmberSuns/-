// =====================================================================
// speech_recognizer.h —— 离线关键词识别（MFCC + DTW 模板匹配）
// ---------------------------------------------------------------------
// 方案理由：
//   · 完全离线、零网络依赖，断网也能完成「说话 → 识别 → 喂养」闭环
//   · 16 个固定词、每词 8 条多声线 TTS 模板（见 generated/kws_templates.h）
//   · MFCC 参数与 Python 生成脚本 tools/make_kws_templates.py 逐公式一致
//   · 支持 `teach <词号>` 现场录一条个人声纹加入模板库（掉电丢失，可重教）
// 识别流程：
//   VAD（20 分位噪声底 + 自适应门限）→ 裁剪 → MFCC(12 维, CMN, Q4) → 对 128 条内置模板
//   + 个人模板逐一算 L1-DTW → 取全局最小距离；≤ KWS_ACCEPT_DIST 判命中，否则 UNKNOWN
// =====================================================================
#ifndef SPEECH_RECOGNIZER_H
#define SPEECH_RECOGNIZER_H

#include <Arduino.h>
#include "config.h"

// 识别状态
enum KwsStatus : uint8_t {
  KWS_OK = 0,        // 命中词表
  KWS_UNKNOWN = 1,   // 有人声但不在词表（或距离超过阈值）
  KWS_NO_VOICE = 2,  // VAD 判断没人说话（仅底噪）
  KWS_TOO_SHORT = 3, // 声音太短/有效帧不足
  KWS_ERROR = 4      // 其他错误（帧数超限等）
};

// 识别结果与耗时/调试指标
struct KwsResult {
  KwsStatus status;
  uint8_t wordId;        // 0..15，未命中为 0xFF
  float bestDist;        // 全局最小 DTW 距离
  float secondDist;      // 次优“词”的最小距离（用于 margin 评估）
  float margin;          // secondDist - bestDist
  uint8_t nearWordId;    // UNKNOWN 时距离最近的词 id（仅日志调试，不触发喂养）
  uint16_t inFrames;     // VAD 裁剪后的 MFCC 帧数
  uint16_t activeFrames; // VAD 活跃小帧数
  uint16_t recSamples;   // 输入样本数
  float noiseFloor;      // 20 分位噪声底
  float gate;            // VAD 门限
  uint32_t mfccUs;       // VAD + MFCC 耗时（微秒）
  uint32_t dtwUs;        // DTW 匹配耗时（微秒）
  uint32_t totalUs;      // 总耗时（微秒）
  char text[24];         // 命中的词（UTF-8）
  // 调试用：前 3 个候选词及其距离（即使 UNKNOWN 也能看出「差多少、像哪个词」）
  uint8_t top3Word[3];
  float top3Dist[3];
  float peakRms;         // 录音期间最大小帧 RMS（判断音量够不够）
  bool fromUserTpl;      // true=最佳匹配来自用户 teach 的个人声纹模板，false=来自内置 TTS 模板
};

void kwsInit();                                                       // 初始化 FFT/Mel/DCT 表并打印模板数量
const char *kwsWordText(uint8_t wordId);                              // 词表文字（0..15）
uint8_t kwsWordCount();                                               // 16
uint16_t kwsBuiltinTemplateCount();                                   // 128
uint8_t kwsUserTemplateCount();                                       // 已教学的个人模板数
bool kwsHasUserTemplate(uint8_t wordId);                              // 查询指定词是否已有个人声纹模板

// 对一段 8kHz PCM 做完整离线识别（阻塞约 0.2~0.4 秒，返回后主循环继续）
void kwsRecognize(const int16_t *pcm, uint32_t samples, KwsResult &res);

// 现场教学：从录音中提取 MFCC 并保存为该词的个人模板（每个词 1 条，新教学覆盖旧模板）
// 返回 KWS_OK 表示成功；KWS_NO_VOICE / KWS_TOO_SHORT 表示没录到有效语音；KWS_ERROR 帧数超限等
KwsStatus kwsTeachFromAudio(const int16_t *pcm, uint32_t samples, uint8_t wordId, uint16_t &outFrames);
void kwsClearUserTemplates();

// 个人模板掉电保存：写在内部 Flash 的独立区域（0x60000 起，3 个 8KB 擦除块），
// 上电自动读回；返回已恢复的模板数（0 表示没有存档或校验失败）
uint8_t kwsLoadUserTemplates();
bool kwsSaveUserTemplates();

#endif // SPEECH_RECOGNIZER_H