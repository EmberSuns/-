// =====================================================================
// storage.h —— 持久化：microSD（JSON 主存档）+ 内部 Flash 后备（SAMD51 NVMCTRL）
// ---------------------------------------------------------------------
// 策略：
//   1. 插卡且 FAT32 可挂载：优先读写 /emotion_plant.json
//   2. 无卡 / 卡挂载失败：使用 SAMD51 内部最后 8KB 擦除块（0x7E000 起）手写擦写
//      （FlashStorage 库只支持 SAMD21，故这里直接操作 NVMCTRL：EB 擦块 → PBC → 写页缓冲 → WP）
//   3. 每次保存两者都写（有卡时），保证拔卡后仍能从内部 Flash 恢复
// 存档字段：stage / water / mood / growth / neglect_ms / decay_ticks /
//           positives / negatives / last_positive_s / version / checksum
// =====================================================================
#ifndef STORAGE_H
#define STORAGE_H

#include <Arduino.h>
#include "config.h"
#include "pet_state.h"

void storageInit(PetStats &outStats);           // 初始化 SD / Flash 并恢复最后一次有效存档
// 保存当前宠物数值；返回位掩码：bit0=Flash 写入成功，bit1=SD 写入成功
uint8_t storageSave(const PetStats &stats);
bool storageSdReady();                          // SD 是否已挂载
bool storageSdDetected();                       // 卡检测引脚是否检测到卡（低电平）
const char *storageSourceName();                // "SD" / "FLASH" / "DEFAULT"
const char *storageSdPath();                    // "/emotion_plant.json"

#endif // STORAGE_H