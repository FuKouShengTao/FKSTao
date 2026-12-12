#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
idle_vs_gen.py — 严格 A/B：空闲 vs 生成中，谁的 HTTP 失败率高

之前一直靠感觉判断"推理把网络拖死了"，但时间戳显示多数失败发生在生成结束后，
说明混进了这条烂 2.4G 链路本身的随机抖动。这里分三段各 30 秒严格统计：
  段1 空闲 → 段2 生成中（400 token，约 50 秒，只统计前 30 秒）→ 段3 空闲
每段独立记成功/失败，最后给失败率对比。

用法: python tools/idle_vs_gen.py [IP]
"""
import base64
import json
import os
import socket
import struct
import sys
import threading
import time
import urllib.request

try:
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception:
    pass

IP = sys.argv[1] if len(sys.argv) > 1 else '192.168.0.19'
SEG = 30          # 每段秒数
POLL = 1.0        # 轮询间隔


def probe(timeout=5):
    t0 = time.time()
    try:
        urllib.request.urlopen('http://%s/api/status' % IP, timeout=timeout).read()
        return True, time.time() - t0
    except Exception:
        return False, time.time() - t0


def run_segment(name, gen=False, secs=SEG):
    ok = fail = 0
    lat = []
    t0 = time.time()
    while time.time() - t0 < secs:
        good, dt = probe()
        lat.append(dt)
        ok += good
        fail += (not good)
        time.sleep(POLL)
    mx = max(lat) if lat else 0
    avg = sum(lat) / len(lat) if lat else 0
    print('  %-14s 成功 %2d  失败 %d   平均 %.2fs  最慢 %.2fs'
          % (name, ok, fail, avg, mx))
    return ok, fail


def ws_connect():
    s = socket.create_connection((IP, 80), timeout=10)
    k = base64.b64encode(os.urandom(16)).decode()
    s.sendall(('GET /ws HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
               'Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n' % (IP, k)).encode())
    b = b''
    while b'\r\n\r\n' not in b:
        c = s.recv(4096)
        if not c:
            raise ConnectionError('握手失败')
        b += c
    return s, b.split(b'\r\n\r\n', 1)[1]


def ws_send(s, o):
    p = json.dumps(o, ensure_ascii=False).encode()
    h = bytearray([0x81]); m = os.urandom(4); n = len(p)
    if n < 126: h.append(0x80 | n)
    elif n < 65536: h += bytes([0x80 | 126]) + struct.pack('>H', n)
    else: h += bytes([0x80 | 127]) + struct.pack('>Q', n)
    h += m
    s.sendall(bytes(h) + bytes(b ^ m[i % 4] for i, b in enumerate(p)))


print('== A/B：空闲 vs 生成中（每段 %d 秒，轮询 %.1fs）==' % (SEG, POLL))
r1 = run_segment('① 空闲')

print('\n  发起 400 token 生成…')
s, buf = ws_connect()
ws_send(s, {'t': 'llm_gen', 'text': '小猫', 'tokens': 400, 'token': 'esp32'})
time.sleep(0.5)
r2 = run_segment('② 生成中', gen=True)

print('\n  （等生成结束）')
t0 = time.time()
toks = 0
s.settimeout(0.5)
while time.time() - t0 < 60:
    try:
        c = s.recv(65536)
    except socket.timeout:
        continue
    except Exception:
        break
    if not c:
        break
    buf += c
    while len(buf) >= 2:
        ln = buf[1] & 0x7F; hdr = 2
        if ln == 126:
            if len(buf) < 4: break
            ln = struct.unpack('>H', buf[2:4])[0]; hdr = 4
        if len(buf) < hdr + ln: break
        d = buf[hdr:hdr + ln]; buf = buf[hdr + ln:]
        try:
            m = json.loads(d.decode('utf-8', 'replace'))
        except Exception:
            continue
        if m.get('t') == 'llm_tok':
            toks += 1
        elif m.get('t') == 'llm_end':
            print('  生成结束：%s tokens / %sms' % (m.get('toks'), m.get('ms')))
            break
    else:
        continue
    break
try:
    s.close()
except Exception:
    pass
time.sleep(3)

r3 = run_segment('③ 空闲（生成后）')

print('\n== 结论 ==')
print('  空闲段合计   失败 %d / %d' % (r1[1] + r3[1], r1[0] + r1[1] + r3[0] + r3[1]))
print('  生成段       失败 %d / %d' % (r2[1], r2[0] + r2[1]))
if r2[1] > (r1[1] + r3[1]):
    print('  ★ 生成期间失败率明显更高 → 推理确实在拖累网络')
else:
    print('  ✓ 生成期间与空闲无显著差别 → 那些超时是链路自身抖动，不是推理造成')
