# 只监听 WS 日志（不发请求），看设备当前在干什么
import base64
import json
import os
import socket
import struct
import sys
import time

sys.stdout.reconfigure(encoding='utf-8', errors='replace')
IP = sys.argv[1] if len(sys.argv) > 1 else '192.168.0.19'
DUR = float(sys.argv[2]) if len(sys.argv) > 2 else 15.0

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

t0 = time.time()
s.settimeout(0.5)
while time.time() - t0 < DUR:
    try:
        chunk = s.recv(65536)
    except socket.timeout:
        continue
    if not chunk:
        print('  !! 连接被关闭')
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
            print('  !! CLOSE')
            break
        try:
            m = json.loads(data.decode('utf-8', 'replace'))
        except Exception:
            continue
        if m.get('t') == 'log':
            print('  [%4.1fs] %s' % (time.time() - t0, m.get('line', '')[:170]))
        elif m.get('t') in ('reply', 'error', 'cloud_ack'):
            print('  [%4.1fs] << %s %s' % (time.time() - t0, m.get('t'),
                                           json.dumps({k: v for k, v in m.items() if k != 'text'}, ensure_ascii=False)[:100]))
s.close()
