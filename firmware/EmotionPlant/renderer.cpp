// =====================================================================
// renderer.cpp —— 昼夜双模式「分块重合成」渲染器实现
// ---------------------------------------------------------------------
// 像素纪律：
//   * 白天：只输出调色板里的 RGB565 实色，层次靠色块 + 4×4 Bayer 有序抖动；无灰度、无抗锯齿。
//   * 夜晚：只输出 0x0000 / 0xFFFF 两色，层次靠 2×2 有序图案（25% / 50% / 75%）。
//   * 世界按逻辑 160×120 创作，屏幕 2× 放大；文字按屏幕 1× 原生像素绘制。
// 合成：脏矩形 → 拆块 → 每块「填背景 → 场景回调 → 推屏」，块内是完整重合成。
// =====================================================================
#include "renderer.h"
#include <TFT_eSPI.h>
#include "generated/art_bg.h"
#include "generated/art_sprites.h"
#include "generated/art_icons.h"
#include "generated/zh_font.h"
#include "generated/font5x7.h"

// ---------------- 屏幕 / 分块缓冲 ----------------
static TFT_eSPI tft;
static const int16_t SCR_W = 320;
static const int16_t SCR_H = 240;
// 单块最大尺寸（屏幕像素）。取 160×120 而不是 128×64：角色整体倾斜/滑动时脏区可达 180×130，
// 小块会被切成 12 块、每块都要重跑一遍场景回调；放大后同样区域只需 4 块，合成耗时降到约 1/3。
// 代价是缓冲从 16KB 涨到 38KB RAM（SAMD51 共 192KB，实测占用约 70%）。
static const int16_t TILE_W = 160;
static const int16_t TILE_H = 120;
static uint16_t gBuf[TILE_W * TILE_H];              // 分块缓冲（38,400 字节）

// 当前块的裁剪矩形（屏幕坐标，恒为偶数对齐，保证 2×2 逻辑块要么整块在内要么整块在外）
static int16_t gClipX = 0, gClipY = 0, gClipW = 0, gClipH = 0;

// ---------------- 脏矩形（逻辑坐标）----------------
static const uint8_t DIRTY_MAX = 12;
struct DirtyRect { int16_t x, y, w, h; };
static DirtyRect gDirty[DIRTY_MAX];
static uint8_t gDirtyCount = 0;
static bool gAllDirty = true;                       // 上电首次必须整屏重合成
static int16_t gHealY = 0;                          // 自愈扫描带当前行（逻辑坐标）

// ---------------- 昼夜模式与溶解过渡 ----------------
static bool gNight = false;                        // 目标模式
static bool gTransition = false;                   // 是否正在溶解
static bool gTransToNight = false;
static uint32_t gTransStartMs = 0;
static const uint32_t TRANS_MS = UI_MODE_ANIM_MS;    // 溶解时长（config.h）
static float gDissolve = 0.0f;                     // 0 = 纯白天，1 = 纯夜晚
static uint8_t gDissolveTh = 0;                    // 整数化溶解阈值（0..16），避免逐像素浮点乘法

// ---------------- 性能统计 ----------------
static uint32_t gFrameCount = 0;
static uint32_t gLastCommitUs = 0;
static uint32_t gMaxCommitUs = 0;
static uint32_t gPushedPixels = 0;
static uint32_t gLastComposeUs = 0;                  // 最近一次重合成（背景+场景）耗时
static uint32_t gLastPushUs = 0;                     // 最近一次推屏耗时
static uint32_t gLastSceneUs = 0;                    // 最近一次提交中「场景回调」总耗时（调试用）
static uint16_t gLastTiles = 0;                      // 最近一次提交合成的屏幕块数（调试用）
static uint32_t gLastFrameMs = 0;
static float gFpsEma = 0.0f;
static bool gHaveLastFrame = false;

// ---------------- 精灵缓存（白天 RLE 解码到 RAM，48×48）----------------
static uint8_t gSprCache[ART_SPRITE_W * ART_SPRITE_H];
static uint8_t gSprStage = 0xFF;
static uint8_t gSprFrame = 0xFF;

static SceneDrawFn gScene = nullptr;

// 调色板与夜晚等级缓存到 RAM：重合成时逐像素查表不再读 Flash。
// gPalBase 存原始小端 RGB565，gPalRam 存已转大端的 RGB565（SAMD51 上 pushColors 走 SPI DMA
// 原始字节，ILI9341 期望高字节在前；在调色板生成阶段转一次，省去渲染热路径每像素移位）。
static uint16_t gPalRam[ART_PAL_COUNT];             // 调色板缓存（大端 RGB565，可直接写入 gBuf）
static uint16_t gPalBase[ART_PAL_COUNT];            // 原始调色板（PROGMEM 拷到 RAM，小端 RGB565），心情调色板在此基础上变形
static uint8_t gNightLv[ART_PAL_COUNT];
static bool gPalReady = false;
static float gLookSat = 1.0f, gLookWarm = 0.0f, gLookDim = 0.0f;   // 当前「颜色气质」

// 16 位高低字节交换（仅用于把原始 RGB565 预转为 SPI DMA 大端，或诊断日志还原显示）
static inline uint16_t be16(uint16_t c) { return (uint16_t)((c >> 8) | (c << 8)); }

// 按当前气质重算 gPalRam：饱和度 → 色温 → 压暗（下标 0 = 透明/黑，始终不动）
static void palApplyLook() {
  gPalRam[0] = 0x0000;
  for (uint8_t i = 1; i < ART_PAL_COUNT; i++) {
    uint16_t c = gPalBase[i];
    float rf = (float)((c >> 11) & 31) * (255.0f / 31.0f);
    float gf = (float)((c >> 5) & 63) * (255.0f / 63.0f);
    float bf = (float)(c & 31) * (255.0f / 31.0f);
    float luma = 0.299f * rf + 0.587f * gf + 0.114f * bf;
    rf = luma + (rf - luma) * gLookSat;               // 饱和度：向灰度收缩或外推
    gf = luma + (gf - luma) * gLookSat;
    bf = luma + (bf - luma) * gLookSat;
    rf += gLookWarm * 22.0f;                           // 色温：暖 = 红加蓝减，冷反之
    bf -= gLookWarm * 22.0f;
    float k = 1.0f - gLookDim;                        // 压暗
    rf *= k; gf *= k; bf *= k;
    if (rf < 0.0f) rf = 0.0f; else if (rf > 255.0f) rf = 255.0f;
    if (gf < 0.0f) gf = 0.0f; else if (gf > 255.0f) gf = 255.0f;
    if (bf < 0.0f) bf = 0.0f; else if (bf > 255.0f) bf = 255.0f;
    uint16_t rgb = (uint16_t)(((uint16_t)(rf * 31.0f / 255.0f + 0.5f) << 11) |
                              ((uint16_t)(gf * 63.0f / 255.0f + 0.5f) << 5) |
                              (uint16_t)(bf * 31.0f / 255.0f + 0.5f));
    gPalRam[i] = be16(rgb);                           // 预转大端，写缓冲时无需再逐像素交换
  }
}

static void palInit() {
  if (gPalReady) return;
  for (uint8_t i = 0; i < ART_PAL_COUNT; i++) {
    gPalBase[i] = pgm_read_word(&ART_PAL[i]);     // 存原始值，字节序统一在写缓冲时处理（避免二次交换）
    gNightLv[i] = pgm_read_byte(&ART_NIGHT_LEVEL[i]);
  }
  palApplyLook();
  gPalReady = true;
}

