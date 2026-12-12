# 隔离测试：N 个 WS 客户端同时连上并发 status，看设备会不会 panic
import base64
import json
import os
import socket
import struct
import sys
import time

sys.stdout.reconfigure(encoding='utf-8', errors='replace')
IP = sys.argv[1] if len(sys.argv) > 1 else '192.168.0.19'
N = int(sys.argv[2]) if len(sys.argv) > 2 else 3
DO_STATUS = 'status' in sys.argv
DO_STORY = 'story' in sys.argv


def connect():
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


def send(s, obj):
    p = json.dumps(obj, ensure_ascii=False).encode()
    hdr = bytearray([0x81]); mask = os.urandom(4); n = len(p)
    if n < 126: hdr.append(0x80 | n)
    elif n < 65536: hdr += bytes([0x80 | 126]) + struct.pack('>H', n)
    else: hdr += bytes([0x80 | 127]) + struct.pack('>Q', n)
    hdr += mask
    s.sendall(bytes(hdr) + bytes(b ^ mask[i % 4] for i, b in enumerate(p)))


def uptime():
    import urllib.request
    d = json.load(urllib.request.urlopen('http://%s/api/status' % IP, timeout=10))
    return d.get('up'), d.get('reset')


print('== 复位设备 ==')
import subprocess
subprocess.run([sys.executable, r'D:\esp32\.pio-home\packages\tool-esptoolpy\esptool.py',
                '--port', 'COM9', '--after', 'hard_reset', 'chip_id'],
               capture_output=True, text=True, timeout=60)
time.sleep(8)

u0, r0 = uptime()
print('启动后 up=%s reset=%s' % (u0, r0))

conns = []
print('== 连 %d 个 WS 客户端 ==' % N)
for i in range(N):
    try:
        s, _ = connect()
        conns.append(s)
        print('  #%d 连上' % (i + 1))
        time.sleep(0.2)
    except Exception as e:
        print('  #%d 失败 %s' % (i + 1, e))

if DO_STATUS:
    print('== 每个客户端发 status ==')
    for i, s in enumerate(conns):
        try:
            send(s, {'t': 'status', '_c': 100 + i})
        except Exception as e:
            print('  #%d 发送失败 %s' % (i + 1, e))

if DO_STORY:
    print('== 发本地故事（llm_gen）==')
    try:
        send(conns[0], {'t': 'llm_gen', 'text': '小狗', 'tokens': 20, 'token': 'esp32'})
    except Exception as e:
        print('  发送失败', e)

print('== 等 25 秒看是否重启 ==')
for k in range(5):
    time.sleep(5)
    try:
        u, r = uptime()
        print('  t+%2ds up=%s reset=%s %s' % ((k + 1) * 5, u, r,
                                             '← 重启过!' if u < (k + 1) * 5 else ''))
    except Exception as e:
        print('  t+%2ds 设备失联: %s' % ((k + 1) * 5, type(e).__name__))

for s in conns:
    try:
        s.close()
    except Exception:
        pass
