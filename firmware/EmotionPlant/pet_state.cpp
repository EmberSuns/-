// =====================================================================
// pet_state.cpp —— 宠物数值状态机实现
// ---------------------------------------------------------------------
// 全部规则以 config.h 的可调参数为准；本文件只负责逻辑分支与边界裁剪。
// =====================================================================
#include "pet_state.h"

static PetStats gStats;              // 当前宠物数值
static bool gSleeping = false;       // 是否在打盹（光敏/手动睡眠，不持久化）
static uint32_t gSadHoldUntilMs = 0; // 负面情绪强制保持到该时刻（millis 毫秒）

// 成长值 → 阶段：0/5/10/15/20 为五个阶段的起点，之后每 5 点升一级，封顶 STAGE_COUNT-1
uint8_t petStageFromGrowth(uint8_t growth) {
  uint8_t stage = growth / GROWTH_PER_LEVEL;
  if (stage >= STAGE_COUNT) stage = STAGE_COUNT - 1;
  return stage;
}

// 中文字符串均已收录进 zh_font.h（若新增阶段名需同步更新 tools/zh_charset.txt 并重跑 gen_fonts.py）
const char *petStageName(uint8_t stage) {
  static const char *const names[STAGE_COUNT] = {"种子", "发芽", "幼苗", "花苞", "开花"};
  if (stage >= STAGE_COUNT) stage = STAGE_COUNT - 1;
  return names[stage];
}

const char *petMoodName(MoodState m) {
  switch (m) {
    case MOOD_HAPPY: return "HAPPY";
    case MOOD_NORMAL: return "NORMAL";
    case MOOD_SAD: return "SAD";
    case MOOD_THIRSTY: return "THIRSTY";
    case MOOD_SLEEPING: return "SLEEP";
    default: return "NORMAL";
  }
}

void petInitDefaults(PetStats &s) {
  s.stage = 0;
  s.water = INIT_WATER;
  s.mood = INIT_MOOD;
  s.growth = INIT_GROWTH;
  s.positives = 0;
  s.negatives = 0;
  s.decayTicks = 0;
  s.neglectMs = 0;
  s.lastPositiveUptimeS = 0;
}

// 从存档载入后做一致性校正：上限裁剪 + 阶段与成长值对齐
void petSetStats(const PetStats &s) {
  gStats = s;
  if (gStats.water > WATER_MAX) gStats.water = WATER_MAX;
  if (gStats.mood > MOOD_MAX) gStats.mood = MOOD_MAX;
  if (gStats.growth > GROWTH_MAX) gStats.growth = GROWTH_MAX;
  gStats.stage = petStageFromGrowth(gStats.growth);  // 以成长值为准，防止旧存档阶段错位
}

const PetStats &petGetStats() { return gStats; }

void petBegin(uint32_t now) {
  gSadHoldUntilMs = 0;  // 重新上电后不延续「负面表情保持期」
  gSleeping = false;
  (void)now;
}

void petSetSleeping(bool sleeping) { gSleeping = sleeping; }
bool petIsSleeping() { return gSleeping; }

bool petSadHoldActive(uint32_t now) {
  // 用有符号比较防止 millis 回绕误判
  return (int32_t)(gSadHoldUntilMs - now) > 0;
}

// 萎蔫等级：
//   3 级（落叶） water<=5  或 mood<=5
//   2 级         water<=15 或 mood<=15
//   1 级（耷拉） water<=30 或 mood<=40 或处于负面保持期
//   0 级（挺拔）
uint8_t petDroopLevel(uint32_t now) {
  uint8_t w = gStats.water, m = gStats.mood;
  if (w <= DROOP3_WATER || m <= DROOP3_MOOD) return 3;
  if (w <= DROOP2_WATER || m <= DROOP2_MOOD) return 2;
  if (w <= DROOP1_WATER || m <= DROOP1_MOOD || petSadHoldActive(now)) return 1;
  return 0;
}

// 心情状态优先级：睡觉 > 难过 > 口渴 > 开心 > 普通
MoodState petMoodState(uint32_t now) {
  if (gSleeping) return MOOD_SLEEPING;
  if (petSadHoldActive(now) || gStats.mood < MOOD_SAD_THRESHOLD) return MOOD_SAD;
  if (gStats.water <= WATER_THIRSTY_THRESHOLD) return MOOD_THIRSTY;
  if (gStats.mood >= MOOD_HAPPY_THRESHOLD) return MOOD_HAPPY;
  return MOOD_NORMAL;
}