void rendererSetMoodLook(float sat, float warm, float dim) {
  if (fabsf(sat - gLookSat) < 0.01f && fabsf(warm - gLookWarm) < 0.01f && fabsf(dim - gLookDim) < 0.01f) return;
  gLookSat = sat; gLookWarm = warm; gLookDim = dim;
  palApplyLook();
  rendererMarkAllDirty();                          // 整屏重合成：调色板变了，所有像素颜色都变了
#if DEBUG_LOG
  Serial.print(F("[LOOK] sat=")); Serial.print(sat, 2);
  Serial.print(F(" warm=")); Serial.print(warm, 2);
  Serial.print(F(" dim=")); Serial.println(dim, 2);
#endif
}

void rendererGetMoodLook(float &sat, float &warm, float &dim) {
  sat = gLookSat; warm = gLookWarm; dim = gLookDim;
}

// 4×4 Bayer 阈值矩阵（0..15）
static const uint8_t BAYER4[4][4] = {
  {0, 8, 2, 10},
  {12, 4, 14, 6},
  {3, 11, 1, 9},
  {15, 7, 13, 5}
};

// ---------------- 模式与颜色 ----------------
// 该逻辑像素当前是否按夜晚画法绘制（过渡期按 Bayer 整数阈值逐像素溶解）
static inline bool nightAt(int16_t lx, int16_t ly) {
  if (!gTransition) return gNight;
  return BAYER4[ly & 3][lx & 3] < gDissolveTh;
}

// 返回预转大端的 RGB565（可直接写入 gBuf；0x0000/0xFFFF 大小端一致）
static inline uint16_t palColor(uint8_t idx) {
  return gPalRam[idx];
}

// 夜晚等级 → 纯黑/纯白（0 黑 / 1 25% / 2 50% / 3 75% / 4 白），图案锚定在逻辑坐标
static inline uint16_t nightColor(uint8_t level, int16_t lx, int16_t ly) {
  bool white;
  if (level == 0) white = false;
  else if (level >= 4) white = true;
  else if (level == 1) white = ((lx & 1) == 0) && ((ly & 1) == 0);
  else if (level == 2) white = (((lx + ly) & 1) == 0);
  else white = !(((lx & 1) != 0) && ((ly & 1) != 0));
  return white ? 0xFFFF : 0x0000;
}

// 屏幕像素写入（c 须为大端 RGB565；带裁剪，行距 = 当前块宽，保证整块数据连续）
static inline void putS(int16_t sx, int16_t sy, uint16_t c) {
  if (sx < gClipX || sy < gClipY || sx >= gClipX + gClipW || sy >= gClipY + gClipH) return;
  gBuf[(sy - gClipY) * gClipW + (sx - gClipX)] = c;
}

// 逻辑像素写入（2×2 硬边方块，c 须为大端 RGB565）
static inline void putL(int16_t lx, int16_t ly, uint16_t c) {
  int16_t sx = (int16_t)(lx * 2), sy = (int16_t)(ly * 2);
  if (sx < gClipX || sy < gClipY || sx + 1 >= gClipX + gClipW || sy + 1 >= gClipY + gClipH) return;
  uint16_t *p = &gBuf[(sy - gClipY) * gClipW + (sx - gClipX)];
  p[0] = c; p[1] = c;
  p[gClipW] = c; p[gClipW + 1] = c;
}

// ---------------- 脏矩形管理 ----------------
static void addDirtyRaw(int16_t x, int16_t y, int16_t w, int16_t h) {
  if (w <= 0 || h <= 0) return;
  int16_t x1 = x + w, y1 = y + h;
  if (x < 0) x = 0;
  if (y < 0) y = 0;
  if (x1 > 160) x1 = 160;
  if (y1 > 120) y1 = 120;
  if (x1 <= x || y1 <= y) return;
  DirtyRect r = {x, y, (int16_t)(x1 - x), (int16_t)(y1 - y)};
  // 已被某个更大的脏矩形完全包含：直接跳过（不合并成包围盒——包围盒会把小脏区放大成大块）
  for (uint8_t i = 0; i < gDirtyCount; i++) {
    const DirtyRect &e = gDirty[i];
    if (r.x >= e.x && r.y >= e.y && r.x + r.w <= e.x + e.w && r.y + r.h <= e.y + e.h) return;
  }
  if (gDirtyCount < DIRTY_MAX) {
    gDirty[gDirtyCount++] = r;
  } else {
    gAllDirty = true;   // 脏区太多：直接整屏重合成
  }
}

void rendererMarkDirty(int16_t lx, int16_t ly, int16_t w, int16_t h) {
  addDirtyRaw(lx, ly, w, h);
}

void rendererMarkAllDirty() { gAllDirty = true; }

// 注意：这里刻意不清空脏区。事件处理（fxClear、气泡切换等）会在渲染节拍之外登记脏区，
// 若在此清空会丢掉这些标记导致残影；脏区统一由 rendererCommit() 处理完后清空。
void rendererBeginFrame() {
}

// ---------------- 背景 ----------------
static void fillBackground(int16_t sx, int16_t sy, int16_t w, int16_t h) {
  // 快路径：非过渡期整块要么纯白天要么纯夜晚，把分支提到循环外，
  // 并按「1 个逻辑像素 = 2 个屏幕像素」成对写入，省掉一半查表和 pgm_read。
  if (!gTransition) {
    if (gNight) {
      for (int16_t y = 0; y < h; y++) {
        int16_t ly = (int16_t)((sy + y) >> 1);
        const uint8_t *nightRow = &ART_BG_NIGHT[(uint16_t)ly * (ART_BG_W / 8)];
        uint16_t *dst = &gBuf[y * w];
        for (int16_t x = 0; x < w; x += 2) {
          int16_t lx = (int16_t)((sx + x) >> 1);
          bool on = (pgm_read_byte(&nightRow[lx >> 3]) & (uint8_t)(0x80 >> (lx & 7))) != 0;
          uint16_t c = on ? 0xFFFF : 0x0000;     // 黑/白大小端一致
          dst[x] = c;
          if (x + 1 < w) dst[x + 1] = c;
        }
      }
    } else {
      for (int16_t y = 0; y < h; y++) {
        int16_t ly = (int16_t)((sy + y) >> 1);
        const uint8_t *dayRow = &ART_BG_DAY[(uint16_t)ly * ART_BG_W];
        uint16_t *dst = &gBuf[y * w];
        for (int16_t x = 0; x < w; x += 2) {
          int16_t lx = (int16_t)((sx + x) >> 1);
          uint16_t c = gPalRam[pgm_read_byte(&dayRow[lx])];   // gPalRam 已预转大端
          dst[x] = c;
          if (x + 1 < w) dst[x + 1] = c;
        }
      }
    }
    return;
  }
  // 过渡期：Bayer 4×4 整数阈值溶解，按 2 像素成对写入（同一逻辑像素不必查两遍）
  for (int16_t y = 0; y < h; y++) {
    int16_t ly = (int16_t)((sy + y) >> 1);
    const uint8_t *nightRow = &ART_BG_NIGHT[(uint16_t)ly * (ART_BG_W / 8)];
    const uint8_t *dayRow = &ART_BG_DAY[(uint16_t)ly * ART_BG_W];
    const uint8_t *bayerRow = BAYER4[ly & 3];
    uint16_t *dst = &gBuf[y * w];
    for (int16_t x = 0; x < w; x += 2) {
      int16_t lx = (int16_t)((sx + x) >> 1);
      uint16_t c;
      if (bayerRow[lx & 3] < gDissolveTh) {
        bool on = (pgm_read_byte(&nightRow[lx >> 3]) & (uint8_t)(0x80 >> (lx & 7))) != 0;
        c = on ? 0xFFFF : 0x0000;
      } else {
        c = gPalRam[pgm_read_byte(&dayRow[lx])];
      }
      dst[x] = c;
      if (x + 1 < w) dst[x + 1] = c;
    }
  }
}

