// =====================================================================
// sound.h —— 蜂鸣器 8-bit 音效（非阻塞音符队列）
// ---------------------------------------------------------------------
// 硬件：WIO_BUZZER=12；蜂鸣器用 SAMD51 的 TC0 比较中断翻转引脚（自写驱动，不用核心 Tone 库），
//       与麦克风采样 TC3 互不冲突；固定 7.5MHz 计数时钟（GCLK0/16），覆盖 100Hz~7kHz。
// 设计：buzzerTone() 只配置一次频率和翻转次数，ISR 负责方波与自动静音；音序器用 millis()
//       推进到下一音符，主循环无需 delay()，录音前调用 soundStop() 避免蜂鸣器串入麦克风。
// =====================================================================
#ifndef SOUND_H
#define SOUND_H

#include <Arduino.h>
#include "config.h"

enum SoundId : uint8_t {
  SND_NONE = 0,
  SND_BOOT,      // 开机小旋律
  SND_HAPPY,     // 开心上行琶音
  SND_SAD,       // 难过下行小调
  SND_NEUTRAL,   // 中性两音
  SND_NOVOICE,   // 没听清低音两拍
  SND_UPGRADE,   // 升级 6 音 fanfare（按阶段变调）
  SND_CLICK,     // 唤醒/点击两音
  SND_TEACH,     // 教学完成三连音
  SND_TAP,       // 轻敲「叮」
  SND_BOING,     // 弹跳（落地/翻回）
  SND_DIZZY,     // 摇晃眩晕（音高来回晃）
  SND_PURR,      // 抚摸呼噜（柔和小三度）
  SND_WHOA,      // 举高飘起（上行）
  SND_FLIP,      // 翻到倒立（下行）
  SND_BONK,      // 撞边框：低频闷响 + 短促回弹
  SND_POMO_DONE, // 番茄专注完成：温暖清脆的四音胜利钟声
  SND_POMO_BREAK,// 番茄休息结束：轻柔提醒铃，不惊吓
  SND_LULLABY,   // 摇篮曲：勃拉姆斯摇篮曲开头一句，慢而柔
  SND_SPIN       // 画圈旋风：一路向上的快速滑音，像「呼~」
};

void soundInit();
// 播放指定音效；transpose 为升高半音数（升级音效按阶段 0/2/4/5 变调）
void soundPlay(SoundId id, uint8_t transpose = 0);
void soundUpdate(uint32_t now);   // 主循环每帧调用：自动推进到下一音符/结束
void soundStop();                 // 立即停止并静音
bool soundIsPlaying();
bool soundIsToneOn();             // 当前是否正处于音符发声期（非气口休止），用于说话嘴型同步
void soundSetMuted(bool muted);   // 全局静音开关（开启后所有音效静默，适合办公/夜间）
bool soundIsMuted();
// 语气回声 / 学舌回话：播放一段自定义音符序列（freqs[i] Hz / durs[i] ms，最多 16 个），
// 覆盖当前音效；用于把用户的语调轮廓与节奏哼回来
void soundPlayEcho(const uint16_t *freqs, const uint16_t *durs, uint8_t n);
// 阶段对应的升级变调半音数（阶段 1..4 → 0/2/4/5）
uint8_t soundUpgradeSemis(uint8_t stage);

#endif // SOUND_H