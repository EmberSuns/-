// =====================================================================
// optional_sensors.cpp —— 光敏与 LIS3DH 体感驱动实现
// ---------------------------------------------------------------------
// 全部 I/O 都做了容错：传感器缺失（WHO_AM_I 不匹配）只打印日志，不影响主流程。
//
// 体感算法（全部软件判定，不依赖芯片的 click/中断功能，便于离线复现）：
//   1) 重力估计：对原始三轴做 EMA（α=0.2），得到缓慢变化的「重力向量」g。
//      倾斜量 tiltX = gx / TILT_FULL_G（限幅 ±1），tiltY 同理。
//   2) 轻敲/双击：合加速度 mag 与 1g 的偏差 dyn 出现「先静后尖、快速回落」
//      的形态判为一次轻敲；TAP_MIN_GAP_MS 之后的第二次轻敲若落在
//      DOUBLE_TAP_MS 内则升级为双击。持续高 dyn（摇晃）不会判成轻敲。
//   3) 摇晃：dyn 连续 2 次采样超过 SHAKE_TRIGGER_G。
//   4) 抚摸：tiltX 在 PET_WINDOW_MS 内来回翻转 PET_FLIPS 次（左右晃着摸）。
//   5) 翻转：重力方向与上电基准的点积 < FLIP_DOT 持续 FLIP_HOLD_MS → 倒立；
//      点积回到 > UNFLIP_DOT 持续 UNFLIP_HOLD_MS → 翻回。
//   6) 举高：合加速度 < LIFT_MAG_G 持续 LIFT_HOLD_MS → 失重（飘起来）。
// =====================================================================
#include "optional_sensors.h"
#include <Wire.h>
#include <wiring_private.h>
#include "audio_sampler.h"

static const uint8_t LIS_ADDR = 0x18;
static const uint32_t ACCEL_POLL_MS = 20;   // 50Hz 轮询：轻敲需要更细的时间分辨率

static bool gAccelReady = false;

// ---- 光敏 ----
static bool gLightOverride = false;
static int gLightRaw = 54;         // 最近一次原始值

// ---- 新增体感（画圈 / 摇篮 / 三连击）的状态 ----
static uint8_t gTapCount = 0;              // 连击计数：窗口内第 2 下=双击，第 3 下=三连击
static bool gSpinHas = false;              // 上一拍是否有有效的倾斜角度
static float gSpinLastAng = 0.0f;          // 上一拍的倾斜方向角（弧度）
static float gSpinAccum = 0.0f;            // 窗口内累计转过的角度（带符号）
static uint32_t gSpinLastMs = 0;           // 上次有效转动的时刻
static int8_t gRockLastSign = 0;           // 摇篮：上一次的倾斜方向
static uint8_t gRockFlips = 0;             // 摇篮：连续慢速来回次数
static uint32_t gRockLastFlipMs = 0;       // 摇篮：上次换向时刻
static float gLightEma = 54.0f;    // 滑动平均（抑制瞬时噪声）
static uint32_t gLastLightMs = 0;

// ---- 加速度计原始/派生量 ----
static int16_t gRawX = 0, gRawY = 0, gRawZ = 0;      // 原始 mg
static float gGx = 0, gGy = 0, gGz = 0;              // EMA 重力向量（g）
static float gMag = 1.0f;                            // 合加速度（g）
static float gPrevDyn = 0.0f;                        // 上一拍 dyn（判断「先静」）
static uint32_t gLastAccelMs = 0;

// ---- 基准重力方向（上电时取前 8 拍的平均），用于翻转判定 ----
static float gBaseX = 0, gBaseY = 0, gBaseZ = 0;
static uint8_t gBaseSamples = 0;
static float gBaseAccX = 0, gBaseAccY = 0, gBaseAccZ = 0;

// ---- 轻敲/双击 ----
static bool gTapPending = false;         // 已出现尖峰，等待回落确认
static uint32_t gTapPendMs = 0;          // 尖峰出现时刻
static uint32_t gLastTapMs = 0;          // 上一次确认轻敲的时刻（0=无）

