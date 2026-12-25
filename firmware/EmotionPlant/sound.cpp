// =====================================================================
// sound.cpp —— 蜂鸣器音效与音序器实现（自写 TC0 方波驱动，不依赖核心 Tone 库）
// ---------------------------------------------------------------------
// 每个音符 {频率 Hz, 发声时长 ms, 停顿 ms}；频率为 0 表示休止符。
// 变调采用 12 平均律千分比表，整数运算避免昂贵的 pow()。
// 为什么不用 Arduino 的 tone()/noTone()：
//   Seeeduino SAMD 1.8.6 核心的 Tone.cpp 在 resetTC() 里用 while(CTRLA.bit.SWRST)
//   等待软复位结束，而 SAMD51 的 SWRST 位不会自动清零（应等 SYNCBUSY.SWRST），
//   上板实测第一次 soundPlay() 就死在那里。因此这里直接操作 TC0：
//   GCLK0(120MHz)/16 = 7.5MHz 计数，CC0 = 7.5MHz/freq - 1，比较中断里翻转蜂鸣器引脚，
//   按 频率×时长 算好翻转次数后自动拉低静音，全程无阻塞。
// =====================================================================
#include "sound.h"

// 蜂鸣器引脚输出寄存器缓存（ISR 内直接写 OUTTGL/OUTCLR，避免 digitalWrite 开销）
static volatile uint32_t *gBuzToggleReg = nullptr;
static volatile uint32_t *gBuzClearReg = nullptr;
static uint32_t gBuzBitMask = 0;
static volatile uint32_t gBuzTogglesLeft = 0;   // 剩余翻转次数（每次翻转 = 半个周期）
static bool gBuzTimerReady = false;

// TC0 比较中断：每个半周期翻转一次蜂鸣器引脚；次数用尽后拉低并关闭中断
void TC0_Handler() {
  if (!TC0->COUNT16.INTFLAG.bit.MC0) return;
  TC0->COUNT16.INTFLAG.reg = TC_INTFLAG_MC0;     // 写 1 清比较匹配标志
  if (gBuzTogglesLeft == 0) {
    TC0->COUNT16.INTENCLR.reg = TC_INTENCLR_MC0;
    return;
  }
  if (gBuzToggleReg) *gBuzToggleReg = gBuzBitMask;
  gBuzTogglesLeft--;
  if (gBuzTogglesLeft == 0) {
    if (gBuzClearReg) *gBuzClearReg = gBuzBitMask;   // 音长结束：引脚拉低，避免直流偏置
    TC0->COUNT16.INTENCLR.reg = TC_INTENCLR_MC0;     // 停掉后续比较中断
  }
}

// 初始化蜂鸣器 GPIO 与 TC0（只配置一次；时钟源 GCLK0，分频 16 → 7.5MHz）
static void buzzerInit() {
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);
  const PinDescription &pd = g_APinDescription[PIN_BUZZER];
  gBuzToggleReg = &(PORT->Group[pd.ulPort].OUTTGL.reg);
  gBuzClearReg = &(PORT->Group[pd.ulPort].OUTCLR.reg);
  gBuzBitMask = 1UL << pd.ulPin;

  GCLK->PCHCTRL[TC0_GCLK_ID].reg = GCLK_PCHCTRL_GEN_GCLK0_Val | (1 << GCLK_PCHCTRL_CHEN_Pos);
  while (GCLK->SYNCBUSY.reg) {}
  // 软复位：注意 SAMD51 要等 SYNCBUSY.SWRST，而不是 CTRLA.SWRST（核心 Tone 库的死循环根源）
  TC0->COUNT16.CTRLA.reg = TC_CTRLA_SWRST;
  while (TC0->COUNT16.SYNCBUSY.bit.SWRST) {}
  TC0->COUNT16.CTRLA.reg = TC_CTRLA_MODE_COUNT16 | TC_CTRLA_PRESCALER_DIV16;
  while (TC0->COUNT16.SYNCBUSY.reg) {}
  TC0->COUNT16.WAVE.reg = TC_WAVE_WAVEGEN_MFRQ;
  while (TC0->COUNT16.SYNCBUSY.reg) {}
  TC0->COUNT16.CC[0].reg = 7499;                 // 占位比较值（约 1kHz）
  while (TC0->COUNT16.SYNCBUSY.reg) {}
  TC0->COUNT16.INTFLAG.reg = TC_INTFLAG_MC0;
  TC0->COUNT16.INTENCLR.reg = TC_INTENCLR_MC0;
  NVIC_SetPriority(TC0_IRQn, 2);                 // 与麦克风采样同级，低于 SysTick/串口
  NVIC_EnableIRQ(TC0_IRQn);
  gBuzTimerReady = true;
}

