#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
story_soak.py — 长生成过程中的稳定性诊断

现象：本地推理跑着跑着设备就"断了"。这个脚本在生成期间持续探测：
  · /api/status 是否还能响应（HTTP 层）
  · 设备 uptime / reset 计数（判断是不是重启了）
  · 堆内存变化（内部堆 + PSRAM）
  · WS 是否还活着（收 llm_tok）
一次跑完把"断"的那一瞬间的现场打出来。

用法: python tools/story_soak.py [IP] [token数]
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
NTOK = int(sys.argv[2]) if len(sys.argv) > 2 else 300


def http_status(timeout=6):
    t0 = time.time()
    try:
        d = json.load(urllib.request.urlopen('http://%s/api/status' % IP, timeout=timeout))
        return d, time.time() - t0
    except Exception as e:
        return None, time.time() - t0


def ws_connect():
    s = socket.create_connection((IP, 80), timeout=10)
    key = base64.b64encode(os.urandom(16)).decode()
    s.sendall(('GET /ws HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
               'Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n' % (IP, key)).encode())
    buf = b''
    while b'\r\n\r\n' not in buf:
        c = s.recv(4096)
        if not c:
            raise ConnectionError('握手失败')
        buf += c
    return s, buf.split(b'\r\n\r\n', 1)[1]


def send_ws(s, obj):
    p = json.dumps(obj, ensure_ascii=False).encode()
    hdr = bytearray([0x81]); mask = os.urandom(4); n = len(p)
    if n < 126: hdr.append(0x80 | n)
    elif n < 65536: hdr += bytes([0x80 | 126]) + struct.pack('>H', n)
    else: hdr += bytes([0x80 | 127]) + struct.pack('>Q', n)
    hdr += mask
    s.sendall(bytes(hdr) + bytes(b ^ mask[i % 4] for i, b in enumerate(p)))


stop = False
http_log = []


T_GEN = [0.0]        # 生成开始时刻（poller 里换算相对时间）


def poller():
    while not stop:
        t0 = time.time()
        d, dt = http_status()
        rel = t0 - T_GEN[0] if T_GEN[0] else 0
        if d is None:
            http_log.append(('FAIL', rel, dt))
            print('   [HTTP] ✗ 无响应（%.1fs）  生成后 +%.1fs' % (dt, rel), flush=True)
        else:
            http_log.append(('OK', rel, d.get('up'), d.get('reset'),
                             d.get('heap'), d.get('clients')))
        time.sleep(1.5)


print('== 起始状态 ==')
d0, _ = http_status()
if not d0:
    raise SystemExit('设备不可达')
print('   fw=%s up=%ss reset=%s heap=%sKB clients=%s'
      % (d0.get('fw'), d0.get('up'), d0.get('reset'),
         round(d0.get('heap', 0) / 1024), d0.get('clients')))

print('\n== 连 WS 并发起 %d token 生成 ==' % NTOK)
s, buf = ws_connect()
T_GEN[0] = time.time()
th = threading.Thread(target=poller, daemon=True)
th.start()
send_ws(s, {'t': 'llm_gen', 'text': '小猫', 'tokens': NTOK, 'token': 'esp32'})

t0 = time.time()
toks = 0
last_frame = time.time()
ended = None
s.settimeout(0.5)
while time.time() - t0 < 180:
    try:
        chunk = s.recv(65536)
    except socket.timeout:
        # 超过 8 秒没有任何帧 → WS 断了（生成中应该每 130ms 一个 token）
        if time.time() - last_frame > 8 and not ended:
            print('   [WS] ✗ %.1fs 没收到帧（卡住了？）' % (time.time() - last_frame), flush=True)
        continue
    except Exception as e:
        print('   [WS] ✗ 异常 %s（%.1fs）' % (type(e).__name__, time.time() - t0), flush=True)
        break
    if not chunk:
        print('   [WS] ✗ 服务端关闭连接（%.1fs，已收 %d token）' % (time.time() - t0, toks), flush=True)
        break
    last_frame = time.time()
    buf += chunk
    while len(buf) >= 2:
        op = buf[0] & 0x0F
        ln = buf[1] & 0x7F
        hdr = 2
        if ln == 126:
            if len(buf) < 4: break
            ln = struct.unpack('>H', buf[2:4])[0]; hdr = 4
        elif ln == 127:
            if len(buf) < 10: break
            ln = struct.unpack('>Q', buf[2:10])[0]; hdr = 10
        if len(buf) < hdr + ln: break
        data = buf[hdr:hdr + ln]; buf = buf[hdr + ln:]
        if op == 0x8:
            print('   [WS] CLOSE 帧（%.1fs）' % (time.time() - t0), flush=True)
            buf = b''
            break
        try:
            m = json.loads(data.decode('utf-8', 'replace'))
        except Exception:
            continue
        if m.get('t') == 'llm_tok':
            toks += 1
        elif m.get('t') == 'llm_end':
            ended = m
            print('   [WS] llm_end: %s tokens / %sms' % (m.get('toks'), m.get('ms')), flush=True)
stop = True
try:
    s.close()
except Exception:
    pass

print('\n== 统计 ==')
fails = [x for x in http_log if x[0] == 'FAIL']
oks = [x for x in http_log if x[0] == 'OK']
print('   HTTP 探测 %d 次，失败 %d 次' % (len(http_log), len(fails)))
if oks:
    ups = [x[2] for x in oks if x[2] is not None]
    resets = set(x[3] for x in oks if len(x) > 3)
    heaps = [x[4] for x in oks if len(x) > 4 and x[4]]
    print('   uptime: %s → %s' % (ups[0] if ups else '?', ups[-1] if ups else '?'))
    print('   reset 计数: %s' % resets)
    if heaps:
        print('   内部堆: %s → %s KB' % (round(heaps[0] / 1024), round(heaps[-1] / 1024)))
if fails:
    print('   ★ 有 HTTP 失败，设备在生成过程中确实"断"了')
else:
    print('   ✓ 全程 HTTP 可响应')
print('   收到 %d 个 token，结束：%s' % (toks, '是' if ended else '否'))
