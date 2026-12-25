// =====================================================================
// online_asr.cpp —— 在线 ASR 降级适配层实现
// ---------------------------------------------------------------------
// 默认 ENABLE_ONLINE_ASR=0：函数立即返回 DISABLED，不产生任何网络耗时。
// 若开启 ENABLE_ONLINE_ASR=1：此处是接入 Wi-Fi ASR 的唯一入口，需在
// `#if ENABLE_ONLINE_ASR` 分支内引入所用网络库（如 Seeed rpcWiFi + HTTPClient）
// 并实现：连接 Wi-Fi → 8kHz PCM 打包成 WAV → HTTPS POST 到 ASR 服务 →
// 解析返回整句文本；整个过程必须设置 ONLINE_ASR_TIMEOUT_MS=3000ms 超时。
// 超时/断网/解析失败统一返回 TIMEOUT 或 ERROR，主流程会立刻降级到离线 KWS。
// =====================================================================
#include "online_asr.h"

bool onlineAsrAvailable() {
  return ENABLE_ONLINE_ASR != 0;
}

OnlineAsrResult onlineAsrRecognize(const int16_t *pcm, uint32_t samples,
                                   char *outText, size_t outSize) {
  if (outText && outSize > 0) outText[0] = 0;
  (void)pcm;
  (void)samples;
#if !ENABLE_ONLINE_ASR
  // 离线模式：立即降级，不进行任何网络尝试（断网/无库/未配置均可正常工作）
  return ONLINE_ASR_DISABLED;
#else
  // 在线适配层接入点：按设备实际可用的 Wi-Fi/HTTP 库实现，务必遵守 3 秒超时。
  // 当前仓库默认不启用该分支，避免引入未验证的网络依赖。
  return ONLINE_ASR_ERROR;
#endif
}