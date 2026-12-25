#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
prosody_lab.py —— 语气（韵律）分析的离线实验台
=====================================================================
作用：
  1. 用 numpy 逐公式复刻 firmware/EmotionPlant/prosody.cpp 的算法（改参数两边一起改）；
  2. 用 macOS `say` 合成真实语音，验证「音高/语速/响度变了，特征是否跟着变」；
  3. 用语音情感研究里的四类典型语气偏移量，验证情绪分映射是否符号正确；
  4. 可直接分析设备串口 dump 出来的真实录音（`pcmdump on` 后 listen 的输出）。

用法：
  python tools/prosody_lab.py                 # 全量自检（合成 + 映射）
  python tools/prosody_lab.py --pcm dump.txt  # 分析设备真实录音（串口 dumpmic 的输出）
=====================================================================
"""
from __future__ import annotations

import argparse
import math
import re
import subprocess
import wave
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parent.parent

# ---------------- 与 prosody.cpp 一致的参数 ----------------
SR = 8000
FRAME = 200          # 25ms
HOP = 80             # 10ms
MAX_FRAMES = 256
WIN = 100
LAG_MIN, LAG_MAX = 18, 100
VOICED_CONF = 0.50
OCTAVE_TOL = 0.88
ABS_GATE = 60.0
NOISE_MUL, NOISE_ADD = 2.2, 30.0
SYL_MIN_GAP = 12
SYL_REL = 0.30
CLIP_LO, CLIP_HI = 12, 4083
CLIP_RATIO = 0.004
MIN_ACTIVE = 8
MAX_GAP = 12
MIN_OVER_GATE = 1.25

W_F0, W_VAR, W_RATE = 0.45, 0.32, 0.10
W_LOUD_POS, W_LOUD_NEG = 0.10, 0.15
PEN_SHOUT, PEN_PAUSE = 0.25, 0.20
SHOUT_Z_OFFSET = 1.0
GAIN = 0.90
BASE_LOUD_MIN, BASE_LOUD_MAX = 150.0, 400.0

ALPHA_FAST, ALPHA_SLOW, FAST_N = 0.35, 0.10, 5


def analyze(pcm: np.ndarray) -> dict:
    """复刻 prosodyAnalyze：输入 int16 数组，返回特征字典。"""
    out = dict(valid=False, f0Mean=0.0, f0Range=0.0, rmsMean=0.0, rmsPeak=0.0,
               rate=0.0, voicedRatio=0.0, pauseRatio=0.0, spanSec=0.0,
               clipRatio=0.0, syllables=0, frames=0, voiced=0, clipped=False)
    pcm = np.asarray(pcm, dtype=np.int32)
    if pcm.size < FRAME * 2:
        return out
    dc = float(pcm.mean())
    clip = int(np.count_nonzero((pcm <= CLIP_LO) | (pcm >= CLIP_HI)))
    out["clipRatio"] = clip / pcm.size
    out["clipped"] = out["clipRatio"] > CLIP_RATIO

    rms = []
    for off in range(0, pcm.size - FRAME + 1, HOP):
        seg = pcm[off:off + FRAME].astype(np.float64) - dc
        rms.append(math.sqrt(float(np.mean(seg * seg))))
        if len(rms) >= MAX_FRAMES:
            break
    rms = np.array(rms)
    out["frames"] = len(rms)

    noise = float(np.sort(rms)[int(len(rms) * 0.2)])
    gate = max(noise * NOISE_MUL + NOISE_ADD, ABS_GATE)

    # ---- 语音段聚类：取能量最大的一段（与固件一致，孤立噪声尖峰不算说话）----
    best_energy, best_first, best_last = -1.0, -1, -1
    c_start, c_last, c_energy = -1, -1, 0.0
    # 只有「间隔超过 MAX_GAP」才断开；一遇到不活跃帧就断开会把一句话切成音节簇
    for f in range(len(rms) + 1):
        act_f = f < len(rms) and rms[f] > gate
        if act_f:
            if c_start < 0:
                c_start, c_energy = f, 0.0
            elif f - c_last > MAX_GAP:
                if (c_last - c_start + 1) >= MIN_ACTIVE and c_energy > best_energy:
                    best_energy, best_first, best_last = c_energy, c_start, c_last
                c_start, c_energy = f, 0.0
            c_last = f
            c_energy += rms[f] * rms[f]
        if f == len(rms) and c_start >= 0:
            if (c_last - c_start + 1) >= MIN_ACTIVE and c_energy > best_energy:
                best_energy, best_first, best_last = c_energy, c_start, c_last
    if best_first < 0:
        return out
    first, last = best_first, best_last
    act = np.array([f for f in range(first, last + 1) if rms[f] > gate])
    if act.size < MIN_ACTIVE or float(rms[act].mean()) < gate * MIN_OVER_GATE:
        return out
    out["valid"] = True
    out["rmsMean"] = float(rms[act].mean())
    out["rmsPeak"] = float(rms[act].max())
    out["spanSec"] = (last - first + 1) * HOP / SR
    out["pauseRatio"] = 1.0 - act.size / (last - first + 1)

    # ---- 基频：归一化自相关（只算有效帧，且隔帧）----
    st = []
    budget = 0
    for f in range(first, last + 1):
        if rms[f] <= gate:
            continue
        if (budget % 2) != 0:
            budget += 1
            continue
        budget += 1
        seg = pcm[f * HOP: f * HOP + FRAME].astype(np.float64) - dc
        ps = np.concatenate([[0.0], np.cumsum(seg * seg)])
        e0 = ps[WIN]
        if e0 < 1.0:
            continue
        rs = []
        for lag in range(LAG_MIN, LAG_MAX + 1):
            acc = float(np.dot(seg[:WIN], seg[lag:lag + WIN]))
            e1 = ps[lag + WIN] - ps[lag]
            rs.append(acc / math.sqrt(e0 * e1 + 1e-6))
        best = max(rs) if rs else 0.0
        if best >= VOICED_CONF:
            # 八度纠错：取第一个 ≥ 0.88×最大峰的滞后（最短的合理周期）
            pick = next((LAG_MIN + i for i, r in enumerate(rs) if r >= best * OCTAVE_TOL), 0)
            if pick:
                hz = SR / pick
                if 70.0 <= hz <= 460.0:
                    st.append(12.0 * math.log2(hz / 100.0))
    # 3 点中值滤波
    if len(st) >= 5:
        arr = np.array(st)
        med = np.array([np.median(arr[i - 1:i + 2]) for i in range(1, len(arr) - 1)])
        arr[1:-1] = med
        st = list(arr)
    out["voiced"] = len(st)
    out["voicedRatio"] = len(st) / max(1, (budget + 1) // 2)
    if len(st) >= 3:
        st = np.sort(np.array(st))
        lo, hi = int(len(st) * 0.2), int(len(st) * 0.8)
        if hi <= lo:
            lo, hi = 0, len(st) - 1
        st_mean = float(st[lo:hi + 1].mean())
        out["f0Mean"] = 100.0 * 2 ** (st_mean / 12.0)
        out["f0Range"] = float(st[int(len(st) * 0.9)] - st[int(len(st) * 0.1)])

    # ---- 语速：平滑包络上的局部极大值 ----
    sm = np.array([(rms[max(0, i - 1)] + 2 * rms[i] + rms[min(len(rms) - 1, i + 1)]) / 4
                   for i in range(len(rms))])
    env_max = float(sm[first:last + 1].max())
    syl, last_peak = 0, -1000
    for f in range(first + 1, last):
        if sm[f] > env_max * SYL_REL and sm[f] > sm[f - 1] and sm[f] >= sm[f + 1] \
                and (f - last_peak) >= SYL_MIN_GAP:
            syl += 1
            last_peak = f
    out["syllables"] = syl
    active_sec = act.size * HOP / SR
    out["rate"] = syl / active_sec if active_sec > 0.05 else 0.0
    return out


class Baseline:
    """个人基线（复刻 prosodyLearn / prosodyValence 的基线部分）。"""

    def __init__(self):
        self.f0 = self.var = self.rate = self.loud = 0.0
        self.ready = False
        self.n = 0

    def learn(self, f: dict, strong: bool = False):
        if not f["valid"] or f.get("clipped"):
            return
        if strong and self.ready:
            return
        if not self.ready:
            self.f0, self.var, self.rate = f["f0Mean"], f["f0Range"], f["rate"]
            self.loud = clamp(f["rmsMean"], BASE_LOUD_MIN, BASE_LOUD_MAX)
            self.ready, self.n = True, 1
            return
        a = ALPHA_FAST if self.n < FAST_N else ALPHA_SLOW
        self.f0 += a * (f["f0Mean"] - self.f0)
        self.var += a * (f["f0Range"] - self.var)
        self.rate += a * (f["rate"] - self.rate)
        self.loud += a * (f["rmsMean"] - self.loud)
        self.loud = clamp(self.loud, BASE_LOUD_MIN, BASE_LOUD_MAX)
        self.n += 1


def clamp(v, lo, hi):
    return max(lo, min(hi, v))


def valence(f: dict, b: Baseline) -> float:
    """复刻 prosodyValence。"""
    if not f["valid"] or not b.ready:
        return 0.0
    z_f0 = clamp((f["f0Mean"] - b.f0) / (0.12 * b.f0 + 5.0), -2, 2)
    z_var = clamp((f["f0Range"] - b.var) / (0.45 * b.var + 1.0), -2, 2)
    z_rate = clamp((f["rate"] - b.rate) / (0.30 * b.rate + 0.8), -2, 2)
    z_loud = clamp((f["rmsMean"] - b.loud) / (0.35 * b.loud + 15.0), -2, 2)
    if f.get("clipped"):
        z_loud = 0.0          # 削波时响度不可信

    flat_gate = clamp((z_var + 0.3) / 0.8, 0.0, 1.0)
    pitch_gate = 0.25 + 0.75 * flat_gate
    s = W_F0 * z_f0 * pitch_gate + W_VAR * z_var + W_RATE * z_rate
    express = clamp(z_var + 0.5, 0.0, 1.0)
    loud_pos = W_LOUD_POS * clamp(z_loud, 0.0, 1.5) * express
    loud_neg = W_LOUD_NEG * clamp(-z_loud, 0.0, 1.5)
    shout = PEN_SHOUT * clamp(z_loud - SHOUT_Z_OFFSET, 0.0, 1.4) * (1.0 - express)
    s += loud_pos - loud_neg - shout
    if f["pauseRatio"] > 0.40:
        s -= PEN_PAUSE * clamp((f["pauseRatio"] - 0.40) / 0.40, 0.0, 1.0)
    return clamp(s * GAIN, -1.0, 1.0)


# ---------------- 合成与取样 ----------------
def tts(text: str, voice: str = "Tingting", rate: int = 180) -> np.ndarray:
    """用 macOS say 生成 8kHz 单声道 int16，并加上麦克风真实的直流偏置与幅度。"""
    tmp = ROOT / "build" / "prosody_lab.wav"
    tmp.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(["say", "-v", voice, "-r", str(rate), "--data-format=LEI16@8000",
                    "-o", str(tmp), text], check=True)
    with wave.open(str(tmp), "rb") as w:
        raw = np.frombuffer(w.readframes(w.getnframes()), dtype=np.int16).astype(np.float64)
    # 归一化到 ADC 幅度：语音峰值约 1200 码，直流偏置 900
    peak = max(1.0, float(np.abs(raw).max()))
    x = raw / peak * 1200.0
    x = x + 900.0
    return np.clip(np.round(x), 0, 4095).astype(np.int16)


def warp(x: np.ndarray, pitch: float = 1.0, gain: float = 1.0) -> np.ndarray:
    """重采样：pitch>1 = 音高升高且语速变快（时长缩短）；gain = 响度倍率。"""
    y = x.astype(np.float64) - 900.0
    if pitch != 1.0:
        idx = np.arange(0, len(y) - 1, pitch)
        y = np.interp(idx, np.arange(len(y)), y)
    y = y * gain
    y = np.clip(y + 900.0, 0, 4095)
    return np.round(y).astype(np.int16)


def pad(x: np.ndarray, ms: int = 400) -> np.ndarray:
    n = int(SR * ms / 1000)
    return np.concatenate([np.full(n, 900, dtype=np.int16), x, np.full(n, 900, dtype=np.int16)])


def fmt_row(name: str, f: dict, v: float = 0.0) -> str:
    return (f"{name:<14} f0={f['f0Mean']:6.1f}Hz 起伏={f['f0Range']:5.2f}st  语速={f['rate']:4.2f}/s  "
            f"响度={f['rmsMean']:6.1f}  停顿={f['pauseRatio']:4.2f}  音节={f['syllables']:2d}  "
            f"削波={f['clipRatio'] * 100:4.1f}%{'!' if f['clipped'] else ' '}  情绪分={v:+.2f}")


def selftest() -> None:
    print("=" * 100)
    print("A) 特征提取自检：用 say 合成真实语音，人为改音高/语速/响度，看特征是否跟着变")
    print("=" * 100)
    base_sent = "你今天真好看"
    calm = pad(tts(base_sent))
    f_calm = analyze(calm)
    print(fmt_row("平静(基准)", f_calm))

    cases = [
        ("音高+15%", warp(calm, pitch=1.15)),
        ("音高-12%", warp(calm, pitch=0.88)),
        ("响度×2.0", warp(calm, gain=2.0)),
        ("响度×0.5", warp(calm, gain=0.5)),
        ("削波(×4)", warp(calm, gain=4.0)),
    ]
    for name, x in cases:
        print(fmt_row(name, analyze(x)))

    # 噪声鲁棒性：纯底噪 + 一次"咔哒"声，必须判为没说话（否则会污染个人基线）
    rng = np.random.default_rng(7)
    noise_only = np.clip(900 + rng.normal(0, 26, SR * 2).astype(np.int16), 0, 4095)
    click = noise_only.copy()
    click[8000:8006] = 3000          # 6 个样本的尖峰
    f_noise, f_click = analyze(noise_only), analyze(click)
    print()
    print(f"纯底噪        valid={f_noise['valid']}  （期望 False）  {'✅' if not f_noise['valid'] else '❌'}")
    print(f"底噪+咔哒声   valid={f_click['valid']}  （期望 False）  {'✅' if not f_click['valid'] else '❌'}")

    print()
    print("=" * 100)
    print("B) 情绪分映射自检：用研究文献的四类典型语气偏移量（相对个人基线）验证符号")
    print("=" * 100)
    b = Baseline()
    b.learn(f_calm)          # 用平静句建立基线
    base = dict(f0=f_calm["f0Mean"], var=f_calm["f0Range"], rate=f_calm["rate"], loud=f_calm["rmsMean"])
    print(f"个人基线：f0={base['f0']:.1f}Hz 起伏={base['var']:.2f}st 语速={base['rate']:.2f}/s 响度={base['loud']:.1f}")
    print()
    # (名称, 音高偏移%, 起伏偏移%, 语速偏移%, 响度偏移%, 期望符号)
    archetypes = [
        ("开心/兴奋", +0.20, +0.40, +0.15, +0.20, "+"),
        ("愤怒/吼叫", +0.10, -0.30, +0.10, +0.80, "-"),
        ("难过/低落", -0.10, -0.40, -0.25, -0.40, "-"),
        ("冷漠/敷衍", -0.03, -0.50, -0.10, -0.20, "-"),
        ("平静", 0.0, 0.0, 0.0, 0.0, "0"),
    ]
    ok = True
    for name, d_f0, d_var, d_rate, d_loud, expect in archetypes:
        f = dict(valid=True,
                 f0Mean=base["f0"] * (1 + d_f0),
                 f0Range=max(0.2, base["var"] * (1 + d_var)),
                 rate=base["rate"] * (1 + d_rate),
                 rmsMean=base["loud"] * (1 + d_loud),
                 pauseRatio=0.1, clipped=False)
        v = valence(f, b)
        got = "+" if v > 0.12 else ("-" if v < -0.12 else "0")
        good = (got == expect)
        ok = ok and good
        print(f"  {name:<10} 音高{d_f0:+.0%} 起伏{d_var:+.0%} 语速{d_rate:+.0%} 响度{d_loud:+.0%}"
              f"  → 情绪分 {v:+.2f}  期望 {expect}  {'✅' if good else '❌'}")
    print()
    print("映射自检：", "全部通过 ✅" if ok else "有符号错误 ❌（需要调 prosody.cpp 权重）")


def analyze_dump(path: Path) -> None:
    """解析设备 `dumpmic` 导出的录音（逗号分隔的 ADC 码，可换行）。"""
    samples = []
    for line in path.read_text(encoding="utf-8", errors="ignore").splitlines():
        if line.startswith("[") or not line.strip():
            continue
        if line.startswith("PCM "):                      # 十六进制（dumpmic auto）
            hx = line[4:].strip()
            for i in range(0, len(hx) - 3, 4):
                samples.append(int(hx[i:i + 4], 16))
            continue
        for tok in line.split(","):                      # 逗号分隔（dumpmic）
            tok = tok.strip()
            if tok.lstrip("-").isdigit():
                samples.append(int(tok))
    if not samples:
        print("没有解析到 PCM 数据")
        return
    x = np.array(samples, dtype=np.int16)
    print(f"样本数={len(x)}  时长={len(x) / SR:.2f}s  min={int(x.min())} max={int(x.max())} 均值={x.mean():.0f}")
    f = analyze(x)
    print(fmt_row("真实录音", f))


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--pcm", type=Path, help="设备 pcmdump 输出文件")
    args = ap.parse_args()
    if args.pcm:
        analyze_dump(args.pcm)
    else:
        selftest()


if __name__ == "__main__":
    main()
