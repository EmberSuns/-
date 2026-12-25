// =====================================================================
// apps.cpp —— 番茄钟 / 专注花园 / 跨代传承 / 用户偏好实现
// ---------------------------------------------------------------------
// 全部状态都是静态全局，逻辑与宠物数值解耦：
//   · 番茄钟完成/休息结束/里程碑通过一次性事件抛给主程序，
//     主程序负责把它们翻译成宠物数值变化、伴读动画、粒子与音效
//   · 配置落在内部 Flash 0x7C000 的独立 8KB 块（共 4 页），
//     与宠物存档页（0x7E000）和个人声纹区（0x60000）互不干扰
// =====================================================================
#include "apps.h"
#include "nvm_util.h"
#include <string.h>

// ---------------------------------------------------------------------
// 配置持久化（4 页同属 0x7C000 的 8KB 擦除块）
// ---------------------------------------------------------------------
#define APPS_MAGIC          0x41505031UL   // 'APP1'
#define APPS_CFG_VERSION    2              // v2：移除闹钟/假时钟，新增番茄钟档位/轮次/累计专注分钟
#define APPS_SUB_VERSION    1              // 偏好/花园/祖先页沿用 v1，升级固件无损保留用户校准与花园

#define PREFS_FLASH_ADDR    (APPS_FLASH_ADDR + 0x200UL)
#define GARDEN_FLASH_ADDR   (APPS_FLASH_ADDR + 0x400UL)
#define LINEAGE_FLASH_ADDR  (APPS_FLASH_ADDR + 0x600UL)
#define PREFS_MAGIC         0x50524631UL   // 'PRF1'
#define GARDEN_MAGIC        0x47524431UL   // 'GRD1'
#define LINEAGE_MAGIC       0x414E4331UL   // 'ANC1'

// 番茄钟配置页（0x7C000）
struct PomoConfigPage {
  uint32_t magic;
  uint16_t version;
  uint16_t checksum;        // FNV-1a（计算时本字段视为 0）
  uint8_t  presetIdx;       // 0..POMO_PRESET_COUNT-1
  uint8_t  cyclePos;        // 本轮进度 0..POMO_CYCLE_TARGET-1
  uint16_t doneTotal;       // 累计完成番茄颗数
  uint16_t totalFocusMin;   // 累计专注总分钟数
  uint16_t reserved;
};

// 用户偏好页（0x7C200）：新手引导完成标记 + 个人声音基线（掉电不丢）
struct UserPrefsPage {
  uint32_t magic;
  uint16_t version;
  uint16_t checksum;
  uint8_t  onboardDone;     // 0=首次开机自动显示新手图文引导，1=已完成/已跳过
  uint8_t  voiceBaseReady;  // 1=已保存有效声音基线
  uint16_t voiceBaseN;      // 已累计学习句数
  float    voiceF0;
  float    voiceVar;
  float    voiceRate;
  float    voiceLoud;
};

// 花园页（0x7C400）：词频 + 专注花朵
struct GardenPage {
  uint32_t magic;
  uint16_t version;
  uint16_t checksum;
  uint8_t  flowerCount;
  uint8_t  generation;
  uint16_t wordCount[16];
  GardenFlower flowers[GARDEN_MAX];
};

// 祖先页（0x7C600）：历代记录
struct LineagePage {
  uint32_t magic;
  uint16_t version;
  uint16_t checksum;
  uint8_t  count;
  uint8_t  reserved[3];
  Ancestor ancestors[LINEAGE_MAX];
};

// ---- RAM 状态 ----
static GardenFlower gGarden[GARDEN_MAX];
static uint8_t gGardenCount = 0;
static Ancestor gAncestors[LINEAGE_MAX];
static uint8_t gAncestorCount = 0;
static uint8_t gGeneration = 1;
static uint16_t gWordCount[16];
static bool gOnboardDone = false;
static bool gSoundMuted = false;
static bool gMimicEnabled = true;          // 默认开启植物语学舌回话
static bool gVoiceBaseReady = false;
static uint16_t gVoiceBaseN = 0;
static float gVoiceF0 = 0.0f, gVoiceVar = 0.0f, gVoiceRate = 0.0f, gVoiceLoud = 0.0f;

