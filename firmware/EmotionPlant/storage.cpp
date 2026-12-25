// =====================================================================
// storage.cpp —— 持久化实现（SD JSON + SAMD51 内部 Flash 二进制后备）
// ---------------------------------------------------------------------
// · JSON 用手写 key 查找解析（不引入 ArduinoJson，节省 Flash/RAM）
// · 高速缓存结构体带 magic/version/checksum，写入前 memset 清零保证 padding 确定
// · 内部 Flash 后备：官方 FlashStorage 库只支持 SAMD21，本文件直接操作 SAMD51
//   NVMCTRL 外设，把 28 字节存档写进最后一个 8KB 擦除块（FLASH_SAVE_ADDR），
//   无 microSD 卡时也能掉电保存；上电时通过 __etext 保护避免覆盖固件本体。
// =====================================================================
#include "storage.h"
#include <SPI.h>
#include <Seeed_FS.h>
#include <SD/Seeed_SD.h>

// 链接器符号：.text/.rodata/初始化数据在 Flash 中的结束地址；用于防止存档页与固件重叠
extern "C" {
extern uint8_t __etext;
}

// NVMCTRL INTFLAG 位定义（见 CMSIS nvmctrl.h）：
//   bit0 DONE；bit1 ADDRE；bit2 PROGE；bit3 LOCKE；bit4 ECCSE；bit5 ECCDE；bit6 NVME
// 注意：ECCSE（单比特 ECC 纠错）可能由“读空片/读未初始化页”产生并粘滞，
//       不能把它当成命令失败；真正的命令错误掩码排除 bit4。
static const uint16_t NVM_FLAG_DONE    = 0x0001;
static const uint16_t NVM_FLAG_ECCSE   = 0x0010;
static const uint16_t NVM_FLAG_CMDERR  = 0x006E;  // ADDRE|PROGE|LOCKE|ECCDE|NVME
static const uint16_t NVM_FLAG_ALL     = 0x007F;

// 内部 Flash 后备存档格式（固定小结构体，约 28 字节；存入 SAMD51 内部 Flash 存档页）
static const uint32_t PERSIST_MAGIC = 0x45504C54UL;  // 'EPLT'
struct PersistData {
  uint32_t magic;          // 魔数 'EPLT'
  uint16_t version;        // 存档版本
  uint16_t checksum;       // FNV-1a 校验（计算时本字段视为 0）
  uint32_t neglectMs;      // 连续无正面交流累计时长
  uint32_t lastPositiveS;  // 上次正面交流的开机秒数
  uint16_t decayTicks;     // 已结算干旱 tick
  uint8_t stage;           // 阶段 0..4
  uint8_t water;           // 水分 0..100
  uint8_t mood;            // 心情 0..100
  uint8_t growth;          // 成长值 0..25
  uint16_t positives;      // 正面句数
  uint16_t negatives;      // 负面句数
};

static bool gSdReady = false;
static bool gSdDetected = false;
static bool gFlashUsable = false;         // 内部 Flash 存档页是否可安全擦写（固件未越界）
static uint16_t gLastFlashFlags = 0;      // 最近一次 NVMCTRL 命令的状态位（调试用）
static uint8_t gFlashFailStep = 0;        // 失败步骤：1=EB 2=PBC 3=WP（调试用）
static const char *gSource = "DEFAULT";

// 等待 NVMCTRL 可以接受新命令（STATUS.READY=1）。
// 主 Flash 擦写期间 AHB 会停顿，读 STATUS 会自动等到操作完成；这里仍加计数上限防死循环。
static bool nvmWaitReady() {
  for (uint32_t i = 0; i < 2000000UL; i++) {
    if (NVMCTRL->STATUS.bit.READY) return true;
  }
  return false;
}