// ---- 摇晃 ----
static uint32_t gLastShakeMs = 0;
static uint8_t gShakeRun = 0;
static uint32_t gLastHardShakeMs = 0;   // 上次「用力摇晃」事件时刻（独立冷却）

// ---- 抚摸 ----
static int8_t gPetLastSign = 0;          // 上一次倾斜方向（-1/0/+1）
static uint8_t gPetFlips = 0;            // 窗口内已完成的来回次数
static uint32_t gPetFirstMs = 0;         // 第一次来回的时刻

// ---- 翻转 / 失重 ----
static bool gFlipped = false;
static uint32_t gFlipHoldMs = 0;         // 翻转条件开始满足的时刻（0=未满足）
static bool gWeightless = false;
static uint32_t gLiftHoldMs = 0;

// ---- 调试用强制覆盖（sim tilt / sim flip / sim lift）----
static bool gTiltOverride = false;
static bool gGravOverride = false;         // 验收用：重力向量被 sim grav 注入
static float gGravOvX = 0.0f, gGravOvY = 0.0f;
static float gAxisSign = TILT_AXIS_SIGN;   // 倾斜轴手性（运行时可翻）
static float gTiltOverrideX = 0.0f;
static int8_t gFlipOverride = -1;      // -1 自动 / 0 强制正常 / 1 强制倒立
static bool gWeightlessOverride = false;

static void lisWrite(uint8_t reg, uint8_t val) {
  Wire1.beginTransmission(LIS_ADDR);
  Wire1.write(reg);
  Wire1.write(val);
  Wire1.endTransmission();
}

static bool lisRead6(uint8_t reg, uint8_t *buf) {
  Wire1.beginTransmission(LIS_ADDR);
  Wire1.write(reg | 0x80);  // 多字节连续读：最高位置 1
  if (Wire1.endTransmission(false) != 0) return false;
  if (Wire1.requestFrom((int)LIS_ADDR, 6) != 6) return false;
  for (uint8_t i = 0; i < 6; i++) buf[i] = (uint8_t)Wire1.read();
  return true;
}

// 读取光敏原始值（0..4095）：光敏 PD1 与麦克风共用 ADC1，
// 必须走 audioReadAuxAdc() 临时切通道，不能用会把 ADC1 关掉的 analogRead()。
static int readLightRaw() {
  uint8_t ch = g_APinDescription[PIN_LIGHT].ulADCChannelNumber;
  return (int)audioReadAuxAdc(ch);
}

void sensorsInit() {
  pinMode(PIN_LIGHT, INPUT);
  pinPeripheral(PIN_LIGHT, PIO_ANALOG);  // PD1 复用为 ADC1 输入
  // 此时 audioInit 还没运行（ADC1 由 audioInit 配置并常开），先放默认值；
  // gLastLightMs 往前拨 100ms，让上电后第一轮 loop 就采样一次真实光敏值。
  gLightRaw = 54;
  gLightEma = 54.0f;
  gLastLightMs = millis() - 100;

  // LIS3DH 初始化（与 HwProbe2 验证过的寄存器配置一致）
  Wire1.begin();
  Wire1.setClock(400000);
  Wire1.beginTransmission(LIS_ADDR);
  Wire1.write(0x0F);  // WHO_AM_I
  bool ok = (Wire1.endTransmission(false) == 0);
  uint8_t who = 0;
  if (ok) {
    Wire1.requestFrom((int)LIS_ADDR, 1);
    if (Wire1.available()) who = (uint8_t)Wire1.read();
  }
  gAccelReady = ok && (who == 0x33);
  if (gAccelReady) {
    lisWrite(0x20, 0x57);  // CTRL_REG1: 100Hz, XYZ 使能
    lisWrite(0x23, 0x88);  // CTRL_REG4: BDU + HR + ±2g
  }
  gBaseSamples = 0;
  gBaseAccX = gBaseAccY = gBaseAccZ = 0;
  if (DEBUG_LOG && Serial.dtr()) {
    Serial.print(F("[SENS] lightRaw=")); Serial.print(gLightRaw);
    Serial.print(F(" accel=")); Serial.print(gAccelReady ? 1 : 0);
    Serial.print(F(" who=0x")); Serial.println(who, HEX);
  }
}

