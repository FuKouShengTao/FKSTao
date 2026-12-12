#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
diag.py — 烧录后自诊断：flash 容量/分区表/otadata/运行槽 是否自洽

用法: python tools/diag.py COM9
"""
import os, struct, subprocess, sys, tempfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), 'pylibs'))
try:
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception:
    pass

PIO = os.environ.get('PLATFORMIO_CORE_DIR', os.path.expanduser('~/.platformio'))
ESPTOOL = os.path.join(PIO, 'packages', 'tool-esptoolpy', 'esptool.py')
PORT = sys.argv[1] if len(sys.argv) > 1 else 'COM9'


def read(addr, n, tries=3):
    """esptool 4.5.1: read_flash <addr> <size> <filename>"""
    tmp = os.path.join(tempfile.gettempdir(), 'esp_read_%d.bin' % addr)
    for t in range(tries):
        if os.path.exists(tmp): os.remove(tmp)
        r = subprocess.run([sys.executable, ESPTOOL, '--chip', 'esp32', '--port', PORT,
                            '--baud', '460800', '--before', 'default_reset', '--after', 'no_reset',
                            'read_flash', hex(addr), str(n), tmp],
                           capture_output=True, text=True)
        if os.path.exists(tmp) and os.path.getsize(tmp) == n:
            with open(tmp, 'rb') as f:
                return f.read()
        msg = (r.stderr or r.stdout or '').strip().splitlines()
        if t == tries - 1:
            print(f"  读 0x{addr:x} 失败: {msg[-1] if msg else ''}")
    return None


print('== flash ID / 容量 ==')
r = subprocess.run([sys.executable, ESPTOOL, '--chip', 'esp32', '--port', PORT,
                    '--baud', '115200', 'flash_id'], capture_output=True, text=True)
print('\n'.join(l for l in (r.stdout + r.stderr).splitlines()
                if 'flash' in l.lower() or 'Chip' in l or 'Detected' in l))

print('\n== 分区表 (0x8000, 读 4096B) ==')
pt = read(0x8000, 4096)
if not pt:
    sys.exit('读不到分区表')
seen = []
for off in range(0, 4096 - 32, 32):
    e = pt[off:off + 32]
    if e[0] not in (0xAA, 0xAB, 0x01): continue
    if e[1] == 0xFF: continue
    typ, sub = e[1], e[2]
    start, size = struct.unpack('<II', e[3:11])
    label = e[11:27].split(b'\0')[0].decode('ascii', 'replace')
    seen.append((label, typ, sub, start, size))
    tn = {0: 'app', 1: 'data', 0xFF: 'empty'}.get(typ, hex(typ))
    print(f'  {label:9s} {tn:5s} sub={sub:<3d} off=0x{start:06x} size=0x{size:06x} ({size//1024}KB)')
tot = max(s + z for _, _, _, s, z in seen) if seen else 0
print(f'  分区表覆盖到 0x{tot:x} ({tot//1024//1024}MB)')

print('\n== otadata (0xd000) ==')
od = read(0xd000, 32)
if od:
    seq = [struct.unpack('<II', od[i:i + 8]) for i in (0, 8)]
    for i, (sq, crc) in enumerate(seq):
        print(f'  slot{i}: sequence={sq}')
    valid = [sq for sq, crc in seq if sq not in (0xFFFFFFFF, 0)]
    cur = max(valid) if valid else None
    print('  当前运行槽（按 sequence 最大值）:',
          {0: 'ota_0', 1: 'ota_1'}.get((cur or 1) % 2, '?'), f'seq={cur}')
    if all(sq in (0xFFFFFFFF, 0) for sq, _ in seq):
        print('  otadata 为空 → 从 factory/ota_0 启动（正常）')

print('\n== app 头 (0x10000) 校验 ==')
ah = read(0x10000, 32)
if ah:
    magic = ah[0]
    seg = ah[1]
    entry = struct.unpack('<I', ah[4:8])[0]
    print(f'  magic=0x{magic:02x} (期望 0xE9)  segments={seg}  entry=0x{entry:08x}')
    print('  结论:', 'app 镜像头有效' if magic == 0xE9 else '!! app 头无效，bootloader 会立刻复位')

print('\n== 固件里编译进去的分区表是否一致 ==')
local = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..',
                     '.pio', 'build', 'esp32dev', 'partitions.bin')
if os.path.exists(local):
    lb = open(local, 'rb').read(4096)
    same = lb[:len(pt)] == pt[:len(lb)]
    print(f'  本地 partitions.bin 与 flash 内容 {"一致" if lb == pt else "不同（可能未重烧）"}')
else:
    print('  没找到 .pio/build/esp32dev/partitions.bin（先 pio run）')