// 通用 FNV-1a 校验（把 checksum 字段当作 0 计算）
template <typename T>
static uint32_t pageChecksum(const T &page) {
  T t = page;
  t.checksum = 0;
  uint32_t h = 2166136261UL;
  const uint8_t *p = (const uint8_t *)&t;
  for (uint32_t i = 0; i < sizeof(t); i++) { h ^= p[i]; h *= 16777619UL; }
  return h ^ (h >> 16);
}

// ---- 番茄钟状态 ----
// 4 套科学配比档位：{专注分钟, 短休分钟}
struct PomoPreset { uint8_t focus; uint8_t brk; };
static const PomoPreset POMO_PRESETS[POMO_PRESET_COUNT] = {
  {15, 3},   // 轻量热身
  {25, 5},   // 经典番茄（默认）
  {45, 10},  // 深度工作
  {50, 10}   // 学术长专注
};

static PomoState gPomo;
static uint32_t gPomoLastMs = 0;
static bool gPomoFocusDoneEvt = false;
static bool gPomoBreakDoneEvt = false;
static uint8_t gPomoMilestoneEvt = 0;     // 25 / 50 / 75 一次性事件
static uint8_t gPomoMilestoneMask = 0;    // bit0=25% bit1=50% bit2=75%（本轮已触发掩码）

// ---------------------------------------------------------------------
// 番茄钟实现
// ---------------------------------------------------------------------
static void pomoApplyPreset(uint8_t idx) {
  if (idx >= POMO_PRESET_COUNT) idx = 1;
  gPomo.presetIdx = idx;
  gPomo.focusMin = POMO_PRESETS[idx].focus;
  if (gPomo.phase != POMO_BREAK) {
    gPomo.breakMin = POMO_PRESETS[idx].brk;
    gPomo.longBreak = false;
  }
}

static void pomoEnter(PomoPhase ph) {
  gPomo.phase = ph;
  gPomo.resumePhase = ph;
  uint32_t min = (ph == POMO_BREAK) ? gPomo.breakMin : gPomo.focusMin;
  gPomo.totalMs = min * 60000UL;
  gPomo.remainMs = gPomo.totalMs;
  gPomo.distractMs = 0;
  gPomoMilestoneMask = 0;
  gPomoMilestoneEvt = 0;
}

void pomoInit() {
  memset(&gPomo, 0, sizeof(gPomo));
  gPomo.phase = POMO_IDLE;
  gPomo.resumePhase = POMO_FOCUS;
  pomoApplyPreset(1);                      // 默认 25/5 经典番茄
  gPomoLastMs = millis();
  gPomoFocusDoneEvt = false;
  gPomoBreakDoneEvt = false;
  gPomoMilestoneEvt = 0;
  gPomoMilestoneMask = 0;
}

void pomoTick(uint32_t now) {
  uint32_t dt = now - gPomoLastMs;
  gPomoLastMs = now;
  if (dt > 1000UL) dt = 1000UL;            // 主循环偶发阻塞时不一次性扣完
  if (gPomo.phase != POMO_FOCUS && gPomo.phase != POMO_BREAK) return;

  // 分心惩罚期间倒计时暂停
  if (gPomo.distractMs > 0) {
    gPomo.distractMs = (dt >= gPomo.distractMs) ? 0 : (gPomo.distractMs - dt);
    return;
  }
  if (gPomo.remainMs > dt) {
    gPomo.remainMs -= dt;
    // 专注阶段进度里程碑检测（25% / 50% / 75%），用于伴读植物静默鼓励
    if (gPomo.phase == POMO_FOCUS && gPomo.totalMs > 0) {
      uint32_t pct = (gPomo.totalMs - gPomo.remainMs) * 100UL / gPomo.totalMs;
      if (pct >= 25 && !(gPomoMilestoneMask & 1)) { gPomoMilestoneMask |= 1; gPomoMilestoneEvt = 25; }
      else if (pct >= 50 && !(gPomoMilestoneMask & 2)) { gPomoMilestoneMask |= 2; gPomoMilestoneEvt = 50; }
      else if (pct >= 75 && !(gPomoMilestoneMask & 4)) { gPomoMilestoneMask |= 4; gPomoMilestoneEvt = 75; }
    }
    return;
  }

  // 阶段自然结束
  gPomo.remainMs = 0;
  if (gPomo.phase == POMO_FOCUS) {
    gPomo.doneTotal++;
    if (gPomo.totalFocusMin < 65000) gPomo.totalFocusMin = (uint16_t)(gPomo.totalFocusMin + gPomo.focusMin);
    gPomo.cyclePos++;
    // 满 4 颗番茄自动升级为 15 分钟大休息，否则走本档位短休
    if (gPomo.cyclePos >= POMO_CYCLE_TARGET) {
      gPomo.longBreak = true;
      gPomo.breakMin = POMO_LONG_BREAK_MIN;
    } else {
      gPomo.longBreak = false;
      gPomo.breakMin = POMO_PRESETS[gPomo.presetIdx].brk;
    }
    gPomoFocusDoneEvt = true;              // 主程序据此奖励成长、种花、播钟声
    pomoEnter(POMO_BREAK);
    appsSave();                            // 成就立刻落盘，掉电不丢
  } else {
    // 休息结束：回到待机就绪态，等用户按 A 开启下一轮（不会人不在位就空跑）
    if (gPomo.longBreak || gPomo.cyclePos >= POMO_CYCLE_TARGET) {
      gPomo.cyclePos = 0;
      appsSave();
    }
    gPomo.longBreak = false;
    gPomo.breakMin = POMO_PRESETS[gPomo.presetIdx].brk;
    gPomo.phase = POMO_IDLE;
    gPomo.totalMs = 0;
    gPomo.remainMs = 0;
    gPomoBreakDoneEvt = true;
  }
}

