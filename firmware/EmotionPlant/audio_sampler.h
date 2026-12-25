// =====================================================================
// audio_sampler.h —— 麦克风 8kHz 定时采样（TC3 中断）
// ---------------------------------------------------------------------
// 硬件：Wio Terminal 板载麦克风 WIO_MIC=39（PORTC30 → ADC1 通道 12），模拟输出带 DC 偏置（真机实测静音基线约 +900~1000，ADC 12 位码）。
// 方案：TC3 16-bit 定时器以 GCLK0(120MHz)/8=15MHz 计数，CC0=1874 → 1875 tick 一次
//       中断 = 8000Hz；ADC 在 audioInit 中配置好后常开，ISR 仅 SWTRIG 触发一次转换并读结果，
//       避免 analogRead() 每次开关 ADC 的同步开销（否则 8kHz 中断会饿死主循环）。
// 说明：蜂鸣器由 sound.cpp 自写的 TC0 方波驱动，互不冲突。
//       光敏传感器（PD1/ADC1 通道 15）与麦克风共用 ADC1，必须用 audioReadAuxAdc()
//       临时切通道采样；不能用 Arduino analogRead()（它会关闭 ADC1 并改走光敏通道）。
// =====================================================================
#ifndef AUDIO_SAMPLER_H
#define AUDIO_SAMPLER_H

#include <Arduino.h>
#include "config.h"

// 录音缓冲（全局静态，约 38.4KB）：主循环直接读取给 KWS 前端
extern int16_t gMicBuf[MIC_MAX_SAMPLES];
extern volatile uint32_t gMicCount;     // 已录样本数
extern volatile bool gMicRecording;     // 是否在录音

void audioInit();                       // 初始化引脚并启动 TC3 8kHz 定时器
void audioStartRecording();             // 清零计数并开始写入录音缓冲
uint32_t audioStopRecording();          // 停止录音并返回录到的样本数
uint32_t audioRecordedCount();          // 当前已录样本数（供 UI/自动停止判断）
float audioLiveRms();                   // 最近 20ms 去均值 RMS（ADC 码），用于实时音量条

// 复用 ADC1 对另一路慢速模拟通道（如光敏 AIN15）做一次采样：
// 内部短暂关中断 → 切 MUXPOS → 丢弃首转换 → 读取结果 → 恢复麦克风通道 → 开中断。
uint16_t audioReadAuxAdc(uint8_t channel);

#endif // AUDIO_SAMPLER_H