// ---------------- 逻辑坐标图元 ----------------
// 逻辑矩形与当前裁剪块是否完全不相交
static inline bool rectOutsideClip(int16_t lx, int16_t ly, int16_t w, int16_t h) {
  return (lx * 2 >= gClipX + gClipW) || (ly * 2 >= gClipY + gClipH) ||
         ((lx + w) * 2 <= gClipX) || ((ly + h) * 2 <= gClipY);
}

void rRectL(int16_t lx, int16_t ly, int16_t w, int16_t h, uint8_t palIdx) {
  if (rectOutsideClip(lx, ly, w, h)) return;
  uint8_t level = gNightLv[palIdx];
  uint16_t day = palColor(palIdx);
  if (!gTransition) {
    // 非过渡期：整块同色，直接走纯白天或纯夜晚路径
    if (!gNight) {
      for (int16_t y = ly; y < ly + h; y++)
        for (int16_t x = lx; x < lx + w; x++) putL(x, y, day);
    } else {
      for (int16_t y = ly; y < ly + h; y++)
        for (int16_t x = lx; x < lx + w; x++) putL(x, y, nightColor(level, x, y));
    }
    return;
  }
  for (int16_t y = ly; y < ly + h; y++) {
    for (int16_t x = lx; x < lx + w; x++) {
      putL(x, y, nightAt(x, y) ? nightColor(level, x, y) : day);
    }
  }
}

void rDitherL(int16_t lx, int16_t ly, int16_t w, int16_t h, uint8_t palIdx, uint8_t level16) {
  if (rectOutsideClip(lx, ly, w, h)) return;
  uint8_t level = gNightLv[palIdx];
  uint16_t day = palColor(palIdx);
  for (int16_t y = ly; y < ly + h; y++) {
    for (int16_t x = lx; x < lx + w; x++) {
      if (BAYER4[y & 3][x & 3] >= level16) continue;   // 抖动未命中：保留背景
      putL(x, y, nightAt(x, y) ? nightColor(level, x, y) : day);
    }
  }
}

// 圆角胶囊：外圈描边 + 内填充 + 顶部一条高光线（hiIdx < 0 表示不画）
void rPillL(int16_t lx, int16_t ly, int16_t w, int16_t h, uint8_t fill, uint8_t border, int16_t hiIdx) {
  rRectL((int16_t)(lx + 1), ly, (int16_t)(w - 2), h, border);
  rRectL(lx, (int16_t)(ly + 1), w, (int16_t)(h - 2), border);
  rRectL((int16_t)(lx + 1), (int16_t)(ly + 1), (int16_t)(w - 2), (int16_t)(h - 2), fill);
  if (hiIdx >= 0) rRectL((int16_t)(lx + 2), (int16_t)(ly + 1), (int16_t)(w - 4), 1, (uint8_t)hiIdx);
}

// 载入指定帧到 RAM 缓存（同一帧只解码一次）
static void spriteCacheLoad(uint8_t stage, uint8_t frame) {
  if (stage == gSprStage && frame == gSprFrame) return;
  const ArtSpriteMeta &m = ART_SPRITE_META[stage * ART_SPRITE_FRAMES + frame];
  uint32_t off = pgm_read_dword(&m.offset);
  uint16_t len = pgm_read_word(&m.len);
  uint16_t p = 0, i = 0;
  const uint16_t total = (uint16_t)(ART_SPRITE_W * ART_SPRITE_H);
  while (p < total && i + 1 < len) {
    uint8_t cnt = pgm_read_byte(&ART_SPRITE_DAY[off + i]);
    uint8_t v = pgm_read_byte(&ART_SPRITE_DAY[off + i + 1]);
    while (cnt-- && p < total) gSprCache[p++] = v;
    i += 2;
  }
  gSprStage = stage;
  gSprFrame = frame;
}

// 取精灵的 16×16 剪影（1-bit，行优先，每行 2 字节，高位在左）：跨代传承归档用。
// 48×48 精灵按 3×3 取中心点降采样到 16×16，保留轮廓和粗略的明暗分布。
void rSpriteSilhouette16(uint8_t stage, uint8_t frame, uint8_t *out32) {
  if (!out32) return;
  memset(out32, 0, 32);
  if (stage > 4 || frame >= ART_SPRITE_FRAMES) return;
  spriteCacheLoad(stage, frame);
  for (uint8_t y = 0; y < 16; y++) {
    for (uint8_t x = 0; x < 16; x++) {
      uint8_t v = gSprCache[(uint16_t)(y * 3 + 1) * ART_SPRITE_W + (x * 3 + 1)];
      if (v != 0) out32[y * 2 + (x >> 3)] |= (uint8_t)(0x80 >> (x & 7));
    }
  }
}

// 精灵剪切基准行：盆沿以上（植物部分）才跟着倾斜位移，盆身保持不动（像真的长在盆里）
static const int16_t SPRITE_SHEAR_ROW = 27;

// shear：植物顶端相对盆口的水平位移（逻辑像素，正=向右）；rot180：整株倒过来画（设备被翻面时用）
void rSprite(uint8_t stage, uint8_t frame, int16_t lx, int16_t ly, int8_t shear, bool rot180) {
  int16_t pad = (int16_t)((shear < 0 ? -shear : shear) + 1);
  if (rectOutsideClip((int16_t)(lx - pad), ly, (int16_t)(ART_SPRITE_W + pad * 2), ART_SPRITE_H)) return;
  if (stage >= ART_SPRITE_STAGES) stage = ART_SPRITE_STAGES - 1;
  if (frame >= ART_SPRITE_FRAMES) frame = 0;
  spriteCacheLoad(stage, frame);
  const uint8_t *nightBase = &ART_SPRITE_NIGHT[(uint32_t)(stage * ART_SPRITE_FRAMES + frame) *
                                               ((ART_SPRITE_W * ART_SPRITE_H + 3) / 4)];
  for (int16_t sy = 0; sy < ART_SPRITE_H; sy++) {
    // 目标行：倒立时上下翻转
    int16_t dy = rot180 ? (int16_t)(ART_SPRITE_H - 1 - sy) : sy;
    // 剪切量按「源行」线性插值：盆口处为 0，越靠植物顶端越大
    int16_t off = 0;
    if (shear != 0 && sy < SPRITE_SHEAR_ROW) {
      off = (int16_t)((int32_t)shear * (SPRITE_SHEAR_ROW - sy) / SPRITE_SHEAR_ROW);
      if (rot180) off = (int16_t)(-off);   // 倒立后左右镜像，保证屏幕上的倾斜方向一致
    }
    for (int16_t sx = 0; sx < ART_SPRITE_W; sx++) {
      int16_t sxx = rot180 ? (int16_t)(ART_SPRITE_W - 1 - sx) : sx;
      int16_t X = (int16_t)(lx + sx + off), Y = (int16_t)(ly + dy);
      if (X < 0 || Y < 0 || X >= 160 || Y >= 120) continue;
      if (nightAt(X, Y)) {
        uint16_t pi = (uint16_t)(sy * ART_SPRITE_W + sxx);
        uint8_t b = pgm_read_byte(&nightBase[pi >> 2]);
        uint8_t v = (uint8_t)((b >> ((pi & 3) * 2)) & 3);
        if (v == 1) putL(X, Y, 0x0000);
        else if (v == 2) putL(X, Y, 0xFFFF);
      } else {
        uint8_t v = gSprCache[sy * ART_SPRITE_W + sxx];
        if (v) putL(X, Y, palColor(v));
      }
    }
  }
}