void pomoToggle(uint32_t now) {
  gPomoLastMs = now;
  switch (gPomo.phase) {
    case POMO_IDLE:
      // 若上一轮刚好满 4 颗但跳过了休息，开新轮时自动归零本轮番茄槽
      if (gPomo.cyclePos >= POMO_CYCLE_TARGET) gPomo.cyclePos = 0;
      gPomo.longBreak = false;
      gPomo.breakMin = POMO_PRESETS[gPomo.presetIdx].brk;
      pomoEnter(POMO_FOCUS);
      break;
    case POMO_FOCUS:
    case POMO_BREAK:
      gPomo.resumePhase = gPomo.phase;
      gPomo.phase = POMO_PAUSED;
      break;
    case POMO_PAUSED:
      gPomo.phase = gPomo.resumePhase;     // 回到暂停前的阶段继续
      break;
  }
}

void pomoReset() {
  gPomo.phase = POMO_IDLE;
  gPomo.resumePhase = POMO_FOCUS;
  gPomo.remainMs = 0;
  gPomo.totalMs = 0;
  gPomo.distractMs = 0;
  gPomo.longBreak = false;
  gPomo.breakMin = POMO_PRESETS[gPomo.presetIdx].brk;
  gPomoMilestoneMask = 0;
  gPomoMilestoneEvt = 0;
}

void pomoSkipBreak() {
  if (gPomo.phase != POMO_BREAK && !(gPomo.phase == POMO_PAUSED && gPomo.resumePhase == POMO_BREAK)) return;
  if (gPomo.longBreak || gPomo.cyclePos >= POMO_CYCLE_TARGET) {
    gPomo.cyclePos = 0;
    appsSave();
  }
  pomoReset();
}

void pomoCycleFocus(int8_t dir) {
  int8_t next = (int8_t)((gPomo.presetIdx + dir + POMO_PRESET_COUNT) % POMO_PRESET_COUNT);
  pomoApplyPreset((uint8_t)next);
  appsSave();
}

bool pomoSetFocusMin(uint8_t focusMin) {
  for (uint8_t i = 0; i < POMO_PRESET_COUNT; i++) {
    if (POMO_PRESETS[i].focus == focusMin) {
      pomoApplyPreset(i);
      appsSave();
      return true;
    }
  }
  return false;
}

void pomoDistract(uint32_t now) {
  (void)now;
  if (gPomo.phase != POMO_FOCUS) return;   // 只有专注阶段才会被打断
  gPomo.distractMs = POMO_DISTRACT_MS;
}

void pomoSkipToEnd() {
  if (gPomo.phase != POMO_FOCUS && gPomo.phase != POMO_BREAK) return;
  gPomo.distractMs = 0;
  gPomo.remainMs = 1;                      // 下一拍 pomoTick 就会判定阶段结束
}

