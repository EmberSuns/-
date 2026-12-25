#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
make_demo_video.py —— 「情绪植物 · Wio Terminal」高审美产品演示视频生成器
=====================================================================
产出：dist/EmotionPlant_Demo.mp4（1280×720 @ 30fps, H.264 + AAC 44.1kHz 立体声, ~28s）

设计理念：
  · Analogue Pocket × 治愈系像素微缩生态缸：
    温润米白/浅鼠尾草摄影棚背景（夜间丝滑暗场过渡至午夜靛蓝），
    2× 超采样抗锯齿工业设计风 Wio Terminal 白色机身 + 实体顶部 A/B/C 按键按压动效 + 蓝色五向摇杆；
  · 屏幕内 100% 真实调用 firmware 同源美术（tools/art_world.py + generated/zh_font.h），
    整数 2× 邻近放大（320×240 → 640×480）保留锋利像素边缘；
  · 真实还原五大亮点：五阶段成长延时、按 A 语音聆听 + 10 音节上扬疑问植物语学舌（逐帧口型同步）、
    光敏 Bayer 4×4 有序抖动昼夜溶解 + 弯月黑白贴纸夜景、机身真实物理倾斜摆动 + 番茄钟伴读、收尾信息卡；
  · 原创合成 44.1kHz 立体声温暖五声音阶木琴/八音盒配乐 + 帧级精准同步音效（采用实机日志同款 10 音学舌频率）。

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
DURATION = 28.0
TOTAL_FRAMES = int(DURATION * FPS)
SR = 44100

# 实机日志 115_mimic_verify.log 同款 10 音节上扬疑问学舌旋律（Hz）
MIMIC_FREQS = [622, 740, 830, 830, 988, 988, 1108, 1108, 1244, 1480]
MIMIC_START_T = 7.75
MIMIC_NOTE_DUR = 0.068          # 单音节持续秒数（放慢一点让画面口型更有节奏感）
MIMIC_GAP_DUR = 0.036           # 音节间闭嘴停顿
MIMIC_LAST_SCALE = 1.55         # 尾音自然拉长

# ---------------------------------------------------------------------
# 缓动与数学工具
# ---------------------------------------------------------------------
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


FONT_ZH_BOLD = "/System/Library/Fonts/Hiragino Sans GB.ttc"
FONT_ZH_REG = "/System/Library/Fonts/Hiragino Sans GB.ttc"
FONT_MONO = "/System/Library/Fonts/SFNSMono.ttf"

# 预载字体缓存
F_TAG = load_font(FONT_MONO, 15)
F_TAG_ZH = load_font(FONT_ZH_BOLD, 15, index=2)
F_TITLE = load_font(FONT_ZH_BOLD, 40, index=2)
F_TITLE_LG = load_font(FONT_ZH_BOLD, 44, index=2)
F_SUB = load_font(FONT_ZH_REG, 19, index=0)
F_BODY = load_font(FONT_ZH_REG, 17, index=0)
F_MONO_SM = load_font(FONT_MONO, 14)
F_MONO_XS = load_font(FONT_MONO, 12)
F_PILL = load_font(FONT_ZH_BOLD, 14, index=2)


# ---------------------------------------------------------------------
# 学舌音节时间表（供音频合成与画面口型严格共享同一真相源）
# ---------------------------------------------------------------------
def mimic_note_schedule() -> list[tuple[float, float, float]]:
    """返回 [(start_s, end_s, freq_hz), ...]"""
    out = []
    t = MIMIC_START_T
    for i, hz in enumerate(MIMIC_FREQS):
        dur = MIMIC_NOTE_DUR * (MIMIC_LAST_SCALE if i == len(MIMIC_FREQS) - 1 else 1.0)
        out.append((t, t + dur, float(hz)))
        t += dur + MIMIC_GAP_DUR
    return out


MIMIC_SCHEDULE = mimic_note_schedule()


def is_mimic_mouth_open(t: float) -> tuple[bool, int]:
    """返回 (此刻蜂鸣器是否发声张嘴, 当前音节序号或 -1)"""
    for i, (s, e, _) in enumerate(MIMIC_SCHEDULE):
        if s <= t <= e:
            return True, i
    return False, -1


# ---------------------------------------------------------------------
# 屏幕 1× 原生中文 / ASCII 像素绘制（直接用固件生成的 zh_font.h / font5x7.h）
# ---------------------------------------------------------------------
def draw_pixel_text(img_rgb: np.ndarray, x: int, y: int, text: str, color: tuple[int, int, int], scale: int = 1):
    """在 320×240 屏幕上用固件同源 16×16 中文字库 + 5×7 ASCII 字库绘制锐利文字"""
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
# 真实固件 320×240 像素屏帧合成（同步最新打磨版 UI）
# ---------------------------------------------------------------------
BG_DAY = A.make_bg_day()
BG_NIGHT = A.make_bg_night()
ASSETS = AP.build_assets()
STAGE_NAMES = ["种子", "发芽", "幼苗", "花苞", "开花"]