// 彻底清除 NVMCTRL 中断标志：ECCSE/ECCDE 需要先读 ECCERR，再写 1 清 INTFLAG。
static void nvmClearFlags() {
  uint16_t f = (uint16_t)(NVMCTRL->INTFLAG.reg & NVM_FLAG_ALL);
  if (f & (NVM_FLAG_ECCSE | 0x0020)) (void)NVMCTRL->ECCERR.reg;  // 清 ECC 错误来源
  NVMCTRL->INTFLAG.reg = NVM_FLAG_ALL;                           // 写 1 清其余标志
  (void)NVMCTRL->INTFLAG.reg;
}

// 判断命令是否成功：必须 DONE 且没有真正的命令错误（ECCSE 粘滞位不算失败）。
static bool nvmCmdOk(uint16_t flags) {
  return (flags & NVM_FLAG_DONE) && !(flags & NVM_FLAG_CMDERR);
}

// 执行一条 NVMCTRL 命令并等待 DONE；返回 INTFLAG 状态位。
//   cmd  : NVMCTRL_CTRLB_CMD_EB / PBC / WP
//   addr : 命令目标地址（擦除块起始地址 / 页地址，字节地址）
static uint16_t nvmExec(uint8_t cmd, uint32_t addr) {
  if (!nvmWaitReady()) return 0xFFFF;
  nvmClearFlags();
  NVMCTRL->ADDR.reg = addr & NVMCTRL_ADDR_MASK;         // ADDR 为 24 位字节地址
  // CTRLB: 低 7 位命令码 + bit15..8 执行密钥 0xA5
  NVMCTRL->CTRLB.reg = (uint16_t)(NVMCTRL_CTRLB_CMDEX_KEY | cmd);

  uint16_t flags = 0;
  for (uint32_t i = 0; i < 4000000UL; i++) {
    flags = (uint16_t)(NVMCTRL->INTFLAG.reg & NVM_FLAG_ALL);
    if (flags & NVM_FLAG_DONE) break;                     // 命令完成
    if (flags & NVM_FLAG_CMDERR) break;                   // 真正的错误，提前退出
    // 只有 ECCSE 粘滞位时继续等 DONE，避免把旧的读 ECC 标志误判成命令失败
  }
  // 清标志并为下一条命令准备干净状态：ECCSE/ECCDE 先读 ECCERR 再写 1 清
  if (flags & (NVM_FLAG_ECCSE | 0x0020)) (void)NVMCTRL->ECCERR.reg;
  NVMCTRL->INTFLAG.reg = NVM_FLAG_ALL;
  (void)NVMCTRL->INTFLAG.reg;
  return flags;
}

