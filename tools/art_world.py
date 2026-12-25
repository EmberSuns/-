#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
art_world.py —— 「情绪喂养植物」昼夜双模式像素世界美术源
=====================================================================
设计约定
  * 逻辑画布 160×120，屏幕 320×240 —— 世界里的每个「美术像素」= 屏幕 2×2 硬边方块。
  * 白天：8bpp 索引色（全局调色板 ART_PAL，RGB565），层次用色块 + 有序抖动，无灰度无抗锯齿。
  * 夜晚：同一套几何，只留纯黑/纯白两色 —— 每个调色板颜色映射到一个「夜晚上色等级」
          （0 黑 / 1 25%点阵 / 2 50%棋盘 / 3 75% / 4 白），精灵与图标把等级烘焙成 2bpp 位图
          （0 透明 / 1 黑 / 2 白），保证动画时抖动纹理不随位移「游动」。
  * 文字不在本文件生成：中文沿用 generated/zh_font.h（16×16，屏幕 1× 原生像素）。

产物
  assets/art/*.png            预览（联系表、放大图）
  assets/art/mockup_*.png     整屏合成预览（由 art_preview.py 生成）
  firmware/EmotionPlant/generated/art_palette.h   调色板 + 夜晚等级 + 颜色名枚举
  firmware/EmotionPlant/generated/art_bg.h        白天背景 8bpp 原始 / 夜晚背景 1bpp
  firmware/EmotionPlant/generated/art_sprites.h   植物 5 阶段 × 8 帧：白天 RLE(8bpp) + 夜晚 2bpp
  firmware/EmotionPlant/generated/art_icons.h     阶段图标 / 粒子 / HUD 图标 / 氛围生物

用法：  .venv/bin/python tools/art_world.py
"""
from __future__ import annotations

import math
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw

ROOT = Path(__file__).resolve().parent.parent
OUT_PREVIEW = ROOT / "assets" / "art"
OUT_HEADER = ROOT / "firmware" / "EmotionPlant" / "generated"

# ---------------------------------------------------------------------
# 逻辑画布与布局（与 firmware/EmotionPlant/config.h 中的同名常量保持一致）
# ---------------------------------------------------------------------
SCR_W, SCR_H = 160, 120          # 逻辑分辨率（屏幕 2×）
SPR_W, SPR_H = 48, 48            # 植物精灵逻辑尺寸（屏幕 96×96）
STAGES = 5
FRAMES = ["center", "left", "right", "blink", "enter", "droop1", "droop2", "droop3",
          "dizzy", "giggle", "surprise", "shy"]   # 8..11 为体感交互表情
POSE_ID = {n: i for i, n in enumerate(FRAMES)}

# ---------------------------------------------------------------------
# 调色板：(名字, RGB888, 夜晚等级)
#   夜晚等级：0=纯黑 1=25%点阵 2=50%棋盘 3=75% 4=纯白
# ---------------------------------------------------------------------
PAL_DEF = [
    ("NONE",         0x000000, 0),   # 0 = 透明（精灵/图标），背景里不使用
    # 天空
    ("SKY0",         0x2E6FD9, 0),
    ("SKY1",         0x4A8DE8, 0),
    ("SKY2",         0x6FAEF2, 0),
    ("SKY3",         0x9CCBF7, 1),
    ("SKY4",         0xC8E4FB, 2),
    # 太阳
    ("SUN_CORE",     0xFFF6C4, 4),
    ("SUN",          0xFFE066, 4),
    ("SUN_EDGE",     0xFFC93C, 3),
    ("SUN_GLOW",     0xFFE9A8, 2),
    # 云
    ("CLOUD",        0xFFFFFF, 4),
    ("CLOUD_SH",     0xDCEBFA, 3),
    # 远/中/近山丘
    ("HILL_FAR",     0x8FD0B0, 1),
    ("HILL_FAR_SH",  0x7CC0A4, 1),
    ("HILL_MID",     0x5FB37A, 2),
    ("HILL_MID_SH",  0x4EA06C, 1),
    ("HILL_NEAR",    0x3F9A5B, 2),
    # 草地与泥土
    ("GRASS",        0x6CC46A, 2),
    ("GRASS_LIGHT",  0x8EDB7E, 3),
    ("GRASS_DARK",   0x4BA557, 1),
    ("GRASS_DEEP",   0x2F7F45, 1),
    ("SOIL",         0x9A6B42, 2),
    ("SOIL_DARK",    0x7A5231, 1),
    # 野花
    ("FL_RED",       0xFF6B6B, 3),
    ("FL_YELLOW",    0xFFD93D, 4),
    ("FL_WHITE",     0xFFFFFF, 4),
    ("FL_PURPLE",    0xB28DFF, 3),
    # 花盆
    ("POT",          0xE0683C, 4),
    ("POT_LIGHT",    0xF28B5E, 4),
    ("POT_DARK",     0xB44E2A, 3),
    ("POT_RIM",      0xEE7C4E, 4),
    ("POT_SHADOW",   0x8E3A20, 4),
    ("POT_SOIL",     0x6B4428, 1),
    # 植物
    ("STEM",         0x3F9B4F, 4),
    ("STEM_DARK",    0x2C7A3C, 4),
    ("LEAF",         0x5CC264, 4),
    ("LEAF_LIGHT",   0x93DE83, 0),
    ("LEAF_DARK",    0x37904A, 0),
    ("LEAF_HI",      0xC9F2B0, 4),
    ("BUD",          0xFF8FB1, 3),
    ("BUD_LIGHT",    0xFFC2D6, 4),
    ("BUD_DARK",     0xD95E8A, 0),
    ("PETAL",        0xFF7BAC, 4),
    ("PETAL_LIGHT",  0xFFB5D2, 4),
    ("PETAL_DARK",   0xE0528C, 0),
    ("FCENTER",      0xFFD23F, 2),
    ("FCENTER_DARK", 0xF0A020, 0),
    ("SEED",         0xC89B5E, 3),
    ("SEED_DARK",    0x9C6F3A, 4),
    ("SEED_HI",      0xE8C48A, 4),
    # 表情
    ("EYE",          0x22223B, 0),
    ("EYE_HI",       0xFFFFFF, 4),
    ("MOUTH",        0x7A2E3A, 0),
    ("BLUSH",        0xFF9E9E, 3),
    ("TEAR",         0x6EC6FF, 3),
    # HUD
    ("HUD_BG",       0x1E2A44, 0),
    ("HUD_BG_HI",    0x2C3B5E, 0),
    ("HUD_BORDER",   0xC9D6F5, 4),
    ("TEXT",         0xFFFFFF, 4),
    ("TEXT_DIM",     0xAEBBE0, 3),
    ("GAUGE_WATER",  0x4FC3F7, 4),
    ("GAUGE_WATER_HI", 0x8FE0FF, 4),
    ("GAUGE_MOOD",   0xFF6F91, 4),
    ("GAUGE_MOOD_HI", 0xFFA3B8, 4),
    ("GAUGE_SLOT",   0x33415F, 1),
    ("BUBBLE_BG",    0xFFFFFF, 4),
    ("BUBBLE_BORDER", 0x2B3A5C, 4),
    ("METER_GREEN",  0x6EE06E, 4),
    ("METER_YELLOW", 0xFFE066, 4),
    ("METER_RED",    0xFF6B6B, 4),
    # 氛围生物与粒子
    ("BFLY_A",       0xFF9F1C, 3),
    ("BFLY_B",       0xFFE066, 4),
    ("BFLY_DARK",    0x5C3D2E, 4),
    ("HEART",        0xFF4D6D, 3),
    ("HEART_HI",     0xFFB3C1, 4),
    ("NOTE",         0x7B61FF, 3),
    ("NOTE_HI",      0xC3B5FF, 4),
    ("STAR",         0xFFD23F, 4),
    ("STAR_HI",      0xFFF3B0, 4),
    ("DROP",         0x4FC3F7, 3),
    ("DROP_HI",      0xB8E9FF, 4),
    ("SPARK",        0xFFF3B0, 4),
    ("ZZZ",          0x2B3A5C, 4),
    ("OUTLINE",      0x22223B, 0),
    ("SHADOW",       0x3E8A4E, 1),
]
PAL_NAMES = [p[0] for p in PAL_DEF]
PAL = {name: i for i, (name, _, _) in enumerate(PAL_DEF)}
PAL_RGB = np.array([[(c >> 16) & 255, (c >> 8) & 255, c & 255] for _, c, _ in PAL_DEF], np.uint8)
NIGHT_LV = np.array([lv for _, _, lv in PAL_DEF], np.uint8)
assert len(PAL_DEF) <= 256


def rgb565(c: int) -> int:
    r, g, b = (c >> 16) & 255, (c >> 8) & 255, c & 255
    return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)


# ---------------------------------------------------------------------
# 夜晚上色：等级 → 2×2 图案（锚定在资源自身坐标，避免动画时纹理游动）
# ---------------------------------------------------------------------
def night_pattern(level: int, x: int, y: int) -> int:
    """返回 1=黑 2=白。level: 0..4"""
    if level <= 0:
        return 1
    if level >= 4:
        return 2
    if level == 1:
        return 2 if (x % 2 == 0 and y % 2 == 0) else 1
    if level == 2:
        return 2 if ((x + y) % 2 == 0) else 1
    return 1 if (x % 2 == 1 and y % 2 == 1) else 2   # level 3


def to_night2bpp(idx: np.ndarray, halo: bool = True) -> np.ndarray:
    """8bpp 索引图 → 2bpp 值图（0 透明 / 1 黑 / 2 白）

    halo=True 时在轮廓外再烘焙一圈 1px 的黑色描边（1-bit 经典手法），
    让精灵在任何背景元素（山脊白线、星星）上都有一圈明确的黑色隔离带。
    """
    h, w = idx.shape
    out = np.zeros((h, w), np.uint8)
    lv = NIGHT_LV[idx]
    for y in range(h):
        for x in range(w):
            if idx[y, x] == 0:
                continue
            out[y, x] = night_pattern(int(lv[y, x]), x, y)
    if halo:
        opaque = idx > 0
        ring = dilate4(opaque) & ~opaque
        out[ring] = 1
    return out


def pack2bpp(v: np.ndarray) -> bytes:
    """2bpp 值图 → 每字节 4 像素（像素 i 占 bit(i%4)*2..+1）"""
    flat = v.reshape(-1)
    out = bytearray()
    for i in range(0, len(flat), 4):
        b = 0
        for k in range(4):
            if i + k < len(flat):
                b |= (int(flat[i + k]) & 3) << (k * 2)
        out.append(b)
    return bytes(out)


def pack1bpp(bits: np.ndarray) -> bytes:
    """布尔图 → 每字节 8 像素，bit7 为最左"""
    h, w = bits.shape
    out = bytearray()
    for y in range(h):
        for xb in range(0, w, 8):
            b = 0
            for k in range(8):
                if xb + k < w and bits[y, xb + k]:
                    b |= 0x80 >> k
            out.append(b)
    return bytes(out)


def rle_encode(idx: np.ndarray) -> bytes:
    """8bpp 行优先 RLE：(count 1..255, value) 序列，恰好覆盖 w*h 像素"""
    flat = idx.reshape(-1)
    out = bytearray()
    i, n = 0, len(flat)
    while i < n:
        v = int(flat[i])
        j = i + 1
        while j < n and int(flat[j]) == v and j - i < 255:
            j += 1
        out.append(j - i)
        out.append(v)
        i = j
    return bytes(out)


# ---------------------------------------------------------------------
# 画布与蒙版工具
# ---------------------------------------------------------------------
class Canvas:
    """8bpp 索引画布，0 = 透明"""

    def __init__(self, w: int, h: int):
        self.w, self.h = w, h
        self.a = np.zeros((h, w), np.uint8)

    def paint(self, mask: np.ndarray, fill: int, outline: int | None = None) -> None:
        if outline is not None:
            ring = dilate4(mask) & ~mask
            self.a[ring] = outline
        self.a[mask] = fill

    def px(self, x: int, y: int, c: int) -> None:
        if 0 <= x < self.w and 0 <= y < self.h:
            self.a[y, x] = c

    def rect(self, x: int, y: int, w: int, h: int, c: int) -> None:
        x0, y0 = max(0, x), max(0, y)
        x1, y1 = min(self.w, x + w), min(self.h, y + h)
        if x1 > x0 and y1 > y0:
            self.a[y0:y1, x0:x1] = c

    def from_ascii(self, rows: list[str], legend: dict[str, int], ox: int = 0, oy: int = 0) -> None:
        for y, row in enumerate(rows):
            for x, ch in enumerate(row):
                if ch in legend:
                    self.px(ox + x, oy + y, legend[ch])


def _mask(w: int, h: int, draw) -> np.ndarray:
    img = Image.new("L", (w, h), 0)
    draw(ImageDraw.Draw(img))
    return np.array(img) > 127


def m_rect(w, h, x, y, rw, rh):
    return _mask(w, h, lambda d: d.rectangle([x, y, x + rw - 1, y + rh - 1], fill=255))


def m_ellipse(w, h, cx, cy, rx, ry):
    return _mask(w, h, lambda d: d.ellipse([cx - rx, cy - ry, cx + rx, cy + ry], fill=255))


def m_poly(w, h, pts):
    return _mask(w, h, lambda d: d.polygon([(float(px), float(py)) for px, py in pts], fill=255))


def m_line(w, h, p0, p1, width=1):
    return _mask(w, h, lambda d: d.line([p0, p1], fill=255, width=width))


def m_polyline(w, h, pts, width=1):
    return _mask(w, h, lambda d: d.line([(float(x), float(y)) for x, y in pts], fill=255, width=width, joint="curve"))


def dilate4(m: np.ndarray) -> np.ndarray:
    out = m.copy()
    out[1:, :] |= m[:-1, :]
    out[:-1, :] |= m[1:, :]
    out[:, 1:] |= m[:, :-1]
    out[:, :-1] |= m[:, 1:]
    return out


def bez(p0, p1, p2, t):
    u = 1 - t
    return (u * u * p0[0] + 2 * u * t * p1[0] + t * t * p2[0],
            u * u * p0[1] + 2 * u * t * p1[1] + t * t * p2[1])


def point_at(pts, t):
    """沿折线按弧长比例取点"""
    seg = [math.dist(pts[i], pts[i + 1]) for i in range(len(pts) - 1)]
    total = sum(seg) or 1.0
    target = t * total
    acc = 0.0
    for i, s in enumerate(seg):
        if acc + s >= target:
            k = (target - acc) / s if s else 0.0
            return (pts[i][0] + (pts[i + 1][0] - pts[i][0]) * k,
                    pts[i][1] + (pts[i + 1][1] - pts[i][1]) * k)
        acc += s
    return pts[-1]


def lens_poly(cx, cy, length, width, ang_deg, n=14):
    """叶形/花瓣多边形：从 (cx,cy) 沿 ang 方向伸出 length，最大半宽 width/2"""
    a = math.radians(ang_deg)
    dx, dy = math.cos(a), math.sin(a)
    nx, ny = -dy, dx
    up, dn = [], []
    for i in range(n + 1):
        t = i / n
        hw = (width / 2.0) * (math.sin(math.pi * t) ** 0.7)
        px, py = cx + dx * length * t, cy + dy * length * t
        up.append((px + nx * hw, py + ny * hw))
        dn.append((px - nx * hw, py - ny * hw))
    return up + dn[::-1]


# ---------------------------------------------------------------------
# 植物精灵（48×48 逻辑像素）：花盆带表情，植物从盆土里长出来
# ---------------------------------------------------------------------
LEAN = {"center": 0, "left": -2, "right": 2, "blink": 0, "enter": 0, "droop1": 1, "droop2": 4, "droop3": 8,
        "dizzy": 1, "giggle": 0, "surprise": 0, "shy": -1}
DROP = {"center": 0, "left": 0, "right": 0, "blink": 0, "enter": -1, "droop1": 1, "droop2": 4, "droop3": 8,
        "dizzy": 0, "giggle": 0, "surprise": -1, "shy": 0}
DROOP = {"center": 0, "left": 0, "right": 0, "blink": 0, "enter": 0, "droop1": 1, "droop2": 2, "droop3": 3,
         "dizzy": 0, "giggle": 0, "surprise": 0, "shy": 0}


def draw_pot(cv: Canvas) -> None:
    w, h = cv.w, cv.h
    # 盆土（露出一条深色土面）
    cv.paint(m_ellipse(w, h, 24, 28, 11, 3), PAL["POT_SOIL"], outline=PAL["SOIL_DARK"])
    # 盆身：上宽下窄梯形
    body = m_poly(w, h, [(12, 32), (35, 32), (32, 47), (15, 47)])
    cv.paint(body, PAL["POT"], outline=PAL["POT_SHADOW"])
    for y in range(33, 47):
        k = (y - 32) / 15.0
        left = 12 + 3 * k
        right = 35 - 3 * k
        cv.px(int(round(left)) + 1, y, PAL["POT_LIGHT"])
        cv.px(int(round(left)) + 2, y, PAL["POT_LIGHT"])
        cv.px(int(round(right)) - 1, y, PAL["POT_DARK"])
        cv.px(int(round(right)) - 2, y, PAL["POT_DARK"])
    # 盆沿
    rim = m_rect(w, h, 10, 28, 28, 4)
    cv.paint(rim, PAL["POT_RIM"], outline=PAL["POT_SHADOW"])
    cv.rect(11, 28, 3, 3, PAL["POT_LIGHT"])
    cv.rect(34, 28, 3, 3, PAL["POT_DARK"])
    # 盆沿与盆身之间的暗线（夜晚映射为纯黑，保证两段在 1-bit 下仍可分辨）
    cv.rect(12, 31, 24, 1, PAL["OUTLINE"])


def draw_face(cv: Canvas, pose: str) -> None:
    E, HI, M, B, T = PAL["EYE"], PAL["EYE_HI"], PAL["MOUTH"], PAL["BLUSH"], PAL["TEAR"]

    def eye(x, y, w, h):
        cv.rect(x, y, w, h, E)

    if pose in ("center", "left", "right"):
        eye(19, 36, 2, 3); eye(27, 36, 2, 3)
        cv.px(19, 36, HI); cv.px(27, 36, HI)
        for x, y in [(21, 41), (22, 42), (23, 42), (24, 42), (25, 42), (26, 41)]:
            cv.px(x, y, M)
        cv.rect(16, 39, 2, 2, B); cv.rect(30, 39, 2, 2, B)
    elif pose == "blink":
        cv.rect(18, 37, 3, 1, E); cv.rect(27, 37, 3, 1, E)
        for x, y in [(21, 41), (22, 42), (23, 42), (24, 42), (25, 42), (26, 41)]:
            cv.px(x, y, M)
        cv.rect(16, 39, 2, 2, B); cv.rect(30, 39, 2, 2, B)
    elif pose == "enter":
        eye(18, 35, 3, 3); eye(27, 35, 3, 3)
        cv.px(18, 35, HI); cv.px(19, 35, HI); cv.px(18, 36, HI)
        cv.px(27, 35, HI); cv.px(28, 35, HI); cv.px(27, 36, HI)
        cv.rect(21, 40, 6, 3, M)
        cv.rect(22, 42, 4, 1, B)          # 小舌头
        cv.rect(15, 38, 3, 2, B); cv.rect(30, 38, 3, 2, B)
    elif pose == "droop1":
        eye(19, 37, 2, 2); eye(27, 37, 2, 2)
        cv.rect(22, 42, 4, 1, M)
    elif pose == "droop2":
        eye(19, 37, 2, 2); eye(27, 37, 2, 2)
        for x, y in [(21, 42), (22, 41), (23, 41), (24, 41), (25, 41), (26, 42)]:
            cv.px(x, y, M)
        cv.rect(31, 38, 2, 3, T); cv.px(31, 38, PAL["DROP_HI"])
    elif pose == "droop3":
        cv.rect(18, 38, 3, 1, E); cv.rect(27, 38, 3, 1, E)
        for x, y in [(21, 42), (22, 41), (23, 41), (24, 41), (25, 41), (26, 42)]:
            cv.px(x, y, M)
        cv.rect(15, 38, 2, 3, T); cv.px(15, 38, PAL["DROP_HI"])
        cv.rect(31, 38, 2, 3, T); cv.px(31, 38, PAL["DROP_HI"])
    elif pose == "dizzy":
        # 晕：空心眼（3×3 环）+ 波浪嘴 + 一滴汗
        for ox in (18, 26):
            cv.px(ox, 36, E); cv.px(ox + 1, 35, E); cv.px(ox + 2, 36, E)
            cv.px(ox, 37, E);                        cv.px(ox + 2, 37, E)
            cv.px(ox, 38, E); cv.px(ox + 1, 39, E); cv.px(ox + 2, 38, E)
        for i, x in enumerate(range(20, 28)):
            cv.px(x, 42 if (i % 2 == 0) else 41, M)   # 波浪嘴
        cv.rect(32, 35, 2, 3, T); cv.px(32, 35, PAL["DROP_HI"])
    elif pose == "giggle":
        # 笑：^ ^ 眼 + 张嘴笑 + 大腮红
        for ox in (18, 26):
            cv.px(ox + 1, 36, E); cv.px(ox, 37, E); cv.px(ox + 2, 37, E)
        cv.rect(21, 40, 6, 2, M); cv.rect(22, 42, 4, 1, M)
        cv.rect(15, 38, 3, 2, B); cv.rect(30, 38, 3, 2, B)
    elif pose == "surprise":
        # 惊：圆睁大眼 + 小圆嘴
        eye(18, 35, 3, 3); eye(27, 35, 3, 3)
        cv.px(18, 35, HI); cv.px(27, 35, HI)
        cv.rect(23, 40, 2, 3, M)
    elif pose == "shy":
        # 害羞：眼睛往旁边瞟 + 小嘴 + 大片腮红
        cv.rect(21, 37, 2, 2, E); cv.rect(29, 37, 2, 2, E)
        cv.px(23, 42, M); cv.px(24, 42, M)
        cv.rect(14, 39, 4, 2, B); cv.rect(30, 39, 4, 2, B)


def draw_seed(cv: Canvas, pose: str) -> None:
    w, h = cv.w, cv.h
    d = DROOP[pose]
    cy = 23 + (1 if d >= 1 else 0)
    seed = m_ellipse(w, h, 24, cy, 5, 4)
    cv.paint(seed, PAL["SEED"], outline=PAL["SEED_DARK"])
    if d == 0:
        cv.px(22, cy - 1, PAL["SEED_HI"]); cv.px(23, cy - 1, PAL["SEED_HI"])
        cv.px(22, cy - 2, PAL["SEED_HI"])
        # 微微冒头的一点点嫩绿希望芽尖（不喧宾夺主，让种子阶段更有生命感）
        cv.px(24, cy - 4, PAL["LEAF_LIGHT"])
    if pose == "enter":   # 破土：一根小芽尖
        cv.rect(24, cy - 6, 1, 3, PAL["STEM"])
        cv.px(23, cy - 6, PAL["LEAF_LIGHT"]); cv.px(25, cy - 6, PAL["LEAF_LIGHT"])
        cv.px(24, cy - 7, PAL["LEAF_HI"])
    if d >= 2:            # 干裂
        cv.px(24, cy - 1, PAL["OUTLINE"]); cv.px(25, cy, PAL["OUTLINE"]); cv.px(24, cy + 1, PAL["OUTLINE"])
    if d >= 3:            # 土块散落
        cv.px(18, 27, PAL["POT_SOIL"]); cv.px(30, 26, PAL["POT_SOIL"]); cv.px(33, 27, PAL["SOIL_DARK"])


def draw_plant(cv: Canvas, stage: int, pose: str) -> None:
    w, h = cv.w, cv.h
    if stage == 0:
        draw_seed(cv, pose)
        return
    d = DROOP[pose]
    lean = LEAN[pose]
    stretch = 1.06 if pose == "enter" else 1.0
    base_h = {1: 6, 2: 10, 3: 12, 4: 14}[stage] * stretch
    drop = {0: 0, 1: 1, 2: 3, 3: 6}[d]
    base = (24.0, 27.0)
    top = (24.0 + lean, 27.0 - base_h + drop)
    ctrl = (24.0 + lean * 0.25, 27.0 - base_h * 0.6 + drop * 0.25)
    pts = [bez(base, ctrl, top, t) for t in np.linspace(0, 1, 16)]

    # (茎上位置, 左右, 叶长, 叶宽, 上扬角度)
    if stage == 1:
        leaves = [(1.0, -1, 7, 4, 38), (1.0, 1, 7, 4, 38)]
    elif stage == 2:
        leaves = [(0.55, -1, 8, 4, 32), (0.6, 1, 8, 4, 32), (0.95, -1, 9, 5, 48), (0.95, 1, 9, 5, 48)]
    elif stage == 3:
        leaves = [(0.4, -1, 9, 5, 30), (0.45, 1, 9, 5, 30), (0.72, -1, 10, 5, 42), (0.77, 1, 10, 5, 42)]
    else:
        leaves = [(0.3, -1, 9, 5, 26), (0.35, 1, 9, 5, 26), (0.56, -1, 11, 6, 36), (0.6, 1, 11, 6, 36),
                  (0.8, -1, 9, 5, 50), (0.85, 1, 9, 5, 50)]
    stem_w = 2 if stage <= 2 else 3

    # 茎
    cv.paint(m_polyline(w, h, pts, width=stem_w), PAL["STEM"], outline=PAL["STEM_DARK"])

    # 叶
    for (t, side, L, Wd, up) in leaves:
        p = point_at(pts, t)
        ang = (-up if side > 0 else -180 + up) + (36 * d if side > 0 else -36 * d)
        L2 = L * (1.0 - 0.06 * d) * (1.05 if pose == "enter" else 1.0)
        poly = lens_poly(p[0], p[1], L2, Wd, ang)
        cv.paint(m_poly(w, h, poly), PAL["LEAF"], outline=PAL["LEAF_DARK"])
        # 中脉高光
        a = math.radians(ang)
        for k in (0.25, 0.4, 0.55, 0.7):
            cv.px(int(round(p[0] + math.cos(a) * L2 * k)), int(round(p[1] + math.sin(a) * L2 * k)),
                  PAL["LEAF_LIGHT"])

    tx, ty = top
    if stage == 2:   # 顶芽
        cv.paint(m_ellipse(w, h, tx, ty - 1, 2.0, 2.0), PAL["LEAF_LIGHT"], outline=PAL["LEAF_DARK"])
        cv.px(int(tx), int(ty) - 1, PAL["LEAF_HI"])
    elif stage == 3:  # 花苞
        cv.paint(m_ellipse(w, h, tx, ty - 4, 4.0, 5.4), PAL["BUD"], outline=PAL["BUD_DARK"])
        cv.rect(int(tx) - 2, int(ty) - 7, 1, 3, PAL["BUD_LIGHT"])
        cv.px(int(tx) - 1, int(ty) - 8, PAL["BUD_LIGHT"])
        cv.paint(m_poly(w, h, [(tx - 5, ty + 1), (tx - 1, ty - 3), (tx, ty), (tx, ty + 2)]),
                 PAL["LEAF"], outline=PAL["LEAF_DARK"])
        cv.paint(m_poly(w, h, [(tx + 5, ty + 1), (tx + 1, ty - 3), (tx, ty), (tx, ty + 2)]),
                 PAL["LEAF"], outline=PAL["LEAF_DARK"])
    elif stage == 4:  # 开花：饱满对称 6 瓣 + 层次花心 + 底部对称萼片（去除原右偏侧苞造成的孤瓣感）
        cx, cy = tx, ty - 3
        for k in range(6):
            ang = -90 + k * 60
            cv.paint(m_poly(w, h, lens_poly(cx, cy, 8.6, 5.6, ang)), PAL["PETAL"], outline=PAL["PETAL_DARK"])
        for k in range(6):
            ang = math.radians(-90 + k * 60)
            cv.px(int(round(cx + math.cos(ang) * 5.2)), int(round(cy + math.sin(ang) * 5.2)), PAL["PETAL_LIGHT"])
        cv.paint(m_ellipse(w, h, cx, cy, 3.6, 3.6), PAL["FCENTER"], outline=PAL["FCENTER_DARK"])
        cv.px(int(cx) - 1, int(cy) - 1, PAL["SUN_CORE"])
        cv.px(int(cx) + 1, int(cy) + 1, PAL["FCENTER_DARK"])


def make_sprite(stage: int, pose: str) -> np.ndarray:
    cv = Canvas(SPR_W, SPR_H)
    draw_pot(cv)
    draw_plant(cv, stage, pose)
    draw_face(cv, pose)
    return cv.a


# ---------------------------------------------------------------------
# 小资源：阶段图标 / 粒子 / HUD 图标 / 氛围生物（ASCII 手工像素画）
# ---------------------------------------------------------------------
def asset(rows: list[str], legend: dict[str, int]) -> np.ndarray:
    h, w = len(rows), max(len(r) for r in rows)
    a = np.zeros((h, w), np.uint8)
    for y, row in enumerate(rows):
        for x, ch in enumerate(row):
            if ch in legend:
                a[y, x] = legend[ch]
    return a


def make_stage_icon(stage: int) -> np.ndarray:
    """16×16 阶段图标：迷你花盆 + 各阶段植物"""
    cv = Canvas(16, 16)
    # 盆
    cv.paint(m_poly(16, 16, [(4, 11), (11, 11), (10, 15), (5, 15)]), PAL["POT"], outline=PAL["POT_SHADOW"])
    cv.paint(m_rect(16, 16, 3, 10, 10, 2), PAL["POT_RIM"], outline=PAL["POT_SHADOW"])
    cv.px(6, 13, PAL["EYE"]); cv.px(9, 13, PAL["EYE"])
    cv.px(7, 14, PAL["MOUTH"]); cv.px(8, 14, PAL["MOUTH"])
    if stage == 0:
        cv.paint(m_ellipse(16, 16, 7, 9, 2, 1.4), PAL["SEED"], outline=PAL["SEED_DARK"])
    elif stage == 1:
        cv.rect(7, 7, 1, 4, PAL["STEM"])
        cv.paint(m_poly(16, 16, [(7, 8), (4, 6), (5, 5), (7, 7)]), PAL["LEAF"], outline=PAL["LEAF_DARK"])
        cv.paint(m_poly(16, 16, [(8, 8), (11, 6), (10, 5), (8, 7)]), PAL["LEAF"], outline=PAL["LEAF_DARK"])
    elif stage == 2:
        cv.rect(7, 4, 1, 7, PAL["STEM"])
        for (y, s) in [(8, -1), (8, 1), (5, -1), (5, 1)]:
            cv.paint(m_poly(16, 16, lens_poly(7.5, y, 4, 2.6, -40 if s > 0 else -140)),
                     PAL["LEAF"], outline=PAL["LEAF_DARK"])
        cv.px(7, 3, PAL["LEAF_LIGHT"]); cv.px(8, 3, PAL["LEAF_LIGHT"])
    elif stage == 3:
        cv.rect(7, 5, 1, 6, PAL["STEM"])
        for (y, s) in [(9, -1), (9, 1), (7, -1), (7, 1)]:
            cv.paint(m_poly(16, 16, lens_poly(7.5, y, 4, 2.6, -40 if s > 0 else -140)),
                     PAL["LEAF"], outline=PAL["LEAF_DARK"])
        cv.paint(m_ellipse(16, 16, 7.5, 3, 2, 2.6), PAL["BUD"], outline=PAL["BUD_DARK"])
    else:
        cv.rect(7, 5, 1, 6, PAL["STEM"])
        for (y, s) in [(9, -1), (9, 1)]:
            cv.paint(m_poly(16, 16, lens_poly(7.5, y, 4, 2.6, -40 if s > 0 else -140)),
                     PAL["LEAF"], outline=PAL["LEAF_DARK"])
        for k in range(5):
            cv.paint(m_poly(16, 16, lens_poly(7.5, 4, 4, 3.2, -90 + k * 72)),
                     PAL["PETAL"], outline=PAL["PETAL_DARK"])
        cv.paint(m_ellipse(16, 16, 7.5, 4, 1.6, 1.6), PAL["FCENTER"], outline=PAL["FCENTER_DARK"])
    return cv.a


LEG = {}


def _legend():
    if not LEG:
        for k, v in PAL.items():
            LEG[k[0]] = v
        LEG.update({
            "o": PAL["OUTLINE"], "w": PAL["TEXT"], "h": PAL["HEART"], "H": PAL["HEART_HI"],
            "n": PAL["NOTE"], "N": PAL["NOTE_HI"], "s": PAL["STAR"], "S": PAL["STAR_HI"],
            "d": PAL["DROP"], "D": PAL["DROP_HI"], "l": PAL["LEAF"], "L": PAL["LEAF_LIGHT"],
            "k": PAL["LEAF_DARK"], "z": PAL["ZZZ"], "p": PAL["SPARK"], "t": PAL["TEAR"],
            "a": PAL["BFLY_A"], "b": PAL["BFLY_B"], "B": PAL["BFLY_DARK"],
            "c": PAL["CLOUD"], "C": PAL["CLOUD_SH"], "r": PAL["POT"], "R": PAL["POT_RIM"],
            "q": PAL["POT_SHADOW"], "e": PAL["EYE"], "m": PAL["MOUTH"],
            "g": PAL["GAUGE_WATER"], "G": PAL["GAUGE_WATER_HI"],
            "y": PAL["GAUGE_MOOD"], "Y": PAL["GAUGE_MOOD_HI"], "u": PAL["SUN"], "U": PAL["SUN_CORE"],
            "x": PAL["PETAL"], "X": PAL["PETAL_LIGHT"],
        })
    return LEG


PARTICLES = {
    "HEART": [
        ".hh.hh.",
        "hHhhhhh",
        "hhhhhhh",
        "hhhhhhh",
        ".hhhhh.",
        "..hhh..",
        "...h...",
    ],
    "NOTE": [
        "..nnnn.",
        "..n..n.",
        "..n..n.",
        "..n..n.",
        ".nn.nn.",
        "nnn.nnn",
        ".n...n.",
    ],
    "STAR": [
        "...s...",
        "..sSs..",
        "sssssss",
        ".ssSss.",
        "..sss..",
        ".ss.ss.",
        "s.....s",
    ],
    "TEAR": [
        "...t...",
        "..ttt..",
        ".tDttt.",
        ".tDttt.",
        ".ttttt.",
        "..ttt..",
        "...t...",
    ],
    "DROP": [
        "...d...",
        "..ddd..",
        ".dDddd.",
        ".dDddd.",
        ".ddddd.",
        "..ddd..",
        "...d...",
    ],
    "LEAF": [
        "....kk.",
        "..kllk.",
        ".klLllk",
        "kllLllk",
        "klllllk",
        ".kkkkk.",
        ".......",
    ],
    "ZZZ": [
        "zzzzzzz",
        "....zz.",
        "...zz..",
        "..zz...",
        ".zz....",
        "zz.....",
        "zzzzzzz",
    ],
    "SPARK": [
        "...p...",
        "...p...",
        "..ppp..",
        "ppppppp",
        "..ppp..",
        "...p...",
        "...p...",
    ],
    "PETAL": [
        "..xx..",
        ".xXXx.",
        "xXXxx.",
        "xXxxx.",
        ".xxx..",
        "..x...",
    ],
}

HUD_ICONS = {
    "DROP": [
        "..g..",
        ".gGg.",
        "gGGgg",
        "ggggg",
        "ggggg",
        ".ggg.",
    ],
    "HEART": [
        "yy.yy",
        "yYyyy",
        "yyyyy",
        ".yyy.",
        "..y..",
    ],
    "SUN": [
        "...u...",
        ".u.u.u.",
        "..UUU..",
        "uUuuuUu",
        "..uuu..",
        ".u.u.u.",
        "...u...",
    ],
    "MOON": [
        "..www..",
        ".www...",
        "www....",
        "www....",
        "www....",
        ".www..w",
        "..wwww.",
    ],
}


def make_cloud(w: int, h: int, seed: int) -> np.ndarray:
    """程序化云朵：几个椭圆并集 + 底部浅蓝阴影"""
    rng = np.random.default_rng(seed)
    cv = Canvas(w, h)
    mask = np.zeros((h, w), bool)
    n = 3 + (w // 10)
    for i in range(n):
        cx = int(w * (i + 0.5) / n + rng.integers(-1, 2))
        rx = int(w / (n * 1.25)) + 1
        ry = int(h * (0.32 + 0.22 * rng.random()))
        cy = int(h * 0.62 - ry * 0.35)
        mask |= m_ellipse(w, h, cx, cy, rx, ry)
    mask[h - 2:, :] = False
    mask[:, :1] = False
    mask[:, -1:] = False
    cv.a[mask] = PAL["CLOUD"]
    shade = mask & (np.arange(h)[:, None] >= h - 4)
    cv.a[shade] = PAL["CLOUD_SH"]
    return cv.a


BUTTERFLY = [
    [
        "aa...aa",
        "aaa.aaa",
        "aabaaab",
        ".aaBaa.",
        "..aBa..",
        "...B...",
    ],
    [
        "..aBa..",
        ".aaBaa.",
        "aabBab.",
        "..aBa..",
        "...B...",
        ".......",
    ],
]

FIREFLY = [
    [
        ".....",
        ".....",
        "..w..",
        ".....",
        ".....",
    ],
    [
        ".....",
        "..w..",
        ".www.",
        "..w..",
        ".....",
    ],
]

STAR_TWINKLE = [
    [
        "...",
        ".w.",
        "...",
    ],
    [
        ".w.",
        "www",
        ".w.",
    ],
]


# ---------------------------------------------------------------------
# 背景：白天 8bpp 160×120，夜晚 1bpp 160×120
# ---------------------------------------------------------------------
BAYER4 = np.array([[0, 8, 2, 10], [12, 4, 14, 6], [3, 11, 1, 9], [15, 7, 13, 5]], np.float32) / 16.0
SUN_X, SUN_Y = 132, 48   # 太阳/月亮放在 HUD 标签行下方，避免被右上角标签遮住


def _ridge(x: np.ndarray, base: float, terms) -> np.ndarray:
    y = np.full_like(x, base, dtype=np.float32)
    for amp, period, phase in terms:
        y += amp * np.sin(x / period + phase)
    return y


def make_bg_day() -> np.ndarray:
    W, H = SCR_W, SCR_H
    a = np.zeros((H, W), np.uint8)
    yy, xx = np.mgrid[0:H, 0:W]
    horizon = 86
    # ---- 天空：5 段色带，色带之间用 8 行有序抖动过渡（保持色块干净，不满屏噪点）----
    bands = [PAL["SKY0"], PAL["SKY1"], PAL["SKY2"], PAL["SKY3"], PAL["SKY4"]]
    edges = [20, 38, 56, 72]      # 4 条色带边界
    tz = 8                        # 过渡区高度（逻辑像素）
    lvl = np.zeros((H, W), np.float32)
    for i, b in enumerate(edges):
        start = b - tz / 2.0
        lvl = np.where(yy >= start + tz, float(i + 1), lvl)
        lvl = np.where((yy >= start) & (yy < start + tz), i + (yy - start) / tz, lvl)
    base = np.floor(lvl).astype(int)
    frac = lvl - base
    pick = np.clip(base + (BAYER4[yy & 3, xx & 3] < frac), 0, len(bands) - 1)
    for i, c in enumerate(bands):
        a[pick == i] = c
    # ---- 太阳：光晕（抖动）+ 光芒 + 圆盘 ----
    dist = np.hypot(xx - SUN_X, yy - SUN_Y)
    glow = (dist <= 17) & (BAYER4[yy & 3, xx & 3] < (1.0 - (dist - 8) / 10.0) * 0.75)
    a[glow] = PAL["SUN_GLOW"]
    for k in range(8):
        ang = math.radians(k * 45 + 22.5)
        for r in range(11, 15):
            px, py = int(round(SUN_X + math.cos(ang) * r)), int(round(SUN_Y + math.sin(ang) * r))
            if 0 <= px < W and 0 <= py < H:
                a[py, px] = PAL["SUN_EDGE"]
    a[dist <= 8.4] = PAL["SUN_EDGE"]
    a[dist <= 7.4] = PAL["SUN"]
    a[(dist <= 5.2) & (BAYER4[yy & 3, xx & 3] < 0.6)] = PAL["SUN_CORE"]
    # ---- 山丘三层 ----
    xs = np.arange(W, dtype=np.float32)
    far = _ridge(xs, 63.0, [(5.0, 22.0, 0.5), (3.0, 9.0, 2.0)])
    mid = _ridge(xs, 72.0, [(4.0, 30.0, 1.2), (2.5, 11.0, 0.0)])
    near = _ridge(xs, 82.0, [(2.0, 38.0, 0.7)])
    for ridge, col, sh, tex in (
        (far, PAL["HILL_FAR"], PAL["HILL_FAR_SH"], 1),
        (mid, PAL["HILL_MID"], PAL["HILL_MID_SH"], 2),
    ):
        m = yy >= ridge[None, :]
        a[m] = col
        # 山脊亮边 + 底部暗部 + 稀疏纹理点
        edge = (yy >= ridge[None, :]) & (yy < ridge[None, :] + 1)
        a[edge] = PAL["GRASS_LIGHT"] if col == PAL["HILL_MID"] else PAL["HILL_FAR_SH"]
        deep = (yy >= ridge[None, :] + 6) & m
        a[deep & ((xx + yy * tex) % 7 == 0)] = sh
        a[deep & ((xx * 3 + yy * 5) % 23 == 0)] = sh
    # ---- 草地 ----
    m = yy >= near[None, :]
    a[m] = PAL["GRASS"]
    a[(yy >= near[None, :]) & (yy < near[None, :] + 1)] = PAL["GRASS_LIGHT"]
    a[(yy >= near[None, :] + 5) & ((xx + yy * 2) % 6 == 0)] = PAL["GRASS_DARK"]
    # 草丛（单像素点 + 12 簇三叶小草芽，打破纯规则点阵的机械感）
    rng = np.random.default_rng(7)
    for _ in range(56):
        gx = int(rng.integers(0, W))
        gy = int(rng.integers(88, H - 1))
        a[gy, gx] = PAL["GRASS_LIGHT"]
        if gy + 1 < H:
            a[gy + 1, gx] = PAL["GRASS_DARK"]
    for _ in range(14):
        gx = int(rng.integers(3, W - 3))
        gy = int(rng.integers(85, H - 3))
        if 54 <= gx <= 106 and gy < 92:
            continue
        a[gy, gx - 1] = PAL["GRASS_LIGHT"]
        a[gy, gx + 1] = PAL["GRASS_LIGHT"]
        a[gy + 1, gx] = PAL["GRASS_DARK"]
        a[gy + 1, gx - 1] = PAL["GRASS_DARK"]
    # 野花（避开花盆正下方）
    for _ in range(16):
        fx = int(rng.integers(2, W - 2))
        fy = int(rng.integers(88, H - 2))
        if 48 <= fx <= 112 and fy < 96:
            continue
        col = [PAL["FL_RED"], PAL["FL_YELLOW"], PAL["FL_WHITE"], PAL["FL_PURPLE"]][int(rng.integers(0, 4))]
        a[fy, fx] = col
        a[fy, fx + 1] = col
        a[fy + 1, fx] = col
        a[fy + 1, fx + 1] = col
        a[fy + 2, fx] = PAL["GRASS_DEEP"]
    return a


def make_bg_night() -> np.ndarray:
    """夜晚 1-bit 背景：黑天 + 星星 + 月亮；山丘为黑色剪影 + 山脊白线 + 脊线下的稀疏月光点阵"""
    W, H = SCR_W, SCR_H
    b = np.zeros((H, W), bool)
    yy, xx = np.mgrid[0:H, 0:W]
    rng = np.random.default_rng(11)
    # 星星（避开 HUD 与月亮）
    for _ in range(64):
        sx = int(rng.integers(0, W))
        sy = int(rng.integers(24, 72))
        if math.hypot(sx - SUN_X, sy - SUN_Y) < 16:
            continue
        if 48 <= sx <= 112 and 36 <= sy <= 74:      # 植物所在区域留空，保证精灵轮廓干净
            continue
        b[sy, sx] = True
    # 月亮：诗意弯月（外圆减去偏心内圆，彻底告别原先三黑点拼成惊讶小脸的违和感）+ 稀疏月晕
    dist = np.hypot(xx - SUN_X, yy - SUN_Y)
    cut = np.hypot(xx - (SUN_X + 3.6), yy - (SUN_Y - 2.4))
    halo = (dist > 8.8) & (dist <= 13.0) & ((xx % 2 == 0) & (yy % 2 == 0))
    b[halo] = True
    b[(dist <= 8.2) & (cut > 6.6)] = True
    # 弯月旁点缀一颗小伴星
    if 0 <= SUN_X + 6 < W and 0 <= SUN_Y - 4 < H:
        b[SUN_Y - 4, SUN_X + 6] = True
    # 山丘剪影
    xs = np.arange(W, dtype=np.float32)
    far = _ridge(xs, 63.0, [(5.0, 22.0, 0.5), (3.0, 9.0, 2.0)])
    mid = _ridge(xs, 72.0, [(4.0, 30.0, 1.2), (2.5, 11.0, 0.0)])
    near = _ridge(xs, 82.0, [(2.0, 38.0, 0.7)])
    mf = yy >= far[None, :]
    mm = yy >= mid[None, :]
    mn = yy >= near[None, :]
    b[mf] = False
    b[mm] = False
    b[mn] = False
    # 植物所在的竖条（x 50..112）不画山脊白线与点阵：夜里植物是主角，背景给它留一块纯黑
    clear = (xx >= 50) & (xx <= 112)
    # 山脊白线
    for ridge in (far, mid, near):
        b[(yy >= ridge[None, :]) & (yy < ridge[None, :] + 1) & ~clear] = True
    # 脊线下方 2 行：远山 25%，中山 12.5%（月光打在山脊上）
    dyf = yy - far[None, :]
    b[(dyf >= 1) & (dyf < 3) & mf & ((xx % 2 == 0) & (yy % 2 == 0)) & ~clear] = True
    dym = yy - mid[None, :]
    b[(dym >= 1) & (dym < 3) & mm & ((xx % 4 == 0) & (yy % 4 == 2)) & ~clear] = True
    # 草尖（白色 1×2）
    rng2 = np.random.default_rng(5)
    for _ in range(46):
        gx = int(rng2.integers(0, W))
        gy = int(rng2.integers(88, H - 2))
        b[gy, gx] = True
        b[gy + 1, gx] = True
    return b


# ---------------------------------------------------------------------
# 头文件输出
# ---------------------------------------------------------------------
def _fmt_bytes(data: bytes, per_line: int = 16) -> str:
    lines = []
    for i in range(0, len(data), per_line):
        lines.append("  " + ", ".join(f"0x{b:02X}" for b in data[i:i + per_line]) + ",")
    return "\n".join(lines)


def write_palette_header() -> None:
    out = ["// 本文件由 tools/art_world.py 自动生成，请勿手改。",
           "// 白天调色板（RGB565）与夜晚上色等级（0 黑 / 1 25% / 2 50% / 3 75% / 4 白）。",
           "#ifndef ART_PALETTE_H", "#define ART_PALETTE_H", "", "#include <Arduino.h>", "",
           f"static const uint8_t ART_PAL_COUNT = {len(PAL_DEF)};", "",
           "// 颜色名 → 调色板下标（固件 UI 代码统一用这些名字，不写魔法数字）",
           "enum ArtColor : uint8_t {"]
    for i, (name, _, _) in enumerate(PAL_DEF):
        out.append(f"  PAL_{name} = {i},")
    out += ["};", "",
            "static const uint16_t ART_PAL[ART_PAL_COUNT] PROGMEM = {"]
    out.append("  " + ", ".join(f"0x{rgb565(c):04X}" for _, c, _ in PAL_DEF))
    out += ["};", "",
            "static const uint8_t ART_NIGHT_LEVEL[ART_PAL_COUNT] PROGMEM = {"]
    out.append("  " + ", ".join(str(lv) for _, _, lv in PAL_DEF))
    out += ["};", "", "#endif // ART_PALETTE_H", ""]
    (OUT_HEADER / "art_palette.h").write_text("\n".join(out), encoding="utf-8")


def write_bg_header(day: np.ndarray, night: np.ndarray) -> None:
    out = ["// 本文件由 tools/art_world.py 自动生成，请勿手改。",
           "// 逻辑画布 160×120（屏幕 2×）。白天 8bpp 调色板索引；夜晚 1bpp（bit7 最左，1=白）。",
           "#ifndef ART_BG_H", "#define ART_BG_H", "", "#include <Arduino.h>", "",
           f"#define ART_BG_W {SCR_W}", f"#define ART_BG_H {SCR_H}", "",
           f"static const uint8_t ART_BG_DAY[{SCR_W * SCR_H}] PROGMEM = {{",
           _fmt_bytes(day.reshape(-1).tobytes()), "};", "",
           f"static const uint8_t ART_BG_NIGHT[{(SCR_W // 8) * SCR_H}] PROGMEM = {{",
           _fmt_bytes(pack1bpp(night)), "};", "", "#endif // ART_BG_H", ""]
    (OUT_HEADER / "art_bg.h").write_text("\n".join(out), encoding="utf-8")


def write_sprite_header(sprites: dict) -> tuple[int, int]:
    """sprites[(stage,pose)] = 8bpp 数组。输出白天 RLE + 夜晚 2bpp。"""
    rle_all = bytearray()
    meta = []
    night_all = bytearray()
    for st in range(STAGES):
        for pose in FRAMES:
            a = sprites[(st, pose)]
            enc = rle_encode(a)
            meta.append((len(rle_all), len(enc)))
            rle_all += enc
            night_all += pack2bpp(to_night2bpp(a))
    out = ["// 本文件由 tools/art_world.py 自动生成，请勿手改。",
           "// 植物主精灵：5 阶段 × 8 帧，逻辑 48×48（屏幕 96×96）。",
           "//   帧序：0 中心 1 左摇 2 右摇 3 眨眼 4 升级入场 5 耷拉1 6 耷拉2 7 枯萎3",
           "//   白天：8bpp 调色板索引，行优先 RLE（(count, value) 序列，count 1..255）",
           "//   夜晚：2bpp，每字节 4 像素（像素 i 占 bit(i%4)*2..+1），0 透明 / 1 黑 / 2 白",
           "#ifndef ART_SPRITES_H", "#define ART_SPRITES_H", "", "#include <Arduino.h>", "",
           f"#define ART_SPRITE_W {SPR_W}", f"#define ART_SPRITE_H {SPR_H}",
           f"#define ART_SPRITE_STAGES {STAGES}", f"#define ART_SPRITE_FRAMES {len(FRAMES)}", "",
           "struct ArtSpriteMeta { uint32_t offset; uint16_t len; };", "",
           f"static const ArtSpriteMeta ART_SPRITE_META[{STAGES * len(FRAMES)}] PROGMEM = {{"]
    for off, ln in meta:
        out.append(f"  {{ {off}, {ln} }},")
    out += ["};", "", f"static const uint8_t ART_SPRITE_DAY[{len(rle_all)}] PROGMEM = {{",
            _fmt_bytes(bytes(rle_all)), "};", "",
            f"static const uint8_t ART_SPRITE_NIGHT[{len(night_all)}] PROGMEM = {{",
            _fmt_bytes(bytes(night_all)), "};", "", "#endif // ART_SPRITES_H", ""]
    (OUT_HEADER / "art_sprites.h").write_text("\n".join(out), encoding="utf-8")
    return len(rle_all), len(night_all)


def write_icons_header(assets: list[tuple[str, np.ndarray, np.ndarray | None]]) -> None:
    """assets: [(名字, 白天 8bpp, 夜晚 2bpp 或 None→由白天自动转换)]"""
    out = ["// 本文件由 tools/art_world.py 自动生成，请勿手改。",
           "// 小资源（阶段图标 / 粒子 / HUD 图标 / 氛围生物）：白天 8bpp，夜晚 2bpp（0 透明 / 1 黑 / 2 白）。",
           "#ifndef ART_ICONS_H", "#define ART_ICONS_H", "", "#include <Arduino.h>", "",
           "struct ArtAsset { const uint8_t *day; const uint8_t *night; uint8_t w; uint8_t h; };", ""]
    decls = []
    for name, day, night in assets:
        if night is None:
            night = to_night2bpp(day)
        h, w = day.shape
        decls.append((name, w, h, day.reshape(-1).tobytes(), pack2bpp(night)))
        out.append(f"static const uint8_t ART_{name}_DAY[{w * h}] PROGMEM = {{")
        out.append(_fmt_bytes(day.reshape(-1).tobytes()))
        out.append("};")
        out.append(f"static const uint8_t ART_{name}_NIGHT[{(w * h + 3) // 4}] PROGMEM = {{")
        out.append(_fmt_bytes(pack2bpp(night)))
        out.append("};")
        out.append("")
    out.append("static const ArtAsset ART_ASSETS[] PROGMEM = {")
    for name, w, h, _, _ in decls:
        out.append(f"  {{ ART_{name}_DAY, ART_{name}_NIGHT, {w}, {h} }},")
    out += ["};", "", "#endif // ART_ICONS_H", ""]
    (OUT_HEADER / "art_icons.h").write_text("\n".join(out), encoding="utf-8")

    # 资源下标枚举单独放一个头文件：场景代码（.ino）只需要枚举，不需要数组本体
    ids = ["// 本文件由 tools/art_world.py 自动生成，请勿手改。",
           "// 小资源下标（与 art_icons.h 的 ART_ASSETS 顺序一致）",
           "#ifndef ART_IDS_H", "#define ART_IDS_H", "", "#include <Arduino.h>", "",
           "enum ArtAssetId : uint8_t {"]
    for i, (name, _, _, _, _) in enumerate(decls):
        ids.append(f"  ASSET_{name} = {i},")
    ids += ["};", "", f"static const uint8_t ART_ASSET_COUNT = {len(decls)};", "", "#endif // ART_IDS_H", ""]
    (OUT_HEADER / "art_ids.h").write_text("\n".join(ids), encoding="utf-8")


# ---------------------------------------------------------------------
# 预览图
# ---------------------------------------------------------------------
def idx_to_rgb(a: np.ndarray, bg=(0, 0, 0)) -> np.ndarray:
    rgb = PAL_RGB[a]
    mask = a == 0
    rgb[mask] = np.array(bg, np.uint8)
    return rgb


def night_to_rgb(v: np.ndarray, bg=(0, 0, 0)) -> np.ndarray:
    rgb = np.zeros(v.shape + (3,), np.uint8)
    rgb[v == 1] = (0, 0, 0)
    rgb[v == 2] = (255, 255, 255)
    rgb[v == 0] = bg
    return rgb


def save_png(rgb: np.ndarray, path: Path, scale: int = 1) -> None:
    img = Image.fromarray(rgb, "RGB")
    if scale != 1:
        img = img.resize((rgb.shape[1] * scale, rgb.shape[0] * scale), Image.NEAREST)
    path.parent.mkdir(parents=True, exist_ok=True)
    img.save(path)


def build_all() -> dict:
    sprites = {(st, pose): make_sprite(st, pose) for st in range(STAGES) for pose in FRAMES}
    bg_day = make_bg_day()
    bg_night = make_bg_night()

    leg = _legend()
    assets: list[tuple[str, np.ndarray, np.ndarray | None]] = []
    for st in range(STAGES):
        assets.append((f"STAGE{st}", make_stage_icon(st), None))
    for name, rows in PARTICLES.items():
        assets.append((f"FX_{name}", asset(rows, leg), None))
    for name, rows in HUD_ICONS.items():
        assets.append((f"HUD_{name}", asset(rows, leg), None))
    for i, (cw, ch) in enumerate([(30, 12), (20, 9), (14, 7)]):
        assets.append((f"CLOUD{i}", make_cloud(cw, ch, seed=3 + i), None))
    for i, rows in enumerate(BUTTERFLY):
        assets.append((f"BFLY{i}", asset(rows, leg), None))
    for i, rows in enumerate(FIREFLY):
        a = asset(rows, leg)
        assets.append((f"FIREFLY{i}", a, to_night2bpp(a)))
    for i, rows in enumerate(STAR_TWINKLE):
        a = asset(rows, leg)
        assets.append((f"STAR{i}", a, to_night2bpp(a)))

    # ---- 头文件 ----
    OUT_HEADER.mkdir(parents=True, exist_ok=True)
    write_palette_header()
    write_bg_header(bg_day, bg_night)
    day_bytes, night_bytes = write_sprite_header(sprites)
    write_icons_header(assets)

    # ---- 预览 ----
    OUT_PREVIEW.mkdir(parents=True, exist_ok=True)
    # 白天联系表：5 行 × 8 列，底色用草地绿便于看清透明区域
    for mode in ("day", "night"):
        sheet = np.zeros((STAGES * SPR_H, len(FRAMES) * SPR_W, 3), np.uint8)
        for st in range(STAGES):
            for fi, pose in enumerate(FRAMES):
                a = sprites[(st, pose)]
                if mode == "day":
                    tile = idx_to_rgb(a, bg=(108, 196, 106))
                else:
                    tile = night_to_rgb(to_night2bpp(a), bg=(0, 0, 0))
                sheet[st * SPR_H:(st + 1) * SPR_H, fi * SPR_W:(fi + 1) * SPR_W] = tile
        save_png(sheet, OUT_PREVIEW / f"sprites_{mode}.png", scale=2)
    # 背景预览
    save_png(idx_to_rgb(bg_day), OUT_PREVIEW / "bg_day.png", scale=4)
    nb = np.zeros((SCR_H, SCR_W, 3), np.uint8)
    nb[bg_night] = (255, 255, 255)
    save_png(nb, OUT_PREVIEW / "bg_night.png", scale=4)
    # 小资源联系表
    cols = 8
    rows_n = (len(assets) + cols - 1) // cols
    cell = 34
    for mode in ("day", "night"):
        sheet = np.zeros((rows_n * cell, cols * cell, 3), np.uint8)
        for i, (name, day, night) in enumerate(assets):
            if night is None:
                night = to_night2bpp(day)
            h, w = day.shape
            oy, ox = (i // cols) * cell + (cell - h) // 2, (i % cols) * cell + (cell - w) // 2
            if mode == "day":
                tile = idx_to_rgb(day, bg=(108, 196, 106))
            else:
                tile = night_to_rgb(night, bg=(0, 0, 0))
            sheet[oy:oy + h, ox:ox + w] = tile
        save_png(sheet, OUT_PREVIEW / f"assets_{mode}.png", scale=4)

    stats = {
        "pal": len(PAL_DEF),
        "bg_day": SCR_W * SCR_H,
        "bg_night": (SCR_W // 8) * SCR_H,
        "sprite_day_rle": day_bytes,
        "sprite_night": night_bytes,
        "assets": len(assets),
    }
    return stats


if __name__ == "__main__":
    s = build_all()
    print("调色板颜色数:", s["pal"])
    print("白天背景 8bpp:", s["bg_day"], "B  夜晚背景 1bpp:", s["bg_night"], "B")
    print("白天精灵 RLE:", s["sprite_day_rle"], "B  夜晚精灵 2bpp:", s["sprite_night"], "B")
    print("小资源数:", s["assets"])
    print("Flash 美术合计约:", s["bg_day"] + s["bg_night"] + s["sprite_day_rle"] + s["sprite_night"], "B")
