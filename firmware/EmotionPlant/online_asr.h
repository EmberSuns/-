// =====================================================================
// online_asr.h —— 可选 Wi-Fi 在线 ASR 增强（分层识别第 ② 层，默认关闭）
// ---------------------------------------------------------------------
// 分层方案：
//   ① 默认：本地离线 KWS（MFCC + DTW），零网络、可解释、可教学，保证断网闭环
//   ② 可选：Wi-Fi 在线 ASR 识别整句——通过 ENABLE_ONLINE_ASR=1 编译开启，
//      把录音 PCM 上传到自建/云端 ASR 接口；任何失败或超过 3 秒超时都会
//      立即返回失败，由主流程降级为离线 KWS 结果（或提示没听清）。
// 当前构建：ENABLE_ONLINE_ASR=0，不依赖任何网络库；调用立即返回，耗时≈0ms。
// =====================================================================
#ifndef ONLINE_ASR_H
#define ONLINE_ASR_H

#include <Arduino.h>
#include "config.h"

enum OnlineAsrResult : uint8_t {
  ONLINE_ASR_DISABLED = 0,  // 编译开关关闭：直接走离线
  ONLINE_ASR_OK = 1,        // 在线识别成功，outText 为整句文本
  ONLINE_ASR_TIMEOUT = 2,   // 超过 ONLINE_ASR_TIMEOUT_MS（3 秒）主动放弃
  ONLINE_ASR_ERROR = 3      // 未联网 / 接口错误 → 降级
};

// 尝试在线识别整句：返回 OK 时 outText 填入 UTF-8 整句；任何非 OK 结果调用方都走离线识别
OnlineAsrResult onlineAsrRecognize(const int16_t *pcm, uint32_t samples,
                                   char *outText, size_t outSize);
bool onlineAsrAvailable();  // 当前固件是否编入在线 ASR

#endif // ONLINE_ASR_H