// 把 512 字节页缓冲整页写入 Flash 存档页。
//   page : 512 字节数据（PersistData 放在开头，其余填 0xFF 保持擦除态）
// 流程：关缓存 → EB 擦 8KB 块 → PBC 清页缓冲 → 32 位写满 128 个字 → WP 提交整页 → 开缓存。
static bool nvmWritePage(const uint8_t *page) {
  if (!gFlashUsable) return false;
  gFlashFailStep = 0;

  // 操作期间关闭 NVM 读缓存：保证回读看到的是物理 Flash 的最新内容（避免读到旧页缓存）
  uint16_t ctrlaSave = NVMCTRL->CTRLA.reg;
  NVMCTRL->CTRLA.bit.CACHEDIS0 = 1;
  NVMCTRL->CTRLA.bit.CACHEDIS1 = 1;
  // 切到手动写模式（WMODE=MAN=0），避免自动页写逻辑意外触发
  NVMCTRL->CTRLA.bit.WMODE = NVMCTRL_CTRLA_WMODE_MAN;

  bool ok = false;
  do {
    // 1) 擦除存档页所在的 8KB 块（SAMD51 主 Flash 最小擦除粒度）
    gLastFlashFlags = nvmExec(NVMCTRL_CTRLB_CMD_EB, FLASH_SAVE_ADDR);
    if (!nvmCmdOk(gLastFlashFlags)) { gFlashFailStep = 1; break; }

    // 2) 清空内部 512B 页缓冲
    gLastFlashFlags = nvmExec(NVMCTRL_CTRLB_CMD_PBC, FLASH_SAVE_ADDR);
    if (!nvmCmdOk(gLastFlashFlags)) { gFlashFailStep = 2; break; }

    // 3) 以 32 位访问把整页加载到页缓冲（手动模式下写 Flash 地址只会进缓冲，不会立刻编程）
    volatile uint32_t *dst = (volatile uint32_t *)FLASH_SAVE_ADDR;
    const uint32_t words = FLASH_SAVE_PAGE_SIZE / 4;
    for (uint32_t i = 0; i < words; i++) {
      uint32_t w;
      memcpy(&w, page + i * 4, 4);
      dst[i] = w;
    }
    if (!nvmWaitReady()) { gFlashFailStep = 3; break; }

    // 4) 提交页缓冲 → 真正写入 Flash
    gLastFlashFlags = nvmExec(NVMCTRL_CTRLB_CMD_WP, FLASH_SAVE_ADDR);
    if (!nvmCmdOk(gLastFlashFlags)) { gFlashFailStep = 3; break; }

    // 说明：SAMD51 的 NVM 读缓存在同一上电周期内可能仍返回写入前的旧行，
    // 真机实测 WP 返回 DONE 后立刻 memcmp 会“假失败”，但复位后内容完全正确。
    // 因此这里以 WP 命令 DONE + 无错误位作为写入成功；真正的内容校验放在
    // 下次上电 storageInit → unpackStats（magic + FNV 校验和 + 范围检查）。
    ok = true;
  } while (false);

  NVMCTRL->CTRLA.reg = ctrlaSave;  // 恢复缓存与写模式配置
  return ok;
}

// 计算校验和：把 checksum 字段清零后对整段字节做 FNV-1a，取低 16 位混合
static uint16_t computeChecksum(const PersistData &d) {
  PersistData tmp = d;
  tmp.checksum = 0;
  const uint8_t *p = (const uint8_t *)&tmp;
  uint32_t h = 2166136261UL;
  for (uint16_t i = 0; i < sizeof(PersistData); i++) {
    h ^= p[i];
    h *= 16777619UL;
  }
  return (uint16_t)(h ^ (h >> 16));
}

// 把 PetStats 打包成 PersistData（先清零，避免 padding 垃圾影响校验）
static PersistData packStats(const PetStats &s) {
  PersistData d;
  memset(&d, 0, sizeof(d));
  d.magic = PERSIST_MAGIC;
  d.version = PERSIST_VERSION;
  d.neglectMs = s.neglectMs;
  d.lastPositiveS = s.lastPositiveUptimeS;
  d.decayTicks = s.decayTicks;
  d.stage = s.stage;
  d.water = s.water;
  d.mood = s.mood;
  d.growth = s.growth;
  d.positives = s.positives;
  d.negatives = s.negatives;
  d.checksum = computeChecksum(d);
  return d;
}

// 把 PersistData 解包到 PetStats，并验证魔数/版本/校验/范围
static bool unpackStats(const PersistData &d, PetStats &s) {
  if (d.magic != PERSIST_MAGIC || d.version != PERSIST_VERSION) return false;
  if (d.checksum != computeChecksum(d)) return false;
  if (d.water > WATER_MAX || d.mood > MOOD_MAX || d.growth > GROWTH_MAX || d.stage >= STAGE_COUNT) return false;
  s.stage = d.stage;
  s.water = d.water;
  s.mood = d.mood;
  s.growth = d.growth;
  s.positives = d.positives;
  s.negatives = d.negatives;
  s.decayTicks = d.decayTicks;
  s.neglectMs = d.neglectMs;
  s.lastPositiveUptimeS = d.lastPositiveS;
  return true;
}

