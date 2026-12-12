# -*- coding: utf-8 -*-
# 用 esptool 直接把 PLE1 模型写进 S3 的 model 分区（0x940000），比无线快且不会中途断
import os, subprocess, sys
ROOT = r'D:\esp32'
ESP = os.path.join(ROOT, '.pio-home', 'packages', 'tool-esptoolpy', 'esptool.py')
env = dict(os.environ)
env['PLATFORMIO_CORE_DIR'] = os.path.join(ROOT, '.pio-home')
env['TMP'] = env['TEMP'] = os.path.join(ROOT, '.tmp')
env['PYTHONIOENCODING'] = 'utf-8'
PORT = sys.argv[1] if len(sys.argv) > 1 else 'COM9'
SRC = sys.argv[2] if len(sys.argv) > 2 else os.path.join(ROOT, '.tmp', 'model_current.bin')
p = subprocess.run([sys.executable, ESP, '--port', PORT, '--baud', '921600',
                    'write_flash', '0x940000', SRC],
                   cwd=ROOT, env=env, capture_output=True, text=True, timeout=600)
tail = ((p.stdout or '') + (p.stderr or '')).strip().splitlines()
print('\n'.join(tail[-8:]))
print('exit', p.returncode)
