# 连 WS 触发 cloud_models，把设备返回的云端模型列表打出来
import base64
import json
import os
import socket
import struct
import sys
import time

sys.stdout.reconfigure(encoding='utf-8', errors='replace')
IP = sys.argv[1] if len(sys.argv) > 1 else '192.168.0.19'
KW = sys.argv[2] if len(sys.argv) > 2 else ''

s = socket.create_connection((IP, 80), timeout=15)
key = base64.b64encode(os.urandom(16)).decode()
s.sendall(('GET /ws HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
           'Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n' % (IP, key)).encode())
buf = b''
while b'\r\n\r\n' not in buf:
    c = s.recv(4096)
    if not c:
        raise SystemExit('握手失败')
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


send({'t': 'cloud_models', 'token': 'esp32'})
models = None
t0 = time.time()
s.settimeout(0.5)
while time.time() - t0 < 40:
    try:
        chunk = s.recv(65536)
    except socket.timeout:
        continue
    except Exception:
        break
    if not chunk:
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
            break
        try:
            m = json.loads(data.decode('utf-8', 'replace'))
        except Exception:
            continue
        if m.get('t') == 'cloud_models':
            models = m.get('models') or []
            break
    if models is not None:
        break
s.close()

if models is None:
    print('没拿到模型列表')
    raise SystemExit(1)

print('共 %d 个模型' % len(models))
hits = [x for x in models if KW.lower() in x.lower()] if KW else models
for x in hits[:60]:
    print('   ', x)
if not hits:
    print('（没有匹配 "%s" 的）' % KW)