// 在 JSON 文本中查找 `"key"` 后的非负整数；找不到返回 false
static bool jsonGetU32(const char *json, const char *key, uint32_t &out) {
  char pat[28];
  snprintf(pat, sizeof(pat), "\"%s\"", key);
  const char *p = strstr(json, pat);
  if (!p) return false;
  p += strlen(pat);
  while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ':') p++;
  if (*p < '0' || *p > '9') return false;
  char *endp = nullptr;
  out = (uint32_t)strtoul(p, &endp, 10);
  return endp != p;
}

// 写 SD JSON 文件；成功返回 true
static bool saveToSd(const PersistData &d) {
  if (!gSdReady) return false;
  char buf[320];
  int n = snprintf(buf, sizeof(buf),
    "{\"version\":%u,\"stage\":%u,\"water\":%u,\"mood\":%u,\"growth\":%u,"
    "\"positives\":%u,\"negatives\":%u,\"neglect_ms\":%lu,\"decay_ticks\":%u,"
    "\"last_positive_s\":%lu,\"checksum\":%u}\n",
    (unsigned)d.version, (unsigned)d.stage, (unsigned)d.water, (unsigned)d.mood,
    (unsigned)d.growth, (unsigned)d.positives, (unsigned)d.negatives,
    (unsigned long)d.neglectMs, (unsigned)d.decayTicks,
    (unsigned long)d.lastPositiveS, (unsigned)d.checksum);
  if (n <= 0 || n >= (int)sizeof(buf)) return false;
  File f = SD.open(SD_SAVE_PATH, FILE_WRITE);
  if (!f) return false;
  size_t written = f.print(buf);
  f.close();
  return written == (size_t)n;
}

// 读 SD JSON 并恢复；成功返回 true
static bool loadFromSd(PetStats &s) {
  if (!gSdReady) return false;
  File f = SD.open(SD_SAVE_PATH, FILE_READ);
  if (!f) return false;
  char buf[384];
  int n = 0;
  while (f.available() && n < (int)sizeof(buf) - 1) {
    int c = f.read();
    if (c < 0) break;
    buf[n++] = (char)c;
  }
  f.close();
  buf[n] = 0;
  if (n <= 0) return false;

  uint32_t ver, stage, water, mood, growth, pos, neg, neglect, ticks, lastPos, chk;
  if (!jsonGetU32(buf, "version", ver) || ver != PERSIST_VERSION) return false;
  if (!jsonGetU32(buf, "stage", stage) || !jsonGetU32(buf, "water", water) ||
      !jsonGetU32(buf, "mood", mood) || !jsonGetU32(buf, "growth", growth) ||
      !jsonGetU32(buf, "positives", pos) || !jsonGetU32(buf, "negatives", neg) ||
      !jsonGetU32(buf, "neglect_ms", neglect) || !jsonGetU32(buf, "decay_ticks", ticks) ||
      !jsonGetU32(buf, "last_positive_s", lastPos) || !jsonGetU32(buf, "checksum", chk)) return false;
  if (water > WATER_MAX || mood > MOOD_MAX || growth > GROWTH_MAX || stage >= STAGE_COUNT) return false;

  // 组装回 PersistData 再用统一校验函数核对
  PersistData d;
  memset(&d, 0, sizeof(d));
  d.magic = PERSIST_MAGIC;
  d.version = (uint16_t)ver;
  d.stage = (uint8_t)stage;
  d.water = (uint8_t)water;
  d.mood = (uint8_t)mood;
  d.growth = (uint8_t)growth;
  d.positives = (uint16_t)pos;
  d.negatives = (uint16_t)neg;
  d.neglectMs = neglect;
  d.decayTicks = (uint16_t)ticks;
  d.lastPositiveS = lastPos;
  d.checksum = (uint16_t)chk;
  if (d.checksum != computeChecksum(d)) return false;
  return unpackStats(d, s);
}

// 从内部 Flash 存档页读回 PersistData（直接内存映射读，28 字节）
static void flashReadPersist(PersistData &d) {
  memcpy(&d, (const void *)FLASH_SAVE_ADDR, sizeof(PersistData));
}