void rAssetSize(uint8_t assetId, int16_t *w, int16_t *h) {
  if (assetId >= ART_ASSET_COUNT) { if (w) *w = 0; if (h) *h = 0; return; }
  ArtAsset a;
  memcpy_P(&a, &ART_ASSETS[assetId], sizeof(ArtAsset));
  if (w) *w = a.w;
  if (h) *h = a.h;
}

// 计算旋转后精灵的包围盒（逻辑像素）：绕「盆底中心」(24,47) 旋转 deg 度。
// 供调用方登记脏区，避免用保守的外扩值把整屏都标脏。
void rSpriteRotBounds(int16_t lx, int16_t ly, float deg, int16_t *bx0, int16_t *by0, int16_t *bx1, int16_t *by1) {
  const float px = (float)(lx + 24), py = (float)(ly + 47);
  float rad = deg * 0.01745329252f;
  float c = cosf(rad), s = sinf(rad);
  float minX = 1e9f, maxX = -1e9f, minY = 1e9f, maxY = -1e9f;
  for (uint8_t i = 0; i < 4; i++) {
    float u = (float)((i & 1) ? ART_SPRITE_W : 0) - 24.0f;
    float v = (float)((i & 2) ? ART_SPRITE_H : 0) - 47.0f;
    float X = px + u * c - v * s;
    float Y = py + u * s + v * c;
    if (X < minX) minX = X;
    if (X > maxX) maxX = X;
    if (Y < minY) minY = Y;
    if (Y > maxY) maxY = Y;
  }
  if (bx0) *bx0 = (int16_t)floorf(minX) - 1;
  if (bx1) *bx1 = (int16_t)ceilf(maxX) + 1;
  if (by0) *by0 = (int16_t)floorf(minY) - 1;
  if (by1) *by1 = (int16_t)ceilf(maxY) + 1;
}

// 旋转绘制：绕精灵「盆底中心」(24,47) 旋转 deg 度（正=顺时针），可叠加倾斜剪切。
// 用逆向映射实现（目标像素 → 反算源像素），保证纯硬边、无抗锯齿；
// 剪切在源空间施加（先剪切再整体旋转），与未旋转时的观感一致。
void rSpriteRot(uint8_t stage, uint8_t frame, int16_t lx, int16_t ly, float deg, int8_t shear) {
  if (stage >= ART_SPRITE_STAGES) stage = ART_SPRITE_STAGES - 1;
  if (frame >= ART_SPRITE_FRAMES) frame = 0;
  // 包围盒先与当前合成块求交：不相交直接返回，相交也只遍历相交部分（省掉大量无用像素）
  int16_t x0, y0, x1, y1;
  rSpriteRotBounds(lx, ly, deg, &x0, &y0, &x1, &y1);
  int16_t cx0 = (int16_t)(gClipX / 2), cy0 = (int16_t)(gClipY / 2);
  int16_t cx1 = (int16_t)((gClipX + gClipW + 1) / 2), cy1 = (int16_t)((gClipY + gClipH + 1) / 2);
  if (x1 < cx0 || y1 < cy0 || x0 >= cx1 || y0 >= cy1) return;
  if (x0 < cx0) x0 = cx0;
  if (y0 < cy0) y0 = cy0;
  if (x1 >= cx1) x1 = (int16_t)(cx1 - 1);
  if (y1 >= cy1) y1 = (int16_t)(cy1 - 1);
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 > 159) x1 = 159;
  if (y1 > 119) y1 = 119;
  spriteCacheLoad(stage, frame);
  // 旋转中心：盆底中心（屏幕逻辑坐标）
  const float px = (float)(lx + 24), py = (float)(ly + 47);
  float rad = deg * 0.01745329252f;
  float c = cosf(rad), s = sinf(rad);
  for (int16_t Y = y0; Y <= y1; Y++) {
    float dy = (float)Y - py;
    // 该行起点的源坐标；沿 X 方向按 (c, -s) 线性递增，省掉逐像素乘法
    float u = ((float)x0 - px) * c + dy * s + 24.0f;
    float v = -((float)x0 - px) * s + dy * c + 47.0f;
    for (int16_t X = x0; X <= x1; X++) {
      int16_t sy = (int16_t)floorf(v + 0.5f);
      int16_t sx = (int16_t)floorf(u + 0.5f);
      if (sx >= 0 && sx < ART_SPRITE_W && sy >= 0 && sy < ART_SPRITE_H) {
        int16_t sxx = sx;
        if (shear != 0 && sy < SPRITE_SHEAR_ROW) {     // 源空间剪切：盆沿以上线性横移
          sxx = (int16_t)(sx + (int32_t)shear * (SPRITE_SHEAR_ROW - sy) / SPRITE_SHEAR_ROW);
        }
        if (sxx >= 0 && sxx < ART_SPRITE_W) {
          uint8_t dv = gSprCache[sy * ART_SPRITE_W + sxx];
          if (dv) {
            // 夜晚不走预烘焙的 2bpp 精灵：旋转后最近邻采样会把抖动图案打碎成噪点，
            // 改为按「白天调色板索引 + 屏幕坐标对齐的抖动」现算，1-bit 画面保持干净
            if (nightAt(X, Y)) putL(X, Y, nightColor(gNightLv[dv], X, Y));
            else putL(X, Y, palColor(dv));
          }
        }
      }
      u += c;
      v -= s;
    }
  }
}

void rAsset(uint8_t assetId, int16_t lx, int16_t ly, bool flip) {
  if (assetId >= ART_ASSET_COUNT) return;
  ArtAsset a;
  memcpy_P(&a, &ART_ASSETS[assetId], sizeof(ArtAsset));
  if (rectOutsideClip(lx, ly, a.w, a.h)) return;
  for (int16_t y = 0; y < a.h; y++) {
    for (int16_t x = 0; x < a.w; x++) {
      int16_t sx = flip ? (int16_t)(a.w - 1 - x) : x;
      int16_t X = (int16_t)(lx + x), Y = (int16_t)(ly + y);
      if (X < 0 || Y < 0 || X >= 160 || Y >= 120) continue;
      if (nightAt(X, Y)) {
        uint16_t pi = (uint16_t)(y * a.w + sx);
        uint8_t b = pgm_read_byte(&a.night[pi >> 2]);
        uint8_t v = (uint8_t)((b >> ((pi & 3) * 2)) & 3);
        if (v == 1) putL(X, Y, 0x0000);
        else if (v == 2) putL(X, Y, 0xFFFF);
      } else {
        uint8_t v = pgm_read_byte(&a.day[y * a.w + sx]);
        if (v) putL(X, Y, palColor(v));
      }
    }
  }
}

// ---------------- 文字（屏幕 1× 原生像素）----------------
static uint16_t decodeUtf8(const char *s, int &idx, uint8_t &len) {
  uint8_t c = (uint8_t)s[idx];
  if (c < 0x80) { len = 1; idx += 1; return c; }
  if ((c & 0xE0) == 0xC0 && s[idx + 1]) {
    len = 2;
    uint16_t cp = (uint16_t)(((c & 0x1F) << 6) | ((uint8_t)s[idx + 1] & 0x3F));
    idx += 2;
    return cp;
  }
  if ((c & 0xF0) == 0xE0 && s[idx + 1] && s[idx + 2]) {
    len = 3;
    uint16_t cp = (uint16_t)(((c & 0x0F) << 12) | (((uint8_t)s[idx + 1] & 0x3F) << 6) | ((uint8_t)s[idx + 2] & 0x3F));
    idx += 3;
    return cp;
  }
  len = 1;
  idx += 1;
  return '?';
}

int utf8CharCount(const char *utf8) {
  if (!utf8) return 0;
  int idx = 0, cnt = 0;
  while (utf8[idx]) {
    uint8_t l;
    decodeUtf8(utf8, idx, l);
    cnt++;
  }
  return cnt;
}

