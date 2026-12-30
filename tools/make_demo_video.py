#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
make_demo_video.py —— 「情绪植物 · Wio Terminal」全功能高审美产品演示视频生成器
=====================================================================
产出：dist/EmotionPlant_Demo.mp4（1280×720 @ 30fps, H.264 + AAC 44.1kHz 立体声, 52.0s）

八幕全功能覆盖（100% 源自固件真实实现）：
  01 · 开箱新手图文引导与两句声音校准（APPID_GUIDE + APPID_CALIB）
  02 · 五阶段成长与情绪喂养（种子→发芽→幼苗→花苞→开花 + 恶语萎蔫落泪 + 夸奖救回）
  03 · 离线 KWS、声学韵律与植物语学舌（实机同款 10 音节上扬疑问五声音阶 + 逐帧张嘴同步）
  04 · 光敏昼夜双模式与 Bayer 4×4 抖动溶解（85 色阳光草坡 ↔ 1-bit 黑白弯月星夜打盹）
  05 · 11 种三轴体感物理交互（倾斜不倒翁摇曳 · 强晃撞框星星 · 倒立翻转 · 轻敲笑眯眼弹跳）
  06 · 9 项复古功能菜单与番茄钟伴读（4 档专注循环 · 手绘 7×7 像素番茄 · 晃动防分心提醒）
  07 · 教它认词（16 词个人声纹）· 纯净生态缸摆件模式 · 多代家谱移栽传承
  08 · 单板离线 · MIT 开源（GitHub: EmberSuns/-）· CodeCraft Hub 一键网页烧录