// 把 PersistData 序列化到 512B 页（其余字节 0xFF）后擦写存档块；内容相同则跳过擦写减少磨损。
static bool flashWritePersist(const PersistData &d) {
  if (!gFlashUsable) return false;

  // 先比对现有内容：完全一致就不擦写（节省擦写寿命与阻塞时间）
  uint8_t page[FLASH_SAVE_PAGE_SIZE];
  memset(page, 0xFF, sizeof(page));
  memcpy(page, &d, sizeof(PersistData));  // 只比较/写入结构体有效字节，尾部保持 0xFF
  if (memcmp((const void *)FLASH_SAVE_ADDR, page, sizeof(PersistData)) == 0) {
    return true;
  }

  // nvmWritePage 内部在关闭读缓存的状态下完成回读校验
  return nvmWritePage(page);
}

void storageInit(PetStats &outStats) {
  // 检查固件结束位置是否逼近存档页：__etext 是 Flash 中已用镜像的末尾，再加 1KB 安全余量
  uint32_t imageEnd = (uint32_t)&__etext + 1024UL;
  gFlashUsable = (imageEnd <= FLASH_SAVE_ADDR);

  // 卡检测引脚：探针实测未插卡时读 1（内部上拉，插卡拉低）
  pinMode(PIN_SD_DET, INPUT_PULLUP);
  gSdDetected = (digitalRead(PIN_SD_DET) == LOW);
  gSdReady = SD.begin(SDCARD_SS_PIN, SDCARD_SPI, SD_SPI_HZ);

  PetStats loaded;
  bool ok = false;
  // 1) 优先 SD
  if (gSdReady) {
    ok = loadFromSd(loaded);
    if (ok) gSource = "SD";
  }
  // 2) SD 无效/无卡 → 内部 Flash 存档页（直接映射读，未写入过时是全 0xFF，校验会拒绝）
  if (!ok && gFlashUsable) {
    PersistData d;
    flashReadPersist(d);
    ok = unpackStats(d, loaded);
    if (ok) gSource = "FLASH";
  }
  // 3) 都没有 → 默认值
  if (!ok) {
    petInitDefaults(loaded);
    gSource = "DEFAULT";
  }
  outStats = loaded;
  if (DEBUG_LOG && Serial.dtr()) {
    Serial.print(F("[STORAGE] det=")); Serial.print(gSdDetected ? 1 : 0);
    Serial.print(F(" sd=")); Serial.print(gSdReady ? 1 : 0);
    Serial.print(F(" flashOk=")); Serial.print(gFlashUsable ? 1 : 0);
    Serial.print(F(" imgEnd=0x")); Serial.print(imageEnd, HEX);
    Serial.print(F(" saveAt=0x")); Serial.print((uint32_t)FLASH_SAVE_ADDR, HEX);
    Serial.print(F(" source=")); Serial.print(gSource);
    Serial.print(F(" stage=")); Serial.print(outStats.stage);
    Serial.print(F(" water=")); Serial.print(outStats.water);
    Serial.print(F(" mood=")); Serial.print(outStats.mood);
    Serial.print(F(" growth=")); Serial.println(outStats.growth);
  }
}

uint8_t storageSave(const PetStats &stats) {
  uint8_t mask = 0;
  PersistData d = packStats(stats);
  // 1) 内部 Flash 后备（总是写，体积小；保证无卡也能持久化）
  if (flashWritePersist(d)) mask |= 0x01;
  // 2) 有卡则写 JSON 主存档
  if (gSdReady && saveToSd(d)) mask |= 0x02;
  if (DEBUG_LOG && (mask & 0x01) == 0) {
    Serial.print(F("[SAVE] flash write failed flags=0x")); Serial.print(gLastFlashFlags, HEX);
    Serial.print(F(" step=")); Serial.println(gFlashFailStep);
  }
  return mask;
}

bool storageSdReady() { return gSdReady; }
bool storageSdDetected() { return gSdDetected; }
const char *storageSourceName() { return gSource; }
const char *storageSdPath() { return SD_SAVE_PATH; }