bool pomoFocusFinished() { bool v = gPomoFocusDoneEvt; gPomoFocusDoneEvt = false; return v; }
bool pomoBreakFinished() { bool v = gPomoBreakDoneEvt; gPomoBreakDoneEvt = false; return v; }
uint8_t pomoMilestone()  { uint8_t v = gPomoMilestoneEvt; gPomoMilestoneEvt = 0; return v; }
bool pomoIsActive()      { return gPomo.phase != POMO_IDLE; }
const PomoState &pomoGet() { return gPomo; }

void pomoFormat(char *buf, uint8_t size, bool hideColon) {
  uint32_t sec = (gPomo.remainMs + 999UL) / 1000UL;
  snprintf(buf, size, hideColon ? "%02lu %02lu" : "%02lu:%02lu",
           (unsigned long)(sec / 60UL), (unsigned long)(sec % 60UL));
}

// ---------------------------------------------------------------------
// 配置读写（0x7C000 同块四页一起重写）
// ---------------------------------------------------------------------
void appsSave() {
  PomoConfigPage c;
  memset(&c, 0, sizeof(c));
  c.magic = APPS_MAGIC;
  c.version = APPS_CFG_VERSION;
  c.presetIdx = gPomo.presetIdx;
  c.cyclePos = (gPomo.cyclePos < POMO_CYCLE_TARGET) ? gPomo.cyclePos : 0;
  c.doneTotal = gPomo.doneTotal;
  c.totalFocusMin = gPomo.totalFocusMin;
  c.checksum = (uint16_t)pageChecksum(c);

  // 用户偏好页（onboardDone 字段 bit0=引导完成 bit1=静音 bit2=关闭学舌，向后兼容旧页）
  UserPrefsPage pr;
  memset(&pr, 0, sizeof(pr));
  pr.magic = PREFS_MAGIC;
  pr.version = APPS_SUB_VERSION;
  pr.onboardDone = (uint8_t)((gOnboardDone ? 1 : 0) | (gSoundMuted ? 2 : 0) | (gMimicEnabled ? 0 : 4));
  pr.voiceBaseReady = gVoiceBaseReady ? 1 : 0;
  pr.voiceBaseN = gVoiceBaseN;
  pr.voiceF0 = gVoiceF0;
  pr.voiceVar = gVoiceVar;
  pr.voiceRate = gVoiceRate;
  pr.voiceLoud = gVoiceLoud;
  pr.checksum = (uint16_t)pageChecksum(pr);

  // 花园页 + 祖先页（同一个擦除块，必须一起重写）
  GardenPage g1;
  memset(&g1, 0, sizeof(g1));
  g1.magic = GARDEN_MAGIC;
  g1.version = APPS_SUB_VERSION;
  g1.flowerCount = gGardenCount;
  g1.generation = gGeneration;
  memcpy(g1.wordCount, gWordCount, sizeof(gWordCount));
  memcpy(g1.flowers, gGarden, sizeof(gGarden));
  g1.checksum = (uint16_t)pageChecksum(g1);

  LineagePage g2;
  memset(&g2, 0, sizeof(g2));
  g2.magic = LINEAGE_MAGIC;
  g2.version = APPS_SUB_VERSION;
  g2.count = gAncestorCount;
  memcpy(g2.ancestors, gAncestors, sizeof(gAncestors));
  g2.checksum = (uint16_t)pageChecksum(g2);

  uint16_t saved = nvmuBegin();
  bool ok = nvmuEraseBlock(APPS_FLASH_ADDR) &&
            nvmuWritePage(APPS_FLASH_ADDR, &c, sizeof(c)) &&
            nvmuWritePage(PREFS_FLASH_ADDR, &pr, sizeof(pr)) &&
            nvmuWritePage(GARDEN_FLASH_ADDR, &g1, sizeof(g1)) &&
            nvmuWritePage(LINEAGE_FLASH_ADDR, &g2, sizeof(g2));
  nvmuEnd(saved);
  if (ok) {
    const PomoConfigPage *rb = (const PomoConfigPage *)APPS_FLASH_ADDR;
    ok = (rb->magic == APPS_MAGIC) && (rb->checksum == c.checksum) &&
         (rb->presetIdx == c.presetIdx) && (rb->doneTotal == c.doneTotal);
  }
#if DEBUG_LOG
  Serial.print(F("[APPS] save ok=")); Serial.print(ok ? 1 : 0);
  Serial.print(F(" pomo=")); Serial.print(gPomo.focusMin);
  Serial.print(F("/")); Serial.print(gPomo.breakMin);
  Serial.print(F(" done=")); Serial.print(gPomo.doneTotal);
  Serial.print(F(" min=")); Serial.println(gPomo.totalFocusMin);
#else
  (void)ok;
#endif
}