int16_t rTextWidth(const char *utf8, uint8_t asciiScale) {
  if (!utf8) return 0;
  int idx = 0;
  int16_t w = 0;
  while (utf8[idx]) {
    uint8_t l;
    uint16_t cp = decodeUtf8(utf8, idx, l);
    w += (cp < 0x80) ? (int16_t)(6 * asciiScale) : 16;
  }
  return w;
}

// 文字像素：白天取调色板色，夜晚按等级二值化（等级 ≥2 视为白，保证小字可读）
static inline void putTextPixel(int16_t sx, int16_t sy, uint8_t palIdx) {
  bool n = gTransition ? nightAt((int16_t)(sx >> 1), (int16_t)(sy >> 1)) : gNight;
  if (n) {
    putS(sx, sy, (gNightLv[palIdx] >= 2) ? 0xFFFF : 0x0000);
  } else {
    putS(sx, sy, palColor(palIdx));
  }
}

static void drawAsciiChar(uint16_t cp, int16_t x, int16_t y, uint8_t scale, uint8_t palIdx) {
  if (cp < FONT5X7_FIRST || cp > FONT5X7_LAST) cp = '?';
  uint8_t idx = (uint8_t)(cp - FONT5X7_FIRST);
  for (uint8_t col = 0; col < 5; col++) {
    uint8_t bits = pgm_read_byte(&FONT5X7_DATA[idx][col]);
    for (uint8_t row = 0; row < 7; row++) {
      if (!(bits & (1 << row))) continue;
      if (scale == 1) {
        putTextPixel((int16_t)(x + col), (int16_t)(y + row), palIdx);
      } else {
        for (uint8_t dy = 0; dy < scale; dy++)
          for (uint8_t dx = 0; dx < scale; dx++)
            putTextPixel((int16_t)(x + col * scale + dx), (int16_t)(y + row * scale + dy), palIdx);
      }
    }
  }
}

static void drawZhGlyph(uint16_t cp, int16_t x, int16_t y, uint8_t palIdx) {
  // 字库按码点升序排列：二分查找（每字最多 8 次比较，而不是 158 次线性扫描）
  int lo = 0, hi = (int)ZH_FONT_COUNT - 1, found = -1;
  while (lo <= hi) {
    int mid = (lo + hi) >> 1;
    uint16_t v = pgm_read_word(&ZH_FONT[mid].cp);
    if (v == cp) { found = mid; break; }
    if (v < cp) lo = mid + 1;
    else hi = mid - 1;
  }
  if (found < 0) {
    drawAsciiChar('?', (int16_t)(x + 3), (int16_t)(y + 1), 2, palIdx);   // 缺字兜底
    return;
  }
  for (uint8_t r = 0; r < 16; r++) {
    uint16_t row = pgm_read_word(&ZH_FONT[found].rows[r]);
    for (uint8_t c = 0; c < 16; c++) {
      if (row & (uint16_t)(0x8000 >> c)) putTextPixel((int16_t)(x + c), (int16_t)(y + r), palIdx);
    }
  }
}

int16_t rText(const char *utf8, int16_t sx, int16_t sy, uint8_t asciiScale, uint8_t palIdx, int16_t asciiDy) {
  if (!utf8) return sx;
  int idx = 0;
  int16_t cx = sx;
  while (utf8[idx]) {
    uint8_t l;
    uint16_t cp = decodeUtf8(utf8, idx, l);
    if (cp < 0x80) {
      if (cp != ' ') drawAsciiChar(cp, cx, (int16_t)(sy + asciiDy), asciiScale, palIdx);
      cx += (int16_t)(6 * asciiScale);
    } else {
      drawZhGlyph(cp, cx, sy, palIdx);
      cx += 16;
    }
  }
  return cx;
}

// 逐字绘制并自动换行；reveal<0 全部显示，>=0 只显示前 reveal 个 UTF-8 字符；返回已绘制字符数
int16_t rTextWrapped(const char *utf8, int16_t sx, int16_t sy, int16_t maxW, int16_t lineH,
                     uint8_t asciiScale, uint8_t palIdx, int16_t reveal, int16_t maxLines) {
  if (!utf8) return 0;
  int idx = 0;
  int16_t cx = sx, cy = sy, n = 0, lines = 1;
  while (utf8[idx]) {
    if (reveal >= 0 && n >= reveal) break;
    uint8_t l;
    uint16_t cp = decodeUtf8(utf8, idx, l);
    int16_t w = (cp < 0x80) ? (int16_t)(6 * asciiScale) : 16;
    if (cx > sx && cx + w > sx + maxW) {      // 超出行宽：换行
      lines++;
      if (lines > maxLines) break;
      cx = sx;
      cy = (int16_t)(cy + lineH);
    }
    if (cp < 0x80) {
      if (cp != ' ') drawAsciiChar(cp, cx, cy, asciiScale, palIdx);
    } else {
      drawZhGlyph(cp, cx, cy, palIdx);
    }
    cx = (int16_t)(cx + w);
    n++;
  }
  return n;
}

// 计算自动换行文本中第 [fromN, toN) 个字符所占的逻辑坐标包围盒（用于只重合成新增的字）
void rTextWrappedSpan(const char *utf8, int16_t sx, int16_t sy, int16_t maxW, int16_t lineH,
                      uint8_t asciiScale, int16_t fromN, int16_t toN,
                      int16_t *lx, int16_t *ly, int16_t *lw, int16_t *lh) {
  if (lx) *lx = 0;
  if (ly) *ly = 0;
  if (lw) *lw = 0;
  if (lh) *lh = 0;
  if (!utf8 || toN <= fromN) return;
  int idx = 0;
  int16_t cx = sx, cy = sy, n = 0;
  int16_t x0 = 32767, y0 = 32767, x1 = -32768, y1 = -32768;
  while (utf8[idx] && n < toN) {
    uint8_t l;
    uint16_t cp = decodeUtf8(utf8, idx, l);
    int16_t w = (cp < 0x80) ? (int16_t)(6 * asciiScale) : 16;
    if (cx > sx && cx + w > sx + maxW) { cx = sx; cy = (int16_t)(cy + lineH); }
    if (n >= fromN) {
      if (cx < x0) x0 = cx;
      if (cy < y0) y0 = cy;
      if (cx + w > x1) x1 = (int16_t)(cx + w);
      if (cy + 16 > y1) y1 = (int16_t)(cy + 16);
    }
    cx = (int16_t)(cx + w);
    n++;
  }
  if (x1 < x0) return;
  if (lx) *lx = (int16_t)(x0 >> 1);
  if (ly) *ly = (int16_t)(y0 >> 1);
  if (lw) *lw = (int16_t)(((x1 - x0) + 1) >> 1);
  if (lh) *lh = (int16_t)(((y1 - y0) + 1) >> 1);
}

// ---------------- 氛围元素 ----------------
struct AmbBox { int16_t x, y, w, h; };

static const uint8_t CLOUD_COUNT = 3;
static const int16_t CLOUD_W[3] = {30, 20, 14};
static const int16_t CLOUD_H[3] = {12, 9, 7};
static const int16_t CLOUD_Y[3] = {27, 38, 46};
static const float CLOUD_SPEED[3] = {6.0f, 4.0f, 2.6f};   // 逻辑像素/秒
static const int16_t CLOUD_BASE[3] = {10, 96, 60};
static int16_t gCloudX[3] = {-99, -99, -99};

static int16_t gBflyX = -99, gBflyY = -99;
static uint8_t gBflyFrame = 0;
static bool gBflyFlip = false;

static const uint8_t STAR_COUNT = 6;
static const int16_t STAR_POS[6][2] = {{22, 30}, {48, 44}, {74, 28}, {100, 40}, {118, 52}, {150, 46}};
static uint8_t gStarFrame[6] = {0, 0, 0, 0, 0, 0};

