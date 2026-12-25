#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
精灵序列转换脚本：PNG 序列（1-bit 白墨/透明底）→ Arduino PROGMEM C 头文件
=====================================================================
特点：
  - 输出行优先、每行按 8px 补齐的 1-bit 帧数据；bit=1 表示白墨，bit=0 表示透明（黑底）。
  - 支持透明底 RGBA PNG（alpha>=阈值 且 亮度>=阈值 才算白墨），也支持无 alpha 的黑白 PNG。
  - 支持 --dither：对灰度 PNG 使用 Floyd–Steinberg 误差扩散生成 1-bit（用于需要层次的原画）。
  - 每帧数据带 PROGMEM 修饰，ATSAMD51 上直接存 Flash，不占 RAM。

用法示例：
  python tools/sprite_conv.py \
      --input assets/sprites/stage0_seed --width 96 --height 96 \
      --name SPRITE_STAGE0 --output firmware/EmotionPlant/generated/sprite_stage0.h

依赖：Pillow（pip install pillow）
"""
from __future__ import annotations

import argparse
import sys
from pathlib import Path

from PIL import Image


def gray_and_alpha(img: Image.Image):
    """把任意模式图片转成 (L 灰度图, alpha 图或 None)。"""
    if img.mode in ("RGBA", "LA") or (img.mode == "P" and "transparency" in img.info):
        rgba = img.convert("RGBA")
        alpha = rgba.getchannel("A")
        gray = rgba.convert("L")
        return gray, alpha
    return img.convert("L"), None


def binarize_threshold(gray: Image.Image, alpha, threshold: int) -> list[list[int]]:
    """阈值法：alpha>=128 且 亮度>=threshold 记为白墨 1。"""
    w, h = gray.size
    gp = gray.load()
    ap = alpha.load() if alpha is not None else None
    out = [[0] * w for _ in range(h)]
    for y in range(h):
        for x in range(w):
            if ap is not None and ap[x, y] < 128:
                continue
            if gp[x, y] >= threshold:
                out[y][x] = 1
    return out


def binarize_floyd(gray: Image.Image, threshold: int = 128) -> list[list[int]]:
    """Floyd–Steinberg 抖动：把灰阶图变成 1-bit 黑白点阵，用于需要层次的插画。"""
    w, h = gray.size
    buf = [[float(gray.getpixel((x, y))) for x in range(w)] for y in range(h)]
    out = [[0] * w for _ in range(h)]
    for y in range(h):
        for x in range(w):
            old = buf[y][x]
            new = 255.0 if old >= threshold else 0.0
            out[y][x] = 1 if new > 0 else 0
            err = old - new
            if x + 1 < w:
                buf[y][x + 1] += err * 7 / 16
            if y + 1 < h:
                if x > 0:
                    buf[y + 1][x - 1] += err * 3 / 16
                buf[y + 1][x] += err * 5 / 16
                if x + 1 < w:
                    buf[y + 1][x + 1] += err * 1 / 16
    return out


def pack_frame(bits: list[list[int]], w: int, h: int) -> bytes:
    """按行打包为 1bpp，每行 stride=(w+7)//8 字节，高位在左（bit7=该行最左像素）。"""
    stride = (w + 7) // 8
    data = bytearray(stride * h)
    for y in range(h):
        for x in range(w):
            if bits[y][x]:
                data[y * stride + (x >> 3)] |= (0x80 >> (x & 7))
    return bytes(data)


def format_hex_rows(data: bytes, stride: int, h: int) -> list[str]:
    """格式化为每行 12 字节的 C 数组文本，便于对照代码。"""
    lines = []
    for y in range(h):
        row = data[y * stride:(y + 1) * stride]
        lines.append("    " + ", ".join(f"0x{b:02X}" for b in row) + ",")
    return lines


