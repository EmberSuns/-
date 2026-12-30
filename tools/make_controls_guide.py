#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
make_controls_guide.py —— Wio Terminal 实体键位与传感器图文并茂操作指南图
=====================================================================
产出：assets/art/wio_controls_guide.png（1200×900 4:3 高清配图，适用于 CodeCraft Hub 图文教程）

实体键位经 Seeed Studio 官方硬件定义核实（屏幕朝向自己）：
  · 顶部左上 3 键（从左到右依次为 C → B → A，注意不是 A→B→C！）：
      - 顶部最左键：C 键（WIO_KEY_C / PC28）
      - 顶部中间键：B 键（WIO_KEY_B / PC27）
      - 顶部偏右键：A 键（WIO_KEY_A / PC26）
  · 机身左侧边：电源 / 复位滑动开关（上推开机，快速下拨两次进入 Bootloader 烧录模式）
  · 右下角边框：蓝色五向摇杆（↑↓←→ + 垂直按下中键 OK）

用法：python3 tools/make_controls_guide.py
"""
from __future__ import annotations

import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFilter, ImageFont

sys.path.insert(0, str(Path(__file__).resolve().parent))
import make_demo_video as MV  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
OUT_PNG = ROOT / "assets" / "art" / "wio_controls_guide.png"

W, H = 1200, 900
S = 2  # 2× 超采样抗锯齿

FONT_ZH = "/System/Library/Fonts/Hiragino Sans GB.ttc"
FONT_MONO = "/System/Library/Fonts/SFNSMono.ttf"


def f_zh(sz: int, bold: bool = False):
    return ImageFont.truetype(FONT_ZH, sz * S, index=2 if bold else 0)


def f_mono(sz: int):
    return ImageFont.truetype(FONT_MONO, sz * S)


def draw_callout_card(
    d: ImageDraw.ImageDraw,
    x: int,
    y: int,
    w: int,
    h: int,
    badge: str,
    title: str,
    lines: list[str],
    accent: tuple[int, int, int],
):
    x0, y0, x1, y1 = x * S, y * S, (x + w) * S, (y + h) * S
    d.rounded_rectangle([x0, y0, x1, y1], radius=14 * S, fill=(255, 255, 255, 245), outline=(218, 222, 216, 255), width=2)
    # 左侧强调色竖条
    d.rounded_rectangle([x0 + 8 * S, y0 + 12 * S, x0 + 13 * S, y1 - 12 * S], radius=3 * S, fill=(*accent, 255))
    # 徽标胶囊（使用 Hiragino Sans GB 粗体，完美显示中英文）
    f_b = f_zh(12, bold=True)
    bb = d.textbbox((0, 0), badge, font=f_b)
    bw = (bb[2] - bb[0]) + 16 * S
    d.rounded_rectangle([x0 + 20 * S, y0 + 12 * S, x0 + 20 * S + bw, y0 + 34 * S], radius=10 * S, fill=(*accent, 255))
    d.text((x0 + 28 * S, y0 + 16 * S), badge, font=f_b, fill=(255, 255, 255, 255))
    # 标题
    d.text((x0 + 28 * S + bw, y0 + 13 * S), title, font=f_zh(16, bold=True), fill=(26, 34, 44, 255))
    # 说明行
    cy = y0 + 44 * S
    for line in lines:
        d.text((x0 + 20 * S, cy), line, font=f_zh(14, bold=False), fill=(76, 86, 98, 255))
        cy += 23 * S


def main():
    W2, H2 = W * S, H * S
    img = Image.new("RGBA", (W2, H2), (245, 242, 235, 255))
    d = ImageDraw.Draw(img)

    # 顶部标题区
    d.rectangle([44 * S, 38 * S, 70 * S, 41 * S], fill=(222, 108, 72, 255))
    d.text((80 * S, 28 * S), "HARDWARE CONTROLS  ·  WIO TERMINAL", font=f_mono(14), fill=(222, 108, 72, 255))
    d.text((44 * S, 54 * S), "情绪植物 · 实体按键与传感位置图解", font=f_zh(30, bold=True), fill=(26, 34, 44, 255))
    d.text((44 * S, 96 * S), "面对屏幕时，顶部 3 颗按键从左到右依次为 C → B → A（请勿按习惯记成 A→B→C）", font=f_zh(15), fill=(90, 100, 110, 255))

    # 居中下方绘制一台高精 Wio Terminal（含真实开机画面 + 番茄钟小花草地）
    dev_w, dev_h = 470, 366
    dev_x, dev_y = 365, 318
    bx0, by0, bx1, by1 = dev_x * S, dev_y * S, (dev_x + dev_w) * S, (dev_y + dev_h) * S

    # 机身柔影
    sh = Image.new("RGBA", (W2, H2), (0, 0, 0, 0))
    sd = ImageDraw.Draw(sh)
    sd.rounded_rectangle([bx0 + 4 * S, by0 + 14 * S, bx1 + 4 * S, by1 + 16 * S], radius=24 * S, fill=(20, 30, 44, 52))
    sh = sh.filter(ImageFilter.GaussianBlur(radius=14 * S))
    img.alpha_composite(sh)
    d = ImageDraw.Draw(img)

    # 颜色约定：C=暖橙，B=翠绿，A=天蓝，摇杆=靛蓝，电源=灰蓝
    COL_C = (228, 112, 68)
    COL_B = (62, 166, 110)
    COL_A = (56, 138, 224)
    COL_JOY = (88, 104, 214)
    COL_PWR = (102, 118, 138)

    # 顶部 3 颗物理按键（精确位置：左 C / 中 B / 右 A）
    btn_y0, btn_y1 = (dev_y - 12) * S, (dev_y + 4) * S
    btn_centers = {}
    for label, ox, col in [("C", 42, COL_C), ("B", 92, COL_B), ("A", 142, COL_A)]:
        x0 = (dev_x + ox) * S
        x1 = (dev_x + ox + 36) * S
        d.rounded_rectangle([x0, btn_y0, x1, btn_y1], radius=5 * S, fill=(*col, 255))
        btn_centers[label] = (dev_x + ox + 18, dev_y - 12)

    # 左侧边电源/复位滑动开关（蓝色滑钮位于机身左边缘偏上）
    sw_x0, sw_y0 = (dev_x - 10) * S, (dev_y + 46) * S
    sw_x1, sw_y1 = (dev_x + 3) * S, (dev_y + 92) * S
    d.rounded_rectangle([sw_x0, sw_y0, sw_x1, sw_y1], radius=4 * S, fill=(76, 152, 232, 255))
    pwr_anchor = (dev_x - 10, dev_y + 69)

    # 白色哑光工业外壳
    d.rounded_rectangle([bx0, by0, bx1, by1], radius=24 * S, fill=(214, 212, 206, 255))
    d.rounded_rectangle([bx0 + 3 * S, by0 + 2 * S, bx1 - 3 * S, by1 - 5 * S], radius=22 * S, fill=(252, 251, 248, 255))

    # 黑色屏幕框 + 真实渲染像素主界面（含 3 朵番茄钟小花）
    lcd_w, lcd_h = 400, 300
    lx0, ly0 = dev_x + 35, dev_y + 22
    d.rounded_rectangle([(lx0 - 8) * S, (ly0 - 8) * S, (lx0 + lcd_w + 8) * S, (ly0 + lcd_h + 8) * S], radius=10 * S, fill=(20, 24, 32, 255))

    scr320 = MV.render_firmware_screen(
        t=3.5,
        stage=4,
        frame_idx=0,
        water=92,
        mood=95,
        growth_pip=5,
        mood_label="HAPPY",
        bubble="按A说说话  按C入菜单",
        garden_flowers=[(22, 86, 0, "FL_YELLOW"), (34, 88, 2, "FL_PURPLE"), (126, 87, 1, "FL_RED")],
    )
    scr_pil = Image.fromarray(scr320, mode="RGB").resize((lcd_w * S, lcd_h * S), Image.Resampling.NEAREST)
    img.paste(scr_pil, (lx0 * S, ly0 * S))
    d = ImageDraw.Draw(img)

    # 机身底部文字 + 扬声器孔 + 右下角经典蓝色五向摇杆
    d.text(((dev_x + 36) * S, (dev_y + 338) * S), "Wio Terminal", font=f_mono(11), fill=(148, 152, 158, 255))
    for r in range(2):
        for c in range(5):
            cx = (dev_x + 165 + c * 7) * S
            cy = (dev_y + 340 + r * 6) * S
            d.ellipse([cx - 2 * S, cy - 2 * S, cx + 2 * S, cy + 2 * S], fill=(160, 164, 170, 180))
    jx, jy = dev_x + 422, dev_y + 343
    d.ellipse([(jx - 14) * S, (jy - 14) * S, (jx + 14) * S, (jy + 14) * S], fill=(186, 192, 202, 255))
    d.ellipse([(jx - 11) * S, (jy - 11) * S, (jx + 11) * S, (jy + 11) * S], fill=(*COL_JOY, 255))
    d.ellipse([(jx - 5) * S, (jy - 6) * S, (jx + 4) * S, (jy + 3) * S], fill=(154, 170, 255, 190))

    # 顶部 3 键实体位置上的醒目字母圆点（C / B / A）
    for label, col in [("C", COL_C), ("B", COL_B), ("A", COL_A)]:
        cx, cy = btn_centers[label]
        d.ellipse([(cx - 12) * S, (cy - 26) * S, (cx + 12) * S, (cy - 2) * S], fill=(*col, 255))
        d.text(((cx - 5) * S, (cy - 22) * S), label, font=f_mono(13), fill=(255, 255, 255, 255))

    # ---- 引出标注卡片（不遮挡机身，连线清晰不交叉）----
    # 1) C 键卡片（左上）
    draw_callout_card(
        d, 44, 140, 348, 122,
        "顶部最左 · C 键", "菜单 / 取消返回",
        ["· 主界面：打开 9 项功能菜单", "· 对话 / 录音中：立即取消退出", "· 子界面：返回上一页 / 跳过引导"],
        COL_C,
    )
    cx, cy = btn_centers["C"]
    d.line([(360 * S, 262 * S), (360 * S, 274 * S), (cx * S, 274 * S), (cx * S, (cy - 28) * S)], fill=(*COL_C, 235), width=2 * S)

    # 2) B 键卡片（中上）
    draw_callout_card(
        d, 414, 140, 362, 122,
        "顶部中间 · B 键", "直达番茄钟 / 辅助",
        ["· 主界面：一键打开番茄钟伴读", "· 番茄钟内：重置计时 / 跳过休息", "· 教它认词：录词；家谱：长按移栽"],
        COL_B,
    )
    bx, by = btn_centers["B"]
    d.line([(bx * S, 262 * S), (bx * S, (by - 28) * S)], fill=(*COL_B, 235), width=2 * S)

    # 3) A 键卡片（右上）
    draw_callout_card(
        d, 798, 140, 358, 122,
        "顶部偏右 · A 键", "语音对话 / 确认",
        ["· 主界面：按一下开始 2.4 秒聆听", "· 录音中：再按提前结束并学舌回话", "· 菜单 / 番茄钟：确认 / 开始或暂停"],
        COL_A,
    )
    ax, ay = btn_centers["A"]
    d.line([(856 * S, 262 * S), (856 * S, 274 * S), (ax * S, 274 * S), (ax * S, (ay - 28) * S)], fill=(*COL_A, 235), width=2 * S)

    # 4) 左侧电源/复位滑钮卡片（中左）
    draw_callout_card(
        d, 44, 336, 294, 122,
        "机身左侧 · 滑钮", "电源 / 烧录",
        ["· 向上拨动：开机运行", "· 向下拨动：关机 / 复位", "· 快速连续下拨 2 次：进烧录模式"],
        COL_PWR,
    )
    px, py = pwr_anchor
    d.line([(338 * S, py * S), ((px - 4) * S, py * S)], fill=(*COL_PWR, 235), width=2 * S)
    d.ellipse([(px - 7) * S, (py - 4) * S, (px + 1) * S, (py + 4) * S], fill=(*COL_PWR, 255))

    # 5) 机身内置传感说明卡（左下）
    draw_callout_card(
        d, 44, 494, 294, 146,
        "板载传感 · 零接线", "光敏 + 体感",
        ["· 背面光敏窗：遮暗自动切黑白星夜", "· 三轴加速度计：倾斜/轻敲/翻转/", "  画圈/强晃共 11 种物理反馈", "· 麦克风 + 蜂鸣器：离线识别与学舌"],
        (124, 148, 114),
    )

    # 6) 右下角五向摇杆卡片（中右偏下）
    draw_callout_card(
        d, 858, 502, 298, 144,
        "右下角 · 五向摇杆", "方向 + 确认",
        ["· 上下左右：切换菜单、番茄 4 档", "  时长、翻页与自教词表", "· 垂直按下（OK）：等同 A 键，", "  主界面可直接按中键对植物说话"],
        COL_JOY,
    )
    d.line([(858 * S, jy * S), ((jx + 18) * S, jy * S)], fill=(*COL_JOY, 235), width=2 * S)
    d.ellipse([(jx + 14) * S, (jy - 4) * S, (jx + 22) * S, (jy + 4) * S], fill=(*COL_JOY, 255))

    # 底部速查口诀横条
    d.rounded_rectangle([44 * S, 730 * S, 1156 * S, 856 * S], radius=16 * S, fill=(32, 42, 56, 255))
    d.text((74 * S, 750 * S), "3 秒上手口诀（面对屏幕，顶部 3 键从左到右：C — B — A）", font=f_zh(18, bold=True), fill=(246, 204, 112, 255))
    d.text((74 * S, 786 * S), "左 C 开菜单 / 取消   ·   中 B 直达番茄钟   ·   右 A（或按摇杆中键）跟植物说话学舌", font=f_zh(16), fill=(240, 244, 248, 255))
    d.text((74 * S, 818 * S), "注：开发测试期的「一键模拟浇水」已移除，请通过正常语音夸奖或完成番茄钟来陪伴植物成长。", font=f_zh(14), fill=(168, 184, 204, 255))

    out = img.resize((W, H), Image.Resampling.LANCZOS).convert("RGB")
    OUT_PNG.parent.mkdir(parents=True, exist_ok=True)
    out.save(OUT_PNG, optimize=True)
    print(f"SAVED: {OUT_PNG} ({OUT_PNG.stat().st_size:,} bytes)")


if __name__ == "__main__":
    main()
