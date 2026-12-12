#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
flash_llm_test.py — 把 PLE TinyLM 测试固件烧到 ESP32-S3 N16R8（COM9）

写四个区域（都来自 idf-test 构建产物 + model.bin）：
  0x0       bootloader.bin      （Arduino 引导区，与芙桃同款同位）
  0x8000    partitions.bin      （idf-test 分区表：factory 2MB + model 14.9MB）
  0x10000   firmware.bin        （测试固件本体，~290KB）
  0x210000  model.bin           （合成自检模型 275KB，或将来真实模型）

损伤范围（芙桃恢复成本低的原因）：
  - 只写上面四个区域。芙桃的 app1（0x310000+）、LittleFS（0x610000+ 网页）、
    NVS（0x9000，云端 Key / WiFi）统统不碰 —— 模型 275KB 远够不到 0x310000。
  - 分区表换成测试布局后 otadata 失效自动回落 factory，不用手动清。
恢复芙桃（USB，一条命令 + 串口重启）：
  python -m platformio run -e esp32s3 -t upload --upload-port COM9
  （bootloader/分区表/app0 全部还原，spiffs 内容原封不动）
将来要跑真实模型：训练导出 model.bin 后重烧 0x210000 即可，其余不用动。

用法: python tools\flash_llm_test.py [--port COM9] [--monitor]
"""
import os
import subprocess
import sys
import time

try:
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception:
    pass

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, 'idf-test', '.pio', 'build', 's3llm')
ESPTOOL = os.path.join(ROOT, '.pio-home', 'packages', 'tool-esptoolpy', 'esptool.py')

IMAGES = [
    ('0x0',      os.path.join(BUILD, 'bootloader.bin'), '引导区'),
    ('0x8000',   os.path.join(BUILD, 'partitions.bin'), '分区表'),
    ('0x10000',  os.path.join(BUILD, 'firmware.bin'),   '测试固件'),
    ('0x210000', os.path.join(ROOT, 'idf-test', 'model.bin'), '自检模型'),
]


def main():
    port = 'COM9'
    monitor = False
    if '--port' in sys.argv:
        port = sys.argv[sys.argv.index('--port') + 1]
    monitor = '--monitor' in sys.argv

    for off, path, label in IMAGES:
        if not os.path.isfile(path):
            raise SystemExit('缺 %s: %s —— 先 python -m platformio run -d idf-test' % (label, path))

    args = [sys.executable, ESPTOOL, '--port', port, '-b', '921600', '--chip', 'esp32s3',
            'write_flash']
    for off, path, label in IMAGES:
        args += [off, path]

    print('== 烧录 PLE TinyLM 测试固件到 %s ==' % port)
    for off, path, label in IMAGES:
        print('  %-8s %-10s %s' % (off, label, os.path.basename(path)))
    r = subprocess.run(args, capture_output=True, text=True, timeout=300)
    tail = '\n'.join((r.stdout + r.stderr).splitlines()[-8:])
    print(tail)
    if r.returncode != 0:
        raise SystemExit('烧录失败（exit %d）' % r.returncode)

    print('\n== 复位并抓 90 秒串口输出（115200）==')
    s_args = [sys.executable, ESPTOOL, '--port', port, 'run']
    subprocess.run(s_args, capture_output=True, text=True, timeout=60)

    import serial
    s = serial.Serial(port, 115200, timeout=0.5)
    t0 = time.time()
    buf = bytearray()
    while time.time() - t0 < 90:
        buf += s.read(8192)
        txt = bytes(buf).decode('utf-8', 'replace')
        if 'throughput' in txt:      # 生成结束的标志
            time.sleep(1.0)
            buf += s.read(8192)
            break
    s.close()

    txt = bytes(buf).decode('utf-8', 'replace')
    keys = ('PSRAM', 'psram', 'PLE', 'ple_llm', 'model:', 'head staged', 'Prompt',
            'throughput', 'bad model', 'abort', 'Guru', 'rst:')
    for ln in txt.splitlines():
        if any(k in ln for k in keys):
            print('  ' + ln.strip()[:160])

    ok = 'throughput' in txt
    print('\n结论: %s' % ('✓ 推理流水线跑通（有 throughput 统计）' if ok
                          else '✗ 未跑到生成阶段，看上面的串口输出定位'))


if __name__ == '__main__':
    main()
