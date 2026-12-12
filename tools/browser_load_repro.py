# 复刻浏览器负载：3 个 WS 连接 + 每 4 秒 REST /api/status + 云端对话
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


def connect():
    s = socket.create_connection((IP, 80), timeout=10)
    key = base64.b64encode(os.urandom(16)).decode()
    s.sendall(('GET /ws HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
               'Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n' % (IP, key)).encode())
    buf = b''
    while b'\r\n\r\n' not in buf:
        c = s.recv(4096)
        if not c:
            raise ConnectionError('handshake fail')
        buf += c
    return s


def send(s, obj):
    p = json.dumps(obj, ensure_ascii=False).encode()
    hdr = bytearray([0x81]); mask = os.urandom(4); n = len(p)
    if n < 126: hdr.append(0x80 | n)
    elif n < 65536: hdr += bytes([0x80 | 126]) + struct.pack('>H', n)
    else: hdr += bytes([0x80 | 127]) + struct.pack('>Q', n)
    hdr += mask
    s.sendall(bytes(hdr) + bytes(b ^ mask[i % 4] for i, b in enumerate(p)))


stop = False


def poll_status():
    """模拟前端 setInterval 4 秒一次 /api/status"""
    while not stop:
        try:
            urllib.request.urlopen('http://%s/api/status' % IP, timeout=8).read()
        except Exception:
            pass
        time.sleep(4)


print('== 复位 ==')
subprocess.run([sys.executable, r'D:\esp32\.pio-home\packages\tool-esptoolpy\esptool.py',
                '--port', 'COM9', '--after', 'hard_reset', 'chip_id'],
               capture_output=True, text=True, timeout=60)
time.sleep(9)
print('up/reset/heap =', uptime())

th = threading.Thread(target=poll_status, daemon=True)
th.start()

conns = []
for i in range(3):
    conns.append(connect())
    print('WS #%d 连上' % (i + 1))
    time.sleep(0.3)

print('== 发云端对话（带历史 + effort）==')
hist = json.dumps([{'r': 'user', 'c': '你好'}, {'r': 'assistant', 'c': '你好呀'}], ensure_ascii=False)
send(conns[0], {'t': 'cloud_chat', 'text': '用一句话介绍你自己',
                'effort': 'high', 'history': hist, 'token': 'esp32'})

bufs = [b'' for _ in conns]
t0 = time.time()
u0 = uptime()[0]
while time.time() - t0 < 40:
    for i, s in enumerate(conns):
        try:
            s.settimeout(0.05)
            chunk = s.recv(65536)
            if chunk:
                bufs[i] += chunk
        except socket.timeout:
            pass
        except Exception:
            pass
    txt = b''.join(bufs).decode('utf-8', 'replace')
    if 'reply' in txt and 'cloud' in txt:
        print('  [%4.1fs] 收到云端回复' % (time.time() - t0))
        break
    time.sleep(0.2)

time.sleep(3)
stop = True
try:
    u1, r1, h1 = uptime()
    print('结束 up=%s reset=%s heap=%s' % (u1, r1, h1))
    print('判定:', '★ 设备重启过（panic）' if u1 < u0 else '没有重启')
except Exception as e:
    print('设备失联:', type(e).__name__)
