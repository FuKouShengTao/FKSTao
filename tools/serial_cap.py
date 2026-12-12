#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
serial_cap.py — 安全抓串口（不会把板子按进下载模式）

【踩过的坑】pyserial 打开端口时会默认拉低 DTR/RTS，而 ESP32 开发板的自动
复位电路正好把这两根线接到 EN / IO0 —— 结果就是"我只是看看日志"，板子却被
按进 DOWNLOAD 模式（现象：串口打着 `boot:0x0 (DOWNLOAD(USB/UART0))` /
`waiting for download`，之后网页怎么点都没反应，看起来像固件挂了）。

正确做法：打开后立刻把 DTR/RTS 置为不触发的电平（DTR=False 保持 IO0 高，
RTS=False 保持 EN 高），必要时用 RTS 低→高脉冲做一次正常复位。

用法:
  python tools/serial_cap.py                 # 抓 20 秒日志
  python tools/serial_cap.py 40              # 抓 40 秒
  python tools/serial_cap.py 10 --reset      # 先正常复位再抓
  python tools/serial_cap.py 10 --filter 状态灯,本地生成
"""
import sys
import time

import serial

try:
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception:
    pass

# 参数：端口(COM*)和时长(数字)都可选，顺序随意。
# 【修过的坑】以前 PORT 写死 'COM9'、argv[1] 一律当时长，于是
# `serial_cap.py COM7 20` 实际读的还是 COM9 —— 双设备时两台输出一模一样，
# 会让人误判成'两台跑同一个固件'。
PORT = 'COM9'
DUR = 20.0
for _a in sys.argv[1:]:
    if _a.upper().startswith('COM'):
        PORT = _a.upper()
    elif _a.replace('.', '', 1).isdigit():
        DUR = float(_a)
DO_RESET = '--reset' in sys.argv
KW = []
if '--filter' in sys.argv:
    KW = sys.argv[sys.argv.index('--filter') + 1].split(',')


def main():
    s = serial.Serial(PORT, 115200, timeout=0.4)
    # 关键：不要触发自动复位电路
    try:
        s.setDTR(False)   # IO0 保持高 → 正常启动
        s.setRTS(False)   # EN 保持高 → 不复位
    except Exception:
        pass

    if DO_RESET:
        # 正常复位（不是下载模式）：RTS 拉低再松开
        s.setRTS(True); time.sleep(0.12); s.setRTS(False)
        time.sleep(0.1)
        s.reset_input_buffer()

    t0 = time.time()
    buf = bytearray()
    while time.time() - t0 < DUR:
        buf += s.read(8192)
    s.close()

    txt = bytes(buf).decode('utf-8', 'replace')
    lines = [l.strip() for l in txt.splitlines() if l.strip()]
    if KW:
        lines = [l for l in lines if any(k in l for k in KW)]
    print('=== 抓到 %d 字符 / %d 行 ===' % (len(txt), len(lines)))
    for l in lines[-40:]:
        print(l[:160])

    if 'waiting for download' in txt or 'DOWNLOAD' in txt:
        print('\n⚠ 板子处于下载模式！用 --reset 或重插 USB 让它跑起来')


if __name__ == '__main__':
    main()
