// =====================================================================
// nvm_util.h —— SAMD51 内部 Flash 擦写的公共小工具（header-only）
// ---------------------------------------------------------------------
// 流程：关读缓存 → EB 擦 8KB 块 → PBC 清页缓冲 → 32 位写满 128 字 → WP 提交。
// storage.cpp（宠物存档页）与 speech_recognizer.cpp（个人声纹区）各有一份同构实现，
// 为避免改动已验收代码这里不合并；新模块（apps.cpp）统一用本头文件。
// =====================================================================
#ifndef NVM_UTIL_H
#define NVM_UTIL_H

#include <Arduino.h>

static const uint16_t NVMU_FLAG_DONE   = 0x0001;
static const uint16_t NVMU_FLAG_ECCSE  = 0x0010;
static const uint16_t NVMU_FLAG_CMDERR = 0x006E;   // ADDRE|PROGE|LOCKE|ECCDE|NVME
static const uint16_t NVMU_FLAG_ALL    = 0x007F;

static inline bool nvmuWaitReady() {
  for (uint32_t i = 0; i < 2000000UL; i++) if (NVMCTRL->STATUS.bit.READY) return true;
  return false;
}

static inline void nvmuClearFlags() {
  uint16_t f = (uint16_t)(NVMCTRL->INTFLAG.reg & NVMU_FLAG_ALL);
  if (f & (NVMU_FLAG_ECCSE | 0x0020)) (void)NVMCTRL->ECCERR.reg;
  NVMCTRL->INTFLAG.reg = NVMU_FLAG_ALL;
  (void)NVMCTRL->INTFLAG.reg;
}

static inline bool nvmuCmdOk(uint16_t flags) {
  return (flags & NVMU_FLAG_DONE) && !(flags & NVMU_FLAG_CMDERR);
}

// 执行一条 NVMCTRL 命令并等待完成，返回状态位
static inline uint16_t nvmuExec(uint8_t cmd, uint32_t addr) {
  if (!nvmuWaitReady()) return 0xFFFF;
  nvmuClearFlags();
  NVMCTRL->ADDR.reg = addr & NVMCTRL_ADDR_MASK;
  NVMCTRL->CTRLB.reg = (uint16_t)(NVMCTRL_CTRLB_CMDEX_KEY | cmd);
  uint16_t flags = 0;
  for (uint32_t i = 0; i < 4000000UL; i++) {
    flags = (uint16_t)(NVMCTRL->INTFLAG.reg & NVMU_FLAG_ALL);
    if ((flags & NVMU_FLAG_DONE) || (flags & NVMU_FLAG_CMDERR)) break;
  }
  if (flags & (NVMU_FLAG_ECCSE | 0x0020)) (void)NVMCTRL->ECCERR.reg;
  NVMCTRL->INTFLAG.reg = NVMU_FLAG_ALL;
  (void)NVMCTRL->INTFLAG.reg;
  return flags;
}

// 擦除 addr 所在的 8KB 块
static inline bool nvmuEraseBlock(uint32_t addr) {
  return nvmuCmdOk(nvmuExec(NVMCTRL_CTRLB_CMD_EB, addr));
}

// 把 data（长度 len ≤ 512）写进 addr 所在的页；页内其余字节保持擦除态 0xFF
// 使用栈缓冲而非 static，避免多翻译单元包含本头文件时各占 512B 常驻 RAM
static inline bool nvmuWritePage(uint32_t addr, const void *data, uint32_t len) {
  uint8_t page[512];
  if (len > sizeof(page)) return false;
  memset(page, 0xFF, sizeof(page));
  memcpy(page, data, len);
  if (!nvmuCmdOk(nvmuExec(NVMCTRL_CTRLB_CMD_PBC, addr))) return false;
  volatile uint32_t *dst = (volatile uint32_t *)addr;
  for (uint32_t i = 0; i < sizeof(page) / 4; i++) {
    uint32_t w;
    memcpy(&w, page + i * 4, 4);
    dst[i] = w;
  }
  if (!nvmuWaitReady()) return false;
  return nvmuCmdOk(nvmuExec(NVMCTRL_CTRLB_CMD_WP, addr));
}

// 进入/退出手动写模式（调用方负责保存并恢复 CTRLA）
static inline uint16_t nvmuBegin() {
  uint16_t save = NVMCTRL->CTRLA.reg;
  NVMCTRL->CTRLA.bit.CACHEDIS0 = 1;
  NVMCTRL->CTRLA.bit.CACHEDIS1 = 1;
  NVMCTRL->CTRLA.bit.WMODE = NVMCTRL_CTRLA_WMODE_MAN;
  return save;
}
static inline void nvmuEnd(uint16_t saved) { NVMCTRL->CTRLA.reg = saved; }

#endif // NVM_UTIL_H