// ---------------- 专注花园 ----------------
uint8_t gardenCount() { return gGardenCount; }

const GardenFlower &gardenGet(uint8_t i) {
  static GardenFlower dummy = {0, 0, 0, 0};
  return (i < gGardenCount) ? gGarden[i] : dummy;
}

// 新增一朵花：位置用线性同余伪随机，避开已有的花（最多试 8 次），然后落盘
bool gardenAdd(uint8_t col) {
  uint32_t seed = (uint32_t)millis() ^ ((uint32_t)gGardenCount * 2654435761UL);
  GardenFlower f;
  for (uint8_t tries = 0; tries < 8; tries++) {
    seed = seed * 1103515245UL + 12345UL;
    f.x = (uint8_t)(4 + ((seed >> 16) % 152));
    seed = seed * 1103515245UL + 12345UL;
    f.y = (uint8_t)(GARDEN_Y_MIN + ((seed >> 16) % (GARDEN_Y_MAX - GARDEN_Y_MIN + 1)));
    bool clash = false;
    for (uint8_t i = 0; i < gGardenCount; i++) {
      if (abs((int)gGarden[i].x - (int)f.x) < 6 && abs((int)gGarden[i].y - (int)f.y) < 3) { clash = true; break; }
    }
    if (!clash) break;
  }
  seed = seed * 1103515245UL + 12345UL;
  f.kind = (uint8_t)((seed >> 16) % 4);
  f.col = col;
  if (gGardenCount < GARDEN_MAX) {
    gGarden[gGardenCount++] = f;
  } else {
    memmove(gGarden, gGarden + 1, sizeof(GardenFlower) * (GARDEN_MAX - 1));
    gGarden[GARDEN_MAX - 1] = f;
  }
  appsSave();
  return true;
}

void gardenClear() { gGardenCount = 0; }

// ---------------- 跨代传承 ----------------
uint8_t lineageCount() { return gAncestorCount; }

const Ancestor &lineageGet(uint8_t i) {
  static Ancestor dummy;
  memset(&dummy, 0, sizeof(dummy));
  return (i < gAncestorCount) ? gAncestors[i] : dummy;
}

uint8_t lineageGeneration() { return gGeneration; }

bool lineageArchive(const Ancestor &a) {
  if (gAncestorCount < LINEAGE_MAX) {
    gAncestors[gAncestorCount++] = a;
  } else {
    memmove(gAncestors, gAncestors + 1, sizeof(Ancestor) * (LINEAGE_MAX - 1));
    gAncestors[LINEAGE_MAX - 1] = a;
  }
  gGeneration = (uint8_t)(a.generation + 1);
  appsSave();
  return true;
}

void lineageClear() { gAncestorCount = 0; gGeneration = 1; }

// ---------------- 词频 ----------------
void wordCountAdd(uint8_t wordId) {
  if (wordId >= 16) return;
  if (gWordCount[wordId] < 65535) gWordCount[wordId]++;
}

uint8_t wordCountFav(uint8_t *count) {
  uint8_t best = 0xFF;
  uint16_t bestN = 0;
  for (uint8_t i = 0; i < 16; i++) {
    if (gWordCount[i] > bestN) { bestN = gWordCount[i]; best = i; }
  }
  if (count) *count = (uint8_t)(bestN > 255 ? 255 : bestN);
  return best;
}

void wordCountReset() { memset(gWordCount, 0, sizeof(gWordCount)); }

// ---------------- 用户偏好：新手引导 + 声音基线 ----------------
bool prefsOnboardDone() { return gOnboardDone; }

void prefsSetOnboardDone(bool done) {
  if (gOnboardDone == done) return;
  gOnboardDone = done;
  appsSave();
}

bool prefsSoundMuted() { return gSoundMuted; }

