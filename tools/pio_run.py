#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
pio_run.py — PlatformIO 编译/烧录的统一入口。

【为什么要有这个文件】
以前每次都是在命令行里内联一长串：
    $env:PLATFORMIO_CORE_DIR='D:\esp32\.pio-home'; $env:TMP='D:\esp32\.tmp'; ...
    python -m platformio run -e esp32s3 -t upload --upload-port COM9
结果这种带反斜杠+引号的 `$env:XXX='D:\...'` 赋值会在传输/解析途中被打散成
一个字符一行（实测把 `$env:PLATFORMIO_CORE_DIR=...` 变成 "e n v : P L A..."），
命令发出去就是残的 —— 表现就是"跑一半就停/没反应"。
把这些环境变量收敛进本脚本，调用方只需要发一条短命令、不含任何反斜杠路径。

用法：
    python tools\\pio_run.py <env> <action> [port]
       env    : esp32s3 | esp32dev
       action : build | upload | uploadfs | erase
       port   : 仅 upload/uploadfs/erase 需要，如 COM9
示例：
    python tools\\pio_run.py esp32s3 build
    python tools\\pio_run.py esp32s3 uploadfs COM9
"""
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

env = dict(os.environ)
env['PLATFORMIO_CORE_DIR'] = os.path.join(ROOT, '.pio-home')
env['TMP'] = os.path.join(ROOT, '.tmp')
env['TEMP'] = os.path.join(ROOT, '.tmp')
env['PYTHONUTF8'] = '1'
env['PYTHONIOENCODING'] = 'utf-8'
env['SKIP_BUMP'] = '1'          # 版本号由我们手动控制，别让脚本自动跳

if len(sys.argv) < 3:
    print(__doc__)
    sys.exit(2)

target_env = sys.argv[1]
action = sys.argv[2]
port = sys.argv[3] if len(sys.argv) > 3 else None

cmd = [sys.executable, '-m', 'platformio', 'run', '-e', target_env]
if action == 'build':
    pass
elif action == 'buildfs':
    cmd += ['-t', 'buildfs']
elif action in ('upload', 'uploadfs'):
    cmd += ['-t', action]
    if port:
        cmd += ['--upload-port', port]
elif action == 'erase':
    cmd += ['-t', 'erase']
    if port:
        cmd += ['--upload-port', port]
else:
    print('未知 action: %s' % action)
    sys.exit(2)

# 输出同时写日志文件：调用方的长命令可能被截断/超时，但子进程已启动，
# 结果只要落到 .tmp/pio_last.log 就不会丢，回头读文件即可。
logpath = os.path.join(ROOT, '.tmp', 'pio_last.log')
os.makedirs(os.path.dirname(logpath), exist_ok=True)
head = '[pio_run] %s %s %s\n' % (target_env, action, port or '')

with open(logpath, 'w', encoding='utf-8', errors='replace') as lf:
    lf.write(head)
    lf.flush()
    print(head.strip())
    p = subprocess.run(cmd, cwd=ROOT, env=env,
                       stdout=lf, stderr=subprocess.STDOUT)
    lf.write('\n[pio_run] exit=%d\n' % p.returncode)
    print('[pio_run] exit=%d (日志: %s)' % (p.returncode, logpath))

sys.exit(p.returncode)
