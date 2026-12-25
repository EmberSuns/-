#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
motion_preview.py —— 体感交互离线预览（屏幕无法截图，用与固件同算法合成）
=========================================================================
复用 art_preview.compose()，把 9 个体感状态各合成一屏，拼成联系表：
  IDLE / TILT-R / TILT-L / TAP / DOUBLE-TAP / PET / SHAKE / FLIP / LIFT
参数与固件一致：shear=植物顶端位移（逻辑像素，负=向左）、parallax=天空视差、
lift=离地高度（阴影随之收窄）、rot180=整株倒立、frame=表情帧（8 晕 9 笑 10 惊 11 害羞）。

用法：  .venv/bin/python tools/motion_preview.py
产物：  assets/art/motion_day.jpg / motion_night.jpg
"""
from __future__ import annotations

import sys
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw, ImageFont

sys.path.insert(0, str(Path(__file__).resolve().parent))
import art_preview as P  # noqa: E402

OUT = P.OUT

# (标签, compose 参数) —— 倾斜方向按固件：tiltX=+1（右倾）→ shear=-7、parallax=-3
PANELS = [
    ("IDLE",       dict(stage=4, frame=0)),
    ("TILT RIGHT", dict(stage=4, frame=0, shear=-7, parallax=-3)),
    ("TILT LEFT",  dict(stage=4, frame=0, shear=7, parallax=3)),
    ("TAP",        dict(stage=4, frame=10, yoff=-4, lift=4,
                        fx=[("SPARK", 52, 50), ("SPARK", 104, 46)])),
    ("DOUBLE TAP", dict(stage=4, frame=9, yoff=-6, lift=6,
                        fx=[("HEART", 44, 44), ("HEART", 108, 40), ("STAR", 56, 60), ("STAR", 100, 58)])),
    ("PET",        dict(stage=4, frame=11,
                        fx=[("HEART", 46, 46), ("HEART", 104, 42), ("HEART", 60, 38),
                            ("PETAL", 50, 62), ("PETAL", 108, 60)])),
    ("SHAKE",      dict(stage=4, frame=8, shake=2,
                        fx=[("LEAF", 48, 56), ("LEAF", 106, 50), ("PETAL", 60, 48), ("PETAL", 98, 44)])),
    ("FLIP",       dict(stage=4, frame=10, rot180=True, fx=[("STAR", 50, 50), ("STAR", 106, 48)])),
    ("LIFT",       dict(stage=4, frame=10, yoff=-8, lift=8,
                        fx=[("STAR", 46, 52), ("STAR", 110, 48), ("STAR", 78, 36)])),
]


def build(mode: str, scale: int) -> Image.Image:
    cols, rows = 3, 3
    pw, ph = 320 * scale, 240 * scale
    sheet = Image.new("RGB", (cols * pw, rows * ph), (0, 0, 0))
    for i, (label, kw) in enumerate(PANELS):
        arr = P.compose(mode=mode, bubble=("好开心!",), mood_word="HAPPY", t=1200, **kw)
        img = Image.fromarray(arr, "RGB").resize((pw, ph), Image.NEAREST)
        d = ImageDraw.Draw(img)
        try:
            font = ImageFont.load_default()
        except Exception:
            font = None
        # 标签画在左上角黑底上，避免遮挡 HUD
        d.rectangle([0, ph - 14, 8 + 7 * len(label), ph], fill=(0, 0, 0))
        d.text((4, ph - 13), label, fill=(255, 255, 0), font=font)
        sheet.paste(img, ((i % cols) * pw, (i // cols) * ph))
    return sheet


def main() -> None:
    for mode, scale in (("day", 2), ("night", 1)):
        img = build(mode, scale)
        path = OUT / f"motion_{mode}.jpg"
        img.save(path, quality=92)
        print(f"{path}  {img.size}")


if __name__ == "__main__":
    main()
