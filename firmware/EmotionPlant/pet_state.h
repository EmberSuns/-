// =====================================================================
// pet_state.h —— 宠物数值状态机（水分 / 心情 / 成长 / 干旱衰减）
// ---------------------------------------------------------------------
// 负责：
//   · 成长值 → 5 个成长阶段（种子/发芽/幼苗/花苞/开花）
//   · 情绪分 → 数值增减（正面浇水施肥、负面掉心情、中性不变）
//   · millis() 推进的 6 小时无正面交流干旱衰减
//   · 心情状态（开心/普通/难过/口渴/睡觉）与萎蔫等级推导
//   · 睡眠标志（由光敏/按键控制，不写入存档）
// =====================================================================
#ifndef PET_STATE_H
#define PET_STATE_H

#include <Arduino.h>
#include "config.h"

// 需持久化的字段集合（storage 模块会原样打包）
struct PetStats {
  uint8_t stage;               // 当前阶段 0..4（由 growth 推导，同步保存便于核对）
  uint8_t water;               // 水分 0..100
  uint8_t mood;                // 心情 0..100
  uint8_t growth;              // 成长值 0..25（每 5 点升一级）
  uint16_t positives;          // 累计正面交流句数
  uint16_t negatives;          // 累计负面交流句数
  uint16_t decayTicks;         // 已结算的干旱衰减 tick 数
  uint32_t neglectMs;          // 连续无正面交流的累计运行时长（ms，仅开机运行期间累加）
  uint32_t lastPositiveUptimeS; // 上次正面交流时的开机秒数（用于调试/存档记录）
};

// 心情状态（渲染层据此显示英文标签/表情）
enum MoodState : uint8_t {
  MOOD_HAPPY = 0,
  MOOD_NORMAL,
  MOOD_SAD,
  MOOD_THIRSTY,
  MOOD_SLEEPING
};

// 喂食判定结果：+1 正面 / 0 中性 / -1 负面
struct FeedOutcome {
  int8_t judgment;
  float score;
  int8_t waterDelta;
  int8_t moodDelta;
  int8_t growthDelta;
  bool upgraded;               // 本次是否触发升级
  uint8_t oldStage;
  uint8_t newStage;
  uint8_t droopBefore;
  uint8_t droopAfter;
  uint8_t oldWater;            // 交互前数值（用于日志准确打印）
  uint8_t oldMood;
  uint8_t oldGrowth;
  uint16_t decayTicksBefore;   // 正面交流清掉的干旱 tick 数（调试用）
};

// ---- 生命周期 ----
void petInitDefaults(PetStats &s);            // 填入首次上电默认值
void petSetStats(const PetStats &s);          // 从存档恢复后调用（校正范围/阶段）
const PetStats &petGetStats();
void petBegin(uint32_t now);                  // 上电初始化运行期计时器
void petSetSleeping(bool sleeping);
bool petIsSleeping();

// ---- 状态推导 ----
uint8_t petStageFromGrowth(uint8_t growth);
const char *petStageName(uint8_t stage);      // 中文阶段名（字库已收录）
const char *petMoodName(MoodState m);         // 英文状态标签（顶栏/日志用）
uint8_t petDroopLevel(uint32_t now);          // 0..3，对应精灵帧 droop_1..3
MoodState petMoodState(uint32_t now);         // 心情状态机

// ---- 交互 ----
FeedOutcome petApplySentiment(float score, uint32_t now);  // 应用一句识别/输入文本的情感分
void petAddMood(int delta, uint32_t now);                   // 摇一摇等小互动：微调心情
void petAdvanceNeglect(uint32_t dtMs, uint32_t now);        // 推进干旱衰减（64 位累计防溢出）
void petResetAll(uint32_t now);                             // 复位为默认值并清空计时
bool petSadHoldActive(uint32_t now);                        // 负面情绪保持期是否生效

#endif // PET_STATE_H