用法：python3 tools/make_demo_video.py
"""
from __future__ import annotations

import math
import subprocess
import sys
import wave
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont

sys.path.insert(0, str(Path(__file__).resolve().parent))
import art_world as A  # noqa: E402
import art_preview as AP  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
DIST = ROOT / "dist"
OUT_MP4 = DIST / "EmotionPlant_Demo.mp4"
OUT_WAV = DIST / "_demo_audio.wav"
PREVIEW_DIR = DIST / "_demo_keyframes"

VID_W, VID_H = 1280, 720
FPS = 30
DURATION = 52.0
TOTAL_FRAMES = int(DURATION * FPS)
SR = 44100

# 实机日志 115_mimic_verify.log 同款 10 音节上扬疑问学舌旋律（Hz），位于 Act 3
MIMIC_FREQS = [622, 740, 830, 830, 988, 988, 1108, 1108, 1244, 1480]
MIMIC_START_T = 15.85
MIMIC_NOTE_DUR = 0.068
MIMIC_GAP_DUR = 0.036
MIMIC_LAST_SCALE = 1.55


def clamp(v: float, lo: float = 0.0, hi: float = 1.0) -> float:
    return lo if v < lo else (hi if v > hi else v)


def smoothstep(t: float) -> float:
    t = clamp(t)
    return t * t * (3.0 - 2.0 * t)


def ease_out_cubic(t: float) -> float:
    t = clamp(t)
    return 1.0 - (1.0 - t) ** 3


def lerp(a: float, b: float, t: float) -> float:
    return a + (b - a) * t


def lerp_rgb(c1: tuple[int, int, int], c2: tuple[int, int, int], t: float) -> tuple[int, int, int]:
    t = clamp(t)
    return (
        int(round(c1[0] + (c2[0] - c1[0]) * t)),
        int(round(c1[1] + (c2[1] - c1[1]) * t)),
        int(round(c1[2] + (c2[2] - c1[2]) * t)),
    )


def load_font(path: str, size: int, index: int = 0) -> ImageFont.FreeTypeFont:
    try:
        return ImageFont.truetype(path, size, index=index)
    except Exception:
        return ImageFont.load_default()


FONT_ZH = "/System/Library/Fonts/Hiragino Sans GB.ttc"
FONT_MONO = "/System/Library/Fonts/SFNSMono.ttf"

F_TAG = load_font(FONT_MONO, 15)
F_TITLE = load_font(FONT_ZH, 38, index=2)
F_SUB = load_font(FONT_ZH, 18, index=0)
F_BODY = load_font(FONT_ZH, 17, index=0)
F_MONO_XS = load_font(FONT_MONO, 12)
F_PILL = load_font(FONT_ZH, 14, index=2)


def mimic_note_schedule() -> list[tuple[float, float, float]]:
    out = []
    t = MIMIC_START_T
    for i, hz in enumerate(MIMIC_FREQS):
        dur = MIMIC_NOTE_DUR * (MIMIC_LAST_SCALE if i == len(MIMIC_FREQS) - 1 else 1.0)
        out.append((t, t + dur, float(hz)))
        t += dur + MIMIC_GAP_DUR
    return out


MIMIC_SCHEDULE = mimic_note_schedule()


def is_mimic_mouth_open(t: float) -> tuple[bool, int]:
    for i, (s, e, _) in enumerate(MIMIC_SCHEDULE):
        if s <= t <= e:
            return True, i
    return False, -1


# ---------------------------------------------------------------------
# 320×240 屏幕原生像素字体绘制（直读固件 zh_font.h / font5x7.h）
# ---------------------------------------------------------------------
def draw_pixel_text(img_rgb: np.ndarray, x: int, y: int, text: str, color: tuple[int, int, int], scale: int = 1):
    H_s, W_s = img_rgb.shape[:2]
    cx = x
    for cp, nbytes in AP.utf8_iter(text):
        if nbytes == 1 and 0x20 <= cp <= 0x7E:
            cols = AP.ASCII.get(cp)
            if cols is not None:
                ay = y + (4 if scale == 1 else 0)
                for col_i, bits in enumerate(cols):
                    for row_i in range(7):
                        if (bits >> row_i) & 1:
                            px0 = cx + col_i * scale
                            py0 = ay + row_i * scale
                            px1 = min(W_s, px0 + scale)
                            py1 = min(H_s, py0 + scale)
                            if px0 >= 0 and py0 >= 0 and px1 > px0 and py1 > py0:
                                img_rgb[py0:py1, px0:px1] = color
            cx += 6 * scale
        else:
            rows = AP.ZH.get(cp)
            if rows is not None:
                for ry, bits in enumerate(rows):
                    py = y + ry
                    if 0 <= py < H_s:
                        for rx in range(16):
                            if (bits >> (15 - rx)) & 1:
                                px = cx + rx
                                if 0 <= px < W_s:
                                    img_rgb[py, px] = color
            cx += 16


def measure_pixel_text_w(text: str, scale: int = 1) -> int:
    w = 0
    for cp, nbytes in AP.utf8_iter(text):
        w += (6 * scale) if (nbytes == 1 and 0x20 <= cp <= 0x7E) else 16
    return w


# ---------------------------------------------------------------------
# 固件同源美术资源 + 面板绘制原语
# ---------------------------------------------------------------------
BG_DAY = A.make_bg_day()
BG_NIGHT = A.make_bg_night()
ASSETS = AP.build_assets()
STAGE_NAMES = ["种子", "发芽", "幼苗", "花苞", "开花"]

TOMATO_7X7 = [
    "..GGG..",
    ".GRRRG.",
    "RRHRRRR",
    "RRRRRRR",
    "RRRRRRR",
    ".RRRRR.",
    "..RRR..",
]


def draw_tomato_logical(scr: AP.Screen, x: int, y: int, filled: bool):
    for ry, row in enumerate(TOMATO_7X7):
        for rx, ch in enumerate(row):
            if ch == ".":
                continue
            if not filled:
                idx = A.PAL["GAUGE_SLOT"]
            elif ch == "G":
                idx = A.PAL["LEAF"]
            elif ch == "H":
                idx = A.PAL["PETAL_LIGHT"]
            else:
                idx = A.PAL["HEART"]
            scr.rect(x + rx, y + ry, 1, 1, idx)


# ---------------------------------------------------------------------
# 专注花园小花（与固件 EmotionPlant.ino drawFlower() 100% 几何一致）与生态缸小蜗牛
# ---------------------------------------------------------------------
def draw_garden_flower(scr: AP.Screen, x: int, y: int, kind: int, col_name: str):
    """一朵番茄钟专注小花 = 4×4 花头 + 3px 茎（逻辑像素）"""
    col = A.PAL[col_name]
    stem = A.PAL["STEM"]
    center = A.PAL["FCENTER"]
    scr.rect(x + 1, y + 4, 1, 3, stem)
    if kind == 1:  # 郁金香
        scr.rect(x, y + 1, 3, 3, col)
        scr.rect(x + 1, y, 1, 1, col)
    elif kind == 2:  # 小雏菊
        scr.rect(x + 1, y, 1, 4, col)
        scr.rect(x, y + 1, 3, 1, col)
        scr.rect(x + 1, y + 1, 1, 1, center)
    elif kind == 3:  # 高个子
        scr.rect(x + 1, y + 3, 1, 4, stem)
        scr.rect(x, y, 3, 3, col)
        scr.rect(x + 1, y + 1, 1, 1, center)
    else:  # 圆花 4×4 圆角
        scr.rect(x + 1, y, 2, 4, col)
        scr.rect(x, y + 1, 4, 2, col)
        scr.rect(x + 1, y + 1, 2, 2, center)


def draw_eco_snail(scr: AP.Screen, x: int, y: int):
    """生态缸里缓慢爬过草地的小蜗牛（与固件 drawSnail() 一致）"""
    scr.rect(x + 1, y, 3, 3, A.PAL["POT_LIGHT"])
    scr.rect(x + 2, y + 1, 1, 1, A.PAL["POT_DARK"])
    scr.rect(x, y + 3, 6, 1, A.PAL["STEM_DARK"])
    scr.rect(x + 5, y + 2, 1, 1, A.PAL["STEM_DARK"])


def render_firmware_screen(
    t: float,
    stage: int,
    frame_idx: int,
    water: int,
    mood: int,
    growth_pip: int,
    mood_label: str,
    bubble: str,
    bubble_reveal: float = 1.0,
    dissolve: float | None = None,
    mode: str = "day",
    plant_dx: int = 0,
    plant_dy: int = 0,
    shear: int = 0,
    body_deg: float = 0.0,
    rot180: bool = False,
    mouth_open: bool = False,
    listen_level: int = -1,
    panel: str = "none",         # none | guide | calib | menu | pomo | teach | lineage
    panel_param: dict | None = None,
    eco_mode: bool = False,
    particles: list[tuple[str, float, float]] | None = None,
    garden_flowers: list[tuple[int, int, int, str]] | None = None,
    snail_x: int | None = None,
) -> np.ndarray:
    """渲染 320×240 uint8 RGB 屏幕帧（涵盖全部固件子界面与状态）"""
    scr = AP.Screen(BG_DAY, BG_NIGHT)
    pp = panel_param or {}

    # 1) 动态氛围
    c0x = int((t * 4.5 + 14) % 190) - 30
    c1x = int((t * 2.8 + 92) % 180) - 20
    scr.asset("CLOUD0", c0x, 22)
    scr.asset("CLOUD1", c1x, 31)
    bx = int(26 + 18 * math.sin(t * 0.9))
    by = int(52 + 5 * math.sin(t * 2.7))
    scr.asset(f"BFLY{int(t * 6) % 2}", bx, by)
    for i, (sx, sy) in enumerate([(18, 28), (44, 21), (105, 25), (140, 36)]):
        scr.asset(f"STAR{(int(t * 3) + i) % 2}", sx, sy)
    fx = int(124 + 10 * math.cos(t * 1.1))
    fy = int(66 + 4 * math.sin(t * 1.8))
    scr.asset(f"FIREFLY{int(t * 4) % 2}", fx, fy)

    # 2) 专注花园小花（种在后景草地上，每完成一次番茄钟就多绽放一朵！）+ 生态缸蜗牛
    if garden_flowers:
        for gx, gy, gkind, gcol in garden_flowers:
            draw_garden_flower(scr, gx, gy, gkind, gcol)
    if snail_x is not None:
        draw_eco_snail(scr, snail_x, 89)

    # 3) 植物位置（有左侧子面板时植物优雅右移让位）
    has_left_panel = panel in ("guide", "calib", "menu", "pomo", "teach", "lineage")
    base_x = (98 if has_left_panel else 56) + plant_dx
    base_y = (46 if eco_mode else 40) + plant_dy

    if not rot180:
        scr.dither_rect(base_x + 12, base_y + 47, 24, 3, A.PAL["SHADOW"], 6)
        scr.dither_rect(base_x + 15, base_y + 46, 18, 1, A.PAL["SHADOW"], 4)

    # 3) 植物精灵（支持剪切摇曳、真实倾角旋转与 180° 倒立）
    if rot180:
        scr.sprite_motion(stage, frame_idx, base_x, base_y - 2, shear=shear, rot180=True)
    elif abs(body_deg) > 0.4:
        scr.sprite_rot(stage, frame_idx, base_x, base_y, body_deg, shear=shear)
    else:
        scr.sprite_motion(stage, frame_idx, base_x, base_y, shear=shear)

    # 4) 实时张嘴学舌动画（花盆小脸正中）
    if mouth_open and not rot180:
        mx = base_x + 22
        my = base_y + 38
        scr.rect(mx, my, 4, 3, A.PAL["OUTLINE"])
        scr.rect(mx + 1, my + 1, 2, 1, A.PAL["MOUTH"])

    # 5) 粒子层
    if particles:
        for pname, px, py in particles:
            if pname in ASSETS:
                scr.asset(pname, int(px), int(py))

    is_night_ui = (mode == "night") or (dissolve is not None and dissolve > 0.5)

    # 6) 顶部 HUD（摆件模式下隐藏全部 HUD，还原纯净生态缸）
    if not eco_mode:
        scr.pill(3, 2, 54, 20, A.PAL["HUD_BG"], A.PAL["HUD_BORDER"], A.PAL["HUD_BG_HI"])
        scr.asset(f"STAGE{stage}", 5, 4)
        for p in range(5):
            c = A.PAL["GAUGE_WATER"] if p < growth_pip else A.PAL["GAUGE_SLOT"]
            scr.rect(22 + p * 6, 17, 5, 2, c)

        scr.pill(60, 2, 97, 20, A.PAL["HUD_BG"], A.PAL["HUD_BORDER"], A.PAL["HUD_BG_HI"])
        scr.asset("HUD_DROP", 63, 4)
        scr.asset("HUD_HEART", 63, 13)
        w_segs = int(round(water / 10.0))
        m_segs = int(round(mood / 10.0))
        for s in range(10):
            scr.rect(72 + s * 8, 5, 7, 5, A.PAL["GAUGE_WATER"] if s < w_segs else A.PAL["GAUGE_SLOT"])
            scr.rect(72 + s * 8, 13, 7, 5, A.PAL["GAUGE_MOOD"] if s < m_segs else A.PAL["GAUGE_SLOT"])

        scr.pill(3, 24, 38, 11, A.PAL["HUD_BG"], A.PAL["HUD_BORDER"])
        scr.pill(142, 24, 15, 11, A.PAL["HUD_BG"], A.PAL["HUD_BORDER"])
        scr.asset("HUD_MOON" if is_night_ui else "HUD_SUN", 146, 26)

        if listen_level >= 0:
            scr.pill(42, 24, 76, 11, A.PAL["HUD_BG"], A.PAL["HUD_BORDER"])
            for g in range(12):
                on = g < (listen_level // 2)
                scr.rect(45 + g * 6, 27, 5, 5, A.PAL["METER_GREEN"] if on else A.PAL["GAUGE_SLOT"])

    # 7) 左侧功能子面板（像素圆角弹窗）
    if panel == "guide":
        scr.pill(3, 37, 92, 56, A.PAL["HUD_BG"], A.PAL["HUD_BORDER"], A.PAL["HUD_BG_HI"])
        # 页码小圆点 1..4
        cur_p = pp.get("page", 0)
        for pi in range(4):
            c = A.PAL["GAUGE_WATER"] if pi == cur_p else A.PAL["GAUGE_SLOT"]
            scr.rect(33 + pi * 8, 86, 5, 3, c)
        # 示意图徽章
        scr.asset("HUD_DROP", 10, 54)
        scr.asset("HUD_HEART", 24, 54)
        scr.asset("FX_NOTE", 38, 54)
    elif panel == "calib":
        scr.pill(3, 37, 92, 56, A.PAL["HUD_BG"], A.PAL["HUD_BORDER"], A.PAL["HUD_BG_HI"])
        # 校准进度 2 格 + 实时音量条
        done_n = pp.get("done", 1)
        for ci in range(2):
            scr.rect(10 + ci * 38, 55, 34, 5, A.PAL["GAUGE_WATER"] if ci < done_n else A.PAL["GAUGE_SLOT"])
        lv = pp.get("level", 14)
        for g in range(12):
            on = g < (lv // 2)
            scr.rect(10 + g * 6, 68, 5, 6, A.PAL["METER_GREEN"] if on else A.PAL["GAUGE_SLOT"])
    elif panel == "menu":
        scr.pill(3, 36, 92, 58, A.PAL["HUD_BG"], A.PAL["HUD_BORDER"], A.PAL["HUD_BG_HI"])
        sel = pp.get("sel", 1)
        scr.rect(6, 48 + sel * 11, 86, 10, A.PAL["HUD_BG_HI"])
        scr.rect(7, 50 + sel * 11, 2, 6, A.PAL["GAUGE_WATER"])
    elif panel == "pomo":
        scr.pill(3, 37, 90, 56, A.PAL["HUD_BG"], A.PAL["HUD_BORDER"], A.PAL["HUD_BG_HI"])
        scr.rect(7, 49, 82, 17, A.PAL["OUTLINE"])
        scr.rect(8, 50, 80, 15, A.PAL["HUD_BG_HI"])
        psec = pp.get("sec", 1500)
        prog = clamp(1.0 - (psec / (25 * 60.0)))
        filled_segs = max(1, int(round(prog * 12)) + 3)
        for s in range(12):
            c = A.PAL["GAUGE_WATER"] if s < filled_segs else A.PAL["GAUGE_SLOT"]
            scr.rect(8 + s * 6, 69, 5, 4, c)
            if s < filled_segs:
                scr.rect(8 + s * 6, 69, 5, 1, A.PAL["GAUGE_WATER_HI"])
        pdone = pp.get("done", 2)
        for ti in range(4):
            draw_tomato_logical(scr, 9 + ti * 11, 77, ti < pdone)
    elif panel == "teach":
        scr.pill(3, 37, 92, 56, A.PAL["HUD_BG"], A.PAL["HUD_BORDER"], A.PAL["HUD_BG_HI"])
        scr.rect(8, 52, 82, 14, A.PAL["HUD_BG_HI"])
        lv = pp.get("level", 12)
        for g in range(12):
            on = g < (lv // 2)
            scr.rect(10 + g * 6, 72, 5, 5, A.PAL["METER_GREEN"] if on else A.PAL["GAUGE_SLOT"])
    elif panel == "lineage":
        scr.pill(3, 37, 92, 56, A.PAL["HUD_BG"], A.PAL["HUD_BORDER"], A.PAL["HUD_BG_HI"])
        # 家谱花朵徽章
        scr.asset("STAGE4", 10, 52)
        scr.asset("STAGE4", 30, 52)
        scr.asset("FX_HEART", 52, 55)

    # 8) 底部气泡（摆件模式隐藏，突出纯粹桌面像素生态缸）
    if not eco_mode and bubble:
        scr.pill(4, 96, 152, 22, A.PAL["BUBBLE_BG"], A.PAL["BUBBLE_BORDER"])
        scr.rect(6, 97, 148, 1, A.PAL["CLOUD_SH"])
        tail_x = max(18, min(136, base_x + 22))
        scr.rect(tail_x - 2, 94, 5, 3, A.PAL["BUBBLE_BORDER"])
        scr.rect(tail_x - 1, 95, 3, 2, A.PAL["BUBBLE_BG"])
        caret_y = 113 + (int(t * 3) % 2)
        scr.rect(148, caret_y, 5, 1, A.PAL["TEXT_DIM"])
        scr.rect(149, caret_y + 1, 3, 1, A.PAL["TEXT_DIM"])
        scr.rect(150, caret_y + 2, 1, 1, A.PAL["TEXT_DIM"])

    # 9) 合成 160×120 → 2× 邻近放大 320×240
    rgb160 = scr.to_rgb(mode, dissolve=dissolve)
    rgb320 = np.repeat(np.repeat(rgb160, 2, axis=0), 2, axis=1)

    # 10) 叠加 320×240 原生点阵中文与 ASCII
    txt_white = (255, 255, 255)
    txt_ink = (28, 34, 48) if not is_night_ui else (0, 0, 0)
    txt_sub = (182, 214, 245) if not is_night_ui else (255, 255, 255)
    txt_green = (132, 232, 156) if not is_night_ui else txt_white

    if not eco_mode:
        draw_pixel_text(rgb320, 44, 10, STAGE_NAMES[stage], txt_white, scale=1)
        draw_pixel_text(rgb320, 82, 12, f"LV{stage + 1}", txt_sub, scale=1)
        draw_pixel_text(rgb320, 12, 52, mood_label, txt_white, scale=1)

    if panel == "guide":
        cur_p = pp.get("page", 0)
        draw_pixel_text(rgb320, 16, 80, "新手引导", txt_white, scale=1)
        draw_pixel_text(rgb320, 146, 82, f"{cur_p + 1}/4", txt_sub, scale=1)
        draw_pixel_text(rgb320, 16, 138, "按A说说话", txt_green, scale=1)
    elif panel == "calib":
        done_n = pp.get("done", 1)
        draw_pixel_text(rgb320, 16, 80, "声音校准", txt_white, scale=1)
        draw_pixel_text(rgb320, 144, 82, f"{done_n}/2", txt_green, scale=1)
        draw_pixel_text(rgb320, 18, 156, "请朗读两句" if done_n < 2 else "已完成!", txt_sub, scale=1)
    elif panel == "menu":
        draw_pixel_text(rgb320, 16, 76, "菜单", txt_sub, scale=1)
        draw_pixel_text(rgb320, 134, 78, "2/9", txt_sub, scale=1)
        items = ["喂养", "番茄钟", "学舌:开", "摆件模式"]
        for i, item in enumerate(items):
            col = txt_green if i == pp.get("sel", 1) else txt_white
            draw_pixel_text(rgb320, 22, 98 + i * 22, item, col, scale=1)
    elif panel == "pomo":
        draw_pixel_text(rgb320, 16, 78, "番茄钟", txt_white, scale=1)
        draw_pixel_text(rgb320, 128, 78, "专注", txt_green, scale=1)
        mm, ss = divmod(pp.get("sec", 1500), 60)
        clock_str = f"{mm:02d}:{ss:02d}"
        cw = measure_pixel_text_w(clock_str, scale=2)
        draw_pixel_text(rgb320, 16 + (160 - cw) // 2, 108, clock_str, txt_white, scale=2)
        draw_pixel_text(rgb320, 120, 158, f"{pp.get('done', 2)}/4", txt_sub, scale=1)
    elif panel == "teach":
        draw_pixel_text(rgb320, 16, 78, "教它认词", txt_white, scale=1)
        draw_pixel_text(rgb320, 134, 80, "2/16", txt_sub, scale=1)
        draw_pixel_text(rgb320, 28, 108, "< 喜欢你 >", txt_green, scale=1)
        draw_pixel_text(rgb320, 18, 160, "已教" if pp.get("saved") else "请说: 喜欢你", txt_sub, scale=1)
    elif panel == "lineage":
        draw_pixel_text(rgb320, 16, 78, "家谱", txt_white, scale=1)
        draw_pixel_text(rgb320, 118, 78, "第2代", txt_green, scale=1)
        draw_pixel_text(rgb320, 16, 146, "小豆  阿绿", txt_white, scale=1)
        draw_pixel_text(rgb320, 16, 166, "移栽: 喜欢你", txt_sub, scale=1)

    if not eco_mode and bubble:
        n_chars = max(1, int(math.ceil(len(bubble) * clamp(bubble_reveal))))
        draw_pixel_text(rgb320, 20, 206, bubble[:n_chars], txt_ink, scale=1)

    return rgb320


# ---------------------------------------------------------------------
# 工业设计风 Wio Terminal 机身（带缓存，极速渲染）
# ---------------------------------------------------------------------
_SHELL_CACHE: dict[tuple[int, int, int], tuple[Image.Image, tuple[int, int]]] = {}


def build_wio_shell_template(night_k: float, btn_a_down: float, btn_c_down: float) -> tuple[Image.Image, tuple[int, int]]:
    ckey = (int(round(night_k * 50)), int(round(btn_a_down * 20)), int(round(btn_c_down * 20)))
    if ckey in _SHELL_CACHE:
        cached_img, pos = _SHELL_CACHE[ckey]
        return cached_img.copy(), pos

    S = 2
    W_out, H_out = 760, 620
    W2, H2 = W_out * S, H_out * S
    lcd_x0, lcd_y0 = 60, 68
    bx0, by0, bx1, by1 = 34 * S, 42 * S, 726 * S, 594 * S

    shadow = Image.new("RGBA", (W2, H2), (0, 0, 0, 0))
    sd = ImageDraw.Draw(shadow)
    sh_alpha = int(lerp(46, 112, night_k))
    sd.rounded_rectangle([bx0 + 4 * S, by0 + 14 * S, bx1 + 4 * S, by1 + 16 * S], radius=34 * S, fill=(12, 20, 32, sh_alpha))
    shadow = shadow.filter(ImageFilter.GaussianBlur(radius=12 * S))
    d = ImageDraw.Draw(shadow)

    # 顶部三按键精确物理顺序（从左到右：C → B → A，与 Wio Terminal 真实硬件一致）
    for label, bx, press in [("C", 84, btn_c_down), ("B", 144, 0.0), ("A", 204, btn_a_down)]:
        dy = int(round(press * 5.0))
        x0, x1 = bx * S, (bx + 42) * S
        y0, y1 = (31 + dy) * S, 48 * S
        cap_col = (72, 80, 92, 255) if press < 0.2 else (235, 112, 74, 255)
        d.rounded_rectangle([x0, y0, x1, y1], radius=5 * S, fill=cap_col)
        if press > 0.08:
            ring_a = int(195 * press)
            d.ellipse(
                [(bx + 21 - 24) * S, (27 - 12) * S, (bx + 21 + 24) * S, (27 + 16) * S],
                outline=(238, 122, 82, ring_a),
                width=2 * S,
            )
            f_k = load_font(FONT_MONO, 13 * S)
            d.text(((bx + 17) * S, 6 * S), label, font=f_k, fill=(235, 112, 74, int(255 * press)))

    # 左侧边蓝色电源/复位滑动开关（真实硬件在机身左侧边偏上）
    d.rounded_rectangle([24 * S, 96 * S, 37 * S, 152 * S], radius=4 * S, fill=(76, 152, 232, 255))

    shell_top = lerp_rgb((251, 250, 247), (224, 230, 240), night_k)
    shell_edge = lerp_rgb((216, 214, 208), (138, 148, 166), night_k)
    d.rounded_rectangle([bx0, by0, bx1, by1], radius=30 * S, fill=(*shell_edge, 255))
    d.rounded_rectangle([bx0 + 3 * S, by0 + 2 * S, bx1 - 3 * S, by1 - 5 * S], radius=28 * S, fill=(*shell_top, 255))
    d.rounded_rectangle(
        [bx0 + 5 * S, by0 + 4 * S, bx1 - 5 * S, by1 - 7 * S],
        radius=26 * S,
        outline=(255, 255, 255, int(lerp(195, 85, night_k))),
        width=2 * S,
    )

    gx0, gy0, gx1, gy1 = (lcd_x0 - 12) * S, (lcd_y0 - 12) * S, (lcd_x0 + 640 + 12) * S, (lcd_y0 + 480 + 12) * S
    d.rounded_rectangle([gx0, gy0, gx1, gy1], radius=14 * S, fill=(20, 24, 32, 255))
    d.rounded_rectangle([gx0, gy0, gx1, gy1], radius=14 * S, outline=(50, 56, 70, 255), width=2 * S)

    silk_col = lerp_rgb((150, 154, 160), (118, 128, 144), night_k)
    f_silk = load_font(FONT_MONO, 13 * S)
    d.text((64 * S, 568 * S), "Wio Terminal  ·  SAMD51", font=f_silk, fill=(*silk_col, 255))
    for row in range(2):
        for col in range(6):
            cx = (288 + col * 8) * S
            cy = (571 + row * 7) * S
            d.ellipse([cx - 2 * S, cy - 2 * S, cx + 2 * S, cy + 2 * S], fill=(*silk_col, 135))
    jx, jy = 682 * S, 574 * S
    d.ellipse([jx - 14 * S, jy - 14 * S, jx + 14 * S, jy + 14 * S], fill=(186, 192, 202, 255))
    d.ellipse([jx - 11 * S, jy - 11 * S, jx + 11 * S, jy + 11 * S], fill=(58, 146, 232, 255))
    d.ellipse([jx - 6 * S, jy - 7 * S, jx + 5 * S, jy + 4 * S], fill=(124, 192, 250, 175))

    device = shadow.resize((W_out, H_out), Image.Resampling.LANCZOS)
    if len(_SHELL_CACHE) > 96:
        _SHELL_CACHE.clear()
    _SHELL_CACHE[ckey] = (device, (lcd_x0, lcd_y0))
    return device.copy(), (lcd_x0, lcd_y0)


YY, XX = np.mgrid[0:VID_H, 0:VID_W].astype(np.float32)
RAD_BG = np.sqrt(((XX - 420.0) / 760.0) ** 2 + ((YY - 340.0) / 520.0) ** 2)
RAD_BG = np.clip(RAD_BG, 0.0, 1.0)[..., None]
_BG_CACHE: dict[int, Image.Image] = {}


def make_studio_backdrop(night_k: float) -> Image.Image:
    bkey = int(round(night_k * 50))
    if bkey in _BG_CACHE:
        return _BG_CACHE[bkey].copy()
    c_in_day = np.array([248.0, 245.0, 238.0], dtype=np.float32)
    c_out_day = np.array([228.0, 236.0, 226.0], dtype=np.float32)
    c_in_night = np.array([26.0, 34.0, 52.0], dtype=np.float32)
    c_out_night = np.array([11.0, 15.0, 24.0], dtype=np.float32)
    dk = night_k ** 0.72 if night_k > 0.0 else 0.0
    c_in = c_in_day * (1.0 - dk) + c_in_night * dk
    c_out = c_out_day * (1.0 - dk) + c_out_night * dk
    arr = c_in * (1.0 - RAD_BG) + c_out * RAD_BG
    img = Image.fromarray(np.clip(arr, 0, 255).astype(np.uint8), mode="RGB")
    if len(_BG_CACHE) > 64:
        _BG_CACHE.clear()
    _BG_CACHE[bkey] = img
    return img.copy()


# ---------------------------------------------------------------------
# 八幕全功能章节文案
# ---------------------------------------------------------------------
ACTS = [
    (
        0.0, 6.2,
        "01 / ONBOARDING",
        "开箱引导，两句校准",
        "4 页像素新手引导 · 个人声线基线",
        "首次开机自动进入 4 页图文教程，\n朗读两句正常语气即可建立声线基线，\n大幅减少平淡语气误判，掉电永久保存。",
        ["C 端图文引导", "2 句声音校准", "Flash 持久化"],
    ),
    (
        6.2, 12.8,
        "02 / GROWTH & MOOD",
        "情绪喂养，五阶成长",
        "夸奖浇水 · 恶语萎蔫 · 干旱可救回",
        "从种子、发芽、幼苗、花苞到六瓣开花，\n恶语或久不理会它会耷拉落泪，\n但只要一句温柔夸奖就能立刻焕发生机。",
        ["5 阶段成长", "水分/心情双轨", "6h 干旱衰减"],
    ),
    (
        12.8, 20.6,
        "03 / VOICE & MIMIC",
        "听懂情绪，模仿语气",
        "离线 KWS · 韵律分析 · 植物语学舌",
        "按 A 说句话，离线融合词意与语调打分，\n植物用五声音阶模仿你的起伏、语速与\n疑问尾音，歪头同步张嘴回话。",
        ["16 内置中文词", "疑问尾音识别", "实时口型同步"],
    ),
    (
        20.6, 27.0,
        "04 / DAY & NIGHT",
        "光敏昼夜，抖动溶解",
        "85 色阳光草坡 ↔ 1-bit 黑白星夜",
        "板载光敏实时感应环境明暗，\n以 Bayer 4×4 有序抖动逐像素溶解，\n入夜自动切为弯月贴纸风并打盹 Zzz。",
        ["85 色白昼", "1-bit 贴纸夜景", "晚安隐藏咒语"],
    ),
    (
        27.0, 34.4,
        "05 / 11 GESTURES",
        "11 种三轴体感物理",
        "倾斜摇曳 · 撞框弹星 · 倒立 · 撒娇",
        "内置三轴加速度计驱动弹簧阻尼物理：\n倾斜不倒翁摆动、猛晃撞边反弹冒星、\n翻转倒立卖萌、轻敲双击开心弹跳。",
        ["弹簧阻尼物理", "11 种手势识别", "粒子重力场"],
    ),
    (
        34.4, 42.4,
        "06 / MENU & POMODORO",
        "番茄钟伴读与专注小花",
        "4 档番茄循环 · 防分心 · 专注花园绽放",
        "按左 C 打开 9 项菜单或按中 B 直达番茄钟；\n专注时晃动会撒娇提醒，每完成一颗番茄，\n后景草地就会按语气新绽放一朵像素小花！",
        ["手绘 7×7 番茄", "草地种小花", "晃动防分心"],
    ),
    (
        42.4, 48.0,
        "07 / TEACH · ECO · LINEAGE",
        "自教声纹，桌搭家谱",
        "教它认词 · 纯净摆件蜗牛 · 多代传承",
        "支持自教最多 16 条个人声纹模板，\n一键切入无 HUD 摆件生态缸看蜗牛漫步，\n开花后还能移栽归档至多代家谱留念。",
        ["16 词个人声纹", "生态缸+蜗牛", "跨代家谱移栽"],
    ),
    (
        48.0, 52.0,
        "08 / OPEN SOURCE",
        "单板离线 · 一键烧录",
        "MIT 开源 · GitHub: EmberSuns/-",
        "零外部接线、零 Wi-Fi、单板 Wio Terminal\n即开即玩。完整源码已开源，前往\nCodeCraft Hub 即可网页一键烧录体验。",
        ["Wio Terminal", "0x4000 固件", "AI 造物大赛"],
    ),
]


def draw_editorial_panel(
    canvas: Image.Image,
    t: float,
    night_k: float,
    active_act: int,
    act_alpha: float,
    act_slide_y: float,
):
    _, _, tag, title, subtitle, body, pills = ACTS[active_act]
    overlay = Image.new("RGBA", (VID_W, VID_H), (0, 0, 0, 0))
    d = ImageDraw.Draw(overlay)

    a = clamp(act_alpha)
    text_k = smoothstep((night_k - 0.36) / 0.18)
    ink = lerp_rgb((24, 32, 40), (246, 249, 255), text_k)
    sub_col = lerp_rgb((76, 110, 88), (150, 202, 250), text_k)
    body_col = lerp_rgb((72, 80, 90), (196, 206, 222), text_k)
    pill_bg = lerp_rgb((232, 238, 230), (34, 46, 68), text_k)
    pill_bdr = lerp_rgb((192, 206, 192), (82, 106, 144), text_k)
    accent = lerp_rgb((222, 108, 72), (246, 202, 110), text_k)

    x0 = 814
    y = int(round(146 + act_slide_y))

    d.rectangle([x0, y + 7, x0 + 26, y + 9], fill=(*accent, int(255 * a)))
    d.text((x0 + 36, y - 2), tag, font=F_TAG, fill=(*accent, int(255 * a)))
    y += 38

    d.text((x0, y), title, font=F_TITLE, fill=(*ink, int(255 * a)))
    y += 58

    d.text((x0, y), subtitle, font=F_SUB, fill=(*sub_col, int(255 * a)))
    y += 42

    line_col = lerp_rgb((206, 212, 204), (62, 76, 102), text_k)
    d.rectangle([x0, y, x0 + 392, y + 1], fill=(*line_col, int(200 * a)))
    y += 26

    for line in body.splitlines():
        d.text((x0, y), line, font=F_BODY, fill=(*body_col, int(255 * a)))
        y += 32

    y += 18
    px = x0
    for ptxt in pills:
        bb = d.textbbox((0, 0), ptxt, font=F_PILL)
        pw = (bb[2] - bb[0]) + 22
        if px + pw > 1244:
            px = x0
            y += 36
        d.rounded_rectangle(
            [px, y, px + pw, y + 28],
            radius=14,
            fill=(*pill_bg, int(235 * a)),
            outline=(*pill_bdr, int(230 * a)),
            width=1,
        )
        d.text((px + 11, y + 6), ptxt, font=F_PILL, fill=(*ink, int(245 * a)))
        px += pw + 10

    brand_col = lerp_rgb((138, 144, 140), (138, 152, 174), text_k)
    d.text((1000, 36), "EMOTION PLANT  ·  FULL DEMO", font=F_MONO_XS, fill=(*brand_col, 210))

    # 底部 8 段式章节时间轴
    bar_y = 668
    seg_w = 43
    seg_gap = 7
    bx_start = x0
    track_col = lerp_rgb((206, 212, 206), (48, 60, 82), text_k)
    for i, (s_t, e_t, *_rest) in enumerate(ACTS):
        sx = bx_start + i * (seg_w + seg_gap)
        d.rounded_rectangle([sx, bar_y, sx + seg_w, bar_y + 3], radius=2, fill=(*track_col, 220))
        prog = clamp((t - s_t) / max(0.01, e_t - s_t))
        if prog > 0:
            fw = max(3, int(round(seg_w * prog)))
            d.rounded_rectangle([sx, bar_y, sx + fw, bar_y + 3], radius=2, fill=(*accent, 255))

    canvas.alpha_composite(overlay)


# ---------------------------------------------------------------------
# 主时间轴：驱动 1,560 帧全功能演绎
# ---------------------------------------------------------------------
def render_frame(fi: int) -> Image.Image:
    t = fi / float(FPS)

    active_act = len(ACTS) - 1
    for i, (s_t, e_t, *_r) in enumerate(ACTS):
        if s_t <= t < e_t:
            active_act = i
            break
    act_s, act_e = ACTS[active_act][0], ACTS[active_act][1]
    fade_in = ease_out_cubic((t - act_s) / 0.50)
    fade_out = 1.0 - smoothstep((t - (act_e - 0.30)) / 0.30) if active_act < len(ACTS) - 1 else 1.0
    act_alpha = min(fade_in, fade_out)
    act_slide_y = (1.0 - fade_in) * 14.0

    # Act 4 昼夜氛围系数（20.6..27.0s）
    if t < 21.1:
        night_k = 0.0
    elif t < 22.6:
        night_k = smoothstep((t - 21.1) / 1.5)
    elif t < 26.0:
        night_k = 1.0
    elif t < 27.0:
        night_k = 1.0 - smoothstep((t - 26.0) / 1.0)
    else:
        night_k = 0.0

    stage = 4
    frame_idx = 0
    water = 85
    mood = 86
    growth_pip = 5
    mood_label = "HAPPY"
    bubble = "今天也要开心!"
    bubble_reveal = 1.0
    dissolve = None
    mode = "day"
    plant_dx = 0
    plant_dy = -1 if int(t * 1.6) % 2 else 0
    shear = 0
    body_deg = 0.0
    rot180 = False
    mouth_open = False
    listen_level = -1
    panel = "none"
    panel_param: dict = {}
    eco_mode = False
    particles: list[tuple[str, float, float]] = []
    garden_flowers: list[tuple[int, int, int, str]] = []
    snail_x: int | None = None
    btn_a_down = 0.0
    btn_c_down = 0.0
    device_rot = 0.0
    device_offset_y = 0.0

    # === Act 1 (0.0 - 6.2s): 4页新手图文引导 + 2句声音校准 ===
    if t < 6.2:
        intro_k = ease_out_cubic(t / 0.85)
        device_offset_y = (1.0 - intro_k) * 26.0
        stage, growth_pip, water, mood = 0, 1, 60, 70
        if t < 3.0:
            panel = "guide"
            pg = min(3, int(t / 0.72))
            panel_param = {"page": pg}
            bubble = "你好呀! 今天也要开心!"
            frame_idx = [0, 1, 0, 2][int(t * 2.5) % 4]
        else:
            panel = "calib"
            ct = t - 3.0
            done_n = 0 if ct < 1.1 else (1 if ct < 2.2 else 2)
            lv = int(8 + 13 * abs(math.sin(ct * 8.5))) if done_n < 2 else 4
            panel_param = {"done": done_n, "level": lv}
            bubble = "请朗读两句" if done_n < 2 else "已完成!"
            frame_idx = 1 if (done_n < 2 and int(ct * 5) % 2 == 0) else 0
            if done_n == 2:
                particles.append(("FX_STAR", 112, 46 - (ct - 2.2) * 18))

    # === Act 2 (6.2 - 12.8s): 五阶段成长 + 恶语萎蔫落泪 → 夸奖救回 ===
    elif t < 12.8:
        lt = t - 6.2
        if lt < 3.9:
            # 五阶段快速成长延时
            if lt < 0.7:
                stage, growth_pip, water, mood = 0, 2, 55, 65
                bubble = "你好呀! 今天也要开心!"
            elif lt < 1.5:
                stage, growth_pip, water, mood = 1, 3, 66, 74
                bubble = "我又长大啦! 现在是「发芽」!"
            elif lt < 2.3:
                stage, growth_pip, water, mood = 2, 4, 78, 84
                bubble = "我又长大啦! 现在是「幼苗」!"
            elif lt < 3.1:
                stage, growth_pip, water, mood = 3, 5, 88, 92
                bubble = "我又长大啦! 现在是「花苞」!"
            else:
                stage, growth_pip, water, mood = 4, 5, 96, 98
                bubble = "我又长大啦! 现在是「开花」!"
            for et in (0.7, 1.5, 2.3, 3.1):
                de = lt - et
                if 0.0 <= de < 0.40:
                    frame_idx = 4
                    plant_dy = -int(round(math.sin(de / 0.40 * math.pi) * 5))
                    particles.append(("FX_STAR", 60 - de * 18, 48 - de * 24))
                    particles.append(("FX_STAR", 98 + de * 20, 46 - de * 22))
        elif lt < 5.2:
            # 恶语/萎蔫对比（droop2 + 泪滴）
            stage, growth_pip, water, mood = 4, 5, 40, 35
            mood_label = "SAD"
            frame_idx = 6  # droop2
            plant_dx = -1 if int(lt * 8) % 2 == 0 else 1
            plant_dy = 1
            bubble = "呜…好难过…"
            tt = (lt - 3.9) % 0.9
            particles.append(("FX_TEAR", 72, 66 + tt * 18))
            particles.append(("FX_LEAF", 92 + tt * 10, 56 + tt * 16))
        else:
            # 夸奖立刻救回！
            stage, growth_pip, water, mood = 4, 5, 95, 98
            mood_label = "HAPPY"
            rt = lt - 5.2
            plant_dy = -int(round(abs(math.sin(rt * 6.5)) * 5))
            frame_idx = [1, 0, 2][int(rt * 7) % 3]
            bubble = "谢谢你! 好开心!"
            particles.append(("FX_HEART", 62, 50 - rt * 18))
            particles.append(("FX_HEART", 96, 48 - rt * 20))
            particles.append(("FX_STAR", 78, 42 - rt * 16))

    # === Act 3 (12.8 - 20.6s): 按 A 语音识别 + 10 音节植物语学舌（精准口型同步）===
    elif t < 20.6:
        stage, growth_pip = 4, 5
        if t < 13.45:
            btn_a_down = math.sin(clamp((t - 13.05) / 0.35) * math.pi)
            water, mood = 80, 84
            bubble = "按A说说话"
        elif t < 15.25:
            water, mood = 80, 84
            bubble = "我在听…"
            lt = t - 13.45
            env = math.sin(clamp(lt / 1.8) * math.pi)
            wave_l = 0.55 + 0.45 * math.sin(lt * 19.0) * math.cos(lt * 7.3)
            listen_level = int(clamp(env * wave_l * 22.0, 2, 22))
            frame_idx = 1 if int(lt * 4) % 2 == 0 else 2
        elif t < 15.85:
            water, mood = 80, 84
            bubble = "你: 开心 +0.92"
            bubble_reveal = clamp((t - 15.25) / 0.4)
        else:
            water, mood = 96, 100
            m_open, note_i = is_mimic_mouth_open(t)
            mouth_open = m_open
            bubble = "哔哩? 你在问我吗~"
            bubble_reveal = clamp((t - 15.85) / 0.65)
            if t < 17.45:
                shear = 2
                if m_open:
                    frame_idx = 1 if (note_i % 2 == 0) else 2
                    plant_dy = -2
                else:
                    frame_idx = 0
                    plant_dy = 0
            else:
                phase = ((t - 17.45) % 0.52) / 0.52
                plant_dy = -int(round(4.0 * math.sin(phase * math.pi)))
                frame_idx = [1, 0, 2][int((t - 17.45) * 7) % 3]
            dt_m = t - 15.85
            for k in range(3):
                pt = dt_m - k * 0.35
                if 0.0 <= pt < 2.0:
                    particles.append(("FX_NOTE", 94 + k * 8 + math.sin(pt * 5) * 4, 52 - pt * 18))
            if dt_m > 0.6:
                pt2 = (dt_m - 0.6) % 1.4
                particles.append(("FX_HEART", 56 + math.sin(pt2 * 4) * 5, 54 - pt2 * 16))

    # === Act 4 (20.6 - 27.0s): 光敏 Bayer 4×4 溶解 + 黑白弯月星夜安睡 ===
    elif t < 27.0:
        stage, growth_pip, water, mood = 4, 5, 95, 96
        if t < 21.1:
            mode = "day"
            bubble = "安静下来啦…"
        elif t < 22.6:
            dissolve = smoothstep((t - 21.1) / 1.5)
            mood_label = "SLEEP" if dissolve > 0.5 else "HAPPY"
            bubble = "晚安… 我会梦见你"
            bubble_reveal = clamp((t - 21.3) / 0.9)
            frame_idx = 3 if dissolve > 0.55 else 0
        elif t < 26.0:
            mode = "night"
            mood_label = "SLEEP"
            frame_idx = 3
            plant_dy = int(t * 0.9) % 2
            bubble = "晚安… 我会梦见你"
            zt = (t - 22.6) % 1.5
            particles.append(("FX_ZZZ", 92 + zt * 8, 52 - zt * 15))
            if t > 23.3:
                zt2 = (t - 23.3) % 1.5
                particles.append(("FX_ZZZ", 96 + zt2 * 7, 46 - zt2 * 14))
        else:
            dissolve = 1.0 - smoothstep((t - 26.0) / 1.0)
            mood_label = "HAPPY" if dissolve < 0.5 else "SLEEP"
            bubble = "早安! 新的一天~"
            frame_idx = 0

    # === Act 5 (27.0 - 34.4s): 11 种体感（倾斜摇曳 + 强晃撞框 + 倒立翻转 + 轻敲笑眯眼）===
    elif t < 34.4:
        mt = t - 27.0
        stage, growth_pip, water, mood = 4, 5, 96, 98
        if mt < 2.4:
            # 倾斜摇曳
            device_rot = 9.0 * math.sin(mt * math.pi / 1.15) * (1.0 - 0.12 * mt)
            shear = int(round(-device_rot * 0.75))
            body_deg = -device_rot * 0.65
            plant_dx = int(round(device_rot * 1.1))
            frame_idx = 1 if device_rot > 2 else (2 if device_rot < -2 else 0)
            bubble = "摇摇晃晃好舒服~"
        elif mt < 4.1:
            # 强晃撞框弹星！
            bt = mt - 2.4
            if bt < 0.35:
                k = ease_out_cubic(bt / 0.35)
                plant_dx = int(round(k * 42))
                body_deg = k * 18.0
                frame_idx = 8  # dizzy
            else:
                rb = bt - 0.35
                plant_dx = int(round(42 * math.exp(-rb * 4.0) * math.cos(rb * 9.0)))
                body_deg = -16.0 * math.exp(-rb * 3.5) * math.cos(rb * 8.0)
                frame_idx = 10 if rb < 0.7 else 8  # surprise → dizzy
                particles.append(("FX_STAR", 136 - rb * 18, 52 - rb * 16))
                particles.append(("FX_STAR", 140 - rb * 12, 68 + rb * 8))
                particles.append(("FX_STAR", 130 - rb * 22, 42 - rb * 12))
            bubble = "好晕…"
        elif mt < 5.8:
            # 翻转倒立
            ft = mt - 4.1
            rot180 = True
            frame_idx = 10  # surprise
            plant_dy = int(round(math.sin(ft * 4.0) * 2))
            bubble = "翻转啦!"
            particles.append(("FX_STAR", 52, 48 - (ft % 1.0) * 14))
            particles.append(("FX_STAR", 104, 48 - ((ft + 0.5) % 1.0) * 14))
        else:
            # 轻敲双击开心笑眯眼弹跳
            gt = mt - 5.8
            plant_dy = -int(round(abs(math.sin(gt * 6.8)) * 7 * math.exp(-gt * 1.1)))
            frame_idx = 9  # giggle
            bubble = "好开心! 再摸摸我~"
            particles.append(("FX_HEART", 60, 48 - gt * 18))
            particles.append(("FX_HEART", 96, 46 - gt * 20))

    # === Act 6 (34.4 - 42.4s): 按左 C 菜单 → 番茄钟伴读 → 晃动分心 → 倒计时归零「专注花园」小花绽放！===
    elif t < 42.4:
        pt = t - 34.4
        stage, growth_pip, water, mood = 4, 5, 96, 98
        # 已有 2 朵历史专注小花点缀草地
        garden_flowers = [
            (18, 86, 0, "FL_WHITE"),
            (32, 88, 2, "FL_PURPLE"),
        ]
        if pt < 1.8:
            if pt < 0.35:
                btn_c_down = math.sin((pt / 0.35) * math.pi)
            panel = "menu"
            sel = 0 if pt < 0.7 else 1
            panel_param = {"sel": sel}
            bubble = "按A说说话  按C入菜单"
        elif pt < 3.4:
            # 专注期间晃动触发分心提醒
            dt_d = pt - 1.8
            panel = "pomo"
            panel_param = {"sec": 2, "done": 2}
            device_rot = 4.2 * math.sin(dt_d * 18.0) * math.exp(-dt_d * 2.4)
            frame_idx = 10
            plant_dx = -1 if int(dt_d * 12) % 2 == 0 else 1
            bubble = "别晃我 我在专注"
        elif pt < 5.0:
            # 倒计时最后 2 秒 00:02 → 00:01
            panel = "pomo"
            rem = 2 if pt < 4.2 else 1
            panel_param = {"sec": rem, "done": 2}
            frame_idx = 0 if (int(pt * 1.4) % 3 != 2) else 3
            bubble = "专注完成" if rem == 1 else "安静下来啦…"
        else:
            # 00:00 番茄完成！番茄数 2/4→3/4，花瓣星星绽放，草地依次盛开 3 朵彩色番茄钟专注小花！
            ft = pt - 5.0
            panel = "pomo" if ft < 1.35 else "none"
            panel_param = {"sec": 0, "done": 3}
            garden_flowers.append((136, 86, 0, "FL_YELLOW"))  # 第 3 朵暖黄小花立刻盛开！
            if ft > 0.45:
                garden_flowers.append((146, 89, 1, "FL_RED"))   # 郁金香红花！
            if ft > 0.90:
                garden_flowers.append((124, 88, 3, "FL_PURPLE"))  # 高茎紫花！
            if ft > 1.35:
                # 收起番茄面板，全屏欣赏开满番茄钟小花的草地花园！
                garden_flowers.append((44, 87, 0, "FL_YELLOW"))
                garden_flowers.append((112, 86, 2, "FL_WHITE"))
            plant_dy = -int(round(abs(math.sin(ft * 6.0)) * 4 * math.exp(-ft * 0.7)))
            frame_idx = [1, 0, 2][int(ft * 6) % 3]
            bubble = "休息一下 喝口水吧"
            bubble_reveal = clamp(ft / 0.55)
            # 花瓣 + 星星庆祝特效
            cx_fx = 122 if panel == "pomo" else 80
            particles.append(("FX_PETAL", cx_fx - 18 - ft * 8, 50 - ft * 12))
            particles.append(("FX_PETAL", cx_fx + 18 + ft * 9, 48 - ft * 10))
            particles.append(("FX_STAR", cx_fx, 40 - ft * 14))

    # === Act 7 (42.4 - 48.0s): 教它认词 · 纯净摆件模式（小蜗牛+专注花海）· 多代家谱 ===
    elif t < 48.0:
        st = t - 42.4
        stage, growth_pip, water, mood = 4, 5, 98, 98
        garden_flowers = [
            (18, 86, 0, "FL_WHITE"),
            (32, 88, 2, "FL_PURPLE"),
            (44, 87, 0, "FL_YELLOW"),
            (116, 86, 2, "FL_WHITE"),
            (132, 87, 1, "FL_RED"),
            (144, 88, 3, "FL_YELLOW"),
        ]
        if st < 1.9:
            panel = "teach"
            saved = st > 1.15
            lv = int(8 + 12 * abs(math.sin(st * 11.0))) if not saved else 2
            panel_param = {"level": lv, "saved": saved}
            bubble = "请说: 喜欢你" if not saved else "已记住!"
            if saved:
                particles.append(("FX_STAR", 112, 48 - (st - 1.15) * 18))
        elif st < 3.9:
            # 纯净无 HUD 摆件生态缸 + 番茄钟小花海 + 小蜗牛悠闲爬过草地
            eco_mode = True
            snail_x = int(16 + (st - 1.9) * 14)
            frame_idx = [0, 1, 0, 2][int(st * 1.8) % 4]
            if (st % 2.4) < 0.18:
                frame_idx = 3
        else:
            panel = "lineage"
            frame_idx = [0, 1, 0, 2][int(st * 2.0) % 4]
            bubble = "谢谢你! 好开心!"
            particles.append(("FX_HEART", 114, 48 - (st - 3.9) * 12))

    # === Act 8 (48.0 - 52.0s): 开源与一键烧录收尾卡（满园专注小花相伴）===
    else:
        stage, growth_pip, water, mood = 4, 5, 100, 100
        garden_flowers = [
            (18, 86, 0, "FL_WHITE"),
            (32, 88, 2, "FL_PURPLE"),
            (44, 87, 0, "FL_YELLOW"),
            (116, 86, 2, "FL_WHITE"),
            (132, 87, 1, "FL_RED"),
            (144, 88, 3, "FL_YELLOW"),
        ]
        frame_idx = [0, 1, 0, 2][int(t * 2.0) % 4]
        if (t % 3.0) < 0.18:
            frame_idx = 3
        bubble = "按A说说话  按C入菜单"
        bubble_reveal = clamp((t - 48.0) / 0.7)
        pt = (t - 48.0) % 2.0
        particles.append(("FX_STAR", 50 + math.sin(pt * 3) * 4, 46 - pt * 12))
        particles.append(("FX_NOTE", 104, 48 - pt * 11))

    scr320 = render_firmware_screen(
        t=t,
        stage=stage,
        frame_idx=frame_idx,
        water=water,
        mood=mood,
        growth_pip=growth_pip,
        mood_label=mood_label,
        bubble=bubble,
        bubble_reveal=bubble_reveal,
        dissolve=dissolve,
        mode=mode,
        plant_dx=plant_dx,
        plant_dy=plant_dy,
        shear=shear,
        body_deg=body_deg,
        rot180=rot180,
        mouth_open=mouth_open,
        listen_level=listen_level,
        panel=panel,
        panel_param=panel_param,
        eco_mode=eco_mode,
        particles=particles,
        garden_flowers=garden_flowers,
        snail_x=snail_x,
    )
    scr640 = Image.fromarray(scr320, mode="RGB").resize((640, 480), Image.Resampling.NEAREST)

    device, (lx0, ly0) = build_wio_shell_template(night_k, btn_a_down, btn_c_down)
    device.paste(scr640, (lx0, ly0))

    glint = Image.new("RGBA", device.size, (0, 0, 0, 0))
    gd = ImageDraw.Draw(glint)
    gd.polygon([(lx0, ly0), (lx0 + 230, ly0), (lx0, ly0 + 190)], fill=(255, 255, 255, 10))
    device.alpha_composite(glint)

    if abs(device_rot) > 0.05:
        device = device.rotate(device_rot, resample=Image.Resampling.BICUBIC, expand=False)

    bg = make_studio_backdrop(night_k).convert("RGBA")
    bg.alpha_composite(device, (32, int(round(48 + device_offset_y))))
    draw_editorial_panel(bg, t, night_k, active_act, act_alpha, act_slide_y)

    if t < 0.45:
        k = smoothstep(t / 0.45)
        bg.alpha_composite(Image.new("RGBA", (VID_W, VID_H), (245, 242, 235, int((1.0 - k) * 255))))
    elif t > DURATION - 0.60:
        k = smoothstep((t - (DURATION - 0.60)) / 0.60)
        bg.alpha_composite(Image.new("RGBA", (VID_W, VID_H), (245, 242, 235, int(k * 255))))

    return bg.convert("RGB")


# ---------------------------------------------------------------------
# 52 秒原创立体声配乐 + 全八幕精准同步音效
# ---------------------------------------------------------------------
def synth_audio(wav_path: Path):
    n = int(DURATION * SR)
    L = np.zeros(n, dtype=np.float64)
    R = np.zeros(n, dtype=np.float64)

    def add_tone(t0: float, dur: float, freq: float, amp: float, pan: float = 0.0, kind: str = "kalimba"):
        i0 = int(t0 * SR)
        m = int(dur * SR)
        if i0 >= n or m <= 0:
            return
        i1 = min(n, i0 + m)
        seg = np.arange(i1 - i0, dtype=np.float64) / SR
        if kind == "kalimba":
            env = np.minimum(seg / 0.008, 1.0) * np.exp(-seg * 5.2)
            sig = (
                0.76 * np.sin(2.0 * np.pi * freq * seg)
                + 0.18 * np.sin(2.0 * np.pi * freq * 2.0 * seg) * np.exp(-seg * 9.0)
                + 0.06 * np.sin(2.0 * np.pi * freq * 3.0 * seg) * np.exp(-seg * 14.0)
            ) * env
        elif kind == "chirp":
            f_inst = freq * (1.0 + 0.04 * (seg / max(0.01, dur)))
            ph = 2.0 * np.pi * np.cumsum(f_inst) / SR
            env = np.clip(np.minimum(seg / 0.005, 1.0) * np.minimum((dur - seg) / 0.010, 1.0), 0.0, 1.0)
            sig = (0.72 * np.sin(ph) + 0.22 * np.sin(2.0 * ph) + 0.06 * np.sin(3.0 * ph)) * env
        elif kind == "click":
            env = np.exp(-seg * 140.0)
            sig = (np.sin(2.0 * np.pi * 1600.0 * seg) * 0.6 + np.sin(2.0 * np.pi * 3200.0 * seg) * 0.4) * env
        elif kind == "boing":
            f_inst = freq * (1.0 + 0.45 * np.sin(seg * 26.0) * np.exp(-seg * 7.0))
            ph = 2.0 * np.pi * np.cumsum(f_inst) / SR
            env = np.minimum(seg / 0.006, 1.0) * np.exp(-seg * 7.0)
            sig = (0.8 * np.sin(ph) + 0.2 * np.sin(2.0 * ph)) * env
        elif kind == "bonk":
            f_inst = freq * np.exp(-seg * 10.0) + 110.0
            ph = 2.0 * np.pi * np.cumsum(f_inst) / SR
            env = np.minimum(seg / 0.003, 1.0) * np.exp(-seg * 14.0)
            sig = np.sin(ph) * env
        else:
            env = np.minimum(seg / 0.015, 1.0) * np.exp(-seg * 3.4)
            sig = np.sin(2.0 * np.pi * freq * seg) * env

        gl = amp * math.sqrt(0.5 * (1.0 - pan))
        gr = amp * math.sqrt(0.5 * (1.0 + pan))
        L[i0:i1] += sig * gl
        R[i0:i1] += sig * gr

    # 温暖治愈五声音阶背景旋律（在学舌片段压低避让，在夜间段降八度柔和）
    arp_notes = [261.63, 329.63, 392.00, 523.25, 392.00, 440.00, 329.63, 392.00,
                 293.66, 392.00, 440.00, 587.33, 440.00, 392.00, 329.63, 261.63]
    step = 0.42
    t_bgm = 0.20
    idx = 0
    while t_bgm < DURATION - 0.8:
        in_night = 21.1 <= t_bgm <= 26.2
        in_mimic = 15.5 <= t_bgm <= 17.6
        base_amp = 0.072 if in_mimic else (0.105 if in_night else 0.14)
        freq = arp_notes[idx % len(arp_notes)] * (0.5 if in_night else 1.0)
        pan = 0.28 * math.sin(idx * 0.8)
        add_tone(t_bgm, 0.75, freq, base_amp, pan=pan, kind="kalimba")
        if idx % 4 == 0:
            add_tone(t_bgm, 1.15, freq * 0.5, base_amp * 0.70, pan=-pan * 0.5, kind="sine")
        t_bgm += step
        idx += 1

    # Act 1 校准完成清脆叮咚
    add_tone(5.20, 0.35, 659.25, 0.19, pan=-0.1, kind="kalimba")
    add_tone(5.32, 0.45, 880.00, 0.21, pan=0.1, kind="kalimba")

    # Act 2 五阶段成长上行叮咚 + 委屈下行音 + 救回开心和弦
    for i, et in enumerate([6.9, 7.7, 8.5, 9.3]):
        hz = [523.25, 659.25, 783.99, 1046.50][i]
        add_tone(et, 0.32, hz, 0.19, pan=0.12, kind="kalimba")
        add_tone(et + 0.07, 0.38, hz * 1.25, 0.15, pan=-0.12, kind="kalimba")
    add_tone(10.15, 0.35, 392.00, 0.18, pan=0.0, kind="kalimba")
    add_tone(10.35, 0.45, 329.63, 0.18, pan=0.0, kind="kalimba")
    add_tone(11.42, 0.32, 783.99, 0.20, pan=-0.1, kind="kalimba")
    add_tone(11.55, 0.45, 1046.50, 0.22, pan=0.1, kind="kalimba")

    # Act 3 按 A 咔哒 + 10 音节精准上扬疑问学舌 + 开心回响
    add_tone(13.15, 0.04, 1600.0, 0.24, pan=-0.2, kind="click")
    for s, e, hz in MIMIC_SCHEDULE:
        add_tone(s, e - s, hz, 0.30, pan=0.05, kind="chirp")
    add_tone(17.45, 0.30, 783.99, 0.18, pan=-0.1, kind="kalimba")
    add_tone(17.57, 0.45, 1046.50, 0.20, pan=0.1, kind="kalimba")

    # Act 4 入夜柔和下行钟声
    for i, hz in enumerate([659.25, 523.25, 392.00]):
        add_tone(21.25 + i * 0.22, 0.85, hz, 0.16, pan=(-0.2 + i * 0.2), kind="kalimba")

    # Act 5 撞框 bonk + 翻转 whoa + 轻敲 boing
    add_tone(29.72, 0.22, 340.0, 0.28, pan=0.25, kind="bonk")
    add_tone(31.15, 0.28, 587.33, 0.18, pan=0.0, kind="boing")
    add_tone(32.85, 0.32, 440.0, 0.22, pan=0.0, kind="boing")

    # Act 6 按左 C 咔哒 + 晃动分心提示 + 39.4s 番茄完成温暖四音钟声（专注花园小花绽放！）
    add_tone(34.50, 0.04, 1600.0, 0.22, pan=-0.2, kind="click")
    add_tone(36.25, 0.20, 480.0, 0.22, pan=0.0, kind="bonk")
    for i, hz in enumerate([523.25, 659.25, 783.99, 1046.50]):
        add_tone(39.42 + i * 0.14, 0.65, hz, 0.20, pan=(-0.2 + i * 0.13), kind="kalimba")

    # Act 7 教它认词成功叮咚 + 家谱移栽柔光和弦
    add_tone(43.58, 0.36, 880.00, 0.20, pan=0.1, kind="kalimba")
    add_tone(43.72, 0.48, 1046.50, 0.20, pan=-0.1, kind="kalimba")
    add_tone(46.40, 0.60, 523.25, 0.16, pan=-0.15, kind="kalimba")
    add_tone(46.55, 0.70, 659.25, 0.16, pan=0.15, kind="kalimba")

    fade_in_n = int(0.4 * SR)
    fade_out_n = int(1.0 * SR)
    env_all = np.ones(n, dtype=np.float64)
    env_all[:fade_in_n] = np.linspace(0.0, 1.0, fade_in_n)
    env_all[-fade_out_n:] = np.linspace(1.0, 0.0, fade_out_n)
    L = np.tanh(L * env_all * 1.15) * 0.88
    R = np.tanh(R * env_all * 1.15) * 0.88

    pcm = np.empty(n * 2, dtype=np.int16)
    pcm[0::2] = np.clip(L * 32767.0, -32767, 32767).astype(np.int16)
    pcm[1::2] = np.clip(R * 32767.0, -32767, 32767).astype(np.int16)

    wav_path.parent.mkdir(parents=True, exist_ok=True)
    with wave.open(str(wav_path), "wb") as wf:
        wf.setnchannels(2)
        wf.setsampwidth(2)
        wf.setframerate(SR)
        wf.writeframes(pcm.tobytes())


def main():
    DIST.mkdir(parents=True, exist_ok=True)
    PREVIEW_DIR.mkdir(parents=True, exist_ok=True)

    print(f"[1/3] Synthesizing {DURATION:.1f}s stereo audio -> {OUT_WAV}")
    synth_audio(OUT_WAV)

    print(f"[2/3] Rendering {TOTAL_FRAMES} frames ({VID_W}x{VID_H} @ {FPS}fps) -> {OUT_MP4}")
    cmd = [
        "ffmpeg", "-y",
        "-f", "rawvideo",
        "-vcodec", "rawvideo",
        "-pix_fmt", "rgb24",
        "-s", f"{VID_W}x{VID_H}",
        "-r", str(FPS),
        "-i", "-",
        "-i", str(OUT_WAV),
        "-c:v", "libx264",
        "-preset", "medium",
        "-crf", "18",
        "-pix_fmt", "yuv420p",
        "-movflags", "+faststart",
        "-c:a", "aac",
        "-b:a", "160k",
        "-shortest",
        str(OUT_MP4),
    ]
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stderr=subprocess.PIPE)
    assert proc.stdin is not None

    key_frames = {
        int(4.4 * FPS): "v3_kf1_calib.png",
        int(13.25 * FPS): "v3_kf2_btnA.png",
        int(40.1 * FPS): "v3_kf3_pomo_flower1.png",
        int(41.4 * FPS): "v3_kf4_pomo_garden.png",
        int(45.4 * FPS): "v3_kf5_eco_snail.png",
    }

    for fi in range(TOTAL_FRAMES):
        img = render_frame(fi)
        if fi in key_frames:
            img.save(PREVIEW_DIR / key_frames[fi])
        proc.stdin.write(img.tobytes())
        if (fi + 1) % 300 == 0 or fi + 1 == TOTAL_FRAMES:
            print(f"  progress: {fi + 1}/{TOTAL_FRAMES} ({(fi + 1) * 100 // TOTAL_FRAMES}%)", flush=True)

    proc.stdin.close()
    err = proc.stderr.read().decode("utf-8", errors="ignore") if proc.stderr else ""
    rc = proc.wait()
    if rc != 0:
        print(err, file=sys.stderr)
        raise SystemExit(rc)

    OUT_WAV.unlink(missing_ok=True)
    sz = OUT_MP4.stat().st_size
    print(f"[3/3] DONE: {OUT_MP4} ({sz:,} bytes / {sz / (1024 * 1024):.2f} MB)")


if __name__ == "__main__":
    main()
