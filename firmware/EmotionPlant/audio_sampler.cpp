// =====================================================================
// audio_sampler.cpp —— 麦克风 8kHz 定时采样实现
// ---------------------------------------------------------------------
// TC3_Handler 在中断上下文运行，尽量精简：只做 analogRead + 两次写缓冲。
// =====================================================================
#include "audio_sampler.h"
#include <wiring_private.h>   // pinPeripheral() 声明

int16_t gMicBuf[MIC_MAX_SAMPLES];
volatile uint32_t gMicCount = 0;
volatile bool gMicRecording = false;

// 16ms 环形缓冲：无论是否在录音都持续更新，供聆听界面的实时音量条使用
// 编译期校验 MIC_RING_SIZE 必为 2 的幂，否则 ISR 里的位与回绕会截断有效长度
static_assert((MIC_RING_SIZE & (MIC_RING_SIZE - 1)) == 0, "MIC_RING_SIZE must be a power of 2");
static volatile int16_t gRing[MIC_RING_SIZE];
static volatile uint16_t gRingPos = 0;
static Adc *gMicAdc = nullptr;   // 麦克风所在 ADC 实例（WIO 引脚 39 → ADC1），初始化后保持常开

// TC3 中断服务程序：8kHz 定时触发，软件触发一次 ADC 转换并取结果。
// 关键：不能在这里调用 Arduino 的 analogRead()——它会每次开关 ADC 并做两次转换 + 同步等待，
// 耗时超过 125µs 采样周期，会导致 8kHz 中断连续重入、主循环完全饿死。
// 这里只做：清 RESRDY → SWTRIG 启动 → 等待完成（约 12µs）→ 读 RESULT，总耗时约 15µs（占 CPU ~12%）。
void TC3_Handler() {
  if (!TC3->COUNT16.INTFLAG.bit.MC0) return;
  TC3->COUNT16.INTFLAG.reg = TC_INTFLAG_MC0;   // 写 1 清定时器比较标志

  uint16_t raw = 0;
  Adc *adc = gMicAdc;
  if (adc) {
    adc->INTFLAG.reg = ADC_INTFLAG_RESRDY;     // 清掉上一次转换的就绪标志
    adc->SWTRIG.bit.START = 1;                 // 软件触发单次转换
    for (uint16_t guard = 0; guard < 300; guard++) {
      if (adc->INTFLAG.bit.RESRDY) break;      // 12-bit 转换约 12µs，300 次足够
    }
    raw = adc->RESULT.reg;                     // 读 RESULT 同时清 RESRDY
  }
  int16_t v = (int16_t)raw;

  // 写入 20ms 环形缓冲（最新采样覆盖最旧采样）
  gRing[gRingPos] = v;
  gRingPos = (uint16_t)((gRingPos + 1) & (MIC_RING_SIZE - 1));
  // 录音状态下写入主缓冲，录满后不再写入
  if (gMicRecording && gMicCount < MIC_MAX_SAMPLES) {
    gMicBuf[gMicCount] = v;
    gMicCount = gMicCount + 1;
  }
}

void audioInit() {
  analogReadResolution(12);
  pinMode(PIN_MIC, INPUT);
  pinPeripheral(PIN_MIC, PIO_ANALOG);          // 把引脚切到模拟外设（ADC）功能

  // 按 variant 元数据选择 ADC 实例与通道（WIO_MIC=39：PORTC30，PIN_ATTR_ANALOG_ALT → ADC1 通道 12）
  Adc *adc = (g_APinDescription[PIN_MIC].ulPinAttribute & PIN_ATTR_ANALOG) ? ADC0 : ADC1;
  gMicAdc = adc;
  while (adc->SYNCBUSY.reg & ADC_SYNCBUSY_INPUTCTRL) {}
  adc->INPUTCTRL.bit.MUXPOS = g_APinDescription[PIN_MIC].ulADCChannelNumber;
  while (adc->SYNCBUSY.reg & ADC_SYNCBUSY_ENABLE) {}
  adc->CTRLA.bit.ENABLE = 1;                   // 常开 ADC，后续 ISR 只需 SWTRIG 启动
  while (adc->SYNCBUSY.reg & ADC_SYNCBUSY_ENABLE) {}

  // 丢弃前两次转换：参考/通道刚切换后的第一次转换结果无效，第二次用于稳定
  for (uint8_t i = 0; i < 2; i++) {
    adc->INTFLAG.reg = ADC_INTFLAG_RESRDY;
    adc->SWTRIG.bit.START = 1;
    for (uint16_t guard = 0; guard < 500 && !adc->INTFLAG.bit.RESRDY; guard++) {}
    (void)adc->RESULT.reg;
  }

  // 初始化环形缓冲为 ADC 中点偏置附近，避免刚上电时 RMS 虚假偏高
  for (uint16_t i = 0; i < MIC_RING_SIZE; i++) gRing[i] = 635;
  gRingPos = 0;

  // GCLK0 (120MHz) → TC3；PRESCALER_DIV8 → 15MHz；CC0=1874 → 每 1875 计数溢出一次 = 8000Hz
  GCLK->PCHCTRL[TC3_GCLK_ID].reg = GCLK_PCHCTRL_GEN_GCLK0 | GCLK_PCHCTRL_CHEN;
  while (GCLK->SYNCBUSY.reg) {}                 // 等时钟切换同步完成

  // 软复位 TC3，拿到干净的配置状态
  TC3->COUNT16.CTRLA.reg = TC_CTRLA_SWRST;
  while (TC3->COUNT16.SYNCBUSY.bit.SWRST) {}

  // 16-bit 模式 + DIV8；每写一个需要同步的寄存器后都等 SYNCBUSY 清零。
  // 关键：CC0 写入后必须等同步完成再 ENABLE，否则比较值可能仍是 0，
  // 导致比较中断以 15MHz 频率连续触发，把主循环彻底饿死（上板实测踩过这个坑）。
  TC3->COUNT16.CTRLA.reg = TC_CTRLA_MODE_COUNT16 | TC_CTRLA_PRESCALER_DIV8;
  while (TC3->COUNT16.SYNCBUSY.reg) {}
  TC3->COUNT16.WAVE.reg = TC_WAVE_WAVEGEN_MFRQ;
  while (TC3->COUNT16.SYNCBUSY.reg) {}
  TC3->COUNT16.CC[0].reg = 1874;
  while (TC3->COUNT16.SYNCBUSY.reg) {}

  TC3->COUNT16.INTFLAG.reg = TC_INTFLAG_MC0;    // 清掉可能残留的中断标志
  TC3->COUNT16.INTENSET.reg = TC_INTENSET_MC0;
  NVIC_SetPriority(TC3_IRQn, 2);                // 低于串口/系统节拍的实时优先级
  NVIC_EnableIRQ(TC3_IRQn);
  TC3->COUNT16.CTRLA.bit.ENABLE = 1;
  while (TC3->COUNT16.SYNCBUSY.reg) {}          // 等待 ENABLE 与全部寄存器同步完成
}

