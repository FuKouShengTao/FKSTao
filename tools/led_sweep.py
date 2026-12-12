#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
led_sweep.py — 找出开发板上那几颗普通 LED 接在哪些 GPIO

做法：一次只把一个「安全输出脚」拉高 2.5 秒再拉低，全程用控制台的 gpio 指令
（固件里已经做了保留脚拦截，flash/PSRAM/USB/UART 的脚会被拒绝，扫不到它们）。
你盯着板子看：哪一颗亮起来，就对应终端里正在打印的那个 GPIO。

用法：
    python tools/led_sweep.py 192.168.0.19            # 扫全部候选脚
    python tools/led_sweep.py 192.168.0.19 --only 38,47,48
    python tools/led_sweep.py 192.168.0.19 --list     # 只打印候选脚，不动硬件

扫完后把「亮的那几个脚号」记下来，填进 src/config.h 的 CFG_USER_LED_PINS，
开机自检和设备页就会用它们。
"""
import json
import sys
import time
import urllib.request

try:
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception:
    pass

IP = sys.argv[1] if len(sys.argv) > 1 else '192.168.0.19'
TOKEN = 'esp32'

# 与 src/config.h 里 S3 的 GPIO_SAFE_OUTPUT 对齐，再去掉板载 RGB（48）
S3_CANDIDATES = [1, 2, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18,
                 21, 38, 39, 40, 41, 42, 47]
HOLD = 2.5     # 每个脚亮多久（秒）
GAP  = 0.8     # 两次之间的间隔（留时间看清、也让线路放电）


def cmd(obj, timeout=15):
    req = urllib.request.Request('http://%s/api/cmd' % IP,
                                 data=json.dumps(obj).encode(),
                                 headers={'Content-Type': 'application/json'})
    return json.load(urllib.request.urlopen(req, timeout=timeout))


def drive(pin, level):
    return cmd({'t': 'gpio', 'pin': pin, 'level': level, 'token': TOKEN})


def main():
    args = sys.argv[2:]

    pins = S3_CANDIDATES
    if '--only' in args:
        pins = [int(x) for x in args[args.index('--only') + 1].split(',')]

    if '--list' in args:
        print('候选脚（共 %d 个）：%s' % (len(pins), ' '.join(map(str, pins))))
        print('板载 RGB 不在此列（固定在 GPIO48，已能点亮）')
        return 0

    print('== 逐个点亮，一次一个，每个 %.1f 秒 ==' % HOLD)
    print('   看板子：哪颗 LED 亮起来，就是终端里正在显示的那个 GPIO')
    print('   想跳过/提前结束：Ctrl+C（收尾会把扫过的脚全部拉低）\n')

    hits = {}
    tried = []
    try:
        for i, p in enumerate(pins, 1):
            print('[%2d/%2d] 现在点亮 GPIO%-2d …' % (i, len(pins), p), end='', flush=True)
            tried.append(p)
            t0 = time.time()
            try:
                r = drive(p, 1)
                if r.get('t') != 'ack':
                    print(' 跳过（%s）' % (r.get('msg') or r.get('t')))
                    continue
            except Exception as e:
                print(' 失败（%s）' % e)
                continue
            time.sleep(HOLD)
            drive(p, 0)
            print(' 灭   （%.1f 秒）' % (time.time() - t0))
            time.sleep(GAP)
    except KeyboardInterrupt:
        print('\n中断，正在把所有脚拉低…')
    finally:
        for p in tried:
            try:
                drive(p, 0)
            except Exception:
                pass

    print('\n扫描结束。把你看到亮起的脚号告诉我（例如 38 47 48），')
    print('我写进 src/config.h 的 CFG_USER_LED_PINS，然后做开机自检 + 设备页开关。')
    return 0


if __name__ == '__main__':
    sys.exit(main())
