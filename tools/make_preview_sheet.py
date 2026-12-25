#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""把 assets/art 下的整屏 mockup 拼成一张交付用联系表（带中文标题条）。

用法：.venv/bin/python tools/make_preview_sheet.py
输出：assets/art/preview_sheet.jpg（4×2 网格，每格 400×300 + 标题条）
"""
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parent.parent
ART = ROOT / "assets" / "art"

# (文件名, 标题)
TILES = [
    ("mockup_day.png", "白天 · 开花 · 开心"),
    ("mockup_night.png", "夜晚 · 黑白 1-bit"),
    ("mockup_transition.png", "昼夜溶解过渡（Bayer 抖动）"),
    ("mockup_listening.png", "聆听中 · 音量电平"),
    ("mockup_stage0_day.png", "种子 · 口渴"),
    ("mockup_stage1_upgrade.png", "发芽 · 升级动画"),
    ("mockup_stage2_sad.png", "幼苗 · 难过萎蔫"),
    ("mockup_stage3_sleep.png", "花苞 · 夜里打盹"),
]

TILE_W, TILE_H, BAR_H, GAP = 400, 300, 30, 8
COLS, ROWS = 4, 2
BG = (18, 18, 24)


def load_font(size: int):
    """优先用系统中文黑体，失败则退回 PIL 默认字体。"""
    for p in ("/System/Library/Fonts/PingFang.ttc",
              "/System/Library/Fonts/Hiragino Sans GB.ttc",
              "/Library/Fonts/Arial Unicode.ttf"):
        if Path(p).exists():
            try:
                return ImageFont.truetype(p, size)
            except Exception:
                pass
    return ImageFont.load_default()


def main() -> None:
    font = load_font(18)
    W = COLS * TILE_W + (COLS + 1) * GAP
    H = ROWS * (TILE_H + BAR_H) + (ROWS + 1) * GAP
    sheet = Image.new("RGB", (W, H), BG)
    d = ImageDraw.Draw(sheet)

    for i, (fn, title) in enumerate(TILES):
        r, c = divmod(i, COLS)
        x = GAP + c * (TILE_W + GAP)
        y = GAP + r * (TILE_H + BAR_H + GAP)
        img = Image.open(ART / fn).convert("RGB").resize((TILE_W, TILE_H), Image.NEAREST)
        sheet.paste(img, (x, y))
        d.rectangle([x, y + TILE_H, x + TILE_W, y + TILE_H + BAR_H], fill=(32, 32, 44))
        d.text((x + 8, y + TILE_H + 4), title, font=font, fill=(235, 235, 240))

    out = ART / "preview_sheet.jpg"
    sheet.save(out, quality=92)
    print("已输出", out, sheet.size)


if __name__ == "__main__":
    main()