// ---------------------------------------------------------------------
// 光敏
// ---------------------------------------------------------------------
int sensorsLightRaw() { return gLightRaw; }

void sensorsSetLightOverride(int raw) {
  if (raw < 0) raw = 0;
  if (raw > 4095) raw = 4095;
  gLightOverride = true;
  gLightRaw = raw;
  gLightEma = (float)raw;
}

void sensorsClearLightOverride() {
  gLightOverride = false;
  gLightRaw = readLightRaw();
  gLightEma = (float)gLightRaw;
}

bool sensorsLightIsDark() {
#if LIGHT_INVERTED
  return gLightRaw > LIGHT_DARK_THRESHOLD;
#else
  return gLightRaw <= LIGHT_DARK_THRESHOLD;
#endif
}

bool sensorsLightIsBright() {
#if LIGHT_INVERTED
  return gLightRaw < (LIGHT_DARK_THRESHOLD - LIGHT_WAKE_HYSTERESIS);
#else
  return gLightRaw > (LIGHT_DARK_THRESHOLD + LIGHT_WAKE_HYSTERESIS);
#endif
}

// ---------------------------------------------------------------------
// 加速度计访问接口
// ---------------------------------------------------------------------
bool sensorsAccelReady() { return gAccelReady; }

bool sensorsAccelRaw(int16_t *ax, int16_t *ay, int16_t *az) {
  if (ax) *ax = gRawX;
  if (ay) *ay = gRawY;
  if (az) *az = gRawZ;
  return gAccelReady;
}

float sensorsTiltX() {
  if (gTiltOverride) return gTiltOverrideX;   // sim 注入值不取反：sim tilt 1 = 右倾 = 角色向右滑
  // 实机确认：这颗 LIS3DH 的 X 轴对应屏幕「上下」、Y 轴对应屏幕「左右」（与预期差 90°），
  // 所以屏幕水平倾斜量要读 Y 轴；gAxisSign 修正左右手性（config.h 的 TILT_AXIS_SIGN），
  // 并可在串口用 sim axisinv 运行时翻转（若实机看着还是反的，不用重新烧录）
  float t = gGy * gAxisSign / TILT_FULL_G;
  if (t > 1.0f) t = 1.0f;
  if (t < -1.0f) t = -1.0f;
  return t;
}

float sensorsTiltY() {
  // 与 tiltX 互换：屏幕「上下」方向读 X 轴
  float t = gGx / TILT_FULL_G;
  if (t > 1.0f) t = 1.0f;
  if (t < -1.0f) t = -1.0f;
  return t;
}

float sensorsAccelMag() { return gMag; }
bool sensorsIsFlipped() { return (gFlipOverride >= 0) ? (gFlipOverride == 1) : gFlipped; }
bool sensorsIsWeightless() { return gWeightlessOverride || gWeightless; }

void sensorsSetFlipOverride(int8_t v) { gFlipOverride = (v < 0) ? -1 : ((v > 0) ? 1 : 0); }
void sensorsSetWeightlessOverride(bool on) { gWeightlessOverride = on; }

// 翻转倾斜轴手性（sim axisinv）：返回翻转后的符号
float sensorsInvertAxisSign() {
  gAxisSign = -gAxisSign;
  return gAxisSign;
}

void sensorsSetGravOverride(float gx, float gy) { gGravOvX = gx; gGravOvY = gy; gGravOverride = true; }
void sensorsClearGravOverride() { gGravOverride = false; }
void sensorsSetTiltOverride(float x) {
  if (x < -2.0f) {          // 约定：x < -2 表示取消覆盖，恢复真实读数
    gTiltOverride = false;
    return;
  }
  gTiltOverride = true;
  if (x > 1.0f) x = 1.0f;
  if (x < -1.0f) x = -1.0f;
  gTiltOverrideX = x;
}

void sensorsRecalibrate() {
  // 以当前重力方向作为新的基准（下次采样时重新累计 8 拍）
  gBaseSamples = 0;
  gBaseAccX = gBaseAccY = gBaseAccZ = 0;
  gFlipped = false;
  gFlipHoldMs = 0;
}