// 启动一个非阻塞单音：freq Hz，持续 durMs 毫秒（到点由 ISR 自动静音）
static void buzzerTone(uint16_t freq, uint16_t durMs) {
  if (!gBuzTimerReady) return;
  if (freq < 100) freq = 100;                    // 低于 100Hz 听不清也浪费中断
  uint32_t cc = 7500000UL / (uint32_t)freq - 1UL;  // 7.5MHz / freq - 1
  if (cc > 65535UL) cc = 65535UL;
  if (cc < 50UL) cc = 50UL;

  // 1) 先停掉当前音（只关中断、拉低引脚，不做软复位）
  TC0->COUNT16.INTENCLR.reg = TC_INTENCLR_MC0;
  TC0->COUNT16.INTFLAG.reg = TC_INTFLAG_MC0;
  gBuzTogglesLeft = 0;
  if (gBuzClearReg) *gBuzClearReg = gBuzBitMask;

  // 2) 停表 → 改 CC0 / 清计数 → 等同步完成（避免 CC0 未生效就开表）
  TC0->COUNT16.CTRLA.reg &= ~TC_CTRLA_ENABLE;
  while (TC0->COUNT16.SYNCBUSY.reg) {}
  TC0->COUNT16.CC[0].reg = (uint16_t)cc;
  while (TC0->COUNT16.SYNCBUSY.reg) {}
  TC0->COUNT16.COUNT.reg = 0;
  while (TC0->COUNT16.SYNCBUSY.reg) {}

  // 3) 计算翻转次数：每个周期翻转 2 次 → freq × durMs × 2 / 1000
  uint32_t toggles = ((uint32_t)freq * (uint32_t)durMs * 2UL + 999UL) / 1000UL;
  if (toggles < 2) toggles = 2;
  gBuzTogglesLeft = toggles;
  TC0->COUNT16.INTFLAG.reg = TC_INTFLAG_MC0;
  TC0->COUNT16.INTENSET.reg = TC_INTENSET_MC0;

  // 4) 开表（重新读-改-写 CTRLA 后等同步完成）
  TC0->COUNT16.CTRLA.reg |= TC_CTRLA_ENABLE;
  while (TC0->COUNT16.SYNCBUSY.bit.ENABLE) {}
}

// 立即静音并停表（录音前/切换音效时调用）
static void buzzerSilence() {
  if (!gBuzTimerReady) return;
  TC0->COUNT16.INTENCLR.reg = TC_INTENCLR_MC0;
  TC0->COUNT16.INTFLAG.reg = TC_INTFLAG_MC0;
  gBuzTogglesLeft = 0;
  if (gBuzClearReg) *gBuzClearReg = gBuzBitMask;
  TC0->COUNT16.CTRLA.reg &= ~TC_CTRLA_ENABLE;
  while (TC0->COUNT16.SYNCBUSY.bit.ENABLE) {}
}

struct Note {
  uint16_t freq;   // 频率 Hz；0 = 休止
  uint16_t dur;    // 发声时长 ms
  uint16_t gap;    // 尾部静音 ms
};

