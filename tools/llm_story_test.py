# 通过 WS 触发本地故事机并拼出完整文本（真机验证连贯性）
import base64
import json
import os
import socket
import struct
import sys
import time

sys.stdout.reconfigure(encoding='utf-8', errors='replace')
IP = sys.argv[1] if len(sys.argv) > 1 else '192.168.0.19'
PROMPT = sys.argv[2] if len(sys.argv) > 2 else '芙桃'
NTOK = int(sys.argv[3]) if len(sys.argv) > 3 else 120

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


def frames(timeout=1.0):
    global buf
    s.settimeout(timeout)
    try:
        chunk = s.recv(65536)
    except socket.timeout:
        return
    if not chunk:
        return
    buf += chunk
    while len(buf) >= 2:
        op = buf[0] & 0x0F
        ln = buf[1] & 0x7F
        hdr = 2
        if ln == 126:
            if len(buf) < 4: return
            ln = struct.unpack('>H', buf[2:4])[0]; hdr = 4
        elif ln == 127:
            if len(buf) < 10: return
            ln = struct.unpack('>Q', buf[2:10])[0]; hdr = 10
        if len(buf) < hdr + ln: return
        data = buf[hdr:hdr + ln]; buf = buf[hdr + ln:]
        if op == 0x8:
            return
        try:
            yield json.loads(data.decode('utf-8', 'replace'))
        except Exception:
            pass


print('== 发起：开头「%s」，最多 %d token ==' % (PROMPT, NTOK))
send({'t': 'llm_gen', 'text': PROMPT, 'tokens': NTOK, 'token': 'esp32'})

text = ''
stats = None
t0 = time.time()
while time.time() - t0 < 180:
    got = False
    for m in frames(0.5):
        got = True
        t = m.get('t')
        if t == 'llm_tok':
            text += m.get('s', '')
        elif t == 'llm_end':
            stats = m
        elif t == 'error':
            print('ERROR:', m.get('msg'))
    if stats:
        break
s.close()

print('\n---------------- 生成结果 ----------------')
print(text)
print('------------------------------------------')
if stats:
    print('统计: %s tokens / %.2fs / %s tok/s' %
          (stats.get('toks'), (stats.get('ms') or 0) / 1000.0, stats.get('tps')))
else:
    print('未收到 llm_end（超时）')
