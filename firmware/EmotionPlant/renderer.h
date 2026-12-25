// =====================================================================
// renderer.h —— 昼夜双模式「分块重合成」渲染器
// ---------------------------------------------------------------------
// 世界：逻辑画布 160×120，屏幕 320×240（每个美术像素 = 2×2 硬边方块）。
// 白天：8bpp 调色板索引（RGB565）；夜晚：同一套几何映射成 1-bit（纯黑/纯白 + 有序抖动）。
// 合成：脏矩形（逻辑坐标）→ 拆成 ≤128×64 的屏幕块 → 每块「填背景 → 回调场景绘制 → 推屏」。
//       每块都是该区域的完整重合成，正确性不依赖上一帧；另有自愈扫描带防止漏标残影。
// 文字：屏幕 1× 原生分辨率（ASCII 5×7 可 1×/2×，中文 16×16 子集）。
// =====================================================================
#ifndef RENDERER_H
#define RENDERER_H

#include <Arduino.h>
#include "config.h"
#include "generated/art_palette.h"
#include "generated/art_ids.h"

// 粒子/特效类型
enum FxType : uint8_t {
  FX_HEART = 0,  // 爱心（开心时上飘）
  FX_NOTE,       // 音符（开心/中性）
  FX_STAR,       // 星星（升级/开心）
  FX_TEAR,       // 泪滴（难过下落）
  FX_DROP,       // 水滴（口渴/浇水）
  FX_LEAF,       // 落叶（严重萎蔫）
  FX_ZZZ,        // 睡眠 Z（夜里打盹）
  FX_SPARK,      // 小闪光点
  FX_PETAL       // 花瓣（抚摸/摇晃时飘落）
};

// 场景绘制回调：渲染器在每个重合成块内调用（背景已填好），所有图元自动裁剪到当前块
typedef void (*SceneDrawFn)();

// ---- 生命周期与提交 ----
void rendererInit();                       // 初始化 TFT + 注册场景回调
void rendererSetScene(SceneDrawFn fn);     // 注册场景绘制回调
void rendererBeginFrame();                 // 清空脏区列表
void rendererMarkDirty(int16_t lx, int16_t ly, int16_t w, int16_t h);  // 逻辑坐标脏矩形
void rendererMarkAllDirty();               // 整屏重合成（模式切换、首次上电）
void rendererCommit(uint32_t now);         // 重合成脏区并推屏
float rendererFps();                       // 帧间隔 EMA 推算的帧率
uint32_t rendererLastCommitUs();           // 最近一次推屏耗时（微秒）
uint32_t rendererMaxCommitUs();            // 最大推屏耗时（微秒）
uint32_t rendererFrameCount();             // 累计推屏帧数
uint32_t rendererPushedPixels();           // 累计推送像素数（评估重合成开销）
uint32_t rendererLastComposeUs();
// 调试用：上一次提交中场景回调总耗时（微秒）与合成的屏幕块数
uint32_t rendererLastSceneUs();
uint16_t rendererLastTiles();          // 最近一次「重合成」耗时（背景 + 场景绘制）
uint32_t rendererLastPushUs();             // 最近一次「推屏」耗时（SPI）

// ---- 心情调色板：给白天整屏调色板一个「颜色气质」（夜晚 1-bit 不受影响）----
// sat = 饱和度倍率（1=原始）；warm = 色温（正暖负冷）；dim = 压暗 0..1。参数变化时整屏重合成。
void rendererSetMoodLook(float sat, float warm, float dim);
void rendererGetMoodLook(float &sat, float &warm, float &dim);
// 取精灵的 16×16 剪影（1-bit，行优先，每行 2 字节，高位在左）：跨代传承归档用
void rSpriteSilhouette16(uint8_t stage, uint8_t frame, uint8_t *out32);

// ---- 昼夜模式 ----
void rendererSetNight(bool night, bool animate);  // 切换昼夜（animate=true 时 Bayer 溶解过渡）
bool rendererNight();                              // 当前目标模式
bool rendererTransitioning();                      // 是否正在溶解过渡