// ---------------- 音效表（全部为 8-bit 风格纯方波） ----------------
static const Note SEQ_BOOT[] = {
  {523, 85, 15}, {659, 85, 15}, {784, 85, 15}, {1047, 170, 30}
};
static const Note SEQ_HAPPY[] = {
  {523, 55, 10}, {659, 55, 10}, {784, 55, 10}, {1047, 80, 10}, {1319, 150, 20}
};
static const Note SEQ_SAD[] = {
  {392, 140, 20}, {330, 140, 20}, {262, 220, 30}
};
static const Note SEQ_NEUTRAL[] = {
  {440, 55, 15}, {523, 95, 20}
};
static const Note SEQ_NOVOICE[] = {
  {220, 90, 25}, {165, 150, 20}
};
// 升级 fanfare 基准调（实际播放按阶段升 0/2/4/5 个半音）
static const Note SEQ_UPGRADE[] = {
  {523, 65, 10}, {659, 65, 10}, {784, 65, 10}, {1047, 100, 10}, {784, 65, 10}, {1047, 230, 30}
};
static const Note SEQ_CLICK[] = {
  {880, 30, 10}, {1175, 55, 10}
};
static const Note SEQ_TEACH[] = {
  {784, 45, 10}, {1047, 45, 10}, {1319, 100, 20}
};
// ---- 体感交互音效 ----
static const Note SEQ_TAP[] = {            // 轻敲：短促的「叮」
  {1319, 35, 8}, {1760, 60, 10}
};
static const Note SEQ_BOING[] = {          // 弹跳：上行三连，像「咚~」
  {330, 40, 5}, {494, 45, 5}, {659, 70, 10}
};
static const Note SEQ_DIZZY[] = {          // 眩晕：两个音来回晃
  {523, 70, 15}, {466, 70, 15}, {523, 70, 15}, {466, 110, 20}
};
static const Note SEQ_PURR[] = {           // 抚摸：柔和的呼噜感
  {392, 50, 25}, {494, 50, 25}, {587, 90, 30}
};
static const Note SEQ_WHOA[] = {           // 举高：一路向上
  {392, 60, 5}, {523, 60, 5}, {659, 60, 5}, {784, 110, 15}
};
static const Note SEQ_FLIP[] = {           // 倒立：一路向下
  {784, 50, 5}, {659, 50, 5}, {523, 50, 5}, {392, 100, 15}
};
static const Note SEQ_BONK[] = {           // 撞边框：低频「咚」+ 短促回弹
  {196, 55, 5}, {147, 85, 10}, {330, 25, 5}
};
static const Note SEQ_LULLABY[] = {        // 摇篮曲：勃拉姆斯《摇篮曲》开头，E E G / E E G / E G C B / A A G
  {330, 190, 45}, {330, 190, 45}, {392, 380, 90},
  {330, 190, 45}, {330, 190, 45}, {392, 380, 90},
  {330, 190, 45}, {392, 190, 45}, {523, 380, 45}, {494, 380, 45},
  {440, 190, 45}, {440, 190, 45}, {392, 560, 140}
};
static const Note SEQ_SPIN[] = {           // 画圈旋风：一路向上的快速滑音
  {262, 55, 8}, {330, 55, 8}, {392, 55, 8}, {494, 55, 8},
  {587, 55, 8}, {659, 55, 8}, {784, 70, 10}, {988, 110, 20}
};
static const Note SEQ_POMO_DONE[] = {      // 番茄完成：清脆温暖的四音和弦钟声 + 轻盈尾音
  {523, 75, 18}, {659, 75, 18}, {784, 85, 20}, {1047, 170, 35},
  {784, 70, 15}, {1047, 220, 40}
};
static const Note SEQ_POMO_BREAK[] = {     // 休息结束：轻柔的三音下课铃，温和唤回专注
  {784, 85, 25}, {659, 85, 25}, {784, 150, 30}
};

// 12 平均律升半音倍率（×1000）
static const uint16_t SEMI_MUL[13] = {
  1000, 1059, 1122, 1189, 1260, 1335, 1414, 1498, 1587, 1682, 1782, 1887, 2000
};

// 音序器运行状态
static const Note *gSeq = nullptr;
static uint8_t gSeqLen = 0;
static uint8_t gSeqIndex = 0;
static uint8_t gTranspose = 0;
static uint32_t gNoteStartMs = 0;
static uint16_t gNoteTotalMs = 0;
static bool gPlaying = false;
static bool gToneOn = false;
static bool gMuted = false;                      // 全局静音标志（由菜单/串口控制，掉电保存）

void soundInit() {
  buzzerInit();
  gPlaying = false;
  gSeq = nullptr;
  gToneOn = false;
}

// 把基频按半音数变调
static uint16_t transposeFreq(uint16_t baseFreq, uint8_t semis) {
  if (baseFreq == 0) return 0;
  if (semis > 12) semis = 12;
  uint32_t f = ((uint32_t)baseFreq * SEMI_MUL[semis] + 500UL) / 1000UL;
  if (f > 8000UL) f = 8000UL;
  return (uint16_t)f;
}

// 启动当前序号的音符
static void startNote(uint32_t now) {
  const Note &n = gSeq[gSeqIndex];
  uint16_t f = transposeFreq(n.freq, gTranspose);
  if (f == 0) {
    buzzerSilence();
    gToneOn = false;
  } else {
    buzzerTone(f, n.dur);   // 非阻塞：ISR 按半周期翻转引脚，音长到点自动静音
    gToneOn = true;
  }
  gNoteStartMs = now;
  gNoteTotalMs = (uint16_t)(n.dur + n.gap);
}