def convert(args: argparse.Namespace) -> int:
    in_dir = Path(args.input)
    files = sorted(in_dir.glob(args.pattern))
    if args.order:
        # 可选：显式指定文件名顺序（逗号分隔），方便后续替换帧而不改名
        wanted = [s.strip() for s in args.order.split(",") if s.strip()]
        by_name = {f.name: f for f in files}
        files = [by_name[n] for n in wanted if n in by_name]
    if not files:
        print(f"[sprite_conv] 错误：{in_dir} 中没有匹配 {args.pattern} 的 PNG", file=sys.stderr)
        return 1

    stride = (args.width + 7) // 8
    frame_bytes = stride * args.height
    frames = []
    names = []
    for f in files:
        img = Image.open(f)
        if img.size != (args.width, args.height):
            print(f"[sprite_conv] 错误：{f.name} 尺寸 {img.size} 与 {args.width}x{args.height} 不符", file=sys.stderr)
            return 1
        gray, alpha = gray_and_alpha(img)
        if args.dither:
            bits = binarize_floyd(gray, args.threshold)
        else:
            bits = binarize_threshold(gray, alpha, args.threshold)
        frames.append(pack_frame(bits, args.width, args.height))
        names.append(f.name)

    name = args.name.upper()
    guard = f"SPRITE_HEADER_{name}"
    out = Path(args.output)
    out.parent.mkdir(parents=True, exist_ok=True)
    lines = []
    lines.append("// 本文件由 tools/sprite_conv.py 自动生成，请勿手改。")
    lines.append(f"// 源目录: {in_dir.as_posix()}  帧数: {len(frames)}  单帧: {args.width}x{args.height} 1-bit ({frame_bytes} bytes)")
    lines.append(f"#ifndef {guard}")
    lines.append(f"#define {guard}")
    lines.append("")
    lines.append("#include <Arduino.h>")
    lines.append("")
    lines.append(f"static const uint16_t {name}_W = {args.width};")
    lines.append(f"static const uint16_t {name}_H = {args.height};")
    lines.append(f"static const uint16_t {name}_STRIDE = {stride};")
    lines.append(f"static const uint16_t {name}_FRAME_BYTES = {frame_bytes};")
    lines.append(f"static const uint8_t {name}_FRAME_COUNT = {len(frames)};")
    lines.append("")
    lines.append("// 帧顺序与文件名（替换 PNG 后重新运行脚本即可）：")
    for i, n in enumerate(names):
        lines.append(f"//   [{i}] {n}")
    lines.append("")
    # 为了让生成的 C 文件既能被包含又可读，把数据放在头文件里（PROGMEM）
    lines.append(f"static const uint8_t {name}_DATA[{len(frames)}][{frame_bytes}] PROGMEM = {{")
    for fi, data in enumerate(frames):
        lines.append(f"  {{ // frame {fi}: {names[fi]}")
        lines.extend(format_hex_rows(data, stride, args.height))
        lines.append("  },")
    lines.append("};")
    lines.append("")
    lines.append(f"#endif // {guard}")
    out.write_text("\n".join(lines) + "\n", encoding="utf-8")
    white = sum(sum(bin(b).count("1") for b in fr) for fr in frames)
    print(f"[sprite_conv] {out.name}: {len(frames)} 帧 × {args.width}x{args.height} = {len(frames) * frame_bytes} bytes (白像素 {white})")
    return 0


def main() -> None:
    ap = argparse.ArgumentParser(description="PNG 序列 → PROGMEM 1-bit C 头文件")
    ap.add_argument("--input", required=True, help="PNG 所在目录")
    ap.add_argument("--pattern", default="*.png", help="文件名匹配模式（默认 *.png）")
    ap.add_argument("--order", default="", help="可选：逗号分隔的显式帧顺序")
    ap.add_argument("--output", required=True, help="输出 .h 路径")
    ap.add_argument("--name", required=True, help="C 符号前缀（如 SPRITE_STAGE0）")
    ap.add_argument("--width", type=int, required=True)
    ap.add_argument("--height", type=int, required=True)
    ap.add_argument("--threshold", type=int, default=128, help="亮度阈值 0-255（默认 128）")
    ap.add_argument("--dither", action="store_true", help="对灰度图做 Floyd–Steinberg 抖动后再 1-bit 化")
    args = ap.parse_args()
    raise SystemExit(convert(args))


if __name__ == "__main__":
    main()