// 核心喂养：根据情绪分更新数值
//   score > +阈值：正面 → 加水、加心情、成长 +1、清零干旱计时，可能升级
//   score < -阈值：负面 → 扣心情、进入 15 秒低落保持期，不扣水/成长
//   |score| <= 阈值：中性 → 数值不变（仍算一次交流，但不重置旱计时）
FeedOutcome petApplySentiment(float score, uint32_t now) {
  FeedOutcome o;
  memset(&o, 0, sizeof(o));
  o.score = score;
  o.oldStage = gStats.stage;
  o.newStage = gStats.stage;
  o.droopBefore = petDroopLevel(now);
  o.oldWater = gStats.water;
  o.oldMood = gStats.mood;
  o.oldGrowth = gStats.growth;

  if (score > SENTIMENT_THRESHOLD) {
    // ---------- 正面交流：浇水施肥 ----------
    o.judgment = 1;
    o.waterDelta = (int8_t)(POS_WATER_BASE + (int)lroundf(POS_WATER_SCALE * score));
    o.moodDelta = (int8_t)(POS_MOOD_BASE + (int)lroundf(POS_MOOD_SCALE * score));
    o.growthDelta = POS_GROWTH;

    int w = (int)gStats.water + o.waterDelta;
    if (w > WATER_MAX) w = WATER_MAX;
    gStats.water = (uint8_t)w;

    int m = (int)gStats.mood + o.moodDelta;
    if (m > MOOD_MAX) m = MOOD_MAX;
    gStats.mood = (uint8_t)m;

    int g = (int)gStats.growth + o.growthDelta;
    if (g > GROWTH_MAX) g = GROWTH_MAX;
    gStats.growth = (uint8_t)g;

    // 升级判定：仅当阶段变大时触发一次升级动画
    uint8_t ns = petStageFromGrowth(gStats.growth);
    if (ns > gStats.stage) {
      o.upgraded = true;
      o.newStage = ns;
    }
    gStats.stage = ns;

    // 正面交流重置「连续无正面交流」计时与干旱结算计数
    o.decayTicksBefore = gStats.decayTicks;
    gStats.neglectMs = 0;
    gStats.decayTicks = 0;
    gStats.positives++;
    gStats.lastPositiveUptimeS = now / 1000UL;
    gSadHoldUntilMs = 0;  // 开心起来，提前结束低落保持
  } else if (score < -SENTIMENT_THRESHOLD) {
    // ---------- 负面语言：伤心耷拉 ----------
    o.judgment = -1;
    int drop = NEG_MOOD_BASE + (int)lroundf(NEG_MOOD_SCALE * fabsf(score));
    o.moodDelta = (int8_t)(-drop);
    o.waterDelta = 0;
    o.growthDelta = 0;

    int m = (int)gStats.mood - drop;
    if (m < 0) m = 0;
    gStats.mood = (uint8_t)m;
    gStats.negatives++;
    gSadHoldUntilMs = now + SAD_HOLD_MS;  // 保持低落表情/耷拉至少 15 秒
  } else {
    // ---------- 中性：不奖励也不惩罚 ----------
    o.judgment = 0;
  }

  o.droopAfter = petDroopLevel(now);
  return o;
}

void petAddMood(int delta, uint32_t now) {
  (void)now;
  int m = (int)gStats.mood + delta;
  if (m < 0) m = 0;
  if (m > MOOD_MAX) m = MOOD_MAX;
  gStats.mood = (uint8_t)m;
}

// 干旱衰减：用 64 位累计，避免 uint32 在长时间运行后溢出
//   · 宽限期内（<6h）：只累计，不惩罚
//   · 超过宽限后：每满 60 秒结算 1 个 tick → 水 -1，每 2 个 tick 心情 -1
//   · 衰减不会低于 0；正面交流会清零累计与 tick 计数
void petAdvanceNeglect(uint32_t dtMs, uint32_t now) {
  (void)now;
  if (dtMs == 0) return;
  uint64_t total = (uint64_t)gStats.neglectMs + (uint64_t)dtMs;
  if (total > 0xFFFFFFFFULL) total = 0xFFFFFFFFULL;
  gStats.neglectMs = (uint32_t)total;

  if (gStats.neglectMs < NEGLECT_GRACE_MS) return;  // 仍在 6 小时宽限内

  // 恰好满 6 小时即结算第 1 个 tick，此后每满 60 秒再 +1
  uint32_t due = 1 + (gStats.neglectMs - NEGLECT_GRACE_MS) / DECAY_TICK_MS;
  if (due <= gStats.decayTicks) return;              // 没有新 tick
  if (due > 0xFFFFUL) due = 0xFFFFUL;                // decayTicks 为 uint16 上限保护
  uint32_t newTicks = due - gStats.decayTicks;
  for (uint32_t i = 0; i < newTicks; i++) {
    gStats.decayTicks++;
    // 水分每 tick -1
    if (gStats.water > WATER_DECAY_PER_TICK) gStats.water -= WATER_DECAY_PER_TICK;
    else gStats.water = 0;
    // 每 2 个 tick 心情 -1
    if ((gStats.decayTicks % MOOD_DECAY_EVERY_TICKS) == 0 && gStats.mood > 0) {
      gStats.mood--;
    }
  }
}

// 手动复位（串口 reset / 测试用）
void petResetAll(uint32_t now) {
  petInitDefaults(gStats);
  gSadHoldUntilMs = 0;
  gSleeping = false;
  gStats.lastPositiveUptimeS = now / 1000UL;
}