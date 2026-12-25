#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
bonk_preview.py —— 「角色整体倾斜 + 撞边框」离线预览（屏幕无法回读截图，用与固件同算法合成）
=====================================================================================
复用 art_preview.compose()（已支持 deg 旋转与 bodyx 整体位移），
把「倾斜 → 滑向边框 → 撞击 → 反弹」这条链路的关键帧各合成一屏，拼成联系表。

固件对应关系（config.h 第 7b 节 + EmotionPlant.ino 的 physicsUpdate / appBonk）：
  * 倾斜量当作重力方向：bodyTarget = tilt × (BODY_SLIDE_MAX_PX - 4) = ±42 逻辑像素
  * 整体倾角 degTarget = tilt × BODY_MAX_DEG = ±20°（绕盆底中心旋转，正 = 顺时针）
  * 位移到 ±46 且仍向外运动 → 撞边框：反弹（恢复系数 0.45）+ 星星×5 + SND_BONK + 惊讶表情
  * 植物自身的「不倒翁」剪切与整体旋转方向相反（一个往右倒，植物头往左顶），叠加后更自然

用法：  .venv/bin/python tools/bonk_preview.py
产物：  assets/art/bonk_day.jpg / bonk_night.jpg
"""
from __future__ import annotations

import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

sys.path.insert(0, str(Path(__file__).resolve().parent))
import art_preview as P  # noqa: E402

OUT = P.OUT

# (标签, compose 参数)
#   bodyx = 角色整体水平位移（逻辑像素）   deg = 整体倾角（度，正 = 顺时针）
#   shear = 植物顶端相对盆口的位移（与倾斜方向相反，像不倒翁一样保持竖直）
PANELS = [
    # 1) 静置：整体不倾斜
    ("IDLE", dict(stage=4, frame=0)),
    # 2) 右倾到底：整体滑到右边框内侧并歪过去，植物头反向顶住
    ("TILT RIGHT (rest at wall)", dict(stage=4, frame=0, bodyx=42, deg=20, shear=-7, parallax=-3)),
    # 3) 左倾到底：镜像
    ("TILT LEFT (rest at wall)", dict(stage=4, frame=0, bodyx=-42, deg=-20, shear=7, parallax=3)),
    # 4) 用力摇晃飞行中：整体已经离地冲向边框，眩晕表情 + 落叶
    ("HARD SHAKE (flying)", dict(stage=4, frame=8, bodyx=24, deg=14, shear=-4, parallax=-2,
                                 fx=[("LEAF", 60, 50), ("LEAF", 96, 44), ("PETAL", 70, 40)])),
    # 5) 撞右框：贴边 + 过冲倾角 + 星星打在右边框 + 惊讶表情
    ("BONK RIGHT", dict(stage=4, frame=10, bodyx=46, deg=24, shear=-5, parallax=-3,
                        fx=[("STAR", 150, 48), ("STAR", 152, 62), ("STAR", 146, 74),
                            ("STAR", 154, 86), ("STAR", 148, 96)])),
    # 6) 撞左框：镜像
    ("BONK LEFT", dict(stage=4, frame=10, bodyx=-46, deg=-24, shear=5, parallax=3,
                       fx=[("STAR", 4, 48), ("STAR", 2, 62), ("STAR", 8, 74),
                           ("STAR", 0, 86), ("STAR", 6, 96)])),
    # 7) 反弹：速度反向，整体往回弹，顶部因撞击反向回摆
    ("REBOUND", dict(stage=4, frame=10, bodyx=30, deg=-9, shear=3, parallax=1,
                     fx=[("STAR", 152, 56), ("STAR", 148, 78)])),
    # 8) 轻摇：只有小幅晃动，撞不到边框
    ("LIGHT SHAKE", dict(stage=4, frame=0, bodyx=13, deg=6, shear=-3, parallax=-1)),
]


def build(mode: str, scale: int) -> Image.Image:
    cols, rows = 4, 2
    pw, ph = 320 * scale, 240 * scale
    sheet = Image.new("RGB", (cols * pw, rows * ph), (0, 0, 0))
    for i, (label, kw) in enumerate(PANELS):
        arr = P.compose(mode=mode, bubble=("别闹啦",), mood_word="HAPPY", t=1200, **kw)
        img = Image.fromarray(arr, "RGB").resize((pw, ph), Image.NEAREST)
        d = ImageDraw.Draw(img)
        try:
            font = ImageFont.load_default()
        except Exception:
            font = None
        # 标签画在左下角黑底上，避免遮挡 HUD 和气泡
        d.rectangle([0, ph - 14, 8 + 7 * len(label), ph], fill=(0, 0, 0))
        d.text((4, ph - 13), label, fill=(255, 255, 0), font=font)
        sheet.paste(img, ((i % cols) * pw, (i // cols) * ph))
    # 面板之间画一条分隔线：倾斜/撞击时角色会贴到面板边缘，没有分隔线容易看成「两个花盆」
    d = ImageDraw.Draw(sheet)
    for c in range(1, cols):
        d.line([(c * pw, 0), (c * pw, rows * ph)], fill=(255, 0, 255), width=2)
    for r in range(1, rows):
        d.line([(0, r * ph), (cols * pw, r * ph)], fill=(255, 0, 255), width=2)
    return sheet


def main() -> None:
    for mode, scale in (("day", 2), ("night", 1)):
        img = build(mode, scale)
        path = OUT / f"bonk_{mode}.jpg"
        img.save(path, quality=92)
        print(f"{path}  {img.size}")


if __name__ == "__main__":
    main()
