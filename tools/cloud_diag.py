# 复现「云端对话导致设备重启」：WS 连上 → 发带历史的 cloud_chat → 收集 log/reply，看是否断连
import base64
import json
import os
import socket
import struct
import sys
import time

sys.stdout.reconfigure(encoding='utf-8', errors='replace')
IP = sys.argv[1] if len(sys.argv) > 1 else '192.168.0.19'
HIST = sys.argv[2] if len(sys.argv) > 2 else '0'
WAIT = float(sys.argv[3]) if len(sys.argv) > 3 else 90.0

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


def read_frames(timeout):
    global buf
    s.settimeout(timeout)
    try:
        chunk = s.recv(65536)
    except socket.timeout:
        return
    if not chunk:
        raise ConnectionError('服务端关闭连接（疑似重启）')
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
            raise ConnectionError('收到 CLOSE 帧')
        try:
            yield json.loads(data.decode('utf-8', 'replace'))
        except Exception:
            pass


history = []
if HIST == '1':
    for i in range(6):
        history.append({'r': 'user', 'c': '测试问题 %d' % i})
        history.append({'r': 'assistant', 'c': '测试回答 %d，用来占位模拟真实历史。' % i})

print('== 发 cloud_chat（history %d 条）==', len(history) if False else None)
print('   history 条数:', len(history))
t0 = time.time()
send({'t': 'cloud_chat', 'text': '用一句话介绍你自己', 'history': json.dumps(history, ensure_ascii=False), 'token': 'esp32'})

got_reply = False
try:
    while time.time() - t0 < WAIT:
        for m in read_frames(1.0):
            t = m.get('t')
            if t == 'log':
                line = m.get('line', '')
                if any(k in line for k in ('云 AI', '云端', 'TLS', 'tls', '栈', 'heap', '堆', 'WS #')):
                    print('  [%5.1fs] %s' % (time.time() - t0, line[:150]))
            elif t in ('cloud_ack', 'reply', 'error', 'cloud_busy'):
                print('  [%5.1fs] << %s %s' % (time.time() - t0, t,
                                               json.dumps({k: v for k, v in m.items() if k != 'text'}, ensure_ascii=False)[:120]))
                if t == 'reply':
                    print('       正文:', (m.get('text') or '')[:80])
                    print('       ms=%s ctok=%s ptok=%s' % (m.get('ms'), m.get('ctok'), m.get('ptok')))
                    got_reply = True
except ConnectionError as e:
    print('  !! 连接中断:', e)
    print('  !! 在 %.1fs 处断开（疑似设备重启）' % (time.time() - t0))
except Exception as e:
    print('  !! 异常:', type(e).__name__, str(e)[:80])

print('\n结果: %s（耗时 %.1fs）' % ('收到回复' if got_reply else '没收到回复', time.time() - t0))