static const uint8_t FLY_COUNT = 3;
static const int16_t FLY_POS[3][2] = {{24, 70}, {132, 64}, {140, 84}};
static const float FLY_PHASE[3] = {0.0f, 1.7f, 3.1f};
static int16_t gFlyX[3] = {-99, -99, -99}, gFlyY[3] = {-99, -99, -99};
static uint8_t gFlyFrame[3] = {0, 0, 0};
static int16_t gStarX[6] = {-99, -99, -99, -99, -99, -99};
static int8_t gParallaxX = 0;          // 视差偏移（逻辑像素）：倾斜设备时整个天空平移

// 标记一个移动元素的新旧位置为脏
static void markMove(int16_t ox, int16_t oy, int16_t nx, int16_t ny, int16_t w, int16_t h) {
  if (ox == nx && oy == ny) return;
  if (ox > -50) rendererMarkDirty((int16_t)(ox - 1), (int16_t)(oy - 1), (int16_t)(w + 2), (int16_t)(h + 2));
  rendererMarkDirty((int16_t)(nx - 1), (int16_t)(ny - 1), (int16_t)(w + 2), (int16_t)(h + 2));
}

void ambientSetParallax(int8_t px) { gParallaxX = px; }

void ambientUpdate(uint32_t now) {
  float t = (float)now / 1000.0f;
  // 按昼夜过滤氛围更新：只更新并登记当前可见一侧的脏矩形，避免不可见元素撑爆 DIRTY_MAX(12) 触发整屏重绘
  const bool updateDay = !gNight || gTransition;
  const bool updateNight = gNight || gTransition;

  if (updateDay) {
    for (uint8_t i = 0; i < CLOUD_COUNT; i++) {
      int16_t span = (int16_t)(160 + CLOUD_W[i]);
      int16_t x = (int16_t)((int32_t)(CLOUD_BASE[i] + (int32_t)(t * CLOUD_SPEED[i])) % span) - CLOUD_W[i];
      x = (int16_t)(x + gParallaxX);                       // 视差：云跟着倾斜平移
      markMove(gCloudX[i], CLOUD_Y[i], x, CLOUD_Y[i], CLOUD_W[i], CLOUD_H[i]);
      gCloudX[i] = x;
    }
    int16_t bx = (int16_t)(26 + 16 * sinf(t / 2.6f) + gParallaxX);
    int16_t by = (int16_t)(58 + 7 * sinf(t / 1.5f));
    uint8_t bf = (uint8_t)((now / 220) % 2);
    bool flip = cosf(t / 2.6f) < 0.0f;
    if (bf != gBflyFrame || flip != gBflyFlip) {
      rendererMarkDirty((int16_t)(gBflyX - 1), (int16_t)(gBflyY - 1), 9, 8);
      gBflyFrame = bf;
      gBflyFlip = flip;
      rendererMarkDirty((int16_t)(bx - 1), (int16_t)(by - 1), 9, 8);
    }
    markMove(gBflyX, gBflyY, bx, by, 7, 6);
    gBflyX = bx;
    gBflyY = by;
  }

  if (updateNight) {
    for (uint8_t i = 0; i < STAR_COUNT; i++) {
      uint8_t f = (uint8_t)((now / 700 + i) % 2);
      int16_t sx = (int16_t)(STAR_POS[i][0] + gParallaxX / 2);   // 星星视差减半（更远）
      if (f != gStarFrame[i] || sx != gStarX[i]) {
        markMove(gStarX[i], STAR_POS[i][1], sx, STAR_POS[i][1], 5, 5);
        gStarFrame[i] = f;
        gStarX[i] = sx;
      }
    }
    for (uint8_t i = 0; i < FLY_COUNT; i++) {
      int16_t x = (int16_t)(FLY_POS[i][0] + 6 * sinf(t / 1.8f + FLY_PHASE[i]) + gParallaxX);
      int16_t y = (int16_t)(FLY_POS[i][1] + 4 * sinf(t / 1.3f + FLY_PHASE[i] * 2));
      uint8_t f = (uint8_t)((now / 380 + i) % 2);
      if (f != gFlyFrame[i]) {
        gFlyFrame[i] = f;
        rendererMarkDirty((int16_t)(gFlyX[i] - 1), (int16_t)(gFlyY[i] - 1), 7, 7);
      }
      markMove(gFlyX[i], gFlyY[i], x, y, 5, 5);
      gFlyX[i] = x;
      gFlyY[i] = y;
    }
  }
}

void ambientDraw() {
  if (gNight) {
    // 夜晚：闪烁的星星 + 萤火虫
    for (uint8_t i = 0; i < STAR_COUNT; i++) {
      rAsset((uint8_t)(ASSET_STAR0 + gStarFrame[i]), gStarX[i], STAR_POS[i][1]);
    }
    for (uint8_t i = 0; i < FLY_COUNT; i++) {
      rAsset((uint8_t)(ASSET_FIREFLY0 + gFlyFrame[i]), gFlyX[i], gFlyY[i]);
    }
  } else {
    // 白天：漂移的云 + 蝴蝶
    for (uint8_t i = 0; i < CLOUD_COUNT; i++) {
      rAsset((uint8_t)(ASSET_CLOUD0 + i), gCloudX[i], CLOUD_Y[i]);
    }
    rAsset((uint8_t)(ASSET_BFLY0 + gBflyFrame), gBflyX, gBflyY, gBflyFlip);
  }
}

// ---------------- 粒子系统（内部用逻辑坐标）----------------
static const uint8_t FX_MAX = 32;
struct FxParticle {
  float x, y, vx, vy;   // 逻辑像素
  int16_t px, py;       // 上一帧的整数位置（用于登记脏区）
  uint16_t ttl;         // 存活时长 ms
  uint16_t age;         // 已存活 ms
  uint8_t type;         // FxType
  bool active;
};
static FxParticle gFx[FX_MAX];
static uint32_t gFxLastMs = 0;

// FxType → 资源下标（与 art_icons.h 的 ASSET_FX_* 顺序一致）
static const uint8_t FX_ASSET[9] = {
  ASSET_FX_HEART, ASSET_FX_NOTE, ASSET_FX_STAR, ASSET_FX_TEAR,
  ASSET_FX_DROP, ASSET_FX_LEAF, ASSET_FX_ZZZ, ASSET_FX_SPARK, ASSET_FX_PETAL
};

void fxClear() {
  for (uint8_t i = 0; i < FX_MAX; i++) {
    if (gFx[i].active) rendererMarkDirty((int16_t)(gFx[i].px - 1), (int16_t)(gFx[i].py - 1), 9, 9);
  }
  memset(gFx, 0, sizeof(gFx));
  gFxLastMs = millis();
}

static int16_t rndRange(int16_t lo, int16_t hi) {
  if (hi <= lo) return lo;
  return (int16_t)random(lo, hi + 1);
}