void audioStartRecording() {
  // 先停再清计数，防止 ISR 竞争写入残余样本
  gMicRecording = false;
  gMicCount = 0;
  gMicRecording = true;
}

uint32_t audioStopRecording() {
  gMicRecording = false;
  return gMicCount;
}

uint32_t audioRecordedCount() {
  return gMicCount;
}

float audioLiveRms() {
  // 拷贝快照，避免在读取过程中被 ISR 改写造成均值抖动
  int16_t snap[MIC_RING_SIZE];
  noInterrupts();
  for (uint16_t i = 0; i < MIC_RING_SIZE; i++) snap[i] = gRing[i];
  interrupts();
  // 去均值求 RMS：麦克风有 +635 直流偏置，必须先去掉
  float sum = 0.0f;
  for (uint16_t i = 0; i < MIC_RING_SIZE; i++) sum += snap[i];
  float mean = sum / (float)MIC_RING_SIZE;
  float sq = 0.0f;
  for (uint16_t i = 0; i < MIC_RING_SIZE; i++) {
    float d = (float)snap[i] - mean;
    sq += d * d;
  }
  return sqrtf(sq / (float)MIC_RING_SIZE);
}
// 复用 ADC1 读另一路慢速模拟通道（Wio Terminal 上光敏 PD1 与麦克风 PC30 都在 ADC1）。
// 背景：Arduino 核心的 analogRead(PIN_LIGHT) 会改写 ADC1->INPUTCTRL.MUXPOS 为 15，
// 并在结束时关闭 ADC1，导致 8kHz 麦克风 ISR 采到的全是光敏通道的直流值（真机踩坑）。
// 这里在关中断临界区里完成一次“切通道 → 采样 → 切回麦克风通道”，耗时约 30~60µs，
// 期间最多丢 1 个 8kHz 样本，对语音识别无影响。
uint16_t audioReadAuxAdc(uint8_t channel) {
  Adc *adc = gMicAdc;
  if (!adc) return 0;

  uint16_t raw = 0;
  __disable_irq();  // 防止 TC3 中断在通道切换期间触发采到错误通道
  // 1) 切到目标通道并等同步完成
  while (adc->SYNCBUSY.reg & ADC_SYNCBUSY_INPUTCTRL) {}
  adc->INPUTCTRL.bit.MUXPOS = channel;
  while (adc->SYNCBUSY.reg & ADC_SYNCBUSY_INPUTCTRL) {}
  // 2) 首次转换丢弃（通道切换后采样保持电容需要建立稳定）
  for (uint8_t pass = 0; pass < 2; pass++) {
    adc->INTFLAG.reg = ADC_INTFLAG_RESRDY;
    adc->SWTRIG.bit.START = 1;
    for (uint16_t guard = 0; guard < 3000; guard++) {
      if (adc->INTFLAG.bit.RESRDY) break;
    }
    raw = adc->RESULT.reg;
  }
  // 3) 恢复麦克风通道（AIN12），清掉残留标志，后续 TC3 ISR 继续正常采样
  while (adc->SYNCBUSY.reg & ADC_SYNCBUSY_INPUTCTRL) {}
  adc->INPUTCTRL.bit.MUXPOS = g_APinDescription[PIN_MIC].ulADCChannelNumber;
  while (adc->SYNCBUSY.reg & ADC_SYNCBUSY_INPUTCTRL) {}
  adc->INTFLAG.reg = ADC_INTFLAG_RESRDY;
  __enable_irq();
  return raw;
}
