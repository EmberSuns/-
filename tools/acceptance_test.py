#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Wio Terminal「情绪喂养植物」真机验收脚本
----------------------------------------
用途：
  1. 通过 arduino-cli 重新上传固件制造“冷启动”，抓取 [STORAGE]/[BOOT] 日志验证持久化恢复；
  2. 逐条执行验收用例：正面/负面/否定/程度副词、连续 5 次正面升级、6 小时干旱衰减与救活、
     光敏昼夜（睡眠/Zzz）、轻摇花盆、串口 listen + TTS 扬声器回放的声学闭环；
  3. 把原始串口日志写入 logs/40_acceptance.log，终端打印精简结果。

用法（项目根目录）：
  .venv/bin/python tools/acceptance_test.py

依赖：pyserial（项目 .venv 已装）、arduino-cli、macOS 的 afplay。
注意：全程只使用 arduino-cli upload 触发冷启动，不执行 reboot / NVIC_SystemReset 等复位指令。
"""
import glob
import re
import subprocess
import sys
import time
from pathlib import Path

import serial

ROOT = Path(__file__).resolve().parent.parent
BUILD = ROOT / "build"
SKETCH = ROOT / "firmware" / "EmotionPlant"
LIBS = ROOT / "firmware" / "libraries"
FQBN = "Seeeduino:samd:seeed_wio_terminal"
LOG_PATH = ROOT / "logs" / "61_acceptance_motion.log"
TTS_ZB = BUILD / "tts_cache" / "Meijia_165_e79c9fe6a392.wav"  # 真棒（Meijia@165）
TTS_XH = BUILD / "tts_cache" / "Tingting_150_e8b0a2e8b0a2.wav"  # 谢谢（Tingting@150），备用

RAW_LOG = []      # 全部原始串口输出
SUMMARY = []      # 每个步骤的一句话结论


def log_raw(title: str, text: str) -> None:
    """把一段原始串口文本按步骤分节存入 RAW_LOG。"""
    RAW_LOG.append(f"\n===== {title} =====\n{text}")


def note(line: str) -> None:
    """记录并打印验收摘要。"""
    SUMMARY.append(line)
    print(line, flush=True)


class Device:
    """串口会话封装：每次 wait 只用新到达的字节匹配，避免命中旧日志。"""

    def __init__(self) -> None:
        self.s = None
        self.buf = b""

    def close(self) -> None:
        if self.s:
            try:
                self.s.close()
            except Exception:
                pass
            self.s = None

    def open(self, timeout_s: float = 2.0) -> None:
        """等待 USB CDC 重新枚举后打开串口。"""
        self.close()
        end = time.time() + timeout_s
        last_err = None
        while time.time() < end:
            ports = sorted(glob.glob("/dev/cu.usbmodem*"))
            if ports:
                try:
                    self.s = serial.Serial(ports[0], 115200, timeout=0.03)
                    self.s.dtr = True
                    self.buf = b""
                    return
                except Exception as e:  # 端口刚出现可能短暂占用
                    last_err = e
            time.sleep(0.04)
        raise RuntimeError(f"无法打开串口: {last_err}")

    def read_until(self, patterns, timeout: float):
        """读串口直到任一 pattern 出现或超时。返回 (text, elapsed_ms, matched_pattern)。

        第一个 pattern 支持特殊值 '[REACT] end' 等普通子串；当 patterns 为列表时逐个判断。
        """
        pats = [patterns] if isinstance(patterns, str) else list(patterns)
        t0 = time.time()
        buf = b""
        while time.time() - t0 < timeout:
            d = self.s.read(4096)
            if d:
                buf += d
                txt = buf.decode("utf-8", "replace")
                for p in pats:
                    if p in txt:
                        return txt, int((time.time() - t0) * 1000), p
        return buf.decode("utf-8", "replace"), int((time.time() - t0) * 1000), None

    def send(self, line: str) -> None:
        self.s.write(line.encode("utf-8") + b"\n")

    def drain(self, seconds: float = 0.15) -> str:
        """读取当前串口缓冲，防止残余周期日志拼进下一步判断。"""
        t0 = time.time()
        buf = b""
        while time.time() - t0 < seconds:
            d = self.s.read(4096)
            if d:
                buf += d
        return buf.decode("utf-8", "replace")


def upload_firmware() -> str:
    """编译（增量）并上传；上传成功后固件区域被重写≈冷启动。返回精简输出。"""
    r = subprocess.run(
        ["arduino-cli", "compile", "--fqbn", FQBN, "--libraries", str(LIBS),
         "--build-path", str(BUILD), str(SKETCH)],
        capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError("编译失败:\n" + r.stdout[-2000:] + r.stderr[-2000:])
    size_line = ""
    for ln in (r.stdout + r.stderr).splitlines():
        if "Sketch uses" in ln:
            size_line = ln.strip()
    u = subprocess.run(
        ["arduino-cli", "upload", "-p", "/dev/cu.usbmodem212101", "--fqbn", FQBN,
         "--build-path", str(BUILD)],
        capture_output=True, text=True)
    if u.returncode != 0:
        raise RuntimeError("上传失败:\n" + u.stdout[-1000:] + u.stderr[-1000:])
    return size_line


def keep_lines(text: str, keys=("[STORAGE]", "[BOOT]", "[STATUS:", "[SAVE]", "[LISTEN]",
                               "[MIC]", "[KWS]", "[SENT]", "[FEED]", "[REACT]", "[UPGRADE]",
                               "[SIM]", "[SLEEP]", "[SHAKE]", "[CLI]", "[TEACH]")):
    """过滤出关键日志行（去掉空行与无关的周期日志，便于阅读）。"""
    return [ln for ln in text.splitlines() if any(k in ln for k in keys)]


def step_boot(dev: Device, title: str):
    """上传后立即抓取启动日志。"""
    size_line = upload_firmware()
    time.sleep(0.05)
    dev.open()
    boot, ms, _ = dev.read_until("[STATUS:BOOT]", 3.0)
    # 继续读 0.4s 拿到 [STATUS:BOOT] 整行
    more = dev.drain(0.35)
    boot += more
    log_raw(title + " | " + size_line, boot)
    return size_line, boot


def sim_sentence(dev: Device, sentence: str, timeout: float = 8.0):
    """发送 sim 文本注入，等待本次 REACT/UPGRADE 动画结束；返回 (text, elapsed_ms, ok)。"""
    dev.drain(0.08)
    dev.send("sim " + sentence)
    txt, ms, pat = dev.read_until(["[REACT] end", "[CLI] busy"], timeout)
    return txt, ms, pat == "[REACT] end"


def sim_advance(dev: Device, seconds: int):
    """快进干旱时钟，等待 [STATUS:SIM_ADVANCE]。"""
    dev.drain(0.08)
    dev.send(f"sim advance {seconds}")
    return dev.read_until("[STATUS:SIM_ADVANCE]", 3.0)


def send_wait(dev: Device, cmd: str, pats, timeout: float = 2.0):
    dev.drain(0.06)
    dev.send(cmd)
    return dev.read_until(pats, timeout)


def acoustic_attempt(dev: Device, wav: str, label: str):
    """一次声学闭环：listen → 播放 TTS → 等待识别/喂养；返回 (text, t_feed_ms, t_end_ms, ok)。"""
    import os
    if not os.path.exists(wav):
        # 缺少 TTS 音频时跳过（不阻塞其余验收项），并如实记录
        note(f"声学闭环跳过：缺少 TTS 音频 {wav}")
        return "", None, None, False
    dev.drain(0.08)
    dev.send("listen")
    time.sleep(0.2)
    subprocess.Popen(["afplay", "-v", "1.0", wav])
    # 分开等待：先等 [FEED]（数值变化即成功点），再等动画结束
    t0 = time.time()
    buf = b""
    t_feed = None
    t_end = None
    end = t0 + 8.0
    while time.time() < end:
        d = dev.s.read(4096)
        if d:
            buf += d
            txt = buf.decode("utf-8", "replace")
            if t_feed is None and ("[FEED]" in txt or "status=UNKNOWN" in txt or "status=NO_VOICE" in txt
                                   or "status=TOO_SHORT" in txt):
                t_feed = int((time.time() - t0) * 1000)
            if "[REACT] end" in txt:
                t_end = int((time.time() - t0) * 1000)
                break
    txt = buf.decode("utf-8", "replace")
    ok = "[FEED]" in txt and "[REACT] end" in txt
    log_raw(f"声学闭环 {label}", txt)
    return txt, t_feed, t_end, ok


def main() -> None:
    dev = Device()
    print("[1/10] 上传固件并抓冷启动日志 ...", flush=True)
    size_line, boot = step_boot(dev, "01 冷启动（上传前存档为上次 reset 状态）")
    for ln in keep_lines(boot):
        if any(k in ln for k in ("[STORAGE]", "[BOOT]", "[STATUS:BOOT]")):
            print("   ", ln[:230])
    note("编译占用: " + (size_line or "未获取到 Sketch uses 行"))

    # ---------------- 02 基础情感/喂养闭环（串口文本注入，确定性验证词典与数值） ----------------
    print("[2/10] 正面/负面/否定/程度副词 ...", flush=True)
    dev.drain(0.2)
    r, _, _ = send_wait(dev, "reset", "[STATUS:RESET]", 2.0)
    log_raw("02a reset", r)
    seq = ["你真漂亮", "你真讨厌", "你真不漂亮", "非常漂亮"]
    for s in seq:
        txt, ms, ok = sim_sentence(dev, s)
        log_raw(f"02 sim {s}", txt)
        for ln in keep_lines(txt):
            if any(k in ln for k in ("[SENT]", "[FEED]", "[REACT] start", "[REACT] end")):
                print("   ", ln[:220])
        feed = re.search(r"\[FEED\].*", txt)
        sent = re.search(r"\[SENT\].*", txt)
        react = re.findall(r"\[REACT\] start kind=(\w+)", txt)
        note(f"sim「{s}」: " + (feed.group(0) if feed else "无 FEED")[:150]
             + (f" | score={re.search(r'score=([-0-9.]+)', sent.group(0)).group(1)}" if sent else "")
             + (f" | react={react[-1]}" if react else ""))
        dev.drain(0.1)

    # ---------------- 03 连续 5 次正面交流升一级 ----------------
    print("[3/10] 连续 5 次正面交流升级 ...", flush=True)
    r, _, _ = send_wait(dev, "reset", "[STATUS:RESET]", 2.0)
    log_raw("03a reset", r)
    upgrade_seen = None
    for i in range(1, 6):
        txt, ms, ok = sim_sentence(dev, "你真漂亮")
        log_raw(f"03 sim #{i} 你真漂亮", txt)
        feed = re.search(r"\[FEED\].*", txt)
        up = re.search(r"\[UPGRADE\].*", txt)
        start = re.search(r"\[REACT\] start kind=(\w+)", txt)
        end = re.search(r"\[REACT\] end kind=(\w+) fps=([0-9.]+)", txt)
        if feed:
            print(f"   #{i}", feed.group(0)[:200], flush=True)
        if up:
            upgrade_seen = up.group(0)
            print("   ", up.group(0), flush=True)
        # 注意：FEED 里 growth=旧值->新值、stage=旧->新；摘要取箭头右侧的新值
        g_new = re.search(r"growth=\d+->(\d+)", feed.group(0)).group(1) if feed else "?"
        w_new = re.search(r"water=\d+->(\d+)", feed.group(0)).group(1) if feed else "?"
        m_new = re.search(r"mood=\d+->(\d+)", feed.group(0)).group(1) if feed else "?"
        note(f"第{i}次正面: growth→{g_new} water→{w_new} mood→{m_new}"
             f" kind={start.group(1) if start else ('UPGRADE' if up else '?')}"
             + (f" UPGRADE={up.group(0)}" if up else "")
             + (f" fps={end.group(2)}" if end else ""))
        dev.drain(0.1)
    r, _, _ = send_wait(dev, "status", "[STATUS:CMD]", 1.5)
    log_raw("03b 升级后 status", r)
    for ln in keep_lines(r):
        if "[STATUS:CMD]" in ln:
            print("   ", ln[:220])
            note("升级后状态: " + ln.strip()[:210])

    # ---------------- 04 持久化：save → 重新上传（冷启动）→ 对比恢复 ----------------
    print("[4/10] 持久化保存与冷启动恢复 ...", flush=True)
    r, _, _ = send_wait(dev, "save", "[SAVE]", 2.0)
    log_raw("04a 手动 save", r)
    for ln in keep_lines(r):
        if "[SAVE]" in ln:
            print("   ", ln)
    m_before = re.search(r"\[STATUS:CMD\].*", r)
    before_line = m_before.group(0) if m_before else ""
    time.sleep(0.2)
    size_line, boot2 = step_boot(dev, "04b 重新上传冷启动（掉电恢复）")
    for ln in keep_lines(boot2):
        if any(k in ln for k in ("[STORAGE]", "[BOOT]", "[STATUS:BOOT]")):
            print("   ", ln[:230])
    st = re.search(r"\[STATUS:BOOT\](.*)", boot2)
    sr = re.search(r"\[STORAGE\](.*)", boot2)
    note("冷启动恢复: " + ((sr.group(0)[:170] if sr else "无[STORAGE]")) + " | " + (("src=" + (re.search(r'src=(\w+)', st.group(0)).group(1) if st and re.search(r'src=(\w+)', st.group(0)) else "?")) if st else "无[STATUS:BOOT]"))
    if st:
        note("冷启动 BOOT 行: " + st.group(0).strip()[:230])
    print("   冷启动后再次 status:", flush=True)
    r, _, _ = send_wait(dev, "status", "[STATUS:CMD]", 1.5)
    log_raw("04c 冷启动后 status", r)
    for ln in keep_lines(r):
        if "[STATUS:CMD]" in ln:
            print("   ", ln[:230])

    # ---------------- 05 6 小时无正面交流 → 干旱衰减/萎蔫/落叶 → 正面救活 ----------------
    print("[5/10] 6 小时无正面交流衰减 + 救活 ...", flush=True)
    for label, sec in [("6h 宽限到期", 21600), ("+30min", 1800), ("+60min", 3600), ("+4h 深度干旱", 14400)]:
        txt, ms, pat = sim_advance(dev, sec)
        log_raw(f"05 sim advance {sec} ({label})", txt)
        for ln in keep_lines(txt):
            if "[SIM] advance" in ln or "[SAVE]" in ln:
                print("   ", ln[:230])
        m = re.search(r"\[SIM\] advance.*", txt)
        note(f"干旱 {label}: " + (m.group(0)[:180] if m else "无 [SIM] advance 输出"))
        dev.drain(0.1)
    txt, ms, ok = sim_sentence(dev, "你真漂亮")
    log_raw("05 干旱后正面救活", txt)
    for ln in keep_lines(txt):
        if any(k in ln for k in ("[FEED]", "[REACT] start", "[REACT] end", "[SAVE]")):
            print("   ", ln[:230])
    feed = re.search(r"\[FEED\].*", txt)
    note("干旱后救活: " + (feed.group(0)[:200] if feed else "无 FEED"))
    dev.drain(0.1)

    # ---------------- 06 光敏昼夜：变暗打盹 / 天亮唤醒 / Zzz 帧率 ----------------
    print("[6/10] 光敏昼夜睡眠与唤醒 ...", flush=True)
    r, _, _ = send_wait(dev, "reset", "[STATUS:RESET]", 2.0)
    log_raw("06a reset", r)
    txt, ms, pat = send_wait(dev, "sim light 0", ["[SLEEP] enter", "[CLI] busy"], 5.0)
    log_raw("06b 光敏变暗 → 睡眠", txt)
    for ln in keep_lines(txt):
        if any(k in ln for k in ("[SIM] light", "[SLEEP]", "[STATUS:")):
            print("   ", ln[:220])
    note("光敏变暗: " + (f"收到 [SLEEP] enter（等待 {ms}ms）" if pat == "[SLEEP] enter" else f"未进入睡眠 pat={pat}"))
    r, _, _ = send_wait(dev, "status", "[STATUS:CMD]", 1.5)
    log_raw("06c 睡眠中 status", r)
    for ln in keep_lines(r):
        if "[STATUS:CMD]" in ln:
            print("   ", ln[:230])
    note("睡眠状态行: " + next((ln.strip()[:220] for ln in r.splitlines() if "[STATUS:CMD]" in ln), "无"))
    txt, ms, pat = send_wait(dev, "sim light auto", ["[SLEEP] wake", "[CLI] busy"], 4.0)
    log_raw("06d 光敏恢复 → 唤醒", txt)
    for ln in keep_lines(txt):
        if any(k in ln for k in ("[SIM] light", "[SLEEP]")):
            print("   ", ln[:220])
    note("光敏恢复: " + (f"收到 [SLEEP] wake（等待 {ms}ms）" if pat == "[SLEEP] wake" else f"未唤醒 pat={pat}"))

    # ---------------- 07 轻摇花盆 ----------------
    print("[7/10] 轻摇花盆 ...", flush=True)
    txt, ms, pat = send_wait(dev, "sim shake", ["[STATUS:SHAKE]"], 1.5)
    log_raw("07 sim shake", txt)
    for ln in keep_lines(txt):
        if any(k in ln for k in ("[SHAKE]", "[STATUS:SHAKE]")):
            print("   ", ln[:230])
    sh = re.search(r"\[SHAKE\] forced=\d moodBonus=\d", txt)
    note("轻摇花盆: " + (sh.group(0) if sh else "无 [SHAKE] 输出"))

    # ---------------- 07b 体感交互：轻敲/双击/抚摸/翻转/举高/倾斜（sim 注入 + 真实传感器读数） ----------------
    print("[7b] 体感交互 ...", flush=True)
    txt, ms, pat = send_wait(dev, "accel", ["[ACCEL]"], 1.5)
    log_raw("07b accel", txt)
    for ln in keep_lines(txt, ("[ACCEL]",)):
        print("   ", ln[:200])
    note("加速度计读数: " + next((ln.strip()[:180] for ln in txt.splitlines() if "[ACCEL]" in ln), "无"))

    for cmd, pat, label in [
        ("sim tap", "[TAP] double=0", "轻敲"),
        ("sim dtap", "[TAP] double=1", "双击"),
        ("sim pet", "[PET] forced=1", "抚摸"),
        ("sim flip", "[FLIP] flipped=1", "倒立"),
        ("sim unflip", "[FLIP] flipped=0", "翻回"),
        ("sim lift", "[LIFT] weightless", "举高"),
    ]:
        txt, ms, pat2 = send_wait(dev, cmd, [pat], 2.0)
        log_raw(f"07b {cmd}", txt)
        got = next((ln.strip()[:160] for ln in txt.splitlines() if pat in ln), None)
        print(f"    {label}: {got or '未命中 ' + pat}", flush=True)
        note(f"体感-{label}: " + (got if got else f"未收到 {pat}"))
        dev.drain(0.2)
        time.sleep(1.2)

    # 落地（失重结束）由 loop 自动检测
    txt, ms, pat2 = send_wait(dev, "sim land", ["[LIFT] landed"], 2.0)
    log_raw("07b sim land", txt)
    got = next((ln.strip()[:160] for ln in txt.splitlines() if "[LIFT] landed" in ln), None)
    print(f"    落地: {got or '未命中'}", flush=True)
    note("体感-落地: " + (got if got else "未收到 [LIFT] landed"))

    # 倾斜摆动：强制 tilt=±1 各 1.3s，看是否稳定（不产生误判事件），再恢复自动
    for cmd in ("sim tilt 1", "sim tilt -1", "sim tilt auto"):
        dev.send(cmd)
        txt = dev.drain(1.3)
        log_raw(f"07b {cmd}", txt)
        for ln in keep_lines(txt, ("[SIM]", "[TAP]", "[PET]", "[FLIP]", "[LIFT]")):
            print("   ", ln[:160])
    dev.send("sim flipauto")
    dev.drain(0.3)

    # ---------------- 07c 角色整体倾斜 + 撞边框（冲量注入 + 持续倾斜两条路径） ----------------
    print("[7c] 角色整体倾斜 + 撞边框 ...", flush=True)
    bonk_hits = []
    for cmd, label in [("sim bonk 1", "冲量-右"), ("sim bonk -1", "冲量-左"),
                       ("sim hardshake", "用力摇晃"), ("sim tilt 1", "持续右倾"),
                       ("sim tilt -1", "持续左倾")]:
        txt, ms, _ = send_wait(dev, cmd, ["[BONK]"], 2.5)
        log_raw(f"07c {cmd}", txt)
        got = next((ln.strip()[:160] for ln in txt.splitlines() if "[BONK]" in ln), None)
        print(f"    {label}: {got or '未命中 [BONK]'}", flush=True)
        note(f"撞边框-{label}: " + (got if got else "未收到 [BONK]"))
        if got:
            bonk_hits.append(label)
        dev.send("sim tilt auto")
        dev.drain(0.3)
        time.sleep(1.0)
    note(f"撞边框命中 {len(bonk_hits)}/5: " + "、".join(bonk_hits))

    # 运动期间的合成耗时（旋转绘制会放大脏区，这里取一次状态行看 commit/fps）
    txt, ms, _ = send_wait(dev, "sim hardshake", ["[STATUS"], 1.2)
    log_raw("07c 运动期性能", txt)
    for ln in keep_lines(txt, ("[STATUS]",)):
        m = re.search(r"fps=([0-9.]+) commitUs=(\d+) composeUs=(\d+) sceneUs=(\d+) tiles=(\d+)", ln)
        if m:
            note(f"运动期性能: fps={m.group(1)} commitUs={m.group(2)} composeUs={m.group(3)} "
                 f"sceneUs={m.group(4)} tiles={m.group(5)}")
            break

    # ---------------- 08 声学闭环：listen + 扬声器播放 TTS 真棒（尝试至多 4 次并如实记录） ----------------
    print("[8/10] 声学闭环 listen + TTS 真棒 ...", flush=True)
    r, _, _ = send_wait(dev, "reset", "[STATUS:RESET]", 2.0)
    log_raw("08a reset", r)
    success = None
    attempts = []
    for i in range(1, 5):
        txt, t_feed, t_end, ok = acoustic_attempt(dev, str(TTS_ZB), f"真棒 attempt#{i}")
        kws = re.search(r"\[KWS\].*", txt)
        feedm = re.search(r"\[FEED\].*", txt)
        sent = re.search(r"\[SENT\].*", txt)
        line = f"attempt#{i}: " + (kws.group(0)[:200] if kws else "无 [KWS]")
        print("   ", line, flush=True)
        if feedm:
            print("    ", feedm.group(0)[:200], f"| t_feed={t_feed}ms t_end={t_end}ms", flush=True)
        attempts.append(line)
        if kws and "status=OK" in kws.group(0) and feedm:
            note(f"声学闭环成功(第{i}次): {kws.group(0)[:190]} | {feedm.group(0)[:150]} | t_feed={t_feed}ms t_end={t_end}ms")
            success = i
            break
        dev.drain(0.15)
        time.sleep(0.15)
    if not success:
        note("声学闭环未在 4 次尝试内命中词表: " + " || ".join(x[:120] for x in attempts))
    r, _, _ = send_wait(dev, "status", "[STATUS:CMD]", 1.5)
    log_raw("08b 声学测试后 status", r)
    for ln in keep_lines(r):
        if "[STATUS:CMD]" in ln:
            print("   ", ln[:230])

    # ---------------- 09 周期日志采样（FPS 等） ----------------
    print("[9/10] 收集周期状态日志 ...", flush=True)
    dev.drain(0.2)
    txt = dev.drain(11.0)
    log_raw("09 约 11s 串口采样（覆盖 IDLE 周期日志 [STATUS:PERIODIC]）", txt)
    per = re.findall(r"\[STATUS:PERIODIC\][^\n]*", txt)
    fps_vals = []
    for ln in per:
        m = re.search(r"fps=([0-9.]+)", ln)
        if m:
            fps_vals.append(float(m.group(1)))
        print("   ", ln[:200], flush=True)
    if fps_vals:
        cm = re.search(r"commitUs=(\d+)", per[-1])
        note(f"IDLE 周期日志采样 {len(fps_vals)} 条: fps min={min(fps_vals)} max={max(fps_vals)} last={fps_vals[-1]} commitUs={cm.group(1) if cm else '?'}")

    # ---------------- 10 选测：TAKE 个人模板（teach）后立即再听一次 ----------------
    print("[10/10] 最终复位并确认状态 ...", flush=True)
    dev.drain(0.1)
    dev.send("teach clear")
    dev.read_until("[TEACH] cleared", 1.0)
    dev.drain(0.1)
    r, _, _ = send_wait(dev, "reset", "[STATUS:RESET]", 2.0)
    log_raw("10a 最终 reset", r)
    note("最终状态: " + next((ln.strip()[:220] for ln in r.splitlines() if "[STATUS:RESET]" in ln), "无"))

    dev.close()
    boot_header = [
        "Wio Terminal 情绪喂养植物 · 真机验收日志",
        f"生成时间: {time.strftime('%Y-%m-%d %H:%M:%S')}",
        "=" * 60,
        "【验收摘要】",
    ] + SUMMARY + ["=" * 60]
    LOG_PATH.parent.mkdir(parents=True, exist_ok=True)
    LOG_PATH.write_text("\n".join(boot_header) + "\n" + "\n".join(RAW_LOG), encoding="utf-8")
    print(f"\n日志已写入 {LOG_PATH} (raw {len(''.join(RAW_LOG))} chars)", flush=True)


if __name__ == "__main__":
    try:
        main()
    except Exception as e:
        print("ERROR:", repr(e), flush=True)
        # 即便异常也把已抓到的日志落盘，便于排查
        try:
            LOG_PATH.write_text("\n".join(SUMMARY) + "\n" + "\n".join(RAW_LOG), encoding="utf-8")
        except Exception:
            pass
        sys.exit(1)