// ---- 逻辑坐标图元（自动 2× 放大、自动裁剪、自动按像素取白天/夜晚画法）----
void rRectL(int16_t lx, int16_t ly, int16_t w, int16_t h, uint8_t palIdx);
void rDitherL(int16_t lx, int16_t ly, int16_t w, int16_t h, uint8_t palIdx, uint8_t level);  // level 0..16
void rPillL(int16_t lx, int16_t ly, int16_t w, int16_t h, uint8_t fill, uint8_t border, int16_t hiIdx);
// 48×48 主精灵；shear=植物顶端相对盆口的水平位移（逻辑像素），rot180=整株倒立
void rSprite(uint8_t stage, uint8_t frame, int16_t lx, int16_t ly, int8_t shear = 0, bool rot180 = false);
// 旋转绘制：绕盆底中心转 deg 度（正=顺时针），逆向映射、硬边无抗锯齿，可叠加剪切
void rSpriteRot(uint8_t stage, uint8_t frame, int16_t lx, int16_t ly, float deg, int8_t shear = 0);
// 旋转后精灵的包围盒（逻辑像素），供调用方精确登记脏区
void rSpriteRotBounds(int16_t lx, int16_t ly, float deg, int16_t *bx0, int16_t *by0, int16_t *bx1, int16_t *by1);
void rAsset(uint8_t assetId, int16_t lx, int16_t ly, bool flip = false);     // 小资源（图标/粒子/氛围）
void rAssetSize(uint8_t assetId, int16_t *w, int16_t *h);

// ---- 屏幕坐标文字（1× 原生像素；palIdx 为调色板下标，夜晚按等级映射成黑/白）----
int16_t rTextWidth(const char *utf8, uint8_t asciiScale);
// asciiDy：ASCII 相对行顶的下移像素（0 = 贴顶；中英混排时传 4 让数字/字母与 16px 汉字视觉居中）
int16_t rText(const char *utf8, int16_t sx, int16_t sy, uint8_t asciiScale, uint8_t palIdx, int16_t asciiDy = 0);
// 计算换行文本中第 [fromN, toN) 个字符的逻辑坐标包围盒（只重合成新增的字）
void rTextWrappedSpan(const char *utf8, int16_t sx, int16_t sy, int16_t maxW, int16_t lineH,
                      uint8_t asciiScale, int16_t fromN, int16_t toN,
                      int16_t *lx, int16_t *ly, int16_t *lw, int16_t *lh);
// 逐字绘制并自动换行（气泡用）；reveal<0 全部显示，>=0 只显示前 reveal 个字符
int16_t rTextWrapped(const char *utf8, int16_t sx, int16_t sy, int16_t maxW, int16_t lineH,
                     uint8_t asciiScale, uint8_t palIdx, int16_t reveal, int16_t maxLines);
int utf8CharCount(const char *utf8);

// ---- 氛围元素（白天云+蝴蝶，夜晚闪烁星星+萤火虫）----
void ambientSetParallax(int8_t px); // 倾斜视差：云/蝴蝶/星星/萤火虫整体平移（逻辑像素）
void ambientUpdate(uint32_t now);   // 推进位置并登记脏区
void ambientDraw();                 // 在场景回调里调用

// ---- 粒子系统（坐标参数沿用屏幕像素，内部换算成逻辑像素）----
void fxClear();
void fxSpawn(FxType type, uint8_t count, int16_t cx, int16_t cy, int16_t spreadX, int16_t spreadY);
void fxUpdate(uint32_t now);        // 推进粒子并登记脏区
void fxSetGravity(float gx, float gy);   // 粒子重力场（逻辑像素/秒²）：倾斜时让飘着的粒子往低处滑
void fxDraw();                      // 在场景回调里调用
void fxDump();                      // 验收用：串口打印存活粒子的坐标与速度（验证粒子重力场）
void rendererDiag();                // 验收用：打印「颜色管线」状态并统计一块画面的非黑像素
void rendererTestFill(uint16_t color);   // 验收用：绕过脏矩形管线直接整屏填色（定位黑屏用）
void rendererSetHold(bool hold);     // 验收用：暂停常规渲染（让测试填色留在屏幕上给用户看）
void rendererReinit();              // 验收用：重新跑一遍 tft.begin() + 整屏填红

#endif // RENDERER_H