// 参数沿用屏幕像素（与旧版调用点兼容），内部换算成逻辑像素
void fxSpawn(FxType type, uint8_t count, int16_t cx, int16_t cy, int16_t spreadX, int16_t spreadY) {
  int16_t lx = cx / 2, ly = cy / 2, lsx = spreadX / 2, lsy = spreadY / 2;
  for (uint8_t k = 0; k < count; k++) {
    int slot = -1;
    for (uint8_t i = 0; i < FX_MAX; i++) {
      if (!gFx[i].active) { slot = i; break; }
    }
    if (slot < 0) return;   // 粒子池满
    FxParticle &p = gFx[slot];
    p.active = true;
    p.type = (uint8_t)type;
    p.x = (float)(lx + rndRange((int16_t)-lsx, lsx));
    p.y = (float)(ly + rndRange((int16_t)-lsy, lsy));
    switch (type) {
      case FX_HEART: p.vx = (float)rndRange(-4, 4); p.vy = (float)-rndRange(7, 13); p.ttl = (uint16_t)rndRange(900, 1500); break;
      case FX_NOTE:  p.vx = (float)rndRange(-5, 5); p.vy = (float)-rndRange(6, 11); p.ttl = (uint16_t)rndRange(1000, 1500); break;
      case FX_STAR:  p.vx = (float)rndRange(-3, 3); p.vy = (float)-rndRange(2, 6);  p.ttl = (uint16_t)rndRange(700, 1200); break;
      case FX_TEAR:  p.vx = (float)rndRange(-3, 3); p.vy = (float)rndRange(15, 27); p.ttl = (uint16_t)rndRange(800, 1200); break;
      case FX_DROP:  p.vx = (float)rndRange(-2, 2); p.vy = (float)rndRange(12, 22); p.ttl = (uint16_t)rndRange(900, 1400); break;
      case FX_LEAF:  p.vx = (float)rndRange(-7, 7); p.vy = (float)rndRange(9, 18);  p.ttl = (uint16_t)rndRange(1400, 2200); break;
      case FX_PETAL: p.vx = (float)rndRange(-8, 8); p.vy = (float)rndRange(4, 12);  p.ttl = (uint16_t)rndRange(1500, 2400); break;
      case FX_ZZZ:   p.x = (float)(lx + rndRange(0, 3)); p.y = (float)ly;
                     p.vx = (float)rndRange(2, 5); p.vy = (float)-rndRange(4, 7);  p.ttl = (uint16_t)rndRange(1600, 2200); break;
      default:       p.vx = (float)rndRange(-3, 3); p.vy = (float)rndRange(-4, 3);  p.ttl = (uint16_t)rndRange(400, 800); break;
    }
    p.age = 0;
    p.px = (int16_t)p.x;
    p.py = (int16_t)p.y;
  }
}

// 粒子重力场：平时为 0（粒子按各自设计飘），设备倾斜时给所有粒子一个侧向加速度
static float gFxGravX = 0.0f, gFxGravY = 0.0f;
void fxSetGravity(float gx, float gy) { gFxGravX = gx; gFxGravY = gy; }

// 验收用：打印每个存活粒子的坐标与速度。屏幕无法回读截图，所以用数值验证
// 「倾斜时粒子往低处滑」这件事：配合 sim grav 注入重力向量，对比前后两次 dump 的 x。
void fxDump() {
  uint8_t n = 0;
  for (uint8_t i = 0; i < FX_MAX; i++) {
    if (!gFx[i].active) continue;
    Serial.print(F("[FX] #")); Serial.print(i);
    Serial.print(F(" type=")); Serial.print(gFx[i].type);
    Serial.print(F(" x=")); Serial.print(gFx[i].x, 1);
    Serial.print(F(" y=")); Serial.print(gFx[i].y, 1);
    Serial.print(F(" vx=")); Serial.print(gFx[i].vx, 1);
    Serial.print(F(" vy=")); Serial.println(gFx[i].vy, 1);
    n++;
  }
  Serial.print(F("[FX] alive=")); Serial.println(n);
}

void fxUpdate(uint32_t now) {
  uint32_t dt = now - gFxLastMs;
  gFxLastMs = now;
  if (dt > 120) dt = 120;   // 卡顿后限制单步积分，避免粒子瞬移
  float dts = (float)dt / 1000.0f;
  for (uint8_t i = 0; i < FX_MAX; i++) {
    FxParticle &p = gFx[i];
    if (!p.active) continue;
    rendererMarkDirty((int16_t)(p.px - 1), (int16_t)(p.py - 1), 9, 9);
    p.age = (uint16_t)(p.age + dt);
    if (p.age >= p.ttl) {
      p.active = false;
      continue;
    }
    // 重力场：先改速度再积分（倾斜重力），并限速，避免粒子被甩飞
    if (gFxGravX != 0.0f || gFxGravY != 0.0f) {
      p.vx += gFxGravX * dts;
      p.vy += gFxGravY * dts;
      if (p.vx > 90.0f) p.vx = 90.0f; else if (p.vx < -90.0f) p.vx = -90.0f;
      if (p.vy > 90.0f) p.vy = 90.0f; else if (p.vy < -90.0f) p.vy = -90.0f;
    }
    p.x += p.vx * dts;
    p.y += p.vy * dts;
    if (p.type == FX_LEAF || p.type == FX_PETAL) p.x += sinf((float)p.age * 0.006f) * 9.0f * dts;   // 落叶/花瓣摇摆
    if (p.x < -4 || p.x > 164 || p.y < 20 || p.y > 96) {
      p.active = false;
      continue;
    }
    p.px = (int16_t)p.x;
    p.py = (int16_t)p.y;
    rendererMarkDirty((int16_t)(p.px - 1), (int16_t)(p.py - 1), 9, 9);
  }
}

void fxDraw() {
  for (uint8_t i = 0; i < FX_MAX; i++) {
    const FxParticle &p = gFx[i];
    if (!p.active) continue;
    // 最后 25% 寿命每 70ms 闪烁一次，模拟淡出
    if (p.age > (uint16_t)(p.ttl * 3 / 4) && ((p.age / 70) & 1)) continue;
    if (p.type < 9) rAsset(FX_ASSET[p.type], p.px, p.py);
  }
}

// ---------------- 模式切换 ----------------
void rendererSetNight(bool night, bool animate) {
  if (night == gNight && !gTransition) return;
  if (!animate) {
    gNight = night;
    gTransition = false;
    gDissolve = night ? 1.0f : 0.0f;
    gDissolveTh = night ? 16 : 0;
    gAllDirty = true;
    return;
  }
  if (night == gNight) return;
  gNight = night;
  gTransToNight = night;
  gTransition = true;
  gTransStartMs = millis();
  gDissolve = night ? 0.0f : 1.0f;
  gDissolveTh = night ? 0 : 16;
  gAllDirty = true;
}

bool rendererNight() { return gNight; }
bool rendererTransitioning() { return gTransition; }

// ---------------- 初始化 / 提交 ----------------
void rendererInit() {
  palInit();
  tft.begin();
  tft.setRotation(3);              // Wio Terminal 横屏：320×240，按键在下方
  tft.fillScreen(TFT_BLACK);
  gFrameCount = 0;
  gLastCommitUs = 0;
  gMaxCommitUs = 0;
  gPushedPixels = 0;
  gFpsEma = 0.0f;
  gHaveLastFrame = false;
  gDirtyCount = 0;
  gAllDirty = true;
  gSprStage = 0xFF;
  gSprFrame = 0xFF;
  fxClear();
}

void rendererSetScene(SceneDrawFn fn) { gScene = fn; }

// 重合成一个屏幕块并推屏
static void composeTile(int16_t sx, int16_t sy, int16_t w, int16_t h) {
  gClipX = sx; gClipY = sy; gClipW = w; gClipH = h;
  uint32_t c0 = micros();
  fillBackground(sx, sy, w, h);
  uint32_t cs = micros();
  if (gScene) gScene();
  uint32_t c1 = micros();
  // 必须先 startWrite()：TFT_eSPI 的 setAddrWindow() 内部是 com_begin()+com_end()，
  // 没有外层事务时 com_end() 会把 CS 拉高；而 pushColors() 自己的 com_begin/com_end 是注释掉的，
  // 假定事务已开启。少了这一对调用，像素数据会在 CS 高电平下发出，屏幕完全不出画面。
  tft.startWrite();
  tft.setAddrWindow(sx, sy, w, h);
  tft.pushColors(gBuf, (uint32_t)w * (uint32_t)h, false);   // 缓冲已是大端，不再交换
  tft.endWrite();
  uint32_t c2 = micros();
  gLastSceneUs += (c1 - cs);      // 场景回调耗时
  gLastTiles++;                   // 本次提交合成的块数
  gLastComposeUs += (c1 - c0);
  gLastPushUs += (c2 - c1);
}

