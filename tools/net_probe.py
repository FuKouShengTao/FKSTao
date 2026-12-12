#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""net_probe.py — 从 PC 探测板子 HTTP/WS 是否可达，定位「网页全用不了」"""
import json, socket, subprocess, sys, urllib.request

try: sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception: pass

IP = sys.argv[1] if len(sys.argv) > 1 else '192.168.4.1'

print('== 1) 本机网卡与到 %s 的源地址 ==' % IP)
out = subprocess.run(['ipconfig'], capture_output=True, text=True, errors='replace').stdout
for blk in out.split('\n\n'):
    if 'IPv4' in blk or 'Wireless' in blk or 'WLAN' in blk:
        keep = [l.strip() for l in blk.splitlines()
                if l.strip() and ('IPv4' in l or '适配器' in l or 'adapter' in l.lower()
                                  or 'Media State' in l)]
        for k in keep[:4]:
            print('   ', k)

try:
    s = socket.socket(); s.settimeout(3)
    s.connect((IP, 80)); print('    源地址 =', s.getsockname()[0]); s.close()
except Exception as e:
    print('    无路由到 %s: %s' % (IP, repr(e)[:90]))

print('\n== 2) TCP 80 ==')
try:
    s = socket.create_connection((IP, 80), timeout=6); print('    可连'); s.close()
except Exception as e:
    print('    失败:', repr(e)[:140])

print('\n== 3) HTTP 接口 ==')
for path in ('/api/status', '/', '/app.js'):
    try:
        r = urllib.request.urlopen('http://' + IP + path, timeout=8)
        body = r.read()
        print('    %-14s -> %s  %d B  %s' % (path, r.status, len(body), body[:60]))
    except Exception as e:
        print('    %-14s -> FAIL %s' % (path, repr(e)[:120]))

print('\n== 4) WebSocket 握手（这是控制台功能的关键）==')
try:
    import base64, hashlib, os
    s = socket.create_connection((IP, 80), timeout=8)
    key = base64.b64encode(os.urandom(16)).decode()
    s.sendall(('GET /ws HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
               'Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n' % (IP, key)).encode())
    resp = s.recv(2048).decode('latin1')
    first = resp.split('\r\n')[0]
    print('    握手响应行:', first)
    if '101' in first:
        print('    ✓ WS 可达；网页功能不工作的原因在浏览器侧（见 README 排查节）')
    else:
        print('    ✗ WS 握手失败:\n', resp[:400])
    s.close()
except Exception as e:
    print('    ✗ WS 连接失败:', repr(e)[:160])