void soundPlay(SoundId id, uint8_t transpose) {
  if (gMuted) return;
  soundStop();
  switch (id) {
    case SND_BOOT:    gSeq = SEQ_BOOT;    gSeqLen = sizeof(SEQ_BOOT) / sizeof(Note); break;
    case SND_HAPPY:   gSeq = SEQ_HAPPY;   gSeqLen = sizeof(SEQ_HAPPY) / sizeof(Note); break;
    case SND_SAD:     gSeq = SEQ_SAD;     gSeqLen = sizeof(SEQ_SAD) / sizeof(Note); break;
    case SND_NEUTRAL: gSeq = SEQ_NEUTRAL; gSeqLen = sizeof(SEQ_NEUTRAL) / sizeof(Note); break;
    case SND_NOVOICE: gSeq = SEQ_NOVOICE; gSeqLen = sizeof(SEQ_NOVOICE) / sizeof(Note); break;
    case SND_UPGRADE: gSeq = SEQ_UPGRADE; gSeqLen = sizeof(SEQ_UPGRADE) / sizeof(Note); break;
    case SND_CLICK:   gSeq = SEQ_CLICK;   gSeqLen = sizeof(SEQ_CLICK) / sizeof(Note); break;
    case SND_TEACH:   gSeq = SEQ_TEACH;   gSeqLen = sizeof(SEQ_TEACH) / sizeof(Note); break;
    case SND_TAP:     gSeq = SEQ_TAP;     gSeqLen = sizeof(SEQ_TAP) / sizeof(Note); break;
    case SND_BOING:   gSeq = SEQ_BOING;   gSeqLen = sizeof(SEQ_BOING) / sizeof(Note); break;
    case SND_DIZZY:   gSeq = SEQ_DIZZY;   gSeqLen = sizeof(SEQ_DIZZY) / sizeof(Note); break;
    case SND_PURR:    gSeq = SEQ_PURR;    gSeqLen = sizeof(SEQ_PURR) / sizeof(Note); break;
    case SND_WHOA:    gSeq = SEQ_WHOA;    gSeqLen = sizeof(SEQ_WHOA) / sizeof(Note); break;
    case SND_FLIP:    gSeq = SEQ_FLIP;    gSeqLen = sizeof(SEQ_FLIP) / sizeof(Note); break;
    case SND_BONK:       gSeq = SEQ_BONK;       gSeqLen = sizeof(SEQ_BONK) / sizeof(Note); break;
    case SND_POMO_DONE:  gSeq = SEQ_POMO_DONE;  gSeqLen = sizeof(SEQ_POMO_DONE) / sizeof(Note); break;
    case SND_POMO_BREAK: gSeq = SEQ_POMO_BREAK; gSeqLen = sizeof(SEQ_POMO_BREAK) / sizeof(Note); break;
    case SND_LULLABY:    gSeq = SEQ_LULLABY;    gSeqLen = sizeof(SEQ_LULLABY) / sizeof(Note); break;
    case SND_SPIN:    gSeq = SEQ_SPIN;    gSeqLen = sizeof(SEQ_SPIN) / sizeof(Note); break;
    default: return;
  }
  gSeqIndex = 0;
  gTranspose = transpose;
  gPlaying = true;
  startNote(millis());
}

// 语气回声用的临时音序缓冲（频率/时长由主程序按语调轮廓算好传进来）
static const uint8_t ECHO_BUF_MAX = 16;
static Note gEchoBuf[ECHO_BUF_MAX];

void soundPlayEcho(const uint16_t *freqs, const uint16_t *durs, uint8_t n) {
  if (gMuted || !freqs || !durs || n == 0) return;
  soundStop();
  if (n > ECHO_BUF_MAX) n = ECHO_BUF_MAX;
  for (uint8_t i = 0; i < n; i++) {
    gEchoBuf[i].freq = freqs[i];
    gEchoBuf[i].dur = durs[i];
    gEchoBuf[i].gap = 14;                 // 每个音之间留一点气口，听起来更像「哼」
  }
  gSeq = gEchoBuf;
  gSeqLen = n;
  gSeqIndex = 0;
  gTranspose = 0;
  gPlaying = true;
  startNote(millis());
}

void soundUpdate(uint32_t now) {
  if (!gPlaying) return;
  // 当前音符（含尾部停顿）尚未结束 → 等待
  if ((uint32_t)(now - gNoteStartMs) < (uint32_t)gNoteTotalMs) return;
  gSeqIndex++;
  if (gSeqIndex >= gSeqLen) {
    // 整个音效播放结束
    buzzerSilence();
    gToneOn = false;
    gPlaying = false;
    gSeq = nullptr;
    return;
  }
  startNote(now);
}

void soundStop() {
  buzzerSilence();
  gToneOn = false;
  gPlaying = false;
  gSeq = nullptr;
}

bool soundIsPlaying() { return gPlaying; }
bool soundIsToneOn()  { return gPlaying && gToneOn && (gBuzTogglesLeft > 0); }

void soundSetMuted(bool muted) {
  gMuted = muted;
  if (muted) soundStop();
}

bool soundIsMuted() { return gMuted; }

uint8_t soundUpgradeSemis(uint8_t stage) {
  // 阶段 1→0，阶段 2→+2，阶段 3→+4，阶段 4→+5（逐级更明亮）
  switch (stage) {
    case 1: return 0;
    case 2: return 2;
    case 3: return 4;
    case 4: return 5;
    default: return 0;
  }
}