#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
gen_gz.py — 为 data/ 里的前端资源生成 .gz 副本（PlatformIO pre 脚本）

为什么需要：
  ESPAsyncWebServer 的 serveStatic() 在客户端支持 gzip 时**优先发送 <file>.gz**
  （串口里 'open(): /littlefs/app.js.gz does not exist' 就是它在找）。
  没有 .gz 就只能推原文：app.js 103KB，在这条实测 2~4 KB/s 的 2.4G 链路上要 10 秒
  以上、还常被截断 —— 表现就是网页"连接中…"卡住（前端 : State undefined）。
  压缩后 35KB，直接快 3 倍。

  踩过的坑（必须自动化）：改了 data/*.js 却忘了重新生成 .gz，设备会一直发**旧的**
  压缩内容 —— 页面表现像改动没生效。所以挂进 extra_scripts 的 pre，每次构建都刷新。

用法（手动）: python tools\gen_gz.py
"""
import gzip
import os
import sys

try:
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception:
    pass

# 作为 extra_scripts 的 pre 脚本运行时，SCons 用 exec() 加载本文件，
# __file__ 并不存在（踩过：'File "gen_gz.py", line 27' 直接构建失败）。
# 走 PlatformIO 注入的 env 取项目目录；独立运行时再退回 __file__。
try:
    Import("env")                     # noqa: F821  （SCons 注入）
    PROJ = env.subst("$PROJECT_DIR")  # noqa: F821
except Exception:
    PROJ = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DATA = os.path.join(PROJ, 'data')
# 只压文本类资源；.ain 模型已经是紧凑二进制，压了没收益还白占空间
EXT = ('.js', '.html', '.css', '.json', '.svg')

made = 0
for root, _dirs, files in os.walk(DATA):
    for name in files:
        if name.endswith('.gz') or not name.endswith(EXT):
            continue
        src = os.path.join(root, name)
        dst = src + '.gz'
        raw = open(src, 'rb').read()
        # 已经是最新（.gz 比源文件新）就跳过，避免每次构建都重写
        if os.path.exists(dst) and os.path.getmtime(dst) >= os.path.getmtime(src):
            continue
        with open(dst, 'wb') as f:
            # mtime=0：同样输入 → 同样字节，构建可复现
            with gzip.GzipFile(filename='', mode='wb', fileobj=f, compresslevel=9, mtime=0) as g:
                g.write(raw)
        print('[gen_gz] %-20s %7d -> %6d B' % (name, len(raw), os.path.getsize(dst)))
        made += 1
if made == 0:
    print('[gen_gz] 前端 .gz 已是最新，跳过')
