#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
字模生成脚本：Unifont 16×16 中文子集 + 内置 5×7 ASCII 像素字体
================================================================
输入：
  - tools/zh_charset.txt：屏幕/词典需要的全部中文字符集合（逐行书写，脚本自动去重）
  - Unifont .hex（GNU Unifont 16.0.04，OFL/GPL 字体例外）：
      https://unifoundry.com/pub/unifont/unifont-16.0.04/font-builds/unifont-16.0.04.hex.gz
  - tools/vendor/glcdfont.c：TFT_eSPI 自带的 5×7 ASCII 字库（Adafruit GFX 经典点阵）

输出（PROGMEM，占 Flash 不占 RAM）：
  - firmware/EmotionPlant/generated/zh_font.h   —— 按 Unicode 码点排序的 16×16 点阵子集
  - firmware/EmotionPlant/generated/font5x7.h   —— ASCII 0x20..0x7E 的 5×7 列点阵

用法：
  python tools/gen_fonts.py --unifont /path/to/unifont-16.0.04.hex
"""
from __future__ import annotations

import argparse
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CHARSET_FILE = ROOT / "tools" / "zh_charset.txt"
GLCD_FILE = ROOT / "tools" / "vendor" / "glcdfont.c"
OUT_DIR = ROOT / "firmware" / "EmotionPlant" / "generated"


def load_charset(path: Path) -> list[int]:
    """读取字符集文件，去重排序，只保留非 ASCII 码点。"""
    cps = set()
    for line in path.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        for ch in line:
            if ord(ch) >= 0x80:
                cps.add(ord(ch))
    return sorted(cps)


def load_unifont(path: Path) -> dict[int, str]:
    """解析 Unifont .hex：每行 '码点:十六进制位图'。"""
    table: dict[int, str] = {}
    with path.open("r", encoding="ascii", errors="ignore") as f:
        for line in f:
            line = line.strip()
            if not line or ":" not in line:
                continue
            cp_s, bitmap = line.split(":", 1)
            try:
                cp = int(cp_s, 16)
            except ValueError:
                continue
            table[cp] = bitmap
    return table


def glyph_rows(cp: int, bitmap: str):
    """
    返回 16 个 uint16_t 行掩码（bit15=最左像素）。
    - 64 个 hex 字符 = 16×16 全角点阵，直接按大端 16 位切行；
    - 32 个 hex 字符 = 8×16 半宽字形（部分标点），水平居中放进 16×16；
    - 其他长度返回 None。
    """
    if len(bitmap) == 64:
        return [int(bitmap[i * 4:(i + 1) * 4], 16) for i in range(16)]
    if len(bitmap) == 32:
        rows = []
        for i in range(16):
            v = int(bitmap[i * 2:(i + 1) * 2], 16)  # 8 位
            rows.append((v << 4) & 0xFFFF)           # 居中偏移 4px
        return rows
    return None


def generate_zh_font(unifont_path: Path) -> None:
    cps = load_charset(CHARSET_FILE)
    uni = load_unifont(unifont_path)
    entries = []
    missing = []
    for cp in cps:
        bm = uni.get(cp)
        rows = glyph_rows(cp, bm) if bm else None
        if rows is None:
            missing.append(cp)
            continue
        entries.append((cp, rows))
    lines = []
    lines.append("// 本文件由 tools/gen_fonts.py 自动生成，请勿手改。")
    lines.append(f"// 字模来源: GNU Unifont 16.0.04 (16×16, 1-bit)，子集 {len(entries)} 字；缺失 {len(missing)} 字。")
    lines.append("// 每字 16 行 uint16_t，bit15 对应最左像素（x=0），行从上到下。")
    lines.append("#ifndef EMOTIONPLANT_ZH_FONT_H")
    lines.append("#define EMOTIONPLANT_ZH_FONT_H")
    lines.append("")
    lines.append("#include <Arduino.h>")
    lines.append("")
    lines.append("struct ZhGlyph {")
    lines.append("  uint16_t cp;        // Unicode 码点（UTF-16 BMP）")
    lines.append("  uint16_t rows[16];  // 16×16 点阵，每行 bit15..bit0 = 左..右")
    lines.append("};")
    lines.append("")
    lines.append(f"static const uint16_t ZH_FONT_COUNT = {len(entries)};")
    lines.append(f"static const ZhGlyph ZH_FONT[{len(entries)}] PROGMEM = {{")
    for cp, rows in entries:
        hexrow = ", ".join(f"0x{r:04X}" for r in rows)
        try:
            ch = chr(cp)
        except ValueError:
            ch = "?"
        lines.append(f"  {{ 0x{cp:04X}, {{ {hexrow} }} }},  // {ch}")
    lines.append("};")
    lines.append("")
    lines.append("#endif // EMOTIONPLANT_ZH_FONT_H")
    out = OUT_DIR / "zh_font.h"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"[fonts] {out.name}: {len(entries)} 个 16×16 字形, {len(entries) * 34} bytes 数据")
    if missing:
        print("[fonts] 警告：Unifont 中缺少以下字符: " + " ".join(f"U+{cp:04X}({chr(cp)})" for cp in missing))


def parse_glcd(path: Path) -> list[list[int]]:
    """从 glcdfont.c 提取 0x00..0xFF 每字符 5 字节的列点阵。"""
    txt = path.read_text(encoding="utf-8", errors="ignore")
    body = txt[txt.index("font[]"):]
    body = body[body.index("{") + 1: body.index("};")]
    vals = [int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{2})", body)]
    if len(vals) < 0x7F * 5:
        raise ValueError(f"glcdfont.c 解析长度不足: {len(vals)}")
    return [vals[i * 5:(i + 1) * 5] for i in range(256)]


def generate_ascii_font() -> None:
    cols = parse_glcd(GLCD_FILE)
    lines = []
    lines.append("// 本文件由 tools/gen_fonts.py 自动生成，请勿手改。")
    lines.append("// 来源: tools/vendor/glcdfont.c（TFT_eSPI 内置 5×7 ASCII 像素字体）")
    lines.append("// 每个字符 5 列，每列 bit0..bit6 对应自上而下的 7 行像素。")
    lines.append("#ifndef EMOTIONPLANT_FONT5X7_H")
    lines.append("#define EMOTIONPLANT_FONT5X7_H")
    lines.append("")
    lines.append("#include <Arduino.h>")
    lines.append("")
    lines.append("static const uint8_t FONT5X7_FIRST = 0x20;")
    lines.append("static const uint8_t FONT5X7_LAST = 0x7E;")
    lines.append("static const uint8_t FONT5X7_DATA[95][5] PROGMEM = {")
    for code in range(0x20, 0x7F):
        c = cols[code]
        ch = chr(code).replace("\\", "\\\\").replace("*/", "* /")
        lines.append("  { " + ", ".join(f"0x{b:02X}" for b in c) + f" }}, // 0x{code:02X} '{ch}'")
    lines.append("};")
    lines.append("")
    lines.append("#endif // EMOTIONPLANT_FONT5X7_H")
    out = OUT_DIR / "font5x7.h"
    out.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"[fonts] {out.name}: 95 个 5×7 ASCII 字形, {95 * 5} bytes 数据")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--unifont", default=str(ROOT / ".staging" / "unifont-16.0.04.hex"),
                    help="Unifont .hex 文件路径")
    args = ap.parse_args()
    up = Path(args.unifont)
    if not up.exists():
        raise SystemExit(f"找不到 Unifont 文件: {up}\n请先下载解压: https://unifoundry.com/pub/unifont/unifont-16.0.04/font-builds/unifont-16.0.04.hex.gz")
    generate_zh_font(up)
    generate_ascii_font()


if __name__ == "__main__":
    main()