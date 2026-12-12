# 复现关键组合：本地故事生成中 + 每 300ms 一次 /api/status（浏览器 4 秒轮询的加强版）
import base64
import json
import os
import socket
import struct
import subprocess
import sys
import threading
import time
import urllib.request

sys.stdout.reconfigure(encoding='utf-8', errors='replace')
IP = '192.168.0.19'


def uptime():
    d = json.load(urllib.request.urlopen('http://%s/api/status' % IP, timeout=8))
    return d.get('up'), d.get('reset'), d.get('heap')


s = socket.create_connection((IP, 80), timeout=10)
key = base64.b64encode(os.urandom(16)).decode()
s.sendall(('GET /ws HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
           'Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n' % (IP, key)).encode())
buf = b''
while b'\r\n\r\n' not in buf:
    c = s.recv(4096)
    if not c:
        raise SystemExit('handshake fail')
    buf += c
buf = buf.split(b'\r\n\r\n', 1)[1]


def send(obj):
    p = json.dumps(obj, ensure_ascii=False).encode()
    hdr = bytearray([0x81]); mask = os.urandom(4); n = len(p)
    if n < 126: hdr.append(0x80 | n)
    elif n < 65536: hdr += bytes([0x80 | 126]) + struct.pack('>H', n)
    else: hdr += bytes([0x80 | 127]) + struct.pack('>Q', n)
    hdr += mask
    s.sendall(bytes(hdr) + bytes(b ^ mask[i % 4] for i, b in enumerate(p)))


print('起始:', uptime())
u0 = uptime()[0]

stop = False
polls = [0]


def poll():
    while not stop:
        try:
            urllib.request.urlopen('http://%s/api/status' % IP, timeout=5).read()
            polls[0] += 1
        except Exception:
            pass
        time.sleep(0.3)


print('== 启动 3 个 status 轮询线程（0.3s 一次）==')
ths = [threading.Thread(target=poll, daemon=True) for _ in range(3)]
for t in ths: t.start()

time.sleep(1)
print('== 发起本地故事 400 token（约 60 秒）==')
send({'t': 'llm_gen', 'text': '小狗', 'tokens': 400, 'token': 'esp32'})

t0 = time.time()
s.settimeout(0.5)
tokens = 0
while time.time() - t0 < 70:
    try:
        chunk = s.recv(65536)
    except socket.timeout:
        continue
    except Exception as e:
        print('WS 断开:', type(e).__name__)
        break
    if not chunk:
        print('连接被服务端关闭（%.1fs）' % (time.time() - t0))
        break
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
            print('收到 CLOSE')
            break
        try:
            m = json.loads(data.decode('utf-8', 'replace'))
        except Exception:
            continue
        t = m.get('t')
        if t == 'llm_tok':
            tokens += 1
        elif t == 'llm_end':
            print('  生成结束: %s tokens, %sms' % (m.get('toks'), m.get('ms')))
            time.sleep(2)
stop = True
s.close()

try:
    u1, r1, h1 = uptime()
    print('结束 up=%s reset=%s heap=%s  (生成中收到 %d 个 token)' % (u1, r1, h1, tokens))
    print('status 轮询次数:', polls[0])
    print('判定:', '★ 重启了（复现 panic）' if u1 < u0 else '没重启')
except Exception as e:
    print('设备失联:', type(e).__name__)
