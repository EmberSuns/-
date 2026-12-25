#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
make_ui_mockup.py —— 生成 docs/ui_mockup.png 界面布局示意（带标注）
=====================================================================
屏幕区域严格按照固件 renderer.cpp 的坐标与像素字体绘制：
  · 使用真实生成的 zh_font.h / font5x7.h 字模与 assets 里的 96×96 / 32×32 精灵
  · 1-bit 帧缓冲（纯黑/纯白 + 4×4 Bayer 抖动），再 2 倍最近邻放大，不产生抗锯齿
  · 屏幕外圈用彩色引线把 4 个区域说明标注在右侧（标注不属于屏幕画面）
运行：.venv/bin/python tools/make_ui_mockup.py
"""
import os
import re
import sys
from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GEN = os.path.join(ROOT, "firmware", "EmotionPlant", "generated")
OUT = os.path.join(ROOT, "docs", "ui_mockup.png")

FB_W, FB_H = 320, 240

# ---------------- 读入字模与精灵 ----------------
def load_zh_font():
    """解析 zh_font.h：返回 {码点: [16 行 16bit 掩码]}。"""
    src = open(os.path.join(GEN, "zh_font.h"), encoding="utf-8").read()
    glyphs = {}
    # 形如：{ 0x4E00, { 0x0000, ..., 0x0000 } },
    for m in re.finditer(r"\{\s*0x([0-9A-Fa-f]{4,5}),\s*\{\s*([^}]+)\}\s*\}", src):
        cp = int(m.group(1), 16)
        rows = [int(x.strip(), 16) for x in m.group(2).split(",") if x.strip()]
        if len(rows) == 16:
            glyphs[cp] = rows
    return glyphs


def load_ascii_font():
    """解析 font5x7.h：返回 {ASCII 码: [5 列 bit0..6 掩码]}。"""
    src = open(os.path.join(GEN, "font5x7.h"), encoding="utf-8").read()
    cols = {}
    for i, m in enumerate(re.finditer(r"\{\s*((?:0x[0-9A-Fa-f]{2}\s*,\s*){4}0x[0-9A-Fa-f]{2})\s*\}", src)):
        vals = [int(x.strip(), 16) for x in m.group(1).split(",") if x.strip()]
        if len(vals) == 5:
            cols[0x20 + i] = vals
    return cols


ZH = load_zh_font()
ASCII = load_ascii_font()

# ---------------- 1-bit 帧缓冲（与固件 API 对应） ----------------
fb = [[0] * FB_W for _ in range(FB_H)]  # 0=黑，1=白
BAYER4 = [[0, 8, 2, 10], [12, 4, 14, 6], [3, 11, 1, 9], [15, 7, 13, 5]]


def set_px(x, y, on):
    if 0 <= x < FB_W and 0 <= y < FB_H:
        fb[y][x] = 1 if on else 0


def fill_rect(x, y, w, h, on=True):
    for yy in range(max(0, y), min(FB_H, y + h)):
        for xx in range(max(0, x), min(FB_W, x + w)):
            fb[yy][xx] = 1 if on else 0


def dither_rect(x, y, w, h, level):
    """level 0..16：Bayer 阈值 < level 点亮，模拟固件 fbDitherRect。"""
    for yy in range(max(0, y), min(FB_H, y + h)):
        for xx in range(max(0, x), min(FB_W, x + w)):
            if BAYER4[yy & 3][xx & 3] < level:
                fb[yy][xx] = 1


def draw_ascii(cp, x, y, scale=1, fg=True):
    if cp < 0x20 or cp > 0x7E:
        cp = ord("?")
    cols = ASCII[cp]
    for col in range(5):
        bits = cols[col]
        for row in range(7):
            if bits & (1 << row):
                if scale == 1:
                    set_px(x + col, y + row, fg)
                else:
                    fill_rect(x + col * scale, y + row * scale, scale, scale, fg)


def draw_zh(cp, x, y, fg=True):
    rows = ZH.get(cp)
    if rows is None:
        draw_ascii(ord("?"), x + 3, y + 1, 2, fg)
        return
    for r, row in enumerate(rows):
        for c in range(16):
            if row & (0x8000 >> c):
                set_px(x + c, y + r, fg)


def draw_text(s, x, y, scale=1, fg=True):
    """中文 16px / ASCII 6*scale 步进混排（与 fbDrawText 一致）。"""
    cx = x
    for ch in s:
        cp = ord(ch)
        if cp < 0x80:
            if ch != " ":
                draw_ascii(cp, cx, y, scale, fg)
            cx += 6 * scale
        else:
            draw_zh(cp, cx, y, fg)
            cx += 16
    return cx


def draw_sprite_png(path, x, y):
    """把 1-bit PNG 精灵按 bit=1 画白、0 透明叠到帧缓冲。"""
    im = Image.open(path).convert("L")
    px = im.load()
    for yy in range(im.height):
        for xx in range(im.width):
            if px[xx, yy] > 127:
                set_px(x + xx, y + yy, True)


def draw_char_map(rows, x, y, fg=True):
    for r, line in enumerate(rows):
        for c, ch in enumerate(line):
            if ch == "#":
                set_px(x + c, y + r, fg)


def draw_gauge(x, y, value):
    """10 段进度条：空槽 level=3 抖动，亮段按 1 点精度部分填充。"""
    for i in range(10):
        bx = x + i * 17
        dither_rect(bx, y, 15, 10, 3)
        v = max(0, min(10, value - i * 10))
        if v > 0:
            w = min(15, (v * 15 + 9) // 10)
            fill_rect(bx, y, w, 10, True)


def draw_bubble(text_lines):
    """底部白底黑字气泡（按 fbDrawBubble 的两行折行算法逐字排）。"""
    fill_rect(36, 189, 4, 1)
    fill_rect(35, 190, 6, 1)
    fill_rect(34, 191, 8, 1)
    fill_rect(33, 192, 10, 1)
    fill_rect(8, 193, 304, 43, True)
    for cx, cy in [(8, 193), (9, 193), (8, 194), (311, 193), (310, 193), (311, 194),
                   (8, 235), (9, 235), (8, 234), (311, 235), (310, 235), (311, 234)]:
        set_px(cx, cy, False)
    # 按传入的每一行分别排版（对应固件里气泡 1~2 行的换行结果）
    line_y = [197, 217]
    for line, text in enumerate(text_lines[:2]):
        x = 20
        for ch in text:
            cp = ord(ch)
            w = 12 if cp < 0x80 else 16
            if x + w > 300:          # 行内超宽直接截断，避免越出气泡
                break
            if cp >= 0x80:
                draw_zh(cp, x, line_y[line], False)
            elif ch != " ":
                draw_ascii(cp, x, line_y[line] + 1, 2, False)
            x += w


# ---------------- 绘制一帧示意画面 ----------------
# 背景清零（纯黑）
fill_rect(0, 0, FB_W, FB_H, False)

# 1) 顶栏：图标 + 阶段名 + LV + 5 格阶段进度 + 水/心 + 图标 + 10 段条
ICON = os.path.join(ROOT, "assets", "sprites", "icons", "04_stage4_bloom.png")
draw_sprite_png(ICON, 6, 6)
draw_text("开花", 42, 5, 1, True)
draw_text("LV5", 42, 23, 1, True)
for i in range(5):
    fill_rect(42 + i * 10, 32, 8, 6, True)  # 第 5 阶段：5 格全亮
draw_zh(0x6C34, 102, 7, True)  # 水
draw_zh(0x5FC3, 102, 27, True)  # 心
ICON_DROP = ["....#....", "....#....", "...###...", "...###...", "..#####..", "..#####..",
             ".#######.", ".#######.", ".#######.", "..#####..", "...###...", "........."]
ICON_HEART = [".##...##...", "####.####..", "#########..", "#########..", "#########..",
              ".#######...", "..#####....", "...###.....", "....#......", "..........."]
draw_char_map(ICON_DROP, 124, 10)
draw_char_map(ICON_HEART, 123, 31)
draw_gauge(142, 11, 82)  # 水分 82
draw_gauge(142, 31, 88)  # 心情 88

# 2) 分隔线 y=47（2 亮 2 暗棋盘格）
for x in range(4, 316, 2):
    if ((x >> 1) & 1) == 0:
        set_px(x, 47, True)

# 3) 中央顶部状态文字
draw_text("MOOD HAPPY", 8, 52, 1, True)
draw_text("OFFLINE", 272, 52, 1, True)

# 4) 地面阴影 + 主精灵（开花阶段，第 0 帧居中）
SH_W = [36, 64, 88, 96, 100, 96, 88, 64, 36]
for i, w in enumerate(SH_W):
    dither_rect(160 - w // 2, 176 + i, w, 1, 5)
SPRITE = os.path.join(ROOT, "assets", "sprites", "stage4_bloom", "00_upright_center.png")
draw_sprite_png(SPRITE, 112, 78)

# 5) 底部气泡（正面反应示例：两行）
draw_bubble(["你: 你真漂亮", "好开心! 谢谢你!"])

# ---------------- 拼装带标注的说明图 ----------------
SCALE = 2
SW, SH = FB_W * SCALE, FB_H * SCALE  # 640×480
CANVAS_W, CANVAS_H = 1340, 640
BG = (16, 20, 26)
PANEL = (24, 30, 38)
TEXT = (232, 236, 242)
MUTED = (150, 160, 174)
ACCENTS = [(255, 196, 61), (83, 196, 255), (126, 217, 87), (236, 120, 172)]

out = Image.new("RGB", (CANVAS_W, CANVAS_H), BG)
d = ImageDraw.Draw(out)


def font(size):
    for path in ["/System/Library/Fonts/PingFang.ttc",
                 "/System/Library/Fonts/STHeiti Medium.ttc",
                 "/System/Library/Fonts/Hiragino Sans GB.ttc"]:
        if os.path.exists(path):
            try:
                return ImageFont.truetype(path, size)
            except Exception:
                pass
    return ImageFont.load_default()


f_title, f_sub, f_h, f_b = font(30), font(16), font(18), font(14)
d.text((44, 24), "黑白像素风 · 情绪喂养植物赛博宠物 — 界面布局示意", font=f_title, fill=TEXT)
d.text((44, 64), "Wio Terminal 2.4\" 320×240 · 仅纯黑 #000000 / 纯白 #FFFFFF · 4×4 Bayer 抖动 · 8px 网格对齐",
       font=f_sub, fill=MUTED)

SX, SY = 44, 104
# 1-bit 帧缓冲 → RGB 再最近邻放大 2 倍，保证无灰度、无抗锯齿
mono = Image.new("RGB", (FB_W, FB_H), (0, 0, 0))
mp = mono.load()
for y in range(FB_H):
    for x in range(FB_W):
        if fb[y][x]:
            mp[x, y] = (255, 255, 255)
screen = mono.resize((SW, SH), Image.Resampling.NEAREST)
out.paste(screen, (SX, SY))
d.rectangle([SX - 2, SY - 2, SX + SW + 1, SY + SH + 1], outline=(90, 100, 112), width=2)

# 右侧标注面板：区域名 + 坐标/说明 + 引线指向屏幕
PX = SX + SW + 34
notes = [
    ("① 顶栏", "y = 0..46",
     ["阶段图标 32×32 + 阶段名 + LVn + 5 格阶段进度",
      "「水」「心」标签 + 像素图标 + 10 段水位/心情条",
      "每段 15px×10px，1 点精度，空槽用稀疏抖动"],
     8, 46),
    ("② 状态行 + 聆听音量条", "y = 52..73",
     ["MOOD 状态：HAPPY / NORMAL / SAD / THIRSTY / SLEEP",
      "右侧 OFFLINE 标识；分隔线 y=47 为棋盘格",
      "聆听时叠 24 格音量条（x=88..229, y=62）"],
     48, 76),
    ("③ 中央主精灵", "96×96 @ (112,78)",
     ["5 阶段 × 7 帧（端正/左倾/右倾/进入/耷拉 1~3）",
      "开心弹跳、难过颤抖、升级上抛；阴影 y=176..184",
      "睡眠合叶 + Zzz 粒子；严重枯萎落叶粒子"],
     78, 184),
    ("④ 底部对话气泡", "x=8..311, y=193..235",
     ["白底黑字反色，两行：中文 16px + ASCII 2× 12px",
      "打字机逐字显示；左上三角尾巴 y=189..192",
      "展示宠物台词 / 用户识别句 / 情绪分"],
     188, 236),
]
# 各区域在面板中的纵向起点，按顺序排布，用引线连到屏幕右边缘
panel_y = [96, 242, 386, 510]
for idx, ((title, coord, lines, y0, y1), py) in enumerate(zip(notes, panel_y)):
    color = ACCENTS[idx]
    # 引线：屏幕右边缘区域中点 → 面板左侧圆点
    sy_mid = SY + int(((y0 + y1) / 2) * SCALE)
    d.line([(SX + SW + 4, sy_mid), (PX - 12, py + 14)], fill=color, width=2)
    d.ellipse([SX + SW + 1, sy_mid - 4, SX + SW + 9, sy_mid + 4], fill=color)
    d.ellipse([PX - 16, py + 10, PX - 8, py + 18], fill=color)
    d.text((PX, py), f"{title}  {coord}", font=f_h, fill=color)
    yy = py + 28
    for ln in lines:
        d.text((PX, yy), "· " + ln, font=f_b, fill=TEXT)
        yy += 22

# 底部参数条
d.rounded_rectangle([44, 600, CANVAS_W - 44, 630], radius=6, fill=PANEL)
d.text((58, 606),
       "渲染节拍 50ms（目标 20fps）· 脏矩形推屏仅刷变化区域 · 帧缓冲 2×9600B · 字库：中文 16×16 子集 158 字 + ASCII 5×7",
       font=f_sub, fill=MUTED)

os.makedirs(os.path.dirname(OUT), exist_ok=True)
out.save(OUT)
print("wrote", OUT, out.size)