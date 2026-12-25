#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
serial_capture.py —— Wio Terminal 串口抓取 + 指令注入 / 声学测试小工具
=====================================================================
用途：
  · 打开 Wio Terminal 的 USB 串口（默认自动找 /dev/cu.usbmodem*，115200 8N1），
    把设备日志按 "本地时间 + 相对秒" 写入文件，同时打印到终端。
  · 按顺序执行动作脚本，用于验收测试：
      wait:<秒>          等待（期间持续收日志）
      send:<文本>        发送一行串口命令（自动补 '\\n'）
      play:<wav路径>     用 macOS afplay 播放一段音频（后台播放，不阻塞收日志）
      listen:<wav路径>   发送 listen 命令 → 0.25s 后播放 wav（对着板载麦克风说）→ 等识别结束
      reboot             发送 reboot 软复位 → 关串口 → 等待 USB 重新枚举 → 继续收启动日志
  · 动作可以用多条 --do 传入，也可以写进 --script 文件（每行一个动作，# 开头是注释），
    或用分号分隔的一行字符串。

例子：
  python tools/serial_capture.py --out logs/boot.log --do wait:3 --do send:status
  python tools/serial_capture.py --out logs/voice_pos.log \
      --do send:listen --do wait:0.25 --do play:build/tts_cache/Tingting_180_真棒.wav --do wait:3.5
  python tools/serial_capture.py --out logs/reboot.log --do send:save --do wait:0.4 --do reboot --do wait:3
