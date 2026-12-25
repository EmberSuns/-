#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
离线关键词模板生成器（MFCC + DTW）
=====================================
做什么：
  1. 用 macOS `say` 的 8 个不同中文 TTS 声线/语速，合成 16 个固定词；
  2. 用与固件逐公式一致的前端（8kHz → 帧 RMS VAD 裁剪 → 预加重 → 25ms 汉明窗
     → 256 点 FFT → 20 个 Mel 滤波器 → log → DCT-II 取 C1..C12 → 逐句 CMN → Q4 int8）
     提取模板；
  3. 将 128 条模板压成 `generated/kws_templates.h`（PROGMEM，约 90KB Flash，不占 RAM）；
  4. 做留出验证并写出 `docs/kws_validation.md`，方便复查阈值。

说明：
  - 这里的 TTS 模板是“开箱即用”的默认声学模板，不依赖联网；真实人声的跨说话人差异
    永远存在，因此固件还提供了 `teach <词号>` 录音教学，把自己的声音写进 SD/Flash 模板库，
    识别时与内置模板一起参与 DTW 匹配。
  - 依赖：numpy；macOS `say` 命令（带中文语音包）。
  - 用法：python tools/make_kws_templates.py [--eval-only] [--no-eval]
"""
from __future__ import annotations

import argparse
import math
import os
import subprocess
import sys
import wave
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parent.parent
CACHE_DIR = ROOT / "build" / "tts_cache"
OUT_HEADER = ROOT / "firmware" / "EmotionPlant" / "generated" / "kws_templates.h"
OUT_DOC = ROOT / "docs" / "kws_validation.md"

# ---------------- 与固件 speech_recognizer.cpp 对齐的常量 ----------------
SR = 8000
FRAME_LEN = 200          # 25ms 分析窗
FRAME_SHIFT = 80         # 10ms 帧移
FFT_N = 256
N_MEL = 20
DIM = 12                 # 只取 C1..C12（舍弃 C0 能量项，降低音量差异影响）
PREEMPH = 0.97
FMIN = 100.0
FMAX = 3800.0
Q = 4.0                  # 量化步长 1/4，int8 范围足够覆盖 MFCC+CMN 后的 ±75
VAD_PAD_FRAMES = 12      # 前后各留 120ms，保留起音/尾音
VAD_MIN_ACTIVE = 12      # 至少 120ms 活跃帧才算有效语音
VAD_ABS_GATE = 120.0     # 绝对门限（对应内置麦克风 ADC 去直流后的 RMS）
KWS_ACCEPT_DIST = 31.0   # 接受阈值：≤31.0 才认为命中词表（TTS 验证用）

# 词表顺序 = 固件 KwsWordId（0..15），文字会直接送进情感判定模块
WORDS = [
    ("你好", "NI_HAO"), ("真棒", "ZHEN_BANG"), ("喜欢你", "XI_HUAN_NI"), ("谢谢", "XIE_XIE"),
    ("开心", "KAI_XIN"), ("漂亮", "PIAO_LIANG"), ("可爱", "KE_AI"), ("加油", "JIA_YOU"),
    ("讨厌", "TAO_YAN"), ("闭嘴", "BI_ZUI"), ("笨蛋", "BEN_DAN"), ("坏蛋", "HUAI_DAN"),
    ("走开", "ZOU_KAI"), ("晚安", "WAN_AN"), ("再见", "ZAI_JIAN"), ("安静", "AN_JING"),
]

# 训练模板：8 个声线/语速组合（macOS 中文语音需带地区后缀，否则部分“趣味语音”只输出极短提示音）
TRAIN_VOICES = [
    ("Tingting", "Tingting", 180),
    ("Meijia", "Meijia", 180),
    ("Flo", "Flo (中文（中国大陆）)", 180),
    ("Eddy", "Eddy (中文（中国大陆）)", 180),
    ("Reed", "Reed (中文（中国大陆）)", 180),
    ("Rocko", "Rocko (中文（中国大陆）)", 180),
    ("Tingting", "Tingting", 150),
    ("Shelley", "Shelley (中文（中国大陆）)", 180),
]
# 留出验证集：训练中没出现过的声线/语速 + 16 个词表外词语
HELD_OUT = [
    ("Sandy", "Sandy (中文（中国大陆）)", 180),
    ("Grandma", "Grandma (中文（中国大陆）)", 180),
    ("Grandpa", "Grandpa (中文（中国大陆）)", 180),
    ("Rocko", "Rocko (中文（中国大陆）)", 210),
    ("Tingting", "Tingting", 210),
    ("Flo", "Flo (中文（中国大陆）)", 205),
    ("Meijia", "Meijia", 165),
]
UNKNOWN_WORDS = ["苹果", "香蕉", "今天天气", "你是谁", "吃饭", "睡觉", "喝水", "出去",
                 "红色", "蓝色", "电视机", "大熊猫", "喝水吗", "打开门", "小猫", "手机"]

# ---------------- 预计算 Mel 滤波器组（DCT 矩阵同样固定） ----------------
def hz2mel(f: float) -> float:
    return 2595.0 * math.log10(1.0 + f / 700.0)


def mel2hz(m: float) -> float:
    return 700.0 * (10.0 ** (m / 2595.0) - 1.0)


def build_mel_fb() -> np.ndarray:
    """20 个三角 Mel 滤波器，按 Hz 间隔构造并逐滤波器归一化，固件使用完全相同的表。"""
    mel_pts = np.linspace(hz2mel(FMIN), hz2mel(FMAX), N_MEL + 2)
    bin_hz = np.arange(FFT_N // 2 + 1) * (SR / FFT_N)
    fb = np.zeros((N_MEL, FFT_N // 2 + 1), dtype=np.float32)
    for mi in range(N_MEL):
        lo, ce, hi = mel2hz(mel_pts[mi]), mel2hz(mel_pts[mi + 1]), mel2hz(mel_pts[mi + 2])
        up = (bin_hz - lo) / max(1e-6, ce - lo)
        dn = (hi - bin_hz) / max(1e-6, hi - ce)
        fb[mi] = np.maximum(0.0, np.minimum(up, dn))
    fb /= np.maximum(fb.sum(axis=1, keepdims=True), 1e-6)
    return fb.astype(np.float32)


MEL_FB = build_mel_fb()
_k = np.arange(1, DIM + 1, dtype=np.float32)[:, None]
_m = np.arange(N_MEL, dtype=np.float32)[None, :]
DCT_MAT = (np.cos(np.pi * _k * (_m + 0.5) / N_MEL) * math.sqrt(2.0 / N_MEL)).astype(np.float32)


# ---------------- TTS 合成与缓存 ----------------
def synth_pcm(word: str, voice_key: str, voice_name: str, rate: int) -> np.ndarray:
    """调用 macOS say 生成 8kHz 单声道 WAV；归一化到 ADC 幅度并前后补 0.4s 静音，便于统一 VAD。"""
    CACHE_DIR.mkdir(parents=True, exist_ok=True)
    safe = word.encode("utf-8").hex()
    path = CACHE_DIR / f"{voice_key}_{rate}_{safe}.wav"
    if not path.exists():
        r = subprocess.run(
            ["say", "-v", voice_name, "-r", str(rate), "--data-format=LEI16@8000", "-o", str(path), word],
            capture_output=True, text=True)
        if r.returncode != 0 or not path.exists():
            raise RuntimeError(f"say 失败: voice={voice_name} word={word}: {r.stderr.strip()}")
    with wave.open(str(path), "rb") as w:
        if w.getframerate() != SR or w.getnchannels() != 1:
            raise RuntimeError(f"TTS WAV 格式异常: {path}")
        raw = w.readframes(w.getnframes())
    x = np.frombuffer(raw, dtype="<i2").astype(np.float32)
    peak = max(1.0, float(np.max(np.abs(x))))
    x = x * (1200.0 / peak)
    pad = np.zeros(int(SR * 0.4), dtype=np.float32)
    return np.concatenate([pad, x, pad])


# ---------------- 与固件一致的 VAD 裁剪 / MFCC ----------------
def frame_rms(samples: np.ndarray) -> np.ndarray:
    """10ms 帧（80 点）去均值 RMS，固件 vad_analyze() 同公式。"""
    n = len(samples) // FRAME_SHIFT
    out = np.zeros(n, dtype=np.float32)
    for i in range(n):
        seg = samples[i * FRAME_SHIFT:i * FRAME_SHIFT + FRAME_SHIFT]
        out[i] = float(np.sqrt(np.mean((seg - seg.mean()) ** 2)))
    return out


def vad_trim(samples: np.ndarray):
    """帧 RMS + 20 分位噪声底 + 门限 + 连续 3 帧确认 + 前后 120ms 余量；返回 (start,end,info)。"""
    if len(samples) < FRAME_LEN + FRAME_SHIFT * VAD_MIN_ACTIVE:
        return None, None, {"reason": "too_short_clip"}
    rms = frame_rms(samples)
    noise = float(np.percentile(rms, 20))
    gate = max(VAD_ABS_GATE, noise * 2.2 + 30.0)
    active_idx = np.where(rms > gate)[0]
    runs, ok_runs = 0, False
    for v in rms:
        if v > gate:
            runs += 1
            if runs >= 3:
                ok_runs = True
        else:
            runs = 0
    if not ok_runs:
        return None, None, {"reason": "no_voice", "noise": noise, "gate": gate}
    first, last = int(active_idx[0]), int(active_idx[-1])
    if last - first + 1 < VAD_MIN_ACTIVE:
        return None, None, {"reason": "too_short", "noise": noise, "gate": gate, "active": last - first + 1}
    s = max(0, (first - VAD_PAD_FRAMES) * FRAME_SHIFT)
    e = min(len(samples), (last + 1 + VAD_PAD_FRAMES) * FRAME_SHIFT)
    return s, e, {"noise": noise, "gate": gate, "active": int(last - first + 1), "trim_s": (e - s) / SR}


def mfcc_features(samples: np.ndarray, start: int, end: int):
    """返回 int16 数组 [frames, 12]（Q4 量化、CMN 后）；若帧数不足返回 None。"""
    seg = samples[start:end].astype(np.float32)
    pre = np.empty_like(seg)
    pre[0] = seg[0]
    pre[1:] = seg[1:] - PREEMPH * seg[:-1]
    starts = np.arange(0, len(pre) - FRAME_LEN + 1, FRAME_SHIFT)
    if len(starts) < 3:
        return None
    win = np.hamming(FRAME_LEN).astype(np.float32)
    frames = np.stack([pre[s:s + FRAME_LEN] for s in starts])
    frames -= frames.mean(axis=1, keepdims=True)
    frames *= win
    spec = np.fft.rfft(frames, n=FFT_N, axis=1)
    power = (spec.real ** 2 + spec.imag ** 2) / FFT_N
    logmel = np.log(np.maximum(power @ MEL_FB.T, 1e-6))
    cep = logmel @ DCT_MAT.T
    cep -= cep.mean(axis=0, keepdims=True)  # 倒谱均值归一化，抵消固定信道/音色偏置
    q = np.clip(np.rint(cep * Q), -127, 127).astype(np.int16)
    return q


def extract_template(word, voice_key, voice_name, rate):
    x = synth_pcm(word, voice_key, voice_name, rate)
    s, e, info = vad_trim(x)
    if s is None:
        raise RuntimeError(f"VAD 裁剪失败: {word} {voice_key}@{rate}: {info}")
    f = mfcc_features(x, s, e)
    if f is None:
        raise RuntimeError(f"MFCC 帧数不足: {word} {voice_key}@{rate}")
    return f, info


def dtw_dist(a: np.ndarray, b: np.ndarray) -> float:
    """L1 DTW，按 (len(a)+len(b)) 归一化；与固件 dtwDistance() 完全一致。"""
    n, m = len(a), len(b)
    prev = np.full(m + 1, 1e12, dtype=np.float32)
    cur = np.full(m + 1, 1e12, dtype=np.float32)
    prev[0] = 0.0
    for i in range(1, n + 1):
        diffs = np.abs(b - a[i - 1]).sum(axis=1)
        cur[0] = 1e12
        for j in range(1, m + 1):
            c = diffs[j - 1]
            v1, v2, v3 = prev[j], cur[j - 1], prev[j - 1]
            cur[j] = c + (v1 if v1 < v2 and v1 < v3 else (v2 if v2 < v3 else v3))
        prev, cur = cur, prev
    return float(prev[m]) / (n + m)


def best_scores(feat: np.ndarray, templates: dict):
    """返回 [(best_dist, word_id, word_text), ...]（未排序）。"""
    out = []
    for wid, (text, _) in enumerate(WORDS):
        best = min(dtw_dist(feat, t) for t in templates[wid]) if templates[wid] else 1e9
        out.append((best, wid, text))
    return out


# ---------------- 生成 C 头文件 ----------------
def write_header(templates: list[list[np.ndarray]]) -> int:
    """把全部模板序列化进 PROGMEM 数组，返回总字节数。"""
    flat = []
    metas = []  # (offset, frames, wordId)
    for wid, tlist in enumerate(templates):
        for t in tlist:
            metas.append((len(flat), len(t), wid))
            flat.extend(int(v) for v in t.reshape(-1))
    lines = []
    lines.append("// 本文件由 tools/make_kws_templates.py 自动生成，请勿手改。")
    lines.append("// 前端: 8kHz / 200 点窗 / 80 点帧移 / FFT256 / 20 Mel / 12 MFCC / CMN / Q4 int8")
    lines.append(f"// 模板: {len(metas)} 条，覆盖 {len(WORDS)} 个词；数据量 {len(flat)} 字节（PROGMEM）")
    lines.append("#ifndef KWS_TEMPLATES_H")
    lines.append("#define KWS_TEMPLATES_H")
    lines.append("")
    lines.append("#include <Arduino.h>")
    lines.append("")
    lines.append("static const uint8_t KWS_WORD_COUNT = 16;")
    lines.append(f"static const uint16_t KWS_TEMPLATE_COUNT = {len(metas)};")
    lines.append("")
    lines.append("struct KwsTemplateMeta {")
    lines.append("  uint32_t offset;   // 在 KWS_TEMPLATE_DATA 中的字节偏移")
    lines.append("  uint16_t frames;   // 模板帧数（每帧 12 个 int8）")
    lines.append("  uint8_t wordId;    // 词表编号 0..15")
    lines.append("};")
    lines.append("")
    # 每行 24 个数值，减少头文件体积
    lines.append(f"static const int8_t KWS_TEMPLATE_DATA[{len(flat)}] PROGMEM = {{")
    for i in range(0, len(flat), 24):
        lines.append("  " + ", ".join(str(v) for v in flat[i:i + 24]) + ",")
    lines.append("};")
    lines.append("")
    lines.append(f"static const KwsTemplateMeta KWS_TEMPLATES[{len(metas)}] PROGMEM = {{")
    for off, fr, wid in metas:
        lines.append(f"  {{ {off}, {fr}, {wid} }},")
    lines.append("};")
    lines.append("")
    lines.append("#endif // KWS_TEMPLATES_H")
    OUT_HEADER.parent.mkdir(parents=True, exist_ok=True)
    OUT_HEADER.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return len(flat)


def run_eval(templates, train_voices, eval_voices, unknown_words) -> None:
    """留出验证 + 写 docs/kws_validation.md；同时统计模板条数、时长范围。"""
    doc = []
    doc.append("# 离线 KWS（MFCC + DTW）TTS 验证报告")
    doc.append("")
    doc.append("> 说明：验证样本全部来自 macOS 中文 TTS 的**留出声线/语速**与 16 个**词表外词语**，"
               "不等价于真实人声实测；真实人声请使用固件 `teach` 教学或在线 ASR 增强。")
    doc.append("")
    total_tpl = sum(len(x) for x in templates)
    all_frames = [len(t) for x in templates for t in x]
    doc.append(f"- 训练模板：{total_tpl} 条（{len(train_voices)} 声线/语速 × {len(WORDS)} 词），"
               f"帧数范围 {min(all_frames)}–{max(all_frames)}，平均 {np.mean(all_frames):.1f} 帧")
    doc.append(f"- 距离阈值：`KWS_ACCEPT_DIST = {KWS_ACCEPT_DIST:.1f}`（L1 DTW / (n+m)）")
    doc.append("")
    doc.append("## 留出集（词表内 16 词）")
    doc.append("")
    doc.append("| 声线@语速(wpm) | 接受并识别正确 | 误识 | 拒识 | 最高匹配距离 | 最小间隔 |")
    doc.append("|---|---:|---:|---:|---:|---:|")
    tot_ok = tot_all = 0
    for vk, vn, rate in eval_voices:
        ok = wrong = rej = tot = 0
        bests, margins = [], []
        for w, _ in WORDS:
            x = synth_pcm(w, vk, vn, rate)
            s, e, _ = vad_trim(x)
            if s is None:
                continue
            f = mfcc_features(x, s, e)
            sc = sorted(best_scores(f, templates))
            tot += 1
            bests.append(sc[0][0]); margins.append(sc[1][0] - sc[0][0])
            if sc[0][0] <= KWS_ACCEPT_DIST:
                # 找到输入词对应的编号，判断 top-1 是否命中
                in_wid = next(i for i, (ww, _) in enumerate(WORDS) if ww == w)
                if sc[0][1] == in_wid:
                    ok += 1
                else:
                    wrong += 1
            else:
                rej += 1
        tot_ok += ok; tot_all += tot
        doc.append(f"| {vk}@{rate} | {ok}/{tot} | {wrong} | {rej} | {max(bests):.1f} | {min(margins):.1f} |")
    doc.append("")
    doc.append(f"**留出集合计：{tot_ok}/{tot_all} 接受并识别正确。**")
    doc.append("")
    doc.append("## 词表外拒识")
    doc.append("")
    doc.append("| 词语 | 最近词 | 最近距离 | 是否被正确拒识 |")
    doc.append("|---|---|---:|---|")
    un_rej = 0
    for w in unknown_words:
        x = synth_pcm(w, "Tingting", "Tingting", 180)
        s, e, _ = vad_trim(x)
        if s is None:
            continue
        f = mfcc_features(x, s, e)
        sc = sorted(best_scores(f, templates))
        rejected = sc[0][0] > KWS_ACCEPT_DIST
        un_rej += int(rejected)
        doc.append(f"| {w} | {sc[0][2]} | {sc[0][0]:.1f} | {'是' if rejected else '否'} |")
    doc.append("")
    doc.append(f"**词表外拒识率：{un_rej}/{len(unknown_words)}。**")
    doc.append("")
    OUT_DOC.parent.mkdir(parents=True, exist_ok=True)
    OUT_DOC.write_text("\n".join(doc) + "\n", encoding="utf-8")
    print(f"[kws] 留出验证: {tot_ok}/{tot_all} 正确；词表外拒识 {un_rej}/{len(unknown_words)}；报告 {OUT_DOC.name}")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--no-eval", action="store_true", help="跳过留出验证")
    args = ap.parse_args()

    templates: list[list[np.ndarray]] = [[] for _ in WORDS]
    print(f"[kws] 合成/读取 {len(TRAIN_VOICES)}×{len(WORDS)} 条 TTS 模板...")
    for wi, (word, wid) in enumerate(WORDS):
        for vk, vn, rate in TRAIN_VOICES:
            try:
                f, info = extract_template(word, vk, vn, rate)
            except Exception as ex:  # 某个声线缺失时继续，不让整套模板生成失败
                print(f"[kws] 跳过 {word} {vk}@{rate}: {ex}", file=sys.stderr)
                continue
            templates[wi].append(f)
        if not templates[wi]:
            raise SystemExit(f"[kws] 词 {word} 没有任何模板，终止")
    total = write_header(templates)
    print(f"[kws] 写出 {OUT_HEADER.relative_to(ROOT)}: {sum(len(x) for x in templates)} 条模板, {total} 字节")
    if not args.no_eval:
        run_eval(templates, TRAIN_VOICES, HELD_OUT, UNKNOWN_WORDS)


if __name__ == "__main__":
    main()