# 手绘 7×7 像素小番茄（与最新 apps.cpp drawTomato() 完全一致）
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
    mouth_open: bool = False,
    listen_level: int = -1,
    pomo_sec: int = -1,
    pomo_done: int = 2,
    particles: list[tuple[str, float, float]] | None = None,
) -> np.ndarray:
    """输出 320×240 uint8 RGB 屏幕帧（与最新打磨版固件逐像素一致）"""
    scr = AP.Screen(BG_DAY, BG_NIGHT)

    # 1) 动态氛围：飘云 / 蝴蝶 / 闪烁星星 / 萤火虫
    c0x = int((t * 4.5 + 14) % 190) - 30
    c1x = int((t * 2.8 + 92) % 180) - 20
    scr.asset("CLOUD0", c0x, 22)
    scr.asset("CLOUD1", c1x, 31)
    bx = int(26 + 18 * math.sin(t * 0.9))
    by = int(52 + 5 * math.sin(t * 2.7))
    scr.asset(f"BFLY{int(t * 6) % 2}", bx, by)
    # 夜间星星/萤火虫（同时写入夜晚层）
    for i, (sx, sy) in enumerate([(18, 28), (44, 21), (105, 25), (140, 36)]):
        scr.asset(f"STAR{(int(t * 3) + i) % 2}", sx, sy)
    fx = int(124 + 10 * math.cos(t * 1.1))
    fy = int(66 + 4 * math.sin(t * 1.8))
    scr.asset(f"FIREFLY{int(t * 4) % 2}", fx, fy)

    # 2) 植物位置（番茄钟打开时植物优雅右移让位）
    base_x = (96 if pomo_sec >= 0 else 56) + plant_dx
    base_y = 40 + plant_dy

    # 地面椭圆投影
    scr.dither_rect(base_x + 12, 87, 24, 3, A.PAL["SHADOW"], 6)
    scr.dither_rect(base_x + 15, 86, 18, 1, A.PAL["SHADOW"], 4)

    # 3) 植物精灵（支持剪切摇曳与真实倾角旋转）
    if abs(body_deg) > 0.4:
        scr.sprite_rot(stage, frame_idx, base_x, base_y, body_deg, shear=shear)
    else:
        scr.sprite_motion(stage, frame_idx, base_x, base_y, shear=shear)

    # 4) 实时张嘴学舌动画（直接在花盆小脸上叠画可爱像素张嘴，同步音频音节！）
    if mouth_open:
        mx = base_x + 22
        my = base_y + 38
        scr.rect(mx, my, 4, 3, A.PAL["OUTLINE"])
        scr.rect(mx + 1, my + 1, 2, 1, A.PAL["MOUTH"])

    # 5) 粒子（爱心 / 音符 / 星星 / Zzz）
    if particles:
        for pname, px, py in particles:
            if pname in ASSETS:
                scr.asset(pname, int(px), int(py))

    # 6) 顶部 HUD（与最新打磨版一致：去 OFFLINE、紧凑情绪标、日/月角标）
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

    # 精简情绪标签（去掉 "MOOD " 前缀）
    scr.pill(3, 24, 38, 11, A.PAL["HUD_BG"], A.PAL["HUD_BORDER"])
    # 紧凑日/月图标角标（去掉旧版 OFFLINE）
    scr.pill(142, 24, 15, 11, A.PAL["HUD_BG"], A.PAL["HUD_BORDER"])
    is_night_ui = (mode == "night") or (dissolve is not None and dissolve > 0.5)
    scr.asset("HUD_MOON" if is_night_ui else "HUD_SUN", 146, 26)

    # 7) 聆听实时音量条（24 格绿色跳动）
    if listen_level >= 0:
        scr.pill(42, 24, 76, 11, A.PAL["HUD_BG"], A.PAL["HUD_BORDER"])
        for g in range(12):
            on = g < (listen_level // 2)
            scr.rect(45 + g * 6, 27, 5, 5, A.PAL["METER_GREEN"] if on else A.PAL["GAUGE_SLOT"])

    # 8) 番茄钟伴读面板（最新精修：内嵌时钟框 + 12 格高亮条 + 手绘 7×7 像素番茄）
    if pomo_sec >= 0:
        scr.pill(3, 37, 86, 56, A.PAL["HUD_BG"], A.PAL["HUD_BORDER"], A.PAL["HUD_BG_HI"])
        # 内嵌数字时钟槽
        scr.rect(7, 49, 78, 17, A.PAL["OUTLINE"])
        scr.rect(8, 50, 76, 15, A.PAL["HUD_BG_HI"])
        # 12 格进度条
        prog = clamp(1.0 - (pomo_sec / (25 * 60.0)))
        filled_segs = max(1, int(round(prog * 12)) + 3)
        for s in range(12):
            c = A.PAL["GAUGE_WATER"] if s < filled_segs else A.PAL["GAUGE_SLOT"]
            scr.rect(8 + s * 6, 69, 5, 4, c)
            if s < filled_segs:
                scr.rect(8 + s * 6, 69, 5, 1, A.PAL["GAUGE_WATER_HI"])
        # 4 颗手绘 7×7 番茄徽章
        for ti in range(4):
            draw_tomato_logical(scr, 9 + ti * 11, 77, ti < pomo_done)

    # 9) 底部对话气泡（带植物跟踪小尾巴 + 内阴影）
    scr.pill(4, 96, 152, 22, A.PAL["BUBBLE_BG"], A.PAL["BUBBLE_BORDER"])
    scr.rect(6, 97, 148, 1, A.PAL["CLOUD_SH"])
    tail_x = max(18, min(136, base_x + 22))
    scr.rect(tail_x - 2, 94, 5, 3, A.PAL["BUBBLE_BORDER"])
    scr.rect(tail_x - 1, 95, 3, 2, A.PAL["BUBBLE_BG"])
    # 右下角弹跳小三角光标 ▼
    caret_y = 113 + (int(t * 3) % 2)
    scr.rect(148, caret_y, 5, 1, A.PAL["TEXT_DIM"])
    scr.rect(149, caret_y + 1, 3, 1, A.PAL["TEXT_DIM"])
    scr.rect(150, caret_y + 2, 1, 1, A.PAL["TEXT_DIM"])

    # 10) 合成 160×120 RGB（支持 Bayer 4×4 溶解）并邻近 2× 放大到 320×240
    rgb160 = scr.to_rgb(mode, dissolve=dissolve)
    rgb320 = np.repeat(np.repeat(rgb160, 2, axis=0), 2, axis=1)

    # 11) 在 320×240 原生像素分辨率叠加中英文点阵文字
    txt_white = (255, 255, 255)
    txt_ink = (28, 34, 48) if not is_night_ui else (0, 0, 0)
    txt_sub = (182, 214, 245) if not is_night_ui else (255, 255, 255)

    draw_pixel_text(rgb320, 44, 10, STAGE_NAMES[stage], txt_white, scale=1)
    draw_pixel_text(rgb320, 82, 12, f"LV{stage + 1}", txt_sub, scale=1)
    draw_pixel_text(rgb320, 12, 52, mood_label, txt_white, scale=1)

    # 番茄钟面板文字
    if pomo_sec >= 0:
        draw_pixel_text(rgb320, 14, 78, "番茄钟", txt_white, scale=1)
        draw_pixel_text(rgb320, 122, 78, "专注", (130, 230, 150) if not is_night_ui else txt_white, scale=1)
        mm, ss = divmod(pomo_sec, 60)
        clock_str = f"{mm:02d}:{ss:02d}"
        cw = measure_pixel_text_w(clock_str, scale=2)
        draw_pixel_text(rgb320, 16 + (152 - cw) // 2, 108, clock_str, txt_white, scale=2)
        draw_pixel_text(rgb320, 114, 158, f"{pomo_done}/4", txt_sub, scale=1)

    # 气泡内单行垂直居中打字机文字
    if bubble:
        n_chars = max(1, int(math.ceil(len(bubble) * clamp(bubble_reveal))))
        shown = bubble[:n_chars]
        draw_pixel_text(rgb320, 20, 206, shown, txt_ink, scale=1)

    return rgb320


# ---------------------------------------------------------------------
# 工业设计风 Wio Terminal 机身渲染（2× 超采样抗锯齿 + 动态按键按压）
# ---------------------------------------------------------------------
def render_wio_device(screen320: np.ndarray, btn_a_down: float, btn_c_down: float, night_k: float) -> Image.Image:
    """返回 RGBA 图像（基准尺寸 740×580，含外扩阴影区便于无缝倾斜旋转）"""
    S = 2  # 2× 超采样抗锯齿
    W_out, H_out = 780, 620
    W2, H2 = W_out * S, H_out * S

    # 先画柔和阴影层
    shadow = Image.new("RGBA", (W2, H2), (0, 0, 0, 0))
    sd = ImageDraw.Draw(shadow)
    bx0, by0, bx1, by1 = 55 * S, 62 * S, 725 * S, 578 * S
    sh_alpha = int(lerp(56, 115, night_k))
    sd.rounded_rectangle([bx0 + 6 * S, by0 + 22 * S, bx1 + 6 * S, by1 + 26 * S], radius=34 * S, fill=(14, 22, 34, sh_alpha))
    shadow = shadow.filter(ImageFilter.GaussianBlur(radius=24 * S))

    canvas = shadow
    d = ImageDraw.Draw(canvas)

    # 顶部三个物理按键（A / B / C，位于左上檐，支持平滑下压动画）
    btn_specs = [
        (106, btn_a_down, True),   # Key A
        (166, 0.0, False),         # Key B
        (226, btn_c_down, True),   # Key C
    ]
    for bx, press, active in btn_specs:
        dy = int(round(press * 5.0))
        x0 = bx * S
        x1 = (bx + 42) * S
        y0 = (50 + dy) * S
        y1 = 68 * S
        cap_col = (64, 72, 84, 255) if press < 0.2 else (232, 116, 78, 255)
        d.rounded_rectangle([x0, y0, x1, y1], radius=5 * S, fill=cap_col)
        # 按压高亮微光环
        if press > 0.08:
            ring_a = int(170 * press)
            d.ellipse(
                [(bx + 21 - 24) * S, (46 - 14) * S, (bx + 21 + 24) * S, (46 + 18) * S],
                outline=(236, 128, 86, ring_a),
                width=2 * S,
            )

    # 右上侧蓝色电源/复位小拨动开关特征
    d.rounded_rectangle([658 * S, 53 * S, 688 * S, 66 * S], radius=4 * S, fill=(78, 152, 228, 255))

    # Wio Terminal 经典哑光洁白外壳（带细腻微渐变与倒角高光）
    shell_top = lerp_rgb((250, 249, 246), (222, 228, 238), night_k)
    shell_edge = lerp_rgb((214, 212, 206), (140, 150, 168), night_k)
    d.rounded_rectangle([bx0, by0, bx1, by1], radius=32 * S, fill=(*shell_edge, 255))
    d.rounded_rectangle([bx0 + 3 * S, by0 + 2 * S, bx1 - 3 * S, by1 - 5 * S], radius=30 * S, fill=(*shell_top, 255))
    # 顶部高光棱线
    d.rounded_rectangle(
        [bx0 + 5 * S, by0 + 4 * S, bx1 - 5 * S, by1 - 7 * S],
        radius=28 * S,
        outline=(255, 255, 255, int(lerp(180, 90, night_k))),
        width=2 * S,
    )

    # 黑色屏幕玻璃内框
    gx0, gy0, gx1, gy1 = 76 * S, 82 * S, 704 * S, 536 * S
    d.rounded_rectangle([gx0, gy0, gx1, gy1], radius=16 * S, fill=(22, 26, 34, 255))
    # 内框细微凹槽边
    d.rounded_rectangle([gx0, gy0, gx1, gy1], radius=16 * S, outline=(46, 52, 66, 255), width=2 * S)

    # 底部细节：左侧极简丝印 + 扬声器微孔 + 右下角经典蓝色五向摇杆
    silk_col = lerp_rgb((152, 154, 158), (112, 122, 138), night_k)
    f_silk = load_font(FONT_MONO, 13 * S)
    d.text((88 * S, 549 * S), "Wio Terminal", font=f_silk, fill=(*silk_col, 255))
    # 扬声器点阵微孔
    for row in range(2):
        for col in range(6):
            cx = (232 + col * 8) * S
            cy = (552 + row * 7) * S
            d.ellipse([cx - 2 * S, cy - 2 * S, cx + 2 * S, cy + 2 * S], fill=(*silk_col, 150))
    # 右下角蓝色五向摇杆
    jx, jy = 668 * S, 556 * S
    d.ellipse([jx - 16 * S, jy - 16 * S, jx + 16 * S, jy + 16 * S], fill=(188, 194, 204, 255))
    d.ellipse([jx - 13 * S, jy - 13 * S, jx + 13 * S, jy + 13 * S], fill=(62, 148, 232, 255))
    d.ellipse([jx - 8 * S, jy - 9 * S, jx + 6 * S, jy + 5 * S], fill=(116, 186, 248, 160))

    # 缩回 1× 抗锯齿机身
    device = canvas.resize((W_out, H_out), Image.Resampling.LANCZOS)

    # 严格整数 2× 邻近放大 LCD（320×240 → 640×480）——先精确贴入 604×454? 保持完美 600×450 或精确 2× 640×480!
    # 调整：黑框 gx=76..704 宽 628, gy=82..536 高 454；改用完美 640×480 需 1.875? NO!
    # 坚决保持 100% 整数 2× (640×480) 无插值！上面机身略放宽一点点就能放下 640×480 原生整数像素！
    return device


_SHELL_CACHE: dict[tuple[int, int, int], tuple[Image.Image, tuple[int, int]]] = {}


def build_wio_shell_template(night_k: float, btn_a_down: float, btn_c_down: float) -> tuple[Image.Image, tuple[int, int]]:
    """
    构造精确容纳 640×480（320×240 严格 2× 整数像素）屏幕的 Wio Terminal 机身 RGBA 图像。
    带缓存：静态昼/夜帧 0ms 复用，避免每帧重复做 2× 超采样高斯模糊。
    返回 (device_rgba, (lcd_x0, lcd_y0))
    """
    ckey = (int(round(night_k * 50)), int(round(btn_a_down * 20)), int(round(btn_c_down * 20)))
    if ckey in _SHELL_CACHE:
        cached_img, pos = _SHELL_CACHE[ckey]
        return cached_img.copy(), pos
    S = 2
    W_out, H_out = 760, 620
    W2, H2 = W_out * S, H_out * S

    # 屏幕正好 640×480，居中偏上：(60, 68) .. (700, 548)
    lcd_x0, lcd_y0 = 60, 68
    bx0, by0, bx1, by1 = 34 * S, 42 * S, 726 * S, 594 * S

    shadow = Image.new("RGBA", (W2, H2), (0, 0, 0, 0))
    sd = ImageDraw.Draw(shadow)
    sh_alpha = int(lerp(46, 112, night_k))
    sd.rounded_rectangle([bx0 + 4 * S, by0 + 14 * S, bx1 + 4 * S, by1 + 16 * S], radius=34 * S, fill=(12, 20, 32, sh_alpha))
    shadow = shadow.filter(ImageFilter.GaussianBlur(radius=12 * S))

    d = ImageDraw.Draw(shadow)

    # 顶部三按键 A / B / C
    for bx, press in [(84, btn_a_down), (144, 0.0), (204, btn_c_down)]:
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

    # 顶部右侧蓝色开关
    d.rounded_rectangle([662 * S, 33 * S, 692 * S, 46 * S], radius=4 * S, fill=(76, 152, 232, 255))

    # 哑光白工业外壳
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

    # 深炭灰玻璃屏幕边框
    gx0, gy0, gx1, gy1 = (lcd_x0 - 12) * S, (lcd_y0 - 12) * S, (lcd_x0 + 640 + 12) * S, (lcd_y0 + 480 + 12) * S
    d.rounded_rectangle([gx0, gy0, gx1, gy1], radius=14 * S, fill=(20, 24, 32, 255))
    d.rounded_rectangle([gx0, gy0, gx1, gy1], radius=14 * S, outline=(50, 56, 70, 255), width=2 * S)

    # 底部丝印、扬声器孔与经典蓝色五向摇杆
    silk_col = lerp_rgb((150, 154, 160), (118, 128, 144), night_k)
    f_silk = load_font(FONT_MONO, 13 * S)
    d.text((64 * S, 568 * S), "Wio Terminal  ·  SAMD51", font=f_silk, fill=(*silk_col, 255))
    for row in range(2):
        for col in range(6):
            cx = (288 + col * 8) * S
            cy = (571 + row * 7) * S
            d.ellipse([cx - 2 * S, cy - 2 * S, cx + 2 * S, cy + 2 * S], fill=(*silk_col, 135))
    # 蓝色五向摇杆
    jx, jy = 682 * S, 574 * S
    d.ellipse([jx - 14 * S, jy - 14 * S, jx + 14 * S, jy + 14 * S], fill=(186, 192, 202, 255))
    d.ellipse([jx - 11 * S, jy - 11 * S, jx + 11 * S, jy + 11 * S], fill=(58, 146, 232, 255))
    d.ellipse([jx - 6 * S, jy - 7 * S, jx + 5 * S, jy + 4 * S], fill=(124, 192, 250, 175))

    device = shadow.resize((W_out, H_out), Image.Resampling.LANCZOS)
    if len(_SHELL_CACHE) > 96:
        _SHELL_CACHE.clear()
    _SHELL_CACHE[ckey] = (device, (lcd_x0, lcd_y0))
    return device.copy(), (lcd_x0, lcd_y0)


# 预渲染无按键变化时的背景光晕查找表（极速且丝滑）
YY, XX = np.mgrid[0:VID_H, 0:VID_W].astype(np.float32)
RAD_BG = np.sqrt(((XX - 420.0) / 760.0) ** 2 + ((YY - 340.0) / 520.0) ** 2)
RAD_BG = np.clip(RAD_BG, 0.0, 1.0)[..., None]


_BG_CACHE: dict[int, Image.Image] = {}


def make_studio_backdrop(night_k: float) -> Image.Image:
    """温润摄影棚径向渐变背景：日间米白鼠尾草 ↔ 夜间深邃午夜靛蓝"""
    bkey = int(round(night_k * 50))
    if bkey in _BG_CACHE:
        return _BG_CACHE[bkey].copy()
    c_in_day = np.array([248.0, 245.0, 238.0], dtype=np.float32)
    c_out_day = np.array([228.0, 236.0, 226.0], dtype=np.float32)
    c_in_night = np.array([26.0, 34.0, 52.0], dtype=np.float32)
    c_out_night = np.array([11.0, 15.0, 24.0], dtype=np.float32)

    c_in = c_in_day * (1.0 - night_k) + c_in_night * night_k
    c_out = c_out_day * (1.0 - night_k) + c_out_night * night_k
    # 过渡中段略向深色微倾（gamma=1.35），让昼夜切换显得更有电影感且衬托白色文字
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
# 章节文案定义（五幕结构，留白克制、杂志级排印）
# ---------------------------------------------------------------------
ACTS = [
    (
        0.0, 5.2,
        "01 / GROWTH",
        "情绪植物",
        "Wio Terminal 离线像素赛博宠物",
        "夸奖即浇水，陪伴促成长。\n从一颗种子到六瓣开花，\n五阶段像素生命全离线运行。",
        ["单板即玩", "无需联网", "Flash 掉电存档"],
    ),
    (
        5.2, 12.2,
        "02 / VOICE & MIMIC",
        "听懂情绪，模仿语气",
        "离线 KWS · 韵律分析 · 植物语学舌",
        "按 A 说句话，植物能分辨词意与语调，\n还会用五声音阶模仿你的起伏、语速\n与疑问尾音，同步张嘴歪头回话。",
        ["16 内置词+自教", "疑问尾音识别", "实时口型同步"],
    ),
    (
        12.2, 17.6,
        "03 / DAY & NIGHT",
        "昼夜双模式像素世界",
        "光敏自动感应 · Bayer 4×4 抖动溶解",
        "白天是 85 色阳光草坡，\n环境变暗即逐像素溶解为 1-bit 黑白\n贴纸风星夜与弯月，静静伴你入眠。",
        ["85 色白昼", "1-bit 黑白星夜", "自动打盹 Zzz"],
    ),
    (
        17.6, 23.6,
        "04 / MOTION & FOCUS",
        "11 种体感与番茄伴读",
        "三轴加速度物理反馈 · 4 档番茄钟",
        "倾斜不倒翁摇曳、轻敲开心弹跳、\n画圈起风；切入番茄钟安静伴读，\n专注时晃动机身还会撒娇提醒分心。",
        ["弹簧阻尼物理", "手绘像素番茄", "分心防打扰"],
    ),
    (
        23.6, 28.0,
        "05 / CODECRAFT HUB",
        "单板离线 · 一键烧录",
        "EmotionPlant · Open Source (MIT)",
        "无需外接传感器与任何排线，\n连接 Wio Terminal 即可通过\nCodeCraft Hub 网页一键烧录体验。",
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
    """右侧杂志风排版区（x=812..1236），随昼夜平滑切换文字明暗极性"""
    _, _, tag, title, subtitle, body, pills = ACTS[active_act]
    overlay = Image.new("RGBA", (VID_W, VID_H), (0, 0, 0, 0))
    d = ImageDraw.Draw(overlay)

    a = clamp(act_alpha)
    # 文字极性避开中灰低对比区：在 night_k 0.38..0.52 快速切到高反差象牙白，全程保证可读性
    text_k = smoothstep((night_k - 0.36) / 0.18)
    ink = lerp_rgb((24, 32, 40), (246, 249, 255), text_k)
    sub_col = lerp_rgb((76, 110, 88), (150, 202, 250), text_k)
    body_col = lerp_rgb((72, 80, 90), (196, 206, 222), text_k)
    pill_bg = lerp_rgb((232, 238, 230), (34, 46, 68), text_k)
    pill_bdr = lerp_rgb((192, 206, 192), (82, 106, 144), text_k)
    accent = lerp_rgb((222, 108, 72), (246, 202, 110), text_k)

    x0 = 814
    y = int(round(146 + act_slide_y))

    # 章节编号细线徽标
    d.rectangle([x0, y + 7, x0 + 26, y + 9], fill=(*accent, int(255 * a)))
    d.text((x0 + 36, y - 2), tag, font=F_TAG, fill=(*accent, int(255 * a)))
    y += 38

    # 主标题
    d.text((x0, y), title, font=F_TITLE, fill=(*ink, int(255 * a)))
    y += 60

    # 副标题
    d.text((x0, y), subtitle, font=F_SUB, fill=(*sub_col, int(255 * a)))
    y += 42

    # 极细分割线
    line_col = lerp_rgb((206, 212, 204), (62, 76, 102), night_k)
    d.rectangle([x0, y, x0 + 380, y + 1], fill=(*line_col, int(200 * a)))
    y += 26

    # 正文三行
    for line in body.splitlines():
        d.text((x0, y), line, font=F_BODY, fill=(*body_col, int(255 * a)))
        y += 32

    # 特性胶囊标签
    y += 18
    px = x0
    for ptxt in pills:
        bb = d.textbbox((0, 0), ptxt, font=F_PILL)
        pw = (bb[2] - bb[0]) + 22
        if px + pw > 1240:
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

    # 顶部右上角极简项目铭牌
    brand_col = lerp_rgb((138, 144, 140), (132, 146, 168), night_k)
    d.text((1042, 36), "EMOTION PLANT  ·  v1.0", font=F_MONO_XS, fill=(*brand_col, 200))

    # 底部 5 段式极细进度指示条（像工业设计展示片的时间轴）
    bar_y = 668
    seg_w = 72
    seg_gap = 10
    bx_start = x0
    track_col = lerp_rgb((206, 212, 206), (48, 60, 82), night_k)
    for i, (s_t, e_t, *_rest) in enumerate(ACTS):
        sx = bx_start + i * (seg_w + seg_gap)
        d.rounded_rectangle([sx, bar_y, sx + seg_w, bar_y + 3], radius=2, fill=(*track_col, 220))
        prog = clamp((t - s_t) / max(0.01, e_t - s_t))
        if prog > 0:
            fw = max(3, int(round(seg_w * prog)))
            d.rounded_rectangle([sx, bar_y, sx + fw, bar_y + 3], radius=2, fill=(*accent, 255))

    canvas.alpha_composite(overlay)


# ---------------------------------------------------------------------
# 主时间轴：驱动每一帧画面
# ---------------------------------------------------------------------
def render_frame(fi: int) -> Image.Image:
    t = fi / float(FPS)

    # 确定当前幕与淡入淡出
    active_act = len(ACTS) - 1
    for i, (s_t, e_t, *_r) in enumerate(ACTS):
        if s_t <= t < e_t:
            active_act = i
            break
    act_s, act_e = ACTS[active_act][0], ACTS[active_act][1]
    fade_in = ease_out_cubic((t - act_s) / 0.55)
    fade_out = 1.0 - smoothstep((t - (act_e - 0.35)) / 0.35) if active_act < len(ACTS) - 1 else 1.0
    act_alpha = min(fade_in, fade_out)
    act_slide_y = (1.0 - fade_in) * 14.0

    # 全局昼夜背景气氛系数（Act III 12.2s..17.6s 丝滑入夜又复晓）
    if t < 12.6:
        night_k = 0.0
    elif t < 14.0:
        night_k = smoothstep((t - 12.6) / 1.4)
    elif t < 16.9:
        night_k = 1.0
    elif t < 17.8:
        night_k = 1.0 - smoothstep((t - 16.9) / 0.9)
    else:
        night_k = 0.0

    # 默认屏幕状态
    stage = 4
    frame_idx = 0
    water = 80
    mood = 82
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
    mouth_open = False
    listen_level = -1
    pomo_sec = -1
    pomo_done = 2
    particles: list[tuple[str, float, float]] = []
    btn_a_down = 0.0
    btn_c_down = 0.0
    device_rot = 0.0
    device_offset_y = 0.0

    # === Act I: 0.0 - 5.2s 开场与五阶段成长延时 ===
    if t < 5.2:
        intro_k = ease_out_cubic(t / 0.9)
        device_offset_y = (1.0 - intro_k) * 28.0
        # 阶段延时：0.8->发芽, 1.7->幼苗, 2.6->花苞, 3.5->开花
        if t < 0.8:
            stage, growth_pip, water, mood = 0, 2, 50, 60
            bubble = "你好呀! 今天也要开心!"
        elif t < 1.7:
            stage, growth_pip, water, mood = 1, 3, 62, 70
            bubble = "我又长大啦! 现在是「发芽」!"
        elif t < 2.6:
            stage, growth_pip, water, mood = 2, 4, 74, 80
            bubble = "我又长大啦! 现在是「幼苗」!"
        elif t < 3.5:
            stage, growth_pip, water, mood = 3, 5, 86, 90
            bubble = "我又长大啦! 现在是「花苞」!"
        else:
            stage, growth_pip, water, mood = 4, 5, 95, 96
            bubble = "我又长大啦! 现在是「开花」!"
        # 每次阶段跳变瞬间给 0.35s 弹性拉伸入场 + 星星粒子
        for et in (0.8, 1.7, 2.6, 3.5):
            dt_e = t - et
            if 0.0 <= dt_e < 0.45:
                frame_idx = 4  # enter 拉伸帧
                plant_dy = -int(round(math.sin(dt_e / 0.45 * math.pi) * 5))
                particles.append(("FX_STAR", 62 - dt_e * 20, 48 - dt_e * 28))
                particles.append(("FX_STAR", 98 + dt_e * 22, 46 - dt_e * 24))
                particles.append(("FX_HEART", 78, 38 - dt_e * 30))
        if frame_idx == 0:
            p = int(t * 2.2) % 4
            frame_idx = [0, 1, 0, 2][p]

    # === Act II: 5.2 - 12.2s 按 A 语音喂养 + 10 音节植物语学舌（精准口型同步）===
    elif t < 12.2:
        stage, growth_pip = 4, 5
        if t < 5.75:
            # 按下顶部 A 键
            btn_a_down = math.sin(clamp((t - 5.35) / 0.35) * math.pi)
            water, mood = 80, 82
            bubble = "按A说说话"
            frame_idx = 0
        elif t < 7.25:
            # 聆听态：实时绿色音量条随人声节拍起伏
            water, mood = 80, 82
            bubble = "我在听…"
            lt = t - 5.75
            env = math.sin(clamp(lt / 1.5) * math.pi)
            wave_l = 0.55 + 0.45 * math.sin(lt * 19.0) * math.cos(lt * 7.3)
            listen_level = int(clamp(env * wave_l * 22.0, 2, 22))
            frame_idx = 1 if int(lt * 4) % 2 == 0 else 2
        elif t < 7.75:
            # 识别回显
            water, mood = 80, 82
            bubble = "你: 开心 +0.92"
            bubble_reveal = clamp((t - 7.25) / 0.35)
            frame_idx = 0
        else:
            # 学舌回话！口型严格跟着 MIMIC_SCHEDULE 开合，尾音上扬歪头！
            water, mood = 95, 98
            m_open, note_i = is_mimic_mouth_open(t)
            mouth_open = m_open
            bubble = "哔哩? 你在问我吗~"
            bubble_reveal = clamp((t - 7.75) / 0.65)
            if t < 9.35:
                shear = 2  # 疑问好奇歪头
                if m_open:
                    frame_idx = 1 if (note_i % 2 == 0) else 2
                    plant_dy = -2
                else:
                    frame_idx = 0
                    plant_dy = 0
            else:
                # 开心弹跳收尾
                phase = ((t - 9.35) % 0.52) / 0.52
                plant_dy = -int(round(4.0 * math.sin(phase * math.pi)))
                frame_idx = [1, 0, 2][int((t - 9.35) * 7) % 3]
            # 漂浮音符与爱心粒子
            dt_m = t - 7.75
            for k in range(3):
                pt = (dt_m - k * 0.35)
                if 0.0 <= pt < 1.8:
                    particles.append(("FX_NOTE", 94 + k * 8 + math.sin(pt * 5) * 4, 52 - pt * 18))
            if dt_m > 0.6:
                pt2 = (dt_m - 0.6) % 1.4
                particles.append(("FX_HEART", 56 + math.sin(pt2 * 4) * 5, 54 - pt2 * 16))

    # === Act III: 12.2 - 17.6s Bayer 4×4 昼夜溶解 + 黑白贴纸星夜打盹 ===
    elif t < 17.6:
        stage, growth_pip, water, mood = 4, 5, 95, 96
        if t < 12.6:
            mode = "day"
            bubble = "安静下来啦…"
        elif t < 14.0:
            dissolve = smoothstep((t - 12.6) / 1.4)
            mood_label = "SLEEP" if dissolve > 0.5 else "HAPPY"
            bubble = "晚安… 我会梦见你"
            bubble_reveal = clamp((t - 12.8) / 0.9)
            frame_idx = 3 if dissolve > 0.55 else 0
        elif t < 16.9:
            mode = "night"
            mood_label = "SLEEP"
            frame_idx = 3  # 闭眼安睡
            plant_dy = int(t * 0.9) % 2
            bubble = "晚安… 我会梦见你"
            # Zzz 粒子缓升
            zt = (t - 14.0) % 1.5
            particles.append(("FX_ZZZ", 92 + zt * 8, 52 - zt * 15))
            zt2 = (t - 14.75) % 1.5
            if t > 14.75:
                particles.append(("FX_ZZZ", 96 + zt2 * 7, 46 - zt2 * 14))
        else:
            dissolve = 1.0 - smoothstep((t - 16.9) / 0.7)
            mood_label = "HAPPY" if dissolve < 0.5 else "SLEEP"
            bubble = "早安! 新的一天~"
            frame_idx = 0

    # === Act IV: 17.6 - 23.6s 物理倾斜摆动 + 番茄钟伴读 ===
    elif t < 23.6:
        stage, growth_pip, water, mood = 4, 5, 96, 98
        if t < 20.5:
            # 机身平滑左右倾斜 ±8.5°，盆栽反方向弹性摇曳 + 轻敲弹跳
            mt = t - 17.6
            if mt < 1.9:
                device_rot = 8.5 * math.sin(mt * math.pi / 0.95) * (1.0 - 0.15 * mt)
                shear = int(round(-device_rot * 0.75))
                body_deg = -device_rot * 0.65
                plant_dx = int(round(device_rot * 1.1))
                frame_idx = 1 if device_rot > 2 else (2 if device_rot < -2 else 0)
                bubble = "摇摇晃晃好舒服~"
            else:
                # 轻敲开心弹跳
                bt = mt - 1.9
                plant_dy = -int(round(abs(math.sin(bt * 6.5)) * 7 * math.exp(-bt * 1.3)))
                frame_idx = 9  # giggle 笑眯眼
                bubble = "好开心! 再摸摸我~"
                particles.append(("FX_HEART", 64, 46 - bt * 18))
                particles.append(("FX_HEART", 96, 48 - bt * 20))
        else:
            # 按 C 键切入番茄钟伴读界面
            pt = t - 20.5
            if pt < 0.35:
                btn_c_down = math.sin((pt / 0.35) * math.pi)
            pomo_sec = max(0, 25 * 60 - int(pt))
            pomo_done = 2
            frame_idx = 0 if (int(pt * 1.2) % 3 != 2) else 3
            bubble = "专注中… 别晃我哦"
            bubble_reveal = clamp(pt / 0.5)

    # === Act V: 23.6 - 28.0s 收尾英雄卡 ===
    else:
        stage, growth_pip, water, mood = 4, 5, 100, 100
        frame_idx = [0, 1, 0, 2][int(t * 2.0) % 4]
        if (t % 3.2) < 0.18:
            frame_idx = 3  # 自然眨眼
        bubble = "按A说说话  按C入菜单"
        bubble_reveal = clamp((t - 23.6) / 0.7)
        pt = (t - 23.6) % 2.0
        particles.append(("FX_STAR", 50 + math.sin(pt * 3) * 4, 46 - pt * 12))
        particles.append(("FX_NOTE", 104, 48 - pt * 11))

    # 1) 渲染 320×240 像素屏并 2× 严格邻近放大到 640×480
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
        mouth_open=mouth_open,
        listen_level=listen_level,
        pomo_sec=pomo_sec,
        pomo_done=pomo_done,
        particles=particles,
    )
    scr640 = Image.fromarray(scr320, mode="RGB").resize((640, 480), Image.Resampling.NEAREST)

    # 2) 合成工业风 Wio Terminal 机身 + LCD
    device, (lx0, ly0) = build_wio_shell_template(night_k, btn_a_down, btn_c_down)
    device.paste(scr640, (lx0, ly0))

    # 玻璃极淡斜向高光（增加真实硬件质感但不遮挡像素）
    glint = Image.new("RGBA", device.size, (0, 0, 0, 0))
    gd = ImageDraw.Draw(glint)
    gd.polygon([(lx0, ly0), (lx0 + 230, ly0), (lx0, ly0 + 190)], fill=(255, 255, 255, 10))
    device.alpha_composite(glint)

    if abs(device_rot) > 0.05:
        device = device.rotate(device_rot, resample=Image.Resampling.BICUBIC, expand=False)

    # 3) 合成主画布（背景 + Wio Terminal + 右侧杂志风排版）
    bg = make_studio_backdrop(night_k).convert("RGBA")
    dev_x = 32
    dev_y = int(round(48 + device_offset_y))
    bg.alpha_composite(device, (dev_x, dev_y))

    draw_editorial_panel(bg, t, night_k, active_act, act_alpha, act_slide_y)

    # 4) 全局淡入淡出（开头 0.45s，结尾 0.55s）
    if t < 0.45:
        k = smoothstep(t / 0.45)
        black = Image.new("RGBA", (VID_W, VID_H), (245, 242, 235, int((1.0 - k) * 255)))
        bg.alpha_composite(black)
    elif t > DURATION - 0.55:
        k = smoothstep((t - (DURATION - 0.55)) / 0.55)
        fade = Image.new("RGBA", (VID_W, VID_H), (245, 242, 235, int(k * 255)))
        bg.alpha_composite(fade)

    return bg.convert("RGB")


# ---------------------------------------------------------------------
# 原创合成 44.1kHz 立体声配乐 + 帧级同步 SFX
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
            # 温暖五声音阶木琴/八音盒（基频 + 柔和二次/三次谐波 + 指数衰减）
            env = np.minimum(seg / 0.008, 1.0) * np.exp(-seg * 5.2)
            sig = (
                0.76 * np.sin(2.0 * np.pi * freq * seg)
                + 0.18 * np.sin(2.0 * np.pi * freq * 2.0 * seg) * np.exp(-seg * 9.0)
                + 0.06 * np.sin(2.0 * np.pi * freq * 3.0 * seg) * np.exp(-seg * 14.0)
            ) * env
        elif kind == "chirp":
            # 植物语动森风可爱学舌（带微小上滑尾音 + 圆润柔方波泛音）
            f_inst = freq * (1.0 + 0.04 * (seg / max(0.01, dur)))
            ph = 2.0 * np.pi * np.cumsum(f_inst) / SR
            env = np.minimum(seg / 0.005, 1.0) * np.minimum((dur - seg) / 0.010, 1.0)
            env = np.clip(env, 0.0, 1.0)
            sig = (0.72 * np.sin(ph) + 0.22 * np.sin(2.0 * ph) + 0.06 * np.sin(3.0 * ph)) * env
        elif kind == "click":
            env = np.exp(-seg * 140.0)
            sig = (np.sin(2.0 * np.pi * 1600.0 * seg) * 0.6 + np.sin(2.0 * np.pi * 3200.0 * seg) * 0.4) * env
        elif kind == "boing":
            f_inst = freq * (1.0 + 0.45 * np.sin(seg * 26.0) * np.exp(-seg * 7.0))
            ph = 2.0 * np.pi * np.cumsum(f_inst) / SR
            env = np.minimum(seg / 0.006, 1.0) * np.exp(-seg * 7.0)
            sig = (0.8 * np.sin(ph) + 0.2 * np.sin(2.0 * ph)) * env
        else:
            env = np.minimum(seg / 0.015, 1.0) * np.exp(-seg * 3.4)
            sig = np.sin(2.0 * np.pi * freq * seg) * env

        gl = amp * math.sqrt(0.5 * (1.0 - pan))
        gr = amp * math.sqrt(0.5 * (1.0 + pan))
        L[i0:i1] += sig * gl
        R[i0:i1] += sig * gr

    # 1) 轻柔治愈五声音阶背景旋律（C 大调五声：C4/D4/E4/G4/A4/C5/D5/E5）
    #    在学舌片段（7.5s..9.4s）主动让出声场（ducking），突出植物回话！
    arp_notes = [261.63, 329.63, 392.00, 523.25, 392.00, 440.00, 329.63, 392.00,
                 293.66, 392.00, 440.00, 587.33, 440.00, 392.00, 329.63, 261.63]
    step = 0.42
    t_bgm = 0.20
    idx = 0
    while t_bgm < DURATION - 0.8:
        # 夜间模式移低半个八度更安静，学舌期间压低音量
        in_night = 12.6 <= t_bgm <= 17.2
        in_mimic = 7.4 <= t_bgm <= 9.5
        base_amp = 0.075 if in_mimic else (0.11 if in_night else 0.145)
        freq = arp_notes[idx % len(arp_notes)] * (0.5 if in_night else 1.0)
        pan = 0.28 * math.sin(idx * 0.8)
        add_tone(t_bgm, 0.75, freq, base_amp, pan=pan, kind="kalimba")
        if idx % 4 == 0:
            add_tone(t_bgm, 1.15, freq * 0.5, base_amp * 0.72, pan=-pan * 0.5, kind="sine")
        t_bgm += step
        idx += 1

    # 2) Act I 五阶段成长上行叮咚音效
    for i, et in enumerate([0.8, 1.7, 2.6, 3.5]):
        hz = [523.25, 659.25, 783.99, 1046.50][i]
        add_tone(et, 0.35, hz, 0.20, pan=0.15, kind="kalimba")
        add_tone(et + 0.07, 0.42, hz * 1.25, 0.16, pan=-0.15, kind="kalimba")

    # 3) Act II 按 A 键微动咔哒 + 精确 10 音节植物语上扬学舌
    add_tone(5.45, 0.04, 1600.0, 0.24, pan=-0.2, kind="click")
    for s, e, hz in MIMIC_SCHEDULE:
        add_tone(s, e - s, hz, 0.30, pan=0.05, kind="chirp")
    # 开心反馈小和弦
    add_tone(9.35, 0.30, 783.99, 0.18, pan=-0.1, kind="kalimba")
    add_tone(9.47, 0.45, 1046.50, 0.20, pan=0.1, kind="kalimba")

    # 4) Act III 昼夜切换柔和下行夜曲钟声
    for i, hz in enumerate([659.25, 523.25, 392.00]):
        add_tone(12.75 + i * 0.22, 0.85, hz, 0.16, pan=(-0.2 + i * 0.2), kind="kalimba")

    # 5) Act IV 轻敲弹跳 boing + 按 C 番茄钟清脆提示音
    add_tone(19.55, 0.32, 420.0, 0.22, pan=0.0, kind="boing")
    add_tone(20.55, 0.04, 1600.0, 0.22, pan=-0.2, kind="click")
    add_tone(20.68, 0.55, 880.0, 0.18, pan=0.12, kind="kalimba")
    add_tone(20.86, 0.65, 1174.66, 0.16, pan=-0.12, kind="kalimba")

    # 软限幅 + 头尾淡入淡出
    fade_in_n = int(0.4 * SR)
    fade_out_n = int(0.9 * SR)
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


# ---------------------------------------------------------------------
# 主流程：流式喂给 ffmpeg 编码 MP4（无需落盘几百张 PNG，又快又省空间）
# ---------------------------------------------------------------------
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

    # 顺便保存 5 张关键帧截图供审美自检
    key_frames = {
        int(3.9 * FPS): "kf1_growth.png",
        int(8.35 * FPS): "kf2_mimic.png",
        int(13.3 * FPS): "kf3_dissolve.png",
        int(15.2 * FPS): "kf4_night.png",
        int(21.4 * FPS): "kf5_pomo.png",
    }

    for fi in range(TOTAL_FRAMES):
        img = render_frame(fi)
        if fi in key_frames:
            img.save(PREVIEW_DIR / key_frames[fi])
        proc.stdin.write(img.tobytes())
        if (fi + 1) % 150 == 0 or fi + 1 == TOTAL_FRAMES:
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