"""
import argparse
import datetime
import glob
import os
import re
import subprocess
import sys
import time

try:
    import serial
except ImportError:
    print("缺少 pyserial：请用项目 venv 运行（.venv/bin/python tools/serial_capture.py ...）", file=sys.stderr)
    sys.exit(2)

PORT_GLOBS = ["/dev/cu.usbmodem*", "/dev/tty.usbmodem*"]


def find_port(preferred=None):
    """返回可用串口：优先 --port 指定值，其次自动搜索 usbmodem。"""
    if preferred and preferred != "auto":
        return preferred if os.path.exists(preferred) else None
    for pat in PORT_GLOBS:
        ports = sorted(glob.glob(pat))
        if ports:
            return ports[0]
    return None


class Capture:
    def __init__(self, port, baud, out_path, listen_wait=3.8):
        self.port_hint = port
        self.baud = baud
        self.out_path = out_path
        self.listen_wait = listen_wait
        self.ser = None
        self.port = None
        self.t0 = time.time()
        self.rxbuf = b""
        self.audio_proc = None
        self.out_fp = None

    # ---------- 日志输出 ----------
    def _emit(self, line):
        """给一行设备日志加上时间戳，写到终端与文件。"""
        elapsed = time.time() - self.t0
        stamp = datetime.datetime.now().strftime("%H:%M:%S.%f")[:-3]
        text = f"[{stamp} +{elapsed:7.3f}s] {line}"
        print(text, flush=True)
        if self.out_fp:
            self.out_fp.write(text + "\n")
            self.out_fp.flush()

    # ---------- 串口开关 ----------
    def open(self):
        """打开串口并拉高 DTR（SAMD USB CDC 需要 DTR 才输出日志）。"""
        port = find_port(self.port_hint)
        if not port:
            return False
        try:
            ser = serial.Serial(port, self.baud, timeout=0.05)
            ser.dtr = True
            ser.reset_input_buffer()
        except (serial.SerialException, OSError):
            return False
        self.ser = ser
        self.port = port
        self.rxbuf = b""
        self._emit(f"=== 已打开串口 {port} @ {self.baud} ===")
        return True

    def close(self):
        if self.ser:
            try:
                self.ser.close()
            except Exception:
                pass
            self.ser = None

    def reconnect(self, timeout=12.0):
        """等待设备复位后 USB 重新枚举并打开串口。"""
        self.close()
        t_end = time.time() + timeout
        while time.time() < t_end:
            if self.open():
                return True
            time.sleep(0.15)
        self._emit("=== 重连超时：未找到 usbmodem 串口 ===")
        return False

    def pump(self, seconds):
        """在 seconds 秒内持续读取串口并按行输出（处理半行缓存）。"""
        t_end = time.time() + max(0.0, seconds)
        while True:
            remain = t_end - time.time()
            if remain <= 0:
                break
            if not self.ser:
                time.sleep(min(remain, 0.05))
                continue
            try:
                chunk = self.ser.read(self.ser.in_waiting or 1)
            except (serial.SerialException, OSError):
                # 设备复位时 USB 会短暂掉线，由 reboot 动作显式重连
                time.sleep(min(remain, 0.05))
                continue
            if not chunk:
                continue
            self.rxbuf += chunk
            while b"\n" in self.rxbuf:
                raw, self.rxbuf = self.rxbuf.split(b"\n", 1)
                line = raw.rstrip(b"\r").decode("utf-8", errors="replace")
                if line:
                    self._emit(line)

    def send(self, text):
        """发送一行命令（带换行）。"""
        if not self.ser:
            self._emit(f"!!! 串口未打开，丢弃命令: {text}")
            return
        self._emit(f">>> {text}")
        try:
            self.ser.write((text + "\n").encode("utf-8"))
            self.ser.flush()
        except (serial.SerialException, OSError) as exc:
            self._emit(f"!!! 发送失败: {exc}")

    def play_wav(self, wav):
        """用 afplay 后台播放 wav（声学测试时让 Mac 扬声器对着 Wio 麦克风）。"""
        if not os.path.exists(wav):
            self._emit(f"!!! 找不到音频文件: {wav}")
            return
        self._emit(f"AUDIO {os.path.basename(wav)}")
        try:
            self.audio_proc = subprocess.Popen(["afplay", wav],
                                               stdout=subprocess.DEVNULL,
                                               stderr=subprocess.DEVNULL)
        except OSError as exc:
            self._emit(f"!!! afplay 启动失败: {exc}")

    def stop_audio(self):
        if self.audio_proc and self.audio_proc.poll() is None:
            try:
                self.audio_proc.terminate()
            except Exception:
                pass
        self.audio_proc = None

    # ---------- 动作执行 ----------
    def run_action(self, action):
        action = action.strip()
        if not action or action.startswith("#"):
            return
        if action == "reboot":
            self.send("reboot")
            self.pump(0.5)
            self._emit("=== 等待设备复位并重新枚举 USB ===")
            # 给板子 0.4s 真正复位，再反复尝试打开串口
            self.close()
            time.sleep(0.4)
            self.reconnect(12.0)
        elif action.startswith("send:"):
            self.send(action[5:])
        elif action.startswith("wait:"):
            self.pump(float(action[5:]))
        elif action.startswith("play:"):
            self.play_wav(action[5:])
        elif action.startswith("listen:"):
            # 与真人按 A 键一致的代码路径：先进入聆听，再把音频播给板载麦克风
            wav = action[7:]
            self.send("listen")
            self.pump(0.20)
            self.play_wav(wav)
            self.pump(self.listen_wait)
            self.stop_audio()
        else:
            self._emit(f"!!! 未知动作，已跳过: {action}")


def load_actions(args):
    """合并 --do 与 --script / --script-text（分号分隔）中的动作。"""
    actions = []
    if args.script:
        with open(args.script, "r", encoding="utf-8") as fp:
            for line in fp:
                line = line.strip()
                if line and not line.startswith("#"):
                    actions.append(line)
    if args.script_text:
        actions.extend([s.strip() for s in args.script_text.split(";") if s.strip()])
    actions.extend(args.do or [])
    return actions


def main():
    ap = argparse.ArgumentParser(description="Wio Terminal 串口日志抓取与测试动作执行")
    ap.add_argument("--port", default="auto", help="串口设备，auto 自动找 /dev/cu.usbmodem*")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--out", default="", help="日志输出文件路径")
    ap.add_argument("--do", action="append", default=[], help="动作，可重复：wait:2 / send:status / play:x.wav / listen:x.wav / reboot")
    ap.add_argument("--script", default="", help="动作脚本文件（每行一个动作）")
    ap.add_argument("--script-text", default="", help="分号分隔的一行动作脚本")
    ap.add_argument("--listen-wait", type=float, default=3.8, help="listen 动作播放后等待识别完成的秒数")
    ap.add_argument("--tail", type=float, default=0.8, help="所有动作结束后继续收日志的秒数")
    args = ap.parse_args()

    actions = load_actions(args)
    out_dir = os.path.dirname(os.path.abspath(args.out)) if args.out else None
    if out_dir:
        os.makedirs(out_dir, exist_ok=True)
    cap = Capture(args.port, args.baud, args.out, listen_wait=args.listen_wait)
    if args.out:
        cap.out_fp = open(args.out, "w", encoding="utf-8")
    try:
        if not cap.open():
            print("找不到 Wio Terminal 串口（/dev/cu.usbmodem*）。请检查 USB 连接后重试。", file=sys.stderr)
            return 1
        # 刚打开时先收 0.2s 残留缓冲，再按动作执行
        cap.pump(0.2)
        for act in actions:
            cap.run_action(act)
        cap.pump(args.tail)
    finally:
        cap.stop_audio()
        cap.close()
        if cap.out_fp:
            cap.out_fp.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())