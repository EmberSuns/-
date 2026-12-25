// =====================================================================
// optional_sensors.h —— 光敏昼夜 + LIS3DH 体感交互（倾斜/轻敲/抚摸/翻转/举高）
// ---------------------------------------------------------------------
// 光敏：WIO_LIGHT=27（板背 microSD 槽上方），原始 ADC 值越大越亮（实测室内 ~54）
// 加速度计：LIS3DH @ Wire1 0x18，WHO_AMI=0x33；CTRL_REG1=0x57(100Hz XYZ)，
//           CTRL_REG4=0x88(BDU+HR ±2g)，读 0x28 起 6 字节，mg 量级
// 说明：板载没有陀螺仪，这里用重力向量做「倾斜体感」，事件全部软件判定。
// =====================================================================
#ifndef OPTIONAL_SENSORS_H
#define OPTIONAL_SENSORS_H

#include <Arduino.h>
#include "config.h"

// 体感事件位掩码（sensorsUpdate 返回值）
enum SensorEvent : uint16_t {
  SEV_NONE       = 0,
  SEV_SHAKE      = 1 << 0,   // 摇一摇（连续突变）
  SEV_TAP        = 1 << 1,   // 轻敲一次
  SEV_DOUBLE_TAP = 1 << 2,   // 双击
  SEV_PET        = 1 << 3,   // 抚摸（左右来回倾斜）
  SEV_FLIP       = 1 << 4,   // 翻到倒立
  SEV_UNFLIP     = 1 << 5,   // 翻回正常
  SEV_LIFT       = 1 << 6,   // 举高/失重
  SEV_SHAKE_HARD = 1 << 7,   // 用力摇晃（合加速度峰值 > SHAKE_HARD_G）
  SEV_SPIN       = 1 << 8,   // 画圈：倾斜方向在屏幕平面内连续转满一圈
  SEV_ROCK       = 1 << 9,   // 摇篮：慢速、小幅、持续的左右摇摆
  SEV_TRIPLE_TAP = 1 << 10   // 三连击
};

void sensorsInit();
// 主循环定期调用：更新光敏 EMA、轮询加速度计；返回本轮触发的体感事件位掩码
uint16_t sensorsUpdate(uint32_t now);

// ---- 光敏 ----
int sensorsLightRaw();                 // 当前生效的光敏原始值（可能是 sim 覆盖值）
void sensorsSetLightOverride(int raw); // 强制光敏值（sim light 测试用）
void sensorsClearLightOverride();      // 恢复真实光敏
bool sensorsLightIsDark();             // 低于暗阈值
bool sensorsLightIsBright();           // 高于暗阈值 + 回差（用于唤醒）

// ---- 加速度计 ----
bool sensorsAccelReady();              // LIS3DH 是否初始化成功
bool sensorsAccelRaw(int16_t *ax, int16_t *ay, int16_t *az);  // 原始 mg（调试用）
float sensorsTiltX();                  // 屏幕水平轴倾斜 -1..+1（右倾为正）；实机读加速度计 Y 轴
float sensorsTiltY();                  // 屏幕垂直轴倾斜 -1..+1
float sensorsAccelMag();               // 合加速度（g）
bool sensorsIsFlipped();               // 当前是否处于倒立状态
bool sensorsIsWeightless();            // 当前是否失重
void sensorsSetTiltOverride(float x);  // 强制倾斜（sim tilt 测试用），x<-2 表示取消
void sensorsSetGravOverride(float gx, float gy);  // 直接注入重力向量（sim grav 验收画圈/摇篮判定用）
void sensorsClearGravOverride();
float sensorsInvertAxisSign();        // 翻转倾斜轴手性（实机方向反了时用），返回翻转后的符号
void sensorsRecalibrate();             // 把当前姿态记为新的基准（重新校准翻转判定）
// 验收用强制覆盖：翻转 -1=自动 0=强制正常 1=强制倒立；失重 true=强制飘起
void sensorsSetFlipOverride(int8_t v);
void sensorsSetWeightlessOverride(bool on);

#endif // OPTIONAL_SENSORS_H
