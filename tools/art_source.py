#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
像素美术源文件生成器（96×96 透明底白墨 PNG）
================================================
用途：
  1. 程序化绘制 5 个成长阶段 × 7 个姿态帧的「盆栽小生命」主精灵；
  2. 生成 5 个 32×32 顶栏阶段图标；
  3. 输出一张放大对照表，便于人工检查 1-bit 造型。

约定：
  - 画布 96×96，透明背景 (0,0,0,0)，白墨 (255,255,255,255)；转换脚本会把白墨压成 1 bit。
  - 盆栽的脸部区域保持纯白留空（x=34..62, y=74..90），由固件按心情覆盖 1-bit 表情。
  - 每个阶段固定 7 帧顺序：
        upright_center, upright_left, upright_right, enter,
        droop_1, droop_2, droop_3
  - 依赖：Pillow（仅用于写 PNG 与拼接预览图）。
"""
from __future__ import annotations

import math
import os
from pathlib import Path
from typing import Iterable, Tuple

from PIL import Image, ImageDraw

ROOT = Path(__file__).resolve().parent.parent
SPRITE_DIR = ROOT / "assets" / "sprites"
PREVIEW_DIR = ROOT / "assets" / "preview"
SIZE = 96
FRAME_ORDER = [
    "upright_center", "upright_left", "upright_right",
    "enter", "droop_1", "droop_2", "droop_3",
]
STAGE_SLUGS = ["stage0_seed", "stage1_sprout", "stage2_seedling", "stage3_bud", "stage4_bloom"]

INK = 255
CLEAR = 0


class Canvas:
    """单色 1-bit 画布：0 = 透明（显示为黑底），255 = 白墨。"""

    def __init__(self, w: int = SIZE, h: int = SIZE):
        self.w, self.h = w, h
        self.p = bytearray(w * h)  # 行优先，0 或 255

    def get(self, x: int, y: int) -> int:
        if 0 <= x < self.w and 0 <= y < self.h:
            return self.p[y * self.w + x]
        return 0

    def set(self, x: int, y: int, v: int = INK) -> None:
        if 0 <= x < self.w and 0 <= y < self.h:
            self.p[y * self.w + x] = v

    def plot(self, x: float, y: float, v: int = INK) -> None:
        self.set(int(round(x)), int(round(y)), v)

    def disc(self, cx: float, cy: float, r: float, v: int = INK, erase: bool = False) -> None:
        """实心圆：逐像素判断，硬边无抗锯齿。"""
        col = CLEAR if erase else v
        for y in range(int(cy - r - 1), int(cy + r + 2)):
            for x in range(int(cx - r - 1), int(cx + r + 2)):
                if (x - cx) ** 2 + (y - cy) ** 2 <= r * r + 0.15:
                    self.set(x, y, col)

    def ring(self, cx: float, cy: float, r_out: float, r_in: float, v: int = INK, dither: bool = False) -> None:
        """圆环，可选用棋盘抖动填充。"""
        for y in range(int(cy - r_out - 1), int(cy + r_out + 2)):
            for x in range(int(cx - r_out - 1), int(cx + r_out + 2)):
                d2 = (x - cx) ** 2 + (y - cy) ** 2
                if r_in * r_in <= d2 <= r_out * r_out:
                    if dither and ((x + y) & 1):
                        continue
                    self.set(x, y, v)

    def ellipse(self, cx: float, cy: float, rx: float, ry: float, pattern: str = "solid") -> None:
        """椭圆填充：pattern = solid / checker / sparse。"""
        for y in range(int(cy - ry - 1), int(cy + ry + 2)):
            for x in range(int(cx - rx - 1), int(cx + rx + 2)):
                nx = (x - cx) / rx
                ny = (y - cy) / ry
                if nx * nx + ny * ny <= 1.0:
                    if pattern == "checker" and ((x + y) & 1):
                        continue
                    if pattern == "sparse" and ((x + 2 * y) % 4 not in (0, 1)):
                        continue
                    self.set(x, y, INK)


# ----------------------------------------------------------------------------
# 基础造型：叶片、茎、花苞、花、种子、花盆
# ----------------------------------------------------------------------------

def leaf(c: Canvas, bx: float, by: float, angle_deg: float, length: float, halfw: float,
         vein: bool = True, v: int = INK) -> None:
    """
    沿角度 angle_deg（数学角，0=右，90=上）从叶柄 (bx,by) 画一片尖叶。
    宽度轮廓使用 sin(pi*t)^0.72，两端尖、中段饱满；vein=True 时在叶面刻出透明叶脉纹理。
    """
    a = math.radians(angle_deg)
    ca, sa = math.cos(a), math.sin(a)
    reach = int(length + halfw + 2)
    for py in range(int(by) - reach, int(by) + reach + 1):
        for px in range(int(bx) - reach, int(bx) + reach + 1):
            dx = px - bx
            dy = -(py - by)  # 数学 y 向上
            u = dx * ca + dy * sa
            if u < -0.5 or u > length + 0.5:
                continue
            t = max(0.0, min(1.0, u / length))
            hw = halfw * (math.sin(math.pi * t) ** 0.72) * (0.90 + 0.10 * (1.0 - t))
            vv = -dx * sa + dy * ca
            if abs(vv) <= hw - 0.15:
                c.set(px, py, v)
                # 叶脉：用透明短划替代连续细线，避免 1px 线在缩小时糊成一片
                if vein and length >= 13 and abs(vv) < 0.7 and 3 <= t * length <= length * 0.82:
                    if int(round(u)) % 5 in (0, 1):
                        c.set(px, py, CLEAR)


def stem(c: Canvas, p0: Tuple[float, float], p1: Tuple[float, float], p2: Tuple[float, float],
         radius: float = 1.35, v: int = INK) -> None:
    """二次贝塞尔茎：沿曲线连续盖章形成 3px 左右粗细的硬边线条。"""
    steps = max(24, int(math.dist(p0, p2) * 2.2))
    for i in range(steps + 1):
        t = i / steps
        u = 1.0 - t
        x = u * u * p0[0] + 2 * u * t * p1[0] + t * t * p2[0]
        y = u * u * p0[1] + 2 * u * t * p1[1] + t * t * p2[1]
        c.disc(x, y, radius, v)


def bez(p0, p1, p2, t: float) -> Tuple[float, float]:
    """取贝塞尔茎上参数 t 处的点，用于挂接叶片。"""
    u = 1.0 - t
    return (u * u * p0[0] + 2 * u * t * p1[0] + t * t * p2[0],
            u * u * p0[1] + 2 * u * t * p1[1] + t * t * p2[1])


def draw_seed(c: Canvas, cx: float, cy: float, scale: float = 1.0, tilt: float = 0.0) -> None:
    """阶段 0：一颗饱满的种子，顶部略尖、底部圆润；tilt 为顶部偏移（枯萎时下陷倾斜）。"""
    rx = 7.3 * scale
    ry = 9.8 * scale
    for py in range(int(cy - ry - 2), int(cy + ry + 3)):
        for px in range(int(cx - rx - 4), int(cx + rx + 5)):
            ny = (py - cy) / ry
            if abs(ny) > 1.0:
                continue
            nx = (px - (cx + tilt * (-ny))) / rx
            hw = math.sqrt(max(0.0, 1.0 - ny * ny))
            # 上半部逐渐收尖：形成种子的尖头
            if ny < 0:
                tt = (ny + 1.0)  # 0(顶部) -> 1(中部)
                hw *= 0.22 + 0.78 * (tt ** 0.75)
            if abs(nx) <= hw + 0.02:
                c.set(px, py, INK)
    # 种子外壳的高光/裂纹：透明短线，避免大白块过于呆板
    for i in range(3):
        c.set(int(round(cx - 3 + tilt * 0.5 + i * 0.4)), int(round(cy - 4 + i)), CLEAR)
    c.set(int(round(cx - 2)), int(round(cy - 5)), CLEAR)
    for i in range(5):
        yy = int(round(cy - 1 + i))
        xx = int(round(cx + 1.5 + tilt * (0.3 - i * 0.08) + (i % 2) * 0.5))
        c.set(xx, yy, CLEAR)
    # 底端小蒂
    c.set(int(round(cx)), int(round(cy + ry - 1)), INK)
    c.set(int(round(cx - 1)), int(round(cy + ry)), INK)
    c.set(int(round(cx + 1)), int(round(cy + ry)), INK)


def draw_bud(c: Canvas, cx: float, cy: float, scale: float = 1.0, lean: float = 0.0) -> None:
    """阶段 3：闭合花苞（水滴形），外层两片萼片向上包住花苞。"""
    h = 17.0 * scale
    maxw = 6.2 * scale
    bottom = cy + h * 0.5
    for py in range(int(cy - h * 0.6), int(cy + h * 0.6) + 1):
        t = (bottom - py) / h  # 0=底部，1=顶部
        if t < 0 or t > 1:
            continue
        # 水滴：底部稍收，中上部最宽，顶端收尖
        prof = (math.sin(math.pi * min(1.0, t * 1.04)) ** 0.78) * (0.35 + 0.65 * min(1.0, t * 2.0))
        hw = maxw * prof
        ox = cx + lean * (t ** 1.4)
        for px in range(int(ox - hw) - 1, int(ox + hw) + 2):
            if abs(px - ox) <= hw + 0.05:
                c.set(px, py, INK)
    # 花瓣合缝：两条 1px 透明弧线
    for i in range(int(4 * scale) + 1):
        yy = int(round(bottom - 2 - i))
        ox = cx + lean * (((bottom - yy) / h) ** 1.4)
        c.set(int(round(ox - 2.2 * scale + (i % 3) * 0.4)), yy, CLEAR)
        c.set(int(round(ox + 2.4 * scale - (i % 2) * 0.5)), yy, CLEAR)
    # 两片萼片从底部向两侧上方托住花苞
    leaf(c, cx, bottom - 1, 62, 10.5 * scale, 3.2 * scale, vein=False)
    leaf(c, cx, bottom - 1, 118, 10.5 * scale, 3.2 * scale, vein=False)
    # 花苞中心一条主缝透明像素，强调“闭合”
    for i in range(int(6 * scale)):
        yy = int(round(bottom - 3 - i))
        ox = cx + lean * (((bottom - yy) / h) ** 1.4)
        if i % 3 != 2:
            c.set(int(round(ox)), yy, CLEAR)


def draw_flower(c: Canvas, cx: float, cy: float, radius: float = 15.5, droop: float = 0.0) -> None:
    """
    阶段 4：八瓣雏菊状花盘。
    droop=0 精神饱满；droop 越大上方花瓣越短、下方花瓣越长（难过时花盘下垂）。
    """
    n = 8
    for k in range(n):
        ang = k * 45.0
        # 上方花瓣(30..150°)在 droop 时收缩，下方花瓣伸长
        up = max(0.0, math.sin(math.radians(ang)))
        down = max(0.0, -math.sin(math.radians(ang)))
        plen = radius * (1.0 - 0.62 * droop * up + 0.30 * droop * down)
        pw = radius * 0.42 * (1.0 - 0.18 * droop * up)
        leaf(c, cx, cy, ang, plen, pw, vein=False)
    # 花瓣之间的透明刻缝：在 22.5° 方向刻入一小段，形成清晰分瓣
    for k in range(n):
        ang = math.radians(k * 45.0 + 22.5)
        for rr in range(int(radius * 0.45), int(radius * 0.86)):
            c.set(int(round(cx + rr * math.cos(ang))), int(round(cy - rr * math.sin(ang))), CLEAR)
    # 花心：先挖空成黑色圆盘，再用棋盘抖动白点做花蕊，保留 1-bit 层次
    cr = max(2.6, radius * 0.36)
    c.disc(cx, cy, cr, erase=True)
    for yy in range(int(cy - cr), int(cy + cr) + 1):
        for xx in range(int(cx - cr), int(cx + cr) + 1):
            d2 = (xx - cx) ** 2 + (yy - cy) ** 2
            if d2 <= (cr - 0.8) ** 2:
                if d2 >= (cr - 2.0) ** 2:
                    if ((xx + yy) & 1) == 0:
                        c.set(xx, yy, INK)
                elif (xx + yy) % 2 == 0:
                    c.set(xx, yy, INK)
    c.disc(cx, cy, max(1.0, radius * 0.10), v=INK)


def draw_pot(c: Canvas) -> None:
    """白色陶盆：盆口 + 梯形盆身 + 抖动阴影；脸区（34..62, 74..90）保持纯白供固件叠加表情。"""
    # 盆身：y=72..92（21 行），上宽 44px、下宽 34px，底部两角收圆
    for y in range(72, 93):
        t = (y - 72) / 20.0
        xl = 26 + int(round(t * 5))
        xr = 70 - int(round(t * 5))
        if y == 92:
            xl += 3
            xr -= 3
        elif y == 91:
            xl += 1
            xr -= 1
        for x in range(xl, xr + 1):
            c.set(x, y, INK)
        # 右侧斜向棋盘阴影（只刻右边缘 4 列，不碰脸区）
        for x in range(max(62, xr - 3), xr + 1):
            if x >= 62 and y >= 74 and ((x - (xr - 3) + y) & 1) == 0:
                # 最右列保留一点白边，形成“贴着轮廓”的抖动过渡
                if x != xr or (y & 1) == 0:
                    c.set(x, y, CLEAR)
        # 底部一条细阴影抖动
        if y in (89, 90):
            for x in range(xl + 2, xr - 5):
                if (x + y) & 1:
                    c.set(x, y, CLEAR)
    # 盆口：x=20..76, y=63..71，两角切掉 1-2 像素形成圆角
    for y in range(63, 72):
        xl, xr = 20, 76
        if y == 63 or y == 71:
            xl += 1
            xr -= 1
        if y == 64 or y == 70:
            xl += 0
            xr -= 0
        for x in range(xl, xr + 1):
            c.set(x, y, INK)
    # 切掉盆口四角
    for (x, y) in [(20, 63), (76, 63), (20, 71), (76, 71)]:
        c.set(x, y, CLEAR)
    # 盆口右端棋盘阴影 + 一条水平刻线表现厚度
    for y in range(64, 71):
        for x in range(70, 76):
            if ((x - 70 + y) & 1) == 0:
                c.set(x, y, CLEAR)
    for x in range(23, 70):
        if x % 2 == 0 or x < 30 or x > 64:
            pass
    # 盆口下沿刻一排间隔小孔，形成 8-bit 阴影线
    for x in range(28, 69):
        if x % 3 != 0:
            c.set(x, 70, CLEAR)


def draw_soil(c: Canvas) -> None:
    """盆口上方的土丘：棋盘抖动表现颗粒感，不抢植物轮廓。"""
    for y in range(55, 66):
        for x in range(22, 75):
            nx = (x - 48) / 24.0
            ny = (y - 63) / 8.0
            if nx * nx + ny * ny <= 1.0:
                # 不规则稀疏抖动，顶部更稀、靠近盆口更密
                k = (x * 7 + y * 13) % 7
                if k not in (0, 1) if y < 60 else k not in (0,):
                    c.set(x, y, INK)


# ----------------------------------------------------------------------------
# 各成长阶段姿态参数
# ----------------------------------------------------------------------------

def _mode_params(stage: int, mode: str):
    """返回 (p0,p1,p2,植物参数 dict)。集中管理七种姿态，方便微调像素造型。"""
    base = (48.0, 62.0)
    if stage == 0:
        # 种子：只调整位置/倾斜
        seeds = {
            "upright_center": (48, 51.0, 1.0, 0.0),
            "upright_left":   (47.2, 51.2, 1.0, -1.0),
            "upright_right":  (48.8, 51.2, 1.0, 1.0),
            "enter":          (48, 48.5, 1.10, 0.0),
            "droop_1":        (47, 54.0, 0.99, -1.0),
            "droop_2":        (46, 56.0, 0.95, -2.0),
            "droop_3":        (45, 57.5, 0.90, -3.0),
        }
        return seeds[mode]
    if stage == 1:
        cfg = {
            "upright_center": dict(p1=(49.5, 50), p2=(48, 37), la=(-148, 38), ll=(16.5, 16.5), lw=5.3, tip=True),
            "upright_left":   dict(p1=(47.0, 50), p2=(45.2, 37), la=(-152, 34), ll=(16.5, 16.5), lw=5.3, tip=True),
            "upright_right":  dict(p1=(52.0, 50), p2=(50.8, 37), la=(-144, 42), ll=(16.5, 16.5), lw=5.3, tip=True),
            "enter":          dict(p1=(49.5, 48), p2=(48, 32), la=(-130, 50), ll=(18.5, 18.5), lw=5.8, tip=True),
            "droop_1":        dict(p1=(46.0, 56), p2=(42, 45), la=(-155, -28), ll=(15.5, 15.0), lw=4.8, tip=False),
            "droop_2":        dict(p1=(45.0, 57), p2=(40, 48), la=(-165, -18), ll=(11.0, 10.0), lw=4.1, tip=False),
            "droop_3":        dict(p1=(45.0, 58), p2=(40, 51), la=None, ll=(0, 0), lw=0, tip=False),
        }
        return base, cfg[mode]
    if stage == 2:
        cfg = {
            "upright_center": dict(p1=(50.5, 46), p2=(48, 28), low=(-160, 20), mid=(-130, 50), top=(-105, 75),
                                   low_l=(18.5, 18.5), mid_l=(15.0, 15.0), low_w=5.2, mid_w=4.4),
            "upright_left":   dict(p1=(47.5, 46), p2=(44.8, 28), low=(-165, 16), mid=(-136, 45), top=(-112, 68),
                                   low_l=(18.5, 18.5), mid_l=(15.0, 15.0), low_w=5.2, mid_w=4.4),
            "upright_right":  dict(p1=(53.5, 46), p2=(51.2, 28), low=(-155, 25), mid=(-124, 56), top=(-98, 82),
                                   low_l=(18.5, 18.5), mid_l=(15.0, 15.0), low_w=5.2, mid_w=4.4),
            "enter":          dict(p1=(50.5, 43), p2=(48, 24), low=(-145, 35), mid=(-115, 65), top=(-95, 85),
                                   low_l=(20.5, 20.5), mid_l=(17.5, 17.5), low_w=5.8, mid_w=4.9),
            "droop_1":        dict(p1=(45.0, 53), p2=(41, 36), low=(-155, -25), mid=(-175, 5), top=None,
                                   low_l=(16.0, 15.5), mid_l=(12.0, 11.5), low_w=4.7, mid_w=3.9),
            "droop_2":        dict(p1=(44.0, 54), p2=(39, 41), low=None, mid=(-150, -30), top=None,
                                   low_l=(0, 0), mid_l=(11.0, 11.0), low_w=0, mid_w=3.9),
            "droop_3":        dict(p1=(44.0, 55), p2=(38, 46), low=None, mid=None, top=None,
                                   low_l=(0, 0), mid_l=(0, 0), low_w=0, mid_w=0),
        }
        return base, cfg[mode]
    if stage == 3:
        cfg = {
            "upright_center": dict(p1=(50.5, 43), p2=(48, 25), low=(-158, 22), mid=(-132, 48), top=(-112, 68),
                                   low_l=(19.0, 19.0), mid_l=(15.5, 15.5), low_w=5.2, mid_w=4.4,
                                   bud=(48, 14.5, 1.0, 0.0)),
            "upright_left":   dict(p1=(47.5, 43), p2=(44.8, 25), low=(-163, 18), mid=(-138, 43), top=(-120, 60),
                                   low_l=(19.0, 19.0), mid_l=(15.5, 15.5), low_w=5.2, mid_w=4.4,
                                   bud=(44.2, 14.5, 1.0, -1.2)),
            "upright_right":  dict(p1=(53.5, 43), p2=(51.2, 25), low=(-153, 27), mid=(-126, 54), top=(-104, 74),
                                   low_l=(19.0, 19.0), mid_l=(15.5, 15.5), low_w=5.2, mid_w=4.4,
                                   bud=(51.8, 14.5, 1.0, 1.2)),
            "enter":          dict(p1=(50.5, 40), p2=(48, 21), low=(-145, 35), mid=(-118, 62), top=(-100, 80),
                                   low_l=(21.0, 21.0), mid_l=(17.5, 17.5), low_w=5.8, mid_w=4.9,
                                   bud=(48, 9.0, 1.12, 0.0)),
            "droop_1":        dict(p1=(45.0, 50), p2=(42, 31), low=(-155, -25), mid=(-178, 2), top=None,
                                   low_l=(17.0, 16.5), mid_l=(12.8, 12.0), low_w=4.7, mid_w=4.0,
                                   bud=(40.5, 24.0, 0.93, -1.6)),
            "droop_2":        dict(p1=(44.0, 51), p2=(40, 36), low=None, mid=(-152, -28), top=None,
                                   low_l=(0, 0), mid_l=(11.8, 11.5), low_w=0, mid_w=3.8,
                                   bud=(38.0, 30.0, 0.82, -2.4)),
            "droop_3":        dict(p1=(44.0, 53), p2=(39, 41), low=None, mid=None, top=None,
                                   low_l=(0, 0), mid_l=(0, 0), low_w=0, mid_w=0,
                                   bud=(36.5, 37.0, 0.70, -3.2)),
        }
        return base, cfg[mode]
    # stage 4
    cfg = {
        "upright_center": dict(p1=(50.5, 44), p2=(48, 26), low=(-160, 20), mid=(-136, 44), top=(-112, 68),
                               low_l=(19.0, 19.0), mid_l=(15.5, 15.5), low_w=5.2, mid_w=4.4,
                               flower=(48, 17.5, 15.3, 0.0)),
        "upright_left":   dict(p1=(47.5, 44), p2=(44.8, 26), low=(-165, 16), mid=(-141, 40), top=(-120, 60),
                               low_l=(19.0, 19.0), mid_l=(15.5, 15.5), low_w=5.2, mid_w=4.4,
                               flower=(44.2, 17.5, 15.3, 0.0)),
        "upright_right":  dict(p1=(53.5, 44), p2=(51.2, 26), low=(-155, 25), mid=(-130, 50), top=(-105, 74),
                               low_l=(19.0, 19.0), mid_l=(15.5, 15.5), low_w=5.2, mid_w=4.4,
                               flower=(51.8, 17.5, 15.3, 0.0)),
        "enter":          dict(p1=(50.5, 42), p2=(48, 27), low=(-146, 34), mid=(-120, 60), top=(-102, 78),
                               low_l=(21.0, 21.0), mid_l=(17.5, 17.5), low_w=5.8, mid_w=4.9,
                               flower=(48, 17.5, 17.2, 0.0)),
        "droop_1":        dict(p1=(45.0, 52), p2=(42, 33), low=(-155, -25), mid=(-178, 2), top=None,
                               low_l=(17.0, 16.5), mid_l=(12.8, 12.0), low_w=4.7, mid_w=4.0,
                               flower=(40.5, 29.5, 12.5, 0.85)),
        "droop_2":        dict(p1=(44.0, 53), p2=(40, 38), low=None, mid=(-152, -28), top=None,
                               low_l=(0, 0), mid_l=(11.5, 11.2), low_w=0, mid_w=3.8,
                               flower=(38.0, 37.0, 10.0, 1.25)),
        "droop_3":        dict(p1=(44.0, 55), p2=(39, 44), low=None, mid=None, top=None,
                               low_l=(0, 0), mid_l=(0, 0), low_w=0, mid_w=0,
                               flower=(37.0, 45.5, 6.6, 1.8)),
    }
    return base, cfg[mode]


def draw_plant(c: Canvas, stage: int, mode: str) -> None:
    """按阶段与姿态绘制整株植物（不含盆与土）。"""
    if stage == 0:
        cx, cy, sc, tilt = _mode_params(0, mode)
        draw_seed(c, cx, cy, sc, tilt)
        return
    p0, d = _mode_params(stage, mode)
    p1, p2 = d["p1"], d["p2"]
    if stage == 1:
        stem(c, p0, p1, p2)
        hx, hy = p2
        if mode == "enter":
            leaf(c, hx, hy - 1, 92, 6.0, 2.6, vein=False)  # 顶芽
        if d["la"] is not None:
            leaf(c, hx - 1, hy, d["la"][0], d["ll"][0], d["lw"])
            leaf(c, hx + 1, hy, d["la"][1], d["ll"][1], d["lw"])
        elif mode == "droop_3":
            # 光杆：顶端留一点残叶芽
            c.disc(hx, hy, 1.0)
        return
    if stage == 2:
        stem(c, p0, p1, p2)
        if d["low"] is not None:
            bx, by = bez(p0, p1, p2, 0.36)
            leaf(c, bx - 1, by, d["low"][0], d["low_l"][0], d["low_w"])
            leaf(c, bx + 1, by, d["low"][1], d["low_l"][1], d["low_w"])
        if d["mid"] is not None:
            mx, my = bez(p0, p1, p2, 0.66)
            leaf(c, mx - 1, my, d["mid"][0], d["mid_l"][0], d["mid_w"])
            leaf(c, mx + 1, my, d["mid"][1], d["mid_l"][1], d["mid_w"])
        if d["top"] is not None:
            tx, ty = bez(p0, p1, p2, 0.93)
            leaf(c, tx - 0.5, ty, d["top"][0], 7.5, 3.2, vein=False)
            leaf(c, tx + 0.5, ty, d["top"][1], 7.0, 3.0, vein=False)
            c.disc(tx, ty - 2.5, 2.0)
        return
    if stage == 3:
        stem(c, p0, p1, p2)
        if d["low"] is not None:
            bx, by = bez(p0, p1, p2, 0.30)
            leaf(c, bx - 1, by, d["low"][0], d["low_l"][0], d["low_w"])
            leaf(c, bx + 1, by, d["low"][1], d["low_l"][1], d["low_w"])
        if d["mid"] is not None:
            mx, my = bez(p0, p1, p2, 0.56)
            leaf(c, mx - 1, my, d["mid"][0], d["mid_l"][0], d["mid_w"])
            leaf(c, mx + 1, my, d["mid"][1], d["mid_l"][1], d["mid_w"])
        bx, by, bs, bl = d["bud"]
        draw_bud(c, bx, by, bs, bl)
        return
    # stage 4
    stem(c, p0, p1, p2)
    if d["low"] is not None:
        bx, by = bez(p0, p1, p2, 0.38)
        leaf(c, bx - 1, by, d["low"][0], d["low_l"][0], d["low_w"])
        leaf(c, bx + 1, by, d["low"][1], d["low_l"][1], d["low_w"])
    if d["mid"] is not None:
        mx, my = bez(p0, p1, p2, 0.62)
        leaf(c, mx - 1, my, d["mid"][0], d["mid_l"][0], d["mid_w"])
        leaf(c, mx + 1, my, d["mid"][1], d["mid_l"][1], d["mid_w"])
    fx, fy, fr, fd = d["flower"]
    draw_flower(c, fx, fy, fr, fd)


def render_frame(stage: int, mode: str) -> Canvas:
    """合成一帧：土 → 植物 → 陶盆（盆遮住植物根部，脸区留白）。"""
    c = Canvas()
    draw_soil(c)
    draw_plant(c, stage, mode)
    draw_pot(c)
    return c


def save_canvas(c: Canvas, path: Path, scale: int = 1) -> None:
    """把 1-bit 画布写成透明底白墨 PNG；scale>1 时最近邻放大，便于肉眼检查。"""
    img = Image.new("RGBA", (c.w, c.h), (0, 0, 0, 0))
    px = img.load()
    for y in range(c.h):
        for x in range(c.w):
            if c.get(x, y):
                px[x, y] = (255, 255, 255, 255)
    if scale > 1:
        img = img.resize((c.w * scale, c.h * scale), Image.Resampling.NEAREST)
    path.parent.mkdir(parents=True, exist_ok=True)
    img.save(path)


def mini_stem(c: Canvas, p0, p1, p2, radius: float = 0.85) -> None:
    """32×32 图标专用的细茎（3px 粗），避免缩放后线条消失。"""
    steps = 16
    for i in range(steps + 1):
        t = i / steps
        u = 1.0 - t
        x = u * u * p0[0] + 2 * u * t * p1[0] + t * t * p2[0]
        y = u * u * p0[1] + 2 * u * t * p1[1] + t * t * p2[1]
        c.disc(x, y, radius, INK)


def make_stage_icon(stage: int) -> Canvas:
    """
    独立绘制 32×32 顶栏阶段图标：
    - 不直接缩小 96×96 精灵，避免细茎与花苞降采样后丢失；
    - 复用同一套叶片/花苞/花盘造型函数，保证与主精灵风格一致；
    - 花盆带迷你表情（两只 2×2 黑眼 + 微笑弧线），一眼能认出是同一只生命体。
    """
    c = Canvas(32, 32)
    base = (16.0, 19.5)
    if stage == 0:
        # 迷你种子：上尖下圆的椭圆，中心 (16, 13)
        cx, cy, rx, ry = 16.0, 13.2, 3.7, 4.9
        for py in range(7, 20):
            for px in range(10, 23):
                ny = (py - cy) / ry
                if abs(ny) > 1.0:
                    continue
                nx = (px - cx) / rx
                hw = math.sqrt(max(0.0, 1.0 - ny * ny))
                if ny < 0:
                    hw *= 0.25 + 0.75 * ((ny + 1.0) ** 0.75)
                if abs(nx) <= hw + 0.02:
                    c.set(px, py, INK)
        for yy in (11, 13, 15):
            c.set(15, yy, CLEAR)
        c.set(18, 11, CLEAR)
    elif stage == 1:
        p0, p1, p2 = base, (16.4, 16.0), (16.0, 11.0)
        mini_stem(c, p0, p1, p2)
        leaf(c, 15.4, 11.0, 148, 7.8, 2.9, vein=False)
        leaf(c, 16.6, 11.0, 32, 7.8, 2.9, vein=False)
        leaf(c, 16.0, 10.2, 90, 4.2, 1.9, vein=False)
    elif stage == 2:
        p0, p1, p2 = base, (16.4, 14.5), (16.0, 9.0)
        mini_stem(c, p0, p1, p2)
        leaf(c, 15.2, 15.4, 160, 8.2, 2.5, vein=False)
        leaf(c, 16.8, 15.4, 20, 8.2, 2.5, vein=False)
        leaf(c, 15.4, 11.6, 130, 6.6, 2.2, vein=False)
        leaf(c, 16.6, 11.6, 50, 6.6, 2.2, vein=False)
        c.disc(16.0, 8.2, 1.6, INK)
    elif stage == 3:
        p0, p1, p2 = base, (16.4, 14.5), (16.0, 11.2)
        mini_stem(c, p0, p1, p2)
        leaf(c, 15.2, 15.2, 162, 8.2, 2.5, vein=False)
        leaf(c, 16.8, 15.2, 18, 8.2, 2.5, vein=False)
        leaf(c, 15.4, 12.4, 132, 6.4, 2.2, vein=False)
        leaf(c, 16.6, 12.4, 48, 6.4, 2.2, vein=False)
        draw_bud(c, 16.0, 6.4, 0.58, 0.0)
    else:
        p0, p1, p2 = base, (16.4, 14.5), (16.0, 11.6)
        mini_stem(c, p0, p1, p2)
        leaf(c, 15.2, 15.2, 162, 8.2, 2.5, vein=False)
        leaf(c, 16.8, 15.2, 18, 8.2, 2.5, vein=False)
        leaf(c, 15.4, 12.8, 132, 6.4, 2.2, vein=False)
        leaf(c, 16.6, 12.8, 48, 6.4, 2.2, vein=False)
        draw_flower(c, 16.0, 7.2, 6.0, 0.0)

    # ---- 迷你陶盆（32×32 下半部 y=18..30）----
    for y in range(22, 31):
        t = (y - 22) / 8.0
        xl = 5 + int(round(t * 2))
        xr = 26 - int(round(t * 2))
        if y == 30:
            xl += 2
            xr -= 2
        for x in range(xl, xr + 1):
            c.set(x, y, INK)
    # 盆口 x=3..28, y=18..21；底边两端留白作为圆角
    for y in range(18, 22):
        xl, xr = (3, 28) if y in (19, 20) else (4, 27)
        for x in range(xl, xr + 1):
            c.set(x, y, INK)
    # 盆口下沿刻线（保留两端）分隔盆口与盆身
    for x in range(6, 26):
        c.set(x, 21, CLEAR)
    # 迷你表情：2×2 方眼 + 3px 微笑
    for (ex, ey) in ((10, 24), (20, 24)):
        for dy in (0, 1):
            for dx in (0, 1):
                c.set(ex + dx, ey + dy, CLEAR)
    for (mx, my) in ((13, 28), (14, 27), (15, 28), (16, 28), (17, 28), (18, 27), (19, 28)):
        c.set(mx, my, CLEAR)
    return c


def build_contact_sheet() -> None:
    """生成 5×7 精灵对照表（放大 2 倍）+ 32×32 图标条 + 单帧 4 倍细节图。"""
    cell = 96 * 2
    pad = 8
    sheet_w = 7 * (cell + pad) + pad
    sheet_h = pad + 5 * (cell + pad) + 8 + 96 * 2 + pad
    sheet = Image.new("RGB", (sheet_w, sheet_h), (12, 12, 12))
    for s in range(5):
        for fi, mode in enumerate(FRAME_ORDER):
            c = render_frame(s, mode)
            img = Image.new("RGB", (96, 96), (0, 0, 0))
            px = img.load()
            for y in range(96):
                for x in range(96):
                    px[x, y] = (255, 255, 255) if c.get(x, y) else (0, 0, 0)
            img = img.resize((cell, cell), Image.Resampling.NEAREST)
            sheet.paste(img, (pad + fi * (cell + pad), pad + s * (cell + pad)))
    # 底部图标条：每个图标放大 3 倍展示
    base_y = pad + 5 * (cell + pad) + 8
    for s in range(5):
        icon = make_stage_icon(s)
        img = Image.new("RGB", (32, 32), (0, 0, 0))
        px = img.load()
        for y in range(32):
            for x in range(32):
                px[x, y] = (255, 255, 255) if icon.get(x, y) else (0, 0, 0)
        img = img.resize((96, 96), Image.Resampling.NEAREST)
        sheet.paste(img, (pad + s * (96 + pad), base_y))
    out = PREVIEW_DIR / "sprites_contact_sheet.png"
    out.parent.mkdir(parents=True, exist_ok=True)
    sheet.save(out)

    # 细节放大图（每帧 4 倍）：用于检查表情留白区与轮廓
    zoom_names = [(0, "upright_center"), (1, "upright_center"), (2, "upright_center"),
                  (3, "upright_center"), (4, "upright_center"), (4, "droop_1")]
    zc = 96 * 4
    zp = 8
    zoom = Image.new("RGB", (3 * (zc + zp) + zp, 2 * (zc + zp) + zp), (18, 18, 18))
    for i, (s, mode) in enumerate(zoom_names):
        c = render_frame(s, mode)
        img = Image.new("RGB", (96, 96), (0, 0, 0))
        px = img.load()
        for y in range(96):
            for x in range(96):
                px[x, y] = (255, 255, 255) if c.get(x, y) else (0, 0, 0)
        img = img.resize((zc, zc), Image.Resampling.NEAREST)
        zoom.paste(img, (zp + (i % 3) * (zc + zp), zp + (i // 3) * (zc + zp)))
    zoom.save(PREVIEW_DIR / "sprites_zoom4x.png")


def main() -> None:
    # 1) 导出全部 PNG 序列
    for s, slug in enumerate(STAGE_SLUGS):
        d = SPRITE_DIR / slug
        for fi, mode in enumerate(FRAME_ORDER):
            c = render_frame(s, mode)
            save_canvas(c, d / f"{fi:02d}_{mode}.png")
    # 2) 导出阶段图标（32×32 透明底白墨 PNG）
    for s, slug in enumerate(STAGE_SLUGS):
        icon = make_stage_icon(s)
        save_canvas(icon, SPRITE_DIR / "icons" / f"{s:02d}_{slug}.png")
    # 3) 对照表
    build_contact_sheet()
    print(f"[art] 已生成 {len(STAGE_SLUGS) * len(FRAME_ORDER)} 帧主精灵 + {len(STAGE_SLUGS)} 个图标")
    print(f"[art] 预览图: {PREVIEW_DIR / 'sprites_contact_sheet.png'}")


if __name__ == "__main__":
    main()