// ---------------------------------------------------------------------
// 主更新：光敏 EMA + 加速度计体感事件
// ---------------------------------------------------------------------
uint16_t sensorsUpdate(uint32_t now) {
  uint16_t events = SEV_NONE;

  // ---------- 1) 光敏：每 100ms 采样一次并做 EMA（α=0.3） ----------
  if (!gLightOverride && (uint32_t)(now - gLastLightMs) >= 100UL) {
    gLastLightMs = now;
    int raw = readLightRaw();
    gLightRaw = raw;
    gLightEma = gLightEma * 0.7f + (float)raw * 0.3f;
  }

  // ---------- 2) 加速度计：每 20ms 读一次 ----------
  if (!gAccelReady) return events;
  if ((uint32_t)(now - gLastAccelMs) < ACCEL_POLL_MS) return events;
  gLastAccelMs = now;

  uint8_t b[6];
  if (!lisRead6(0x28, b)) return events;
  // 12-bit 左对齐数据右移 4 位得 mg 量级（±2g 量程下 1g≈1000）
  int16_t ax = (int16_t)(((uint16_t)b[1] << 8) | b[0]) >> 4;
  int16_t ay = (int16_t)(((uint16_t)b[3] << 8) | b[2]) >> 4;
  int16_t az = (int16_t)(((uint16_t)b[5] << 8) | b[4]) >> 4;
  gRawX = ax; gRawY = ay; gRawZ = az;

  float fx = (float)ax / 1000.0f, fy = (float)ay / 1000.0f, fz = (float)az / 1000.0f;
  gMag = sqrtf(fx * fx + fy * fy + fz * fz);
  float dyn = fabsf(gMag - 1.0f);        // 合加速度偏离 1g 的程度（冲击/失重都会让它变大）

  // 重力向量 EMA：α=0.2，倾斜跟随够快，同时能滤掉轻敲尖峰
  if (gBaseSamples == 0 && !gTiltOverride) {
    gGx = fx; gGy = fy; gGz = fz;        // 第一拍直接取原始值，避免从 0 慢慢爬
  } else {
    gGx += (fx - gGx) * 0.2f;
    gGy += (fy - gGy) * 0.2f;
    gGz += (fz - gGz) * 0.2f;
  }

  // 验收用：直接注入重力向量（不动 Z 轴，避免破坏倒立判定）
  if (gGravOverride) { gGx = gGravOvX; gGy = gGravOvY; }

  // 上电/重新校准后的前 8 拍求平均，得到基准重力方向
  if (gBaseSamples < 8) {
    gBaseAccX += gGx; gBaseAccY += gGy; gBaseAccZ += gGz;
    gBaseSamples++;
    if (gBaseSamples >= 8) {
      gBaseX = gBaseAccX / 8.0f;
      gBaseY = gBaseAccY / 8.0f;
      gBaseZ = gBaseAccZ / 8.0f;
      if (DEBUG_LOG && Serial.dtr()) {
        Serial.print(F("[SENS] base g=(")); Serial.print(gBaseX, 2); Serial.print(F(","));
        Serial.print(gBaseY, 2); Serial.print(F(",")); Serial.print(gBaseZ, 2); Serial.println(F(")"));
      }
    }
  }

  // ---------- 3) 摇晃：dyn 连续 2 拍超过阈值 ----------
  if (dyn > SHAKE_TRIGGER_G) {
    gShakeRun++;
    if (gShakeRun >= 2 && (uint32_t)(now - gLastShakeMs) >= SHAKE_COOLDOWN_MS) {
      gLastShakeMs = now;
      gShakeRun = 0;
      events |= SEV_SHAKE;
    }
  } else {
    gShakeRun = 0;
  }

  // ---------- 3b) 用力摇晃：合加速度峰值超过阈值（只算加速，不算失重）----------
  if (gMag > 1.0f && dyn > SHAKE_HARD_G &&
      (gLastHardShakeMs == 0 || (uint32_t)(now - gLastHardShakeMs) >= SHAKE_HARD_COOLDOWN_MS)) {
    gLastHardShakeMs = now;
    events |= SEV_SHAKE_HARD;
  }

  // ---------- 4) 轻敲 / 双击 ----------
  // 刚摇完的 300ms 内不判轻敲（避免摇晃的起手被当成敲击）
  bool shakeRecently = ((uint32_t)(now - gLastShakeMs) < 300UL) && gLastShakeMs != 0;
  if (!gTapPending) {
    // 「先静后尖」：上一拍接近静止，本拍突然出现尖峰
    if (dyn > TAP_TRIGGER_G && gPrevDyn < TAP_ARM_G && !shakeRecently &&
        (gLastTapMs == 0 || (uint32_t)(now - gLastTapMs) >= TAP_MIN_GAP_MS)) {
      gTapPending = true;
      gTapPendMs = now;
    }
  } else {
    if (dyn < TAP_RELEASE_G) {
      // 尖峰已快速回落 → 确认一次轻敲
      gTapPending = false;
      // 连击计数：窗口内第 2 下 = 双击，第 3 下 = 三连击（原来第 3 下会被当成新的一次单击）
      if (gLastTapMs != 0 && (uint32_t)(now - gLastTapMs) <= DOUBLE_TAP_MS) gTapCount++;
      else gTapCount = 1;
      gLastTapMs = now;
      if (gTapCount >= 3) {
        events |= SEV_TRIPLE_TAP;
        gTapCount = 0;
        gLastTapMs = 0;                // 清空，避免第 4 下又被算成双击
      } else if (gTapCount == 2) {
        events |= SEV_DOUBLE_TAP;
      } else {
        events |= SEV_TAP;
      }
    } else if ((uint32_t)(now - gTapPendMs) > 160UL) {
      gTapPending = false;             // 尖峰持续太久 → 是摇晃/掉落，不是轻敲
    }
  }
  gPrevDyn = dyn;

  // ---------- 5) 抚摸：倾斜方向来回翻转 ----------
  if (!gTiltOverride) {
    float tx = gGy / TILT_FULL_G;      // 与 tiltX 同轴：左右来回倾斜才算「抚摸」
    int8_t sign = (tx > PET_MIN_TILT) ? 1 : ((tx < -PET_MIN_TILT) ? -1 : 0);
    if (sign != 0 && sign != gPetLastSign) {
      if (gPetLastSign != 0) {         // 真的完成了一次来回（+1 → -1 或反之）
        if (gPetFlips == 0) gPetFirstMs = now;
        gPetFlips++;
      }
      gPetLastSign = sign;
    }
    if (gPetFlips > 0) {
      if ((uint32_t)(now - gPetFirstMs) > PET_WINDOW_MS) {
        gPetFlips = 0;                 // 超时清零
      } else if (gPetFlips >= PET_FLIPS) {
        gPetFlips = 0;
        gPetLastSign = 0;
        events |= SEV_PET;
      }
    }
  }

  // ---------- 6) 翻转（倒立）判定 ----------
  if (gBaseSamples >= 8) {
    float dot = 0.0f;
    float m1 = sqrtf(gGx * gGx + gGy * gGy + gGz * gGz);
    float m2 = sqrtf(gBaseX * gBaseX + gBaseY * gBaseY + gBaseZ * gBaseZ);
    if (m1 > 0.05f && m2 > 0.05f) dot = (gGx * gBaseX + gGy * gBaseY + gGz * gBaseZ) / (m1 * m2);
    if (!gFlipped) {
      if (dot < FLIP_DOT) {
        if (gFlipHoldMs == 0) gFlipHoldMs = now;
        else if ((uint32_t)(now - gFlipHoldMs) >= FLIP_HOLD_MS) {
          gFlipped = true;
          gFlipHoldMs = 0;
          events |= SEV_FLIP;
        }
      } else {
        gFlipHoldMs = 0;
      }
    } else {
      if (dot > UNFLIP_DOT) {
        if (gFlipHoldMs == 0) gFlipHoldMs = now;
        else if ((uint32_t)(now - gFlipHoldMs) >= UNFLIP_HOLD_MS) {
          gFlipped = false;
          gFlipHoldMs = 0;
          events |= SEV_UNFLIP;
        }
      } else {
        gFlipHoldMs = 0;
      }
    }
  }

  // ---------- 8) 画圈：倾斜向量在屏幕平面内连续旋转 ----------
  // 板载没有陀螺仪，但「把设备朝一个方向连续倾斜一圈」时，重力在屏幕平面内的投影会转一整圈，
  // 靠累计角度变化就能还原出「画圈」这个动作。
  if (!gTiltOverride) {
    float sx = gGy * gAxisSign / TILT_FULL_G;      // 与 sensorsTiltX 同轴
    float sy = gGx / TILT_FULL_G;                  // 与 sensorsTiltY 同轴
    float mag = sqrtf(sx * sx + sy * sy);
    if (mag > SPIN_MIN_TILT) {
      float ang = atan2f(sy, sx);
      if (gSpinHas) {
        float d = ang - gSpinLastAng;
        if (d > 3.14159265f) d -= 6.28318530f;      // 跨 ±π 时取最短的那一侧
        else if (d < -3.14159265f) d += 6.28318530f;
        gSpinAccum += d;
        // 只有角度真的在变才算「还在画圈」：把设备斜着定住不动时，窗口会过期、累计角会清零，
        // 否则残留角度会被后面一次无关的抖动凑满一圈（实测：重力跳变会把卡在边界上的累计角推过线）。
        if (fabsf(d) > 0.01f) gSpinLastMs = now;
      } else {
        gSpinLastMs = now;                          // 新一段轨迹的起点
      }
      gSpinLastAng = ang;
      gSpinHas = true;
      // 累计满一圈就触发；留 0.02 rad（≈1°）余量，避免「正好一圈」时因浮点误差差一点不触发
      if (fabsf(gSpinAccum) >= SPIN_TURNS * 6.28318530f - 0.02f) {
        gSpinAccum = 0.0f;
        events |= SEV_SPIN;
      }
    } else {
      gSpinHas = false;                             // 倾斜太小：轨迹中断
      gSpinAccum = 0.0f;                            // 同时清零累计角，不留残留
    }
    if ((uint32_t)(now - gSpinLastMs) > SPIN_WINDOW_MS) gSpinAccum = 0.0f;   // 停太久就清零
  }

  // ---------- 9) 摇篮：慢速、小幅、持续的左右摇摆 ----------
  // 与「抚摸」区分：抚摸要求 1.6 秒内来回 3 次（快），摇篮要求每次换向间隔 0.6~2.2 秒（慢）。
  if (!gTiltOverride) {
    float tx = gGy * gAxisSign / TILT_FULL_G;
    int8_t sign = (tx > ROCK_MIN_TILT) ? 1 : ((tx < -ROCK_MIN_TILT) ? -1 : 0);
    if (sign != 0 && sign != gRockLastSign) {
      uint32_t gap = now - gRockLastFlipMs;
      if (gRockLastSign != 0 && gap >= ROCK_MIN_PERIOD_MS && gap <= ROCK_MAX_PERIOD_MS) {
        gRockFlips++;                               // 节奏对：慢速来回 +1
      } else {
        gRockFlips = 0;                             // 太快/太慢/第一次：重新数
      }
      gRockLastSign = sign;
      gRockLastFlipMs = now;
    }
    if (gRockFlips > 0 && (uint32_t)(now - gRockLastFlipMs) > ROCK_MAX_PERIOD_MS) gRockFlips = 0;   // 停了
    if (gRockFlips >= ROCK_FLIPS) {
      gRockFlips = 0;
      gRockLastSign = 0;
      events |= SEV_ROCK;
    }
  }

  // ---------- 7) 举高（失重）判定 ----------
  if (gMag < LIFT_MAG_G) {
    if (gLiftHoldMs == 0) gLiftHoldMs = now;
    else if (!gWeightless && (uint32_t)(now - gLiftHoldMs) >= LIFT_HOLD_MS) {
      gWeightless = true;
      events |= SEV_LIFT;
    }
  } else {
    gLiftHoldMs = 0;
    gWeightless = false;               // 落地由主程序的物理弹跳表现
  }

  return events;
}
