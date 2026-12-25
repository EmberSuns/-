#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
art_preview.py —— 整屏合成预览（离线模拟设备渲染结果）
=====================================================================
设备屏幕无法截图，所以用本脚本按固件同样的布局与绘制顺序，在 PC 上合成 320×240 整屏图，
用于审美自查与「界面布局示意」交付。

绘制顺序与 firmware/EmotionPlant/renderer.cpp 的 chunk 合成顺序一致：
  背景 → 氛围（云/蝴蝶/星星/萤火虫）→ 地面阴影 → 植物精灵 → 粒子 → HUD → 标签 → 气泡 → 文字

用法：  .venv/bin/python tools/art_preview.py
产物：  assets/art/mockup_day.png / mockup_night.png / mockup_transition.png
        assets/art/mockup_<场景>.png（各成长阶段、聆听、负面、升级、睡眠等）
"""
from __future__ import annotations

import math
import re
import sys
from pathlib import Path

import numpy as np
from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parent))
import art_world as A  # noqa: E402

ROOT = A.ROOT
OUT = ROOT / "assets" / "art"
GEN = ROOT / "firmware" / "EmotionPlant" / "generated"

W, H = A.SCR_W, A.SCR_H
PLANT_X, PLANT_Y = 56, 40          # 植物精灵左上角（逻辑坐标）
SHADOW_Y = 87                      # 盆底所在行

# ---------------- 字体（直接解析固件里生成的头文件，保证预览与设备一致） ----------------
def _parse_zh() -> dict[int, list[int]]:
    txt = (GEN / "zh_font.h").read_text(encoding="utf-8")
    glyphs = {}
    for m in re.finditer(r"\{\s*0x([0-9A-Fa-f]{4})\s*,\s*\{([^}]*)\}\s*\}", txt):
        cp = int(m.group(1), 16)
        rows = [int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{4})", m.group(2))]
        if len(rows) == 16:
            glyphs[cp] = rows
    return glyphs


def _parse_ascii() -> dict[int, list[int]]:
    txt = (GEN / "font5x7.h").read_text(encoding="utf-8")
    txt = re.sub(r"//[^\n]*", "", txt)          # 去掉行注释，避免把注释里的 0x20 当成字模数据
    body = txt[txt.index("FONT5X7_DATA"):]
    body = body[body.index("{"):]
    vals = [int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{2})", body)]
    cols = [vals[i:i + 5] for i in range(0, len(vals), 5)]
    return {0x20 + i: c for i, c in enumerate(cols[:95])}


ZH = _parse_zh()
ASCII = _parse_ascii()
ZH_MISSING = set()


def utf8_iter(s: str):
    b = s.encode("utf-8")
    i = 0
    while i < len(b):
        c = b[i]
        if c < 0x80:
            yield c, 1
            i += 1
        elif c < 0xE0:
            yield ((c & 0x1F) << 6) | (b[i + 1] & 0x3F), 2
            i += 2
        elif c < 0xF0:
            yield ((c & 0x0F) << 12) | ((b[i + 1] & 0x3F) << 6) | (b[i + 2] & 0x3F), 3
            i += 3
        else:
            yield 0xFFFD, 4
            i += 4


# ---------------- 逻辑画布：同时维护白天索引图与夜晚 1-bit 图 ----------------
class Screen:
    def __init__(self, day_bg: np.ndarray, night_bg: np.ndarray):
        self.day = day_bg.copy()
        self.night = np.where(night_bg, 2, 1).astype(np.uint8)   # 1 黑 / 2 白
        self.sprites = {}
        self.assets = {}

    # ---- 基本图元（逻辑坐标）----
    def rect(self, x, y, w, h, idx):
        x0, y0 = max(0, x), max(0, y)
        x1, y1 = min(W, x + w), min(H, y + h)
        if x1 <= x0 or y1 <= y0:
            return
        self.day[y0:y1, x0:x1] = idx
        lv = int(A.NIGHT_LV[idx])
        yy, xx = np.mgrid[y0:y1, x0:x1]
        if lv <= 0:
            v = 1
        elif lv >= 4:
            v = 2
        elif lv == 1:
            v = np.where((xx % 2 == 0) & (yy % 2 == 0), 2, 1)
        elif lv == 2:
            v = np.where((xx + yy) % 2 == 0, 2, 1)
        else:
            v = np.where((xx % 2 == 1) & (yy % 2 == 1), 1, 2)
        self.night[y0:y1, x0:x1] = v

    def dither_rect(self, x, y, w, h, idx, level):
        """level: 0..16 的 Bayer4 阈值比例（16 = 实心）"""
        x0, y0 = max(0, x), max(0, y)
        x1, y1 = min(W, x + w), min(H, y + h)
        if x1 <= x0 or y1 <= y0:
            return
        yy, xx = np.mgrid[y0:y1, x0:x1]
        on = (A.BAYER4[yy & 3, xx & 3] * 16) < level
        lv = int(A.NIGHT_LV[idx])
        self.day[y0:y1, x0:x1][on] = idx
        if lv <= 0:
            v = np.ones_like(xx, np.uint8)
        elif lv >= 4:
            v = np.full(xx.shape, 2, np.uint8)
        elif lv == 1:
            v = np.where((xx % 2 == 0) & (yy % 2 == 0), 2, 1)
        elif lv == 2:
            v = np.where((xx + yy) % 2 == 0, 2, 1).astype(np.uint8)
        else:
            v = np.where((xx % 2 == 1) & (yy % 2 == 1), 1, 2).astype(np.uint8)
        self.night[y0:y1, x0:x1][on] = v[on]

    def pill(self, x, y, w, h, fill, border, hi=None):
        self.rect(x + 1, y, w - 2, h, border)
        self.rect(x, y + 1, w, h - 2, border)
        self.rect(x + 1, y + 1, w - 2, h - 2, fill)
        if hi is not None:
            self.rect(x + 2, y + 1, w - 4, 1, hi)

    def blit(self, day_a: np.ndarray, night_v: np.ndarray, x, y):
        h, w = day_a.shape
        x0, y0 = max(0, x), max(0, y)
        x1, y1 = min(W, x + w), min(H, y + h)
        if x1 <= x0 or y1 <= y0:
            return
        sa = day_a[y0 - y:y1 - y, x0 - x:x1 - x]
        sn = night_v[y0 - y:y1 - y, x0 - x:x1 - x]
        d = self.day[y0:y1, x0:x1]
        n = self.night[y0:y1, x0:x1]
        m = sa > 0
        d[m] = sa[m]
        m2 = sn > 0
        n[m2] = sn[m2]

    def sprite(self, stage, frame, x, y):
        key = (stage, frame)
        if key not in self.sprites:
            a = A.make_sprite(stage, A.FRAMES[frame])
            self.sprites[key] = (a, A.to_night2bpp(a))
        a, n = self.sprites[key]
        self.blit(a, n, x, y)

    def sprite_motion(self, stage, frame, x, y, shear=0, rot180=False):
        """与固件 rSprite(stage,frame,lx,ly,shear,rot180) 完全一致的逐行剪切绘制：
        盆沿（源行 27）以上按行线性横移，盆身不动；rot180 时源行/源列都反向映射。"""
        key = (stage, frame)
        if key not in self.sprites:
            a = A.make_sprite(stage, A.FRAMES[frame])
            self.sprites[key] = (a, A.to_night2bpp(a))
        a, n = self.sprites[key]
        h, w = a.shape
        SHEAR_ROW = 27
        for sy in range(h):
            dy = (h - 1 - sy) if rot180 else sy
            off = 0
            if shear and sy < SHEAR_ROW:
                off = (shear * (SHEAR_ROW - sy)) // SHEAR_ROW
                if rot180:
                    off = -off
            cols = slice(None, None, -1) if rot180 else slice(None)
            self.blit(a[sy:sy + 1, cols], n[sy:sy + 1, cols], x + off, y + dy)

    @staticmethod
    def night_from_day(dv, X, Y):
        """白天调色板索引 → 夜晚 1-bit 值（1 黑 / 2 白），抖动相位对齐屏幕坐标"""
        lv = int(A.NIGHT_LV[dv])
        if lv <= 0:
            return 1
        if lv >= 4:
            return 2
        if lv == 1:
            return 2 if (X % 2 == 0 and Y % 2 == 0) else 1
        if lv == 2:
            return 2 if (X + Y) % 2 == 0 else 1
        return 1 if (X % 2 == 1 and Y % 2 == 1) else 2

    def blit_px(self, dv, nv, X, Y):
        """单像素写入（0 = 透明），与 blit() 的掩码规则一致"""
        if 0 <= X < W and 0 <= Y < H:
            if dv > 0:
                self.day[Y, X] = dv
            if nv > 0:
                self.night[Y, X] = nv

    def sprite_rot(self, stage, frame, x, y, deg, shear=0):
        """与固件 rSpriteRot() 完全一致的旋转绘制：
        逆向映射（目标像素 → 反算源像素）、绕盆底中心 (24,47) 旋转、硬边无抗锯齿、
        剪切在源空间施加（盆沿 27 行以上线性横移）。deg 正 = 顺时针。"""
        key = (stage, frame)
        if key not in self.sprites:
            a = A.make_sprite(stage, A.FRAMES[frame])
            self.sprites[key] = (a, A.to_night2bpp(a))
        a, n = self.sprites[key]
        h, w = a.shape
        SHEAR_ROW = 27
        px, py = x + 24, y + 47            # 旋转支点：盆底中心
        rad = math.radians(deg)
        c, s = math.cos(rad), math.sin(rad)
        # 四角旋转后的包围盒（与固件 rSpriteRotBounds 一致，再各外扩 1px）
        xs, ys = [], []
        for (cu, cv) in [(0, 0), (w, 0), (0, h), (w, h)]:
            u, v = cu - 24.0, cv - 47.0
            xs.append(px + u * c - v * s)
            ys.append(py + u * s + v * c)
        x0 = max(0, int(math.floor(min(xs))) - 1)
        y0 = max(0, int(math.floor(min(ys))) - 1)
        x1 = min(W - 1, int(math.ceil(max(xs))) + 1)
        y1 = min(H - 1, int(math.ceil(max(ys))) + 1)
        for Y in range(y0, y1 + 1):
            dy = Y - py
            u = (x0 - px) * c + dy * s + 24.0      # 该行起点的源坐标
            v = -(x0 - px) * s + dy * c + 47.0
            for X in range(x0, x1 + 1):
                sy = int(math.floor(v + 0.5))
                sx = int(math.floor(u + 0.5))
                if 0 <= sx < w and 0 <= sy < h:
                    sxx = sx
                    if shear and sy < SHEAR_ROW:   # 源空间剪切
                        sxx = sx + (shear * (SHEAR_ROW - sy)) // SHEAR_ROW
                    if 0 <= sxx < w:
                        dv = a[sy, sxx]
                        if dv:
                            # 夜晚不走预烘焙 2bpp：按「白天索引 + 屏幕对齐抖动」现算，与固件一致
                            self.blit_px(dv, self.night_from_day(dv, X, Y), X, Y)
                u += c
                v -= s

    def asset(self, name, x, y, flip=False):
        if name not in self.assets:
            self.assets[name] = build_assets()[name]
        a, n = self.assets[name]
        if flip:
            a, n = a[:, ::-1], n[:, ::-1]
        self.blit(a, n, x, y)

    # ---- 合成输出 ----
    def to_rgb(self, mode: str, dissolve: float | None = None) -> np.ndarray:
        """mode: 'day' | 'night'；dissolve: 0..1 过渡进度（1 = 完全夜晚），None = 纯模式"""
        day_rgb = A.PAL_RGB[self.day]
        night_rgb = np.zeros((H, W, 3), np.uint8)
        night_rgb[self.night == 2] = (255, 255, 255)
        if dissolve is None:
            return day_rgb if mode == "day" else night_rgb
        yy, xx = np.mgrid[0:H, 0:W]
        thr = A.BAYER4[yy & 3, xx & 3]
        use_night = thr < dissolve
        out = np.where(use_night[..., None], night_rgb, day_rgb)
        return out.astype(np.uint8)


_ASSETS = None


def build_assets() -> dict:
    """与 art_world.build_all() 完全相同的资源表（按名字索引）"""
    global _ASSETS
    if _ASSETS is not None:
        return _ASSETS
    leg = A._legend()
    out = {}
    for st in range(A.STAGES):
        out[f"STAGE{st}"] = A.make_stage_icon(st)
    for name, rows in A.PARTICLES.items():
        out[f"FX_{name}"] = A.asset(rows, leg)
    for name, rows in A.HUD_ICONS.items():
        out[f"HUD_{name}"] = A.asset(rows, leg)
    for i, (cw, ch) in enumerate([(30, 12), (20, 9), (14, 7)]):
        out[f"CLOUD{i}"] = A.make_cloud(cw, ch, seed=3 + i)
    for i, rows in enumerate(A.BUTTERFLY):
        out[f"BFLY{i}"] = A.asset(rows, leg)
    for i, rows in enumerate(A.FIREFLY):
        out[f"FIREFLY{i}"] = A.asset(rows, leg)
    for i, rows in enumerate(A.STAR_TWINKLE):
        out[f"STAR{i}"] = A.asset(rows, leg)
    _ASSETS = {k: (v, A.to_night2bpp(v)) for k, v in out.items()}
    return _ASSETS


# ---------------- 文字（屏幕 1× 原生分辨率） ----------------
class TextLayer:
    def __init__(self, w=320, h=240):
        self.mask = np.zeros((h, w), bool)

    def zh(self, cp, x, y):
        rows = ZH.get(cp)
        if rows is None:
            ZH_MISSING.add(cp)
            self.ascii(ord('?'), x + 3, y + 1, 2)
            return
        for r in range(16):
            bits = rows[r]
            for c in range(16):
                if bits & (0x8000 >> c):
                    self.plot(x + c, y + r)

    def ascii(self, cp, x, y, scale=1):
        cols = ASCII.get(cp, ASCII[ord('?')])
        for c in range(5):
            bits = cols[c]
            for r in range(7):
                if bits & (1 << r):
                    self.plot(x + c * scale, y + r * scale, scale)

    def plot(self, x, y, s=1):
        x0, y0 = max(0, x), max(0, y)
        x1, y1 = min(self.mask.shape[1], x + s), min(self.mask.shape[0], y + s)
        if x1 > x0 and y1 > y0:
            self.mask[y0:y1, x0:x1] = True

    def text(self, s, x, y, ascii_scale=1, ascii_dy=0):
        cx = x
        for cp, _ in utf8_iter(s):
            if cp < 0x80:
                if cp != 0x20:
                    self.ascii(cp, cx, y + ascii_dy, ascii_scale)
                cx += 6 * ascii_scale
            else:
                self.zh(cp, cx, y)
                cx += 16
        return cx

    def width(self, s, ascii_scale=1):
        return sum((6 * ascii_scale) if cp < 0x80 else 16 for cp, _ in utf8_iter(s))


def apply_text(rgb320: np.ndarray, tl: TextLayer, fg_rgb, bg_mask_rgb=None) -> np.ndarray:
    out = rgb320.copy()
    m = tl.mask
    if bg_mask_rgb is not None:
        out[m] = bg_mask_rgb
    else:
        out[m] = fg_rgb
    return out



# ---------------- 功能面板（菜单 / 番茄钟 / 闹钟 / 声音采样）----------------
# 坐标与 firmware/EmotionPlant/EmotionPlant.ino 的 panelDraw() 一一对应：
#   面板底用逻辑坐标（scr.pill/rect），文字用屏幕坐标（tl.text）
PANEL_X, PANEL_Y, PANEL_W, PANEL_H = 4, 37, 76, 58
MIX_DY = 4          # 中英混排行：ASCII 下移 4px（与固件 PANEL_MIX_DY 一致）
PANEL_PLANT_X = 90
MENU_NAMES = ["喂养", "番茄钟", "闹钟", "声音采样"]


def draw_panel(scr, tl, spec):
    if not spec:
        return
    X, Y, Wd, Hd = PANEL_X, PANEL_Y, PANEL_W, PANEL_H
    SX, SY, SW, SH = X * 2, Y * 2, Wd * 2, Hd * 2
    TX, TITLE_Y, HINT_Y = SX + 8, SY + 4, SY + SH - 18
    scr.pill(X, Y, Wd, Hd, A.PAL["HUD_BG"], A.PAL["HUD_BORDER"], A.PAL["HUD_BG_HI"])

    def title(t, right=""):
        tl.text(t, TX, TITLE_Y, 1)
        if right:
            tl.text(right, SX + SW - 8 - tl.width(right, 1), TITLE_Y, 1)
        scr.rect(X + 3, Y + 11, Wd - 6, 1, A.PAL["HUD_BORDER"])

    kind = spec.get("kind")
    if kind == "menu":
        title("植物菜单", spec.get("clock", "08:00"))
        for i, name in enumerate(MENU_NAMES):
            y = SY + 26 + i * 18
            if i == spec.get("cursor", 0):
                scr.rect(X + 2, Y + 11 + i * 9, Wd - 4, 9, A.PAL["HUD_BG_HI"])
                tl.text(">", TX, y + 4, 1)
            tl.text(name, TX + 10, y, 1)
        tl.text("A进入 C返回", TX, HINT_Y, 1, ascii_dy=MIX_DY)

    elif kind == "pomo":
        title("番茄钟", spec.get("phase", "专注"))
        buf = spec.get("time", "25:00")
        tl.text(buf, SX + (SW - tl.width(buf, 3)) // 2, SY + 26, 3)
        bar_x, bar_y, bar_w = X + 6, Y + 25, Wd - 12
        scr.rect(bar_x, bar_y, bar_w, 4, A.PAL["GAUGE_SLOT"])
        fill = int(bar_w * spec.get("progress", 0.0))
        if fill > 0:
            col = A.PAL["METER_RED"] if spec.get("distract") else (
                A.PAL["GAUGE_MOOD"] if spec.get("phase") == "休息" else A.PAL["GAUGE_WATER"])
            scr.rect(bar_x, bar_y, fill, 4, col)
        tl.text(f"今日 {spec.get('done', 0)} 个", TX, SY + 62, 1, ascii_dy=MIX_DY)
        if spec.get("distract"):
            tl.text("分心! 暂停中", TX, SY + 80, 1, ascii_dy=MIX_DY)
        else:
            tl.text(f"时长 {spec.get('focus_min', 25)} 分", TX, SY + 80, 1, ascii_dy=MIX_DY)
        tl.text("A开始 B重置", TX, HINT_Y, 1, ascii_dy=MIX_DY)

    elif kind == "alarm":
        title("闹钟", spec.get("on", True) and "开" or "关")
        buf = spec.get("time", "07:30")
        w = tl.width(buf, 3)
        tx = SX + (SW - w) // 2
        tl.text(buf, tx, SY + 26, 3)
        half = w // 2
        ux = tx if spec.get("field", 0) == 0 else tx + half
        scr.rect(ux // 2, Y + 26, half // 2, 1, A.PAL["METER_YELLOW"])
        if spec.get("ringing"):
            tl.text("响铃中! 按键停止", TX, SY + 62, 1, ascii_dy=MIX_DY)
        else:
            tl.text(f"贪睡 {spec.get('snooze', 3)} 次", TX, SY + 62, 1, ascii_dy=MIX_DY)
        tl.text(f"现在 {spec.get('clock', '08:00')}", TX, SY + 80, 1, ascii_dy=MIX_DY)
        tl.text("上下调 左右选", TX, HINT_Y, 1, ascii_dy=MIX_DY)

    elif kind == "sampler":
        title("声音采样", spec.get("word", "--"))
        lit = spec.get("level", 0)
        for i in range(12):
            col = A.PAL["METER_GREEN"] if i < 8 else (A.PAL["METER_YELLOW"] if i < 11 else A.PAL["METER_RED"])
            scr.rect(X + 6 + i * 5, Y + 14, 4, 4, col if i < lit else A.PAL["GAUGE_SLOT"])
        if spec.get("has"):
            tl.text(f"音高 {spec.get('f0', 0)} Hz", TX, SY + 42, 1, ascii_dy=MIX_DY)
            tl.text(f"起伏 {spec.get('var', 0.0):.1f}", TX, SY + 60, 1, ascii_dy=MIX_DY)
            tl.text(f"语速 {spec.get('rate', 0.0):.1f}", TX, SY + 78, 1, ascii_dy=MIX_DY)
        else:
            tl.text("音高 --", TX, SY + 42, 1, ascii_dy=MIX_DY)
            tl.text("起伏 --", TX, SY + 60, 1, ascii_dy=MIX_DY)
            tl.text("语速 --", TX, SY + 78, 1, ascii_dy=MIX_DY)
        tl.text("A录音 B教词", TX, HINT_Y, 1, ascii_dy=MIX_DY)


# ---------------- 场景合成 ----------------
STAGE_NAMES = ["种子", "发芽", "幼苗", "花苞", "开花"]
MOOD_WORDS = ["HAPPY", "OK", "SAD", "THIRSTY", "SLEEP"]


def compose(mode="day", stage=2, frame=0, water=70, mood=70, bubble=("你好呀", "今天真美"),
            reveal=None, listening=False, level=0, mood_word="HAPPY", fx=None, t=0,
            dissolve=None, yoff=0, progress=None, online=False, shake=0,
            shear=0, rot180=False, lift=0, parallax=0, deg=0.0, bodyx=0,
            plant_x=None, panel=None):
    bg_day = A.make_bg_day()
    bg_night = A.make_bg_night()
    scr = Screen(bg_day, bg_night)
    tl = TextLayer()
    is_night = (mode == "night")
    # 面板打开时植物让到右侧（固件 gPlantBaseX = PANEL_PLANT_X）
    px = PLANT_X if plant_x is None else plant_x

    # ---- 氛围：白天云 + 蝴蝶；夜晚星星闪烁 + 萤火虫 ----
    if not is_night:
        for i, (base, y, speed) in enumerate([(10, 27, 6.0), (96, 38, 4.0), (60, 46, 2.6)]):
            w = [30, 20, 14][i]
            x = int((base + t * speed / 1000.0) % (W + w)) - w + parallax
            scr.asset(f"CLOUD{i}", x, y)
        bx = int(26 + 16 * math.sin(t / 2600.0) + parallax)
        by = int(58 + 7 * math.sin(t / 1500.0))
        scr.asset(f"BFLY{(t // 220) % 2}", bx, by, flip=math.cos(t / 2600.0) < 0)
    else:
        for i, (sx, sy) in enumerate([(22, 30), (48, 44), (74, 28), (100, 40), (118, 52), (150, 46)]):
            scr.asset(f"STAR{(int(t / 700) + i) % 2}", sx + parallax // 2, sy)
        for i, (fx_, fy_, ph) in enumerate([(24, 70, 0.0), (132, 64, 1.7), (140, 84, 3.1)]):
            x = int(fx_ + 6 * math.sin(t / 1800.0 + ph) + parallax)
            y = int(fy_ + 4 * math.sin(t / 1300.0 + ph * 2))
            scr.asset(f"FIREFLY{(int(t / 380) + i) % 2}", x, y)

    # ---- 地面阴影（抖动椭圆）；植物离地越高阴影越窄（与固件一致）----
    for dy, hw, lvl in [(0, 16, 16), (1, 18, 8), (2, 14, 4)]:
        hw = max(5, hw - lift // 2)
        scr.dither_rect(px + 24 - hw + bodyx, SHADOW_Y + dy, hw * 2, 1, A.PAL["SHADOW"], lvl)

    # ---- 植物（支持倾斜剪切 / 倒立 / 弹跳上浮）----
    # 角色整体位移 bodyx + 整体倾角 deg（|deg|>=0.5 时走旋转绘制，与固件 appDrawScene 一致）
    if abs(deg) >= 0.5:
        # 绕盆底中心旋转时把角色抬起 14·|sin(deg)|，让盆底最低的角正好落在地面上（与固件一致）
        rot_lift = int(round(14 * abs(math.sin(math.radians(deg)))))
        scr.sprite_rot(stage, frame, px + shake + bodyx, PLANT_Y + yoff - rot_lift, deg, shear=shear)
    else:
        scr.sprite_motion(stage, frame, px + shake + bodyx, PLANT_Y + yoff, shear=shear, rot180=rot180)

    # ---- 粒子（演示用）----
    if fx:
        for (name, x, y) in fx:
            scr.asset(f"FX_{name}", x, y)

    # ---- HUD：左胶囊（阶段图标 + 阶段名 + LV + 进度格）、右胶囊（水/心情条）----
    scr.pill(2, 2, 56, 21, A.PAL["HUD_BG"], A.PAL["HUD_BORDER"], A.PAL["HUD_BG_HI"])
    scr.asset(f"STAGE{stage}", 4, 4)
    tl.text(STAGE_NAMES[stage], 42, 6, 1)
    tl.text(f"LV{stage + 1}", 78, 12, 1)
    if progress is None:
        progress = stage
    for i in range(5):
        col = A.PAL["GAUGE_WATER"] if i < progress else A.PAL["GAUGE_SLOT"]
        scr.rect(22 + i * 5, 19, 4, 2, col)

    scr.pill(60, 2, 98, 21, A.PAL["HUD_BG"], A.PAL["HUD_BORDER"], A.PAL["HUD_BG_HI"])
    scr.asset("HUD_DROP", 63, 5)
    scr.asset("HUD_HEART", 63, 14)
    for row, (val, col, hi) in enumerate([(water, A.PAL["GAUGE_WATER"], A.PAL["GAUGE_WATER_HI"]),
                                          (mood, A.PAL["GAUGE_MOOD"], A.PAL["GAUGE_MOOD_HI"])]):
        filled = (val + 5) // 10
        low = val <= 20
        for i in range(10):
            x = 71 + i * 8
            y = 5 + row * 9
            if i < filled:
                if low and is_night and (t // 300) % 2 == 0:
                    scr.rect(x, y, 7, 6, A.PAL["GAUGE_SLOT"])   # 夜晚低电量：闪烁提示
                else:
                    scr.rect(x, y, 7, 6, A.PAL["METER_RED"] if low else col)
                    scr.rect(x, y, 7, 1, hi)
            else:
                scr.rect(x, y, 7, 6, A.PAL["GAUGE_SLOT"])

    # ---- 第二行：聆听音量条 或 心情标签 + 模式图标 + 联网状态 ----
    if listening:
        scr.pill(42, 25, 76, 11, A.PAL["HUD_BG"], A.PAL["HUD_BORDER"], A.PAL["HUD_BG_HI"])
        for i in range(12):
            on = i < level
            col = A.PAL["METER_GREEN"] if i < 8 else (A.PAL["METER_YELLOW"] if i < 11 else A.PAL["METER_RED"])
            scr.rect(47 + i * 6, 28, 5, 5, col if on else A.PAL["GAUGE_SLOT"])
    else:
        label = f"MOOD {mood_word}"
        wtxt = tl.width(label, 1) // 2
        scr.pill(3, 25, wtxt + 6, 11, A.PAL["HUD_BG"], A.PAL["HUD_BORDER"], A.PAL["HUD_BG_HI"])
        tl.text(label, 12, 54, 1)
        net = "ONLINE" if online else "OFFLINE"
        wtxt = tl.width(net, 1) // 2
        scr.pill(157 - wtxt - 16, 25, wtxt + 16, 11, A.PAL["HUD_BG"], A.PAL["HUD_BORDER"], A.PAL["HUD_BG_HI"])
        tl.text(net, (157 - wtxt - 13) * 2, 54, 1)
        scr.asset("HUD_MOON" if is_night else "HUD_SUN", 157 - 10, 27)

    # ---- 气泡 ----
    scr.pill(4, 96, 152, 22, A.PAL["BUBBLE_BG"], A.PAL["BUBBLE_BORDER"])
    tail = px + 20                                  # 尾巴始终指向植物（面板打开时植物在右侧）
    scr.rect(tail, 93, 5, 3, A.PAL["BUBBLE_BORDER"])
    scr.rect(tail + 1, 94, 3, 2, A.PAL["BUBBLE_BG"])
    scr.rect(tail, 96, 5, 1, A.PAL["BUBBLE_BG"])   # 打通气泡与尾巴
    if bubble:
        total = sum(len(l) for l in bubble)
        n = total if reveal is None else reveal
        y = 196
        for line in bubble:
            if not line:
                continue
            take = min(len(line), max(0, n))
            if take > 0:
                tl.text(line[:take], 20, y, 2)
            n -= len(line)
            y += 20

    # ---- 功能面板（菜单 / 番茄钟 / 闹钟 / 采样室）盖在最上层 ----
    draw_panel(scr, tl, panel)

    rgb = scr.to_rgb(mode, dissolve)
    img = Image.fromarray(rgb, "RGB").resize((320, 240), Image.NEAREST)
    arr = np.array(img)
    # 文字：白天用调色板色，夜晚纯白（气泡内为纯黑）
    tl_mask = tl.mask
    fg = A.PAL_RGB[A.PAL["TEXT"]]
    out = arr.copy()
    out[tl_mask] = fg
    # 气泡内文字反色：气泡区域内文字画成深色
    bub = np.zeros_like(tl_mask)
    bub[192:238, 8:312] = True
    inner = tl_mask & bub
    out[inner] = A.PAL_RGB[A.PAL["OUTLINE"]]
    return out


def save(arr: np.ndarray, name: str, scale: int = 2) -> None:
    img = Image.fromarray(arr, "RGB")
    if scale != 1:
        img = img.resize((320 * scale, 240 * scale), Image.NEAREST)
    OUT.mkdir(parents=True, exist_ok=True)
    img.save(OUT / f"{name}.png")


def main() -> None:
    # ---- 菜单与三个子功能（植物让到右侧，面板在左）----
    save(compose(mode="day", stage=2, frame=0, water=70, mood=70, bubble=("按A说说话",), t=1200,
                 plant_x=PANEL_PLANT_X, panel={"kind": "menu", "cursor": 1, "clock": "08:00"}), "mockup_menu")
    save(compose(mode="day", stage=2, frame=0, water=70, mood=70, bubble=("我在这儿呢",), t=1200,
                 plant_x=PANEL_PLANT_X,
                 panel={"kind": "pomo", "phase": "专注", "time": "18:42", "progress": 0.25,
                        "done": 2, "focus_min": 25}), "mockup_pomo")
    save(compose(mode="day", stage=2, frame=0, water=70, mood=70, bubble=("别晃我 我在专注",), t=1200,
                 plant_x=PANEL_PLANT_X,
                 panel={"kind": "pomo", "phase": "专注", "time": "18:42", "progress": 0.25,
                        "done": 2, "focus_min": 25, "distract": True}), "mockup_pomo_distract")
    save(compose(mode="day", stage=2, frame=0, water=70, mood=70, bubble=("起床啦! 起床啦!",), t=1200,
                 plant_x=PANEL_PLANT_X, yoff=-3,
                 panel={"kind": "alarm", "on": True, "time": "07:30", "field": 1,
                        "ringing": True, "clock": "07:30"}), "mockup_alarm")
    save(compose(mode="day", stage=2, frame=0, water=70, mood=70, bubble=("听到:你真棒 语气+0.88",), t=1200,
                 plant_x=PANEL_PLANT_X,
                 panel={"kind": "sampler", "word": "你真棒", "level": 7, "has": True,
                        "f0": 212, "var": 4.2, "rate": 3.1}), "mockup_sampler")
    save(compose(mode="night", stage=2, frame=0, water=70, mood=70, bubble=("晚安啦",), t=1200,
                 plant_x=PANEL_PLANT_X,
                 panel={"kind": "pomo", "phase": "休息", "time": "04:12", "progress": 0.2,
                        "done": 3, "focus_min": 25}), "mockup_pomo_night")
    save(compose(mode="day", stage=4, frame=0, water=80, mood=90, bubble=("你好呀", "今天真美"), t=1200), "mockup_day")
    save(compose(mode="night", stage=4, frame=0, water=80, mood=90, bubble=("晚安啦", "好安静"), t=1200), "mockup_night")
    save(compose(mode="day", stage=2, frame=0, water=60, mood=70, bubble=("你好呀", "今天真美"), dissolve=0.5), "mockup_transition")
    save(compose(mode="day", stage=0, frame=0, water=70, mood=70, bubble=("好渴…", "陪我聊聊"), mood_word="THIRSTY"), "mockup_stage0_day")
    save(compose(mode="day", stage=1, frame=4, water=90, mood=95, bubble=("我长大啦",), mood_word="HAPPY",
                 fx=[("HEART", 44, 46), ("HEART", 108, 40), ("SPARK", 52, 60), ("SPARK", 104, 58)], yoff=-2), "mockup_stage1_upgrade")
    save(compose(mode="day", stage=2, frame=6, water=15, mood=10, bubble=("你好呀", "我好难过"), mood_word="SAD",
                 fx=[("TEAR", 62, 66)]), "mockup_stage2_sad")
    save(compose(mode="night", stage=3, frame=3, water=55, mood=60, bubble=("晚安…",), mood_word="SLEEP",
                 fx=[("ZZZ", 100, 40), ("ZZZ", 108, 32)]), "mockup_stage3_sleep")
    save(compose(mode="day", stage=2, frame=0, water=70, mood=70, bubble=("我在听…",), listening=True, level=7), "mockup_listening")
    if ZH_MISSING:
        print("警告：预览用到但字库缺失的汉字：", "".join(chr(c) for c in sorted(ZH_MISSING)))
    else:
        print("字库覆盖全部预览文字 ✓")
    print("预览已输出到", OUT)


if __name__ == "__main__":
    main()