void prefsSetSoundMuted(bool muted) {
  if (gSoundMuted == muted) return;
  gSoundMuted = muted;
  appsSave();
}

bool prefsMimicEnabled() { return gMimicEnabled; }

void prefsSetMimicEnabled(bool on) {
  if (gMimicEnabled == on) return;
  gMimicEnabled = on;
  appsSave();
}

bool prefsLoadVoiceBase(float &f0, float &var, float &rate, float &loud, uint16_t &n) {
  if (!gVoiceBaseReady) return false;
  f0 = gVoiceF0; var = gVoiceVar; rate = gVoiceRate; loud = gVoiceLoud; n = gVoiceBaseN;
  return true;
}

void prefsSaveVoiceBase(float f0, float var, float rate, float loud, uint16_t n) {
  gVoiceBaseReady = true;
  gVoiceBaseN = (n > 0) ? n : 1;
  gVoiceF0 = f0; gVoiceVar = var; gVoiceRate = rate; gVoiceLoud = loud;
  appsSave();
}

void prefsClearVoiceBase() {
  gVoiceBaseReady = false;
  gVoiceBaseN = 0;
  gVoiceF0 = gVoiceVar = gVoiceRate = gVoiceLoud = 0.0f;
  appsSave();
}

void appsLoad() {
  const PomoConfigPage *p = (const PomoConfigPage *)APPS_FLASH_ADDR;
  if (p->magic == APPS_MAGIC && p->version == APPS_CFG_VERSION &&
      (uint16_t)pageChecksum(*p) == p->checksum) {
    pomoApplyPreset(p->presetIdx);
    gPomo.cyclePos = (p->cyclePos < POMO_CYCLE_TARGET) ? p->cyclePos : 0;
    gPomo.doneTotal = p->doneTotal;
    gPomo.totalFocusMin = p->totalFocusMin;
  }

  // 用户偏好页（沿用 v1，升级固件无损保留声音基线、引导状态、静音与学舌偏好）
  const UserPrefsPage *pr = (const UserPrefsPage *)PREFS_FLASH_ADDR;
  if (pr->magic == PREFS_MAGIC && pr->version == APPS_SUB_VERSION &&
      (uint16_t)pageChecksum(*pr) == pr->checksum) {
    gOnboardDone  = (pr->onboardDone & 1) != 0;
    gSoundMuted   = (pr->onboardDone & 2) != 0;
    gMimicEnabled = (pr->onboardDone & 4) == 0;   // 0=默认开启学舌，兼容升级前旧页
    bool okBase = (pr->voiceBaseReady != 0) &&
                  (pr->voiceF0 >= 70.0f && pr->voiceF0 <= 460.0f) &&
                  (pr->voiceLoud >= 80.0f && pr->voiceLoud <= 1200.0f);
    if (okBase) {
      gVoiceBaseReady = true;
      gVoiceBaseN = pr->voiceBaseN ? pr->voiceBaseN : 1;
      gVoiceF0 = pr->voiceF0;
      gVoiceVar = pr->voiceVar;
      gVoiceRate = pr->voiceRate;
      gVoiceLoud = pr->voiceLoud;
    }
  }

  // 花园页（沿用 v1）
  const GardenPage *g1 = (const GardenPage *)GARDEN_FLASH_ADDR;
  if (g1->magic == GARDEN_MAGIC && g1->version == APPS_SUB_VERSION &&
      (uint16_t)pageChecksum(*g1) == g1->checksum) {
    gGardenCount = (g1->flowerCount <= GARDEN_MAX) ? g1->flowerCount : 0;
    memcpy(gGarden, g1->flowers, sizeof(gGarden));
    memcpy(gWordCount, g1->wordCount, sizeof(gWordCount));
    gGeneration = g1->generation ? g1->generation : 1;
  }

  // 祖先页（沿用 v1）
  const LineagePage *g2 = (const LineagePage *)LINEAGE_FLASH_ADDR;
  if (g2->magic == LINEAGE_MAGIC && g2->version == APPS_SUB_VERSION &&
      (uint16_t)pageChecksum(*g2) == g2->checksum) {
    gAncestorCount = (g2->count <= LINEAGE_MAX) ? g2->count : 0;
    memcpy(gAncestors, g2->ancestors, sizeof(gAncestors));
  }
}