// 验收用：诊断显示链路。屏幕没法回读，所以分两步查——
//   ① 打印决定「画什么颜色」的状态（昼夜 / 溶解 / 心情调色板 / 调色板样本）
//   ② 现场合成中间一块 160×120 并统计非黑像素，确认画面内容不是全黑
void rendererDiag() {
  Serial.print(F("[DIAG] night=")); Serial.print(gNight ? 1 : 0);
  Serial.print(F(" trans=")); Serial.print(gTransition ? 1 : 0);
  Serial.print(F(" dissolve=")); Serial.print(gDissolve, 2);
  Serial.print(F(" look=")); Serial.print(gLookSat, 2);
  Serial.print(F("/")); Serial.print(gLookWarm, 2);
  Serial.print(F("/")); Serial.print(gLookDim, 2);
  Serial.print(F(" palReady=")); Serial.print(gPalReady ? 1 : 0);
  Serial.print(F(" allDirty=")); Serial.println(gAllDirty ? 1 : 0);
  // 调色板前几个非透明色（0 号是透明/黑，不动；gPalRam 存大端，还原成小端 RGB565 打印）
  Serial.print(F("[DIAG] pal1=0x")); Serial.print(be16(gPalRam[1]), HEX);
  Serial.print(F(" pal2=0x")); Serial.print(be16(gPalRam[2]), HEX);
  Serial.print(F(" pal3=0x")); Serial.println(be16(gPalRam[3]), HEX);

  // 现场合成一块，数非黑像素
  composeTile(80, 60, 160, 120);
  uint32_t total = 160UL * 120UL, nonBlack = 0;
  for (uint32_t i = 0; i < total; i++) if (gBuf[i] != 0) nonBlack++;
  Serial.print(F("[DIAG] tile(80,60) nonBlack=")); Serial.print(nonBlack);
  Serial.print(F("/")); Serial.println(total);
  gAllDirty = false;               // 这块已经推过了
  gDirtyCount = 0;
}

// 验收用：绕过脏矩形管线，直接用库的 fillScreen 整屏填色。
// 如果这一下能出颜色 → TFT 初始化/背光/SPI 都正常，问题在合成或调色板；
// 如果还是全黑 → 背光或显示硬件层面的问题。顺便把背光脚重新拉高一次。
void rendererTestFill(uint16_t color) {
#ifdef TFT_BL
  pinMode(TFT_BL, OUTPUT);
  digitalWrite(TFT_BL, TFT_BACKLIGHT_ON);
#endif
  tft.fillScreen(color);
  Serial.print(F("[DIAG] fillScreen 0x")); Serial.println(color, HEX);
}

static bool gHold = false;          // 验收用：暂停常规渲染（fb red 之后保持画面不动）

void rendererSetHold(bool hold) {
  gHold = hold;
  if (!hold) { gAllDirty = true; }
}

// 验收用：重新初始化一次屏幕（排查「tft.begin 初始化没跑通」这类黑屏）
void rendererReinit() {
  gHold = true;                     // 先停住常规渲染，别把测试画面刷掉
  tft.begin();
  tft.setRotation(3);
#ifdef TFT_BL
  pinMode(TFT_BL, OUTPUT);
  digitalWrite(TFT_BL, TFT_BACKLIGHT_ON);
#endif
  tft.fillScreen(0xF800);
  Serial.println(F("[DIAG] reinit + fill red"));
}

void rendererCommit(uint32_t now) {
  if (gHold) return;                // 验收模式：画面冻结
  // 溶解过渡：整屏逐像素溶解，结束后再整屏重合成一次收尾
  if (gTransition) {
    uint32_t el = millis() - gTransStartMs;
    float k = (float)el / (float)TRANS_MS;
    if (k >= 1.0f) {
      gTransition = false;
      gDissolve = gTransToNight ? 1.0f : 0.0f;
      gDissolveTh = gTransToNight ? 16 : 0;
    } else {
      gDissolve = gTransToNight ? k : (1.0f - k);
      gDissolveTh = (uint8_t)lroundf(gDissolve * 16.0f);
    }
    gAllDirty = true;
  }
  // 自愈扫描带：每帧额外重合成一条 160×2 的横带（屏幕 320×4），约 3 秒扫完全屏，
  // 防止漏标脏区留下残影；开销仅 ~1.3k 像素
  rendererMarkDirty(0, gHealY, 160, 2);
  gHealY = (int16_t)((gHealY + 2) % 120);

  if (!gAllDirty && gDirtyCount == 0) return;

  uint32_t t0 = micros();
  uint32_t pushed = 0;
  gLastComposeUs = 0;
  gLastPushUs = 0;
  gLastSceneUs = 0;
  gLastTiles = 0;
  if (gAllDirty) {
    for (int16_t y = 0; y < SCR_H; y += TILE_H) {
      for (int16_t x = 0; x < SCR_W; x += TILE_W) {
        int16_t w = (int16_t)min((int16_t)TILE_W, (int16_t)(SCR_W - x));
        int16_t h = (int16_t)min((int16_t)TILE_H, (int16_t)(SCR_H - y));
        composeTile(x, y, w, h);
        pushed += (uint32_t)w * (uint32_t)h;
      }
    }
  } else {
    for (uint8_t i = 0; i < gDirtyCount; i++) {
      const DirtyRect &r = gDirty[i];
      int16_t sx0 = (int16_t)(r.x * 2), sy0 = (int16_t)(r.y * 2);
      int16_t sw = (int16_t)(r.w * 2), sh = (int16_t)(r.h * 2);
      for (int16_t y = sy0; y < sy0 + sh; y += TILE_H) {
        for (int16_t x = sx0; x < sx0 + sw; x += TILE_W) {
          int16_t w = (int16_t)min((int16_t)TILE_W, (int16_t)(sx0 + sw - x));
          int16_t h = (int16_t)min((int16_t)TILE_H, (int16_t)(sy0 + sh - y));
          composeTile(x, y, w, h);
          pushed += (uint32_t)w * (uint32_t)h;
        }
      }
    }
  }
  gDirtyCount = 0;
  gAllDirty = false;

  uint32_t dur = micros() - t0;
  gLastCommitUs = dur;
  if (dur > gMaxCommitUs) gMaxCommitUs = dur;
  gPushedPixels += pushed;
  if (gHaveLastFrame) {
    uint32_t dt = now - gLastFrameMs;
    if (dt > 0 && dt < 400) {
      float inst = 1000.0f / (float)dt;
      gFpsEma = (gFpsEma <= 0.01f) ? inst : (gFpsEma * 0.75f + inst * 0.25f);
    }
  }
  gLastFrameMs = now;
  gHaveLastFrame = true;
  gFrameCount++;
}

float rendererFps() { return gFpsEma; }
uint32_t rendererLastCommitUs() { return gLastCommitUs; }
uint32_t rendererMaxCommitUs() { return gMaxCommitUs; }
uint32_t rendererFrameCount() { return gFrameCount; }
uint32_t rendererPushedPixels() { return gPushedPixels; }
uint32_t rendererLastComposeUs() { return gLastComposeUs; }
uint32_t rendererLastPushUs() { return gLastPushUs; }
uint32_t rendererLastSceneUs() { return gLastSceneUs; }
uint16_t rendererLastTiles() { return gLastTiles; }
