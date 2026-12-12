#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
monitor.py — 串口抓 log（只拉 EN 复位，IO0 保持高，绝不清空缓冲）

上一版 bug：复位后才 reset_input_buffer()，把 boot banner 全丢了，
看起来像「板子哑了」。ESP32 的 app 只在启动时打一轮日志，之后静默。

用法:
    python tools/monitor.py --port COM9 --time 12
    python tools/monitor.py --port COM9 --no-reset --time 5
    python tools/monitor.py --port COM9 --send "help"      # 复位 3s 后写一行
"""
import argparse, os, sys, time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), 'pylibs'))
try:
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception:
    pass
import serial
from serial.tools import list_ports


def pulse_en(p):
    """
    标准 ESP32 自动下载电路（两只 NPN 反相）：
      pyserial 的 dtr=True  = 线路激活 = 三极管导通 = IO0 被拉到 LOW
      pyserial 的 rts=True  = 线路激活 = EN 被拉到 LOW
    所以「跑 flash 里的 app」必须是 IO0=HIGH，即 dtr=False。

    照抄 esptool 的 RST_TO_RUN 时序：
      dtr=False(IO0 高) → rts=True(EN 低，复位) → 停一下 → rts=False(EN 高，开始 boot)
    上一版写 dtr=True，等于把 IO0 按住不放 → 芯片停在下载模式 →
    boot ROM 一个字节都不发，看起来像「板子哑了」。
    """
    p.dtr = False
    p.rts = True
    time.sleep(0.08)
    p.rts = False
    time.sleep(0.02)
    p.dtr = False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--port', default=None)
    ap.add_argument('--baud', type=int, default=115200)
    ap.add_argument('--time', type=float, default=10.0)
    ap.add_argument('--reset', dest='reset', action='store_true', default=True)
    ap.add_argument('--no-reset', dest='reset', action='store_false')
    ap.add_argument('--send', default=None)
    a = ap.parse_args()

    port = a.port
    if not port:
        cand = [p.device for p in list_ports.comports()]
        if not cand:
            print("没有串口设备"); return 1
        port = cand[0]
        print(f"自动选用 {port}（候选 {cand}）")

    # 先打开并立刻把控制线摆到「运行」态，避免 open 时的默认 DTR/RTS 把芯片带进下载模式
    p = serial.Serial()
    p.port = port
    p.baudrate = a.baud
    p.timeout = 0.2
    p.dtr = True
    p.rts = False
    p.open()
    time.sleep(0.05)
    if a.reset:
        pulse_en(p)

    buf = bytearray()
    t0 = time.time()
    sent = False
    while time.time() - t0 < a.time:
        n = p.in_waiting
        if n:
            buf += p.read(n)
        else:
            time.sleep(0.02)
        if a.send and not sent and time.time() - t0 > max(3.0, a.time * 0.4):
            p.write((a.send + '\n').encode('utf-8'))
            sent = True
    p.close()

    txt = buf.decode('utf-8', 'replace')
    print(txt if txt.strip() else '(没有任何输出 —— 板子静默：可能在下载模式或根本没跑起来)')
    print(f"\n[monitor] {a.time:.0f}s 内收到 {len(buf)} 字节")
    # 常见哑板特征
    if buf and b'ets Jul' in buf and b'rst:' in buf:
        import re
        for m in re.finditer(r'rst:0x([0-9a-fA-F]+) \((\w+)', buf.decode('latin1')):
            pass
        codes = set(re.findall(r'rst:0x\w+ \((\w+)', txt))
        print(f"[monitor] 复位原因集合: {codes}；boot 次数 ≈ {txt.count('ets Jul')}")
        if txt.count('ets Jul') > 3:
            print("[monitor] !! 反复复位 —— 固件在启动极早期就挂了（多半是分区/镜像或 app 崩溃）")
    return 0


if __name__ == '__main__':
    sys.exit(main())
