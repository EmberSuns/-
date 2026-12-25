// =====================================================================
// apps.h —— 番茄钟 / 专注花园 / 跨代传承 / 用户偏好（逻辑与持久化）
// ---------------------------------------------------------------------
// 设计原则：
//   · 已移除离线无 RTC 无法准确运行的闹钟与假软时钟，集中打磨番茄钟体验：
//     - 4 套科学配比档位：15/3、25/5、45/10、50/10 分钟（专注/短休）
//     - 4 颗番茄周期：每完成 4 个自动升级 15 分钟大休息 + 额外鼓励
//     - 专注里程碑（25%/50%/75%）：伴读植物眨眼冒星，静默正向反馈
//     - 专注完成 → 奖励成长与专注花园种花 → 进入休息；休息结束回待机，等用户按 A 开新轮
//     - 专注期间摇一摇 = 分心惩罚（暂停 10 秒，植物皱眉提醒）
//   · 本模块只管状态、数值与 Flash 持久化，屏幕绘制与按键分发由主程序（.ino）负责
// =====================================================================
#ifndef APPS_H
#define APPS_H

#include <Arduino.h>
#include "config.h"

// ---------------------------------------------------------------------
// 番茄钟
// ---------------------------------------------------------------------
enum PomoPhase : uint8_t {
  POMO_IDLE = 0,    // 未开始（可切档位）
  POMO_FOCUS = 1,   // 专注中
  POMO_BREAK = 2,   // 休息中（短休或第 4 轮大休息）
  POMO_PAUSED = 3   // 暂停（保留暂停前所在阶段）
};

struct PomoState {
  PomoPhase phase;
  PomoPhase resumePhase; // 暂停前所在阶段（区分「专注暂停」与「休息暂停」）
  uint8_t  presetIdx;    // 当前档位下标 0..POMO_PRESET_COUNT-1
  uint8_t  focusMin;     // 本轮专注时长（分钟）
  uint8_t  breakMin;     // 当前/默认休息时长（分钟）
  bool     longBreak;    // 当前休息是否为满 4 轮大休息（15 分钟）
  uint8_t  cyclePos;     // 本轮已完成颗数 0..POMO_CYCLE_TARGET（满 4 颗触发大休息）
  uint32_t remainMs;     // 当前阶段剩余毫秒
  uint32_t totalMs;      // 当前阶段总时长（算进度条用）
  uint32_t distractMs;   // 分心惩罚剩余毫秒（>0 时计时暂停）
  uint16_t doneTotal;    // 累计完成番茄数（掉电持久化）
  uint16_t totalFocusMin;// 累计专注总分钟数（掉电持久化）
};

void pomoInit();
void pomoTick(uint32_t now);           // 推进倒计时
void pomoToggle(uint32_t now);         // 开始 / 暂停 / 继续
void pomoReset();                      // 回到未开始（不清空累计成就）
void pomoSkipBreak();                  // 休息中一键跳过，回到未开始就绪态
void pomoCycleFocus(int8_t dir);       // 切换 4 套专注/休息档位（15/3、25/5、45/10、50/10）
bool pomoSetFocusMin(uint8_t focusMin);// 直接按分钟数选档位（串口命令用）
void pomoDistract(uint32_t now);       // 摇一摇打断：专注暂停 10 秒
void pomoSkipToEnd();                  // 把当前阶段快进到结束（串口验收用）
bool pomoFocusFinished();              // 一次性事件：刚完成一个专注（读完自动清）
bool pomoBreakFinished();              // 一次性事件：刚结束一次休息（读完自动清）
uint8_t pomoMilestone();               // 一次性事件：专注跨过 25/50/75% 返回对应百分比，否则 0
bool pomoIsActive();                   // 是否处于专注/休息/暂停任一活动态（用于主界面迷你倒计时）
const PomoState &pomoGet();
// 格式化剩余时间为 "MM:SS"（hideColon=true 时输出 "MM SS" 实现冒号脉冲）
void pomoFormat(char *buf, uint8_t size, bool hideColon = false);

// ---------------------------------------------------------------------
// 专注花园：每完成一次专注，后景草地多一朵花（位置伪随机，颜色取当时语气）
// ---------------------------------------------------------------------
struct GardenFlower {
  uint8_t x, y;      // 花头左上角（逻辑像素）
  uint8_t kind;      // 造型 0..3
  uint8_t col;       // 花瓣调色板下标（PAL_FL_*）
};
uint8_t gardenCount();
const GardenFlower &gardenGet(uint8_t i);
bool gardenAdd(uint8_t col);            // 新增一朵并落盘；满了就顶掉最旧的一朵
void gardenClear();

// ---------------------------------------------------------------------
// 跨代传承：归档当前这株（剪影 / 名字 / 最常听到的词），新的一株继承记忆
// ---------------------------------------------------------------------
struct Ancestor {
  uint8_t  generation;   // 第几代（1 起）
  uint8_t  stage;        // 归档时的阶段
  uint8_t  growth;       // 成长值
  uint8_t  mood;         // 心情
  uint16_t positives;    // 累计正面交流句数
  uint16_t talks;        // 陪伴期间的总对话数（正面 + 负面）
  uint8_t  favWord;      // 最常听到的词（词表下标，0xFF = 没听过）
  uint8_t  favCount;     // 听到次数
  char     name[10];     // 名字（UTF-8，≤3 个汉字）
  uint8_t  sil[32];      // 16×16 剪影（1-bit，行优先，每行 2 字节）
};
uint8_t lineageCount();
const Ancestor &lineageGet(uint8_t i);  // 0 = 最近归档的一代
uint8_t lineageGeneration();            // 当前是第几代（已归档数 + 1）
bool lineageArchive(const Ancestor &a); // 追加一代并落盘；满了丢最旧的一代
void lineageClear();

// 词频统计：当前这株听到每个词的次数（跨代传承挑「最常听到的词」用）
void wordCountAdd(uint8_t wordId);
uint8_t wordCountFav(uint8_t *count);   // 返回最常听到的词下标（没有则 0xFF）
void wordCountReset();

// ---------------------------------------------------------------------
// C 端新手引导状态 & 个人声音基线持久化（0x7C200 页，掉电不丢失）
// ---------------------------------------------------------------------
bool prefsOnboardDone();                // 是否已完成/跳过首次新手引导
void prefsSetOnboardDone(bool done);    // 标记并落盘
bool prefsSoundMuted();                 // 是否处于全局静音模式（办公/夜间免打扰）
void prefsSetSoundMuted(bool muted);    // 切换静音并落盘
bool prefsMimicEnabled();               // 是否开启「植物语学舌回话」（默认开启）
void prefsSetMimicEnabled(bool on);     // 切换学舌回话并落盘
bool prefsLoadVoiceBase(float &f0, float &var, float &rate, float &loud, uint16_t &n);
void prefsSaveVoiceBase(float f0, float var, float rate, float loud, uint16_t n);
void prefsClearVoiceBase();             // 清除已保存的声音基线并落盘

// ---------------------------------------------------------------------
// 配置持久化（内部 Flash 0x7C000 独立 8KB 擦除块）
//   0x7C000 = 番茄钟档位/成就；0x7C200 = 新手引导/声音基线；
//   0x7C400 = 花园+词频；0x7C600 = 历代祖先
//   （同一个 8KB 擦除块，所以 appsSave() 一次把四页都重写）
// ---------------------------------------------------------------------
void appsSave();                        // 番茄钟 / 偏好 / 花园 / 祖先 一起落盘
void appsLoad();

#endif // APPS_H
