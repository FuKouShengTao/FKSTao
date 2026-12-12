# 压力复现：WS 客户端反复连/断 + status + 云端对话（模拟多标签页抖动）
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
    return d.get('up'), d.get('reset')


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


print('== 复位 ==')
subprocess.run([sys.executable, r'D:\esp32\.pio-home\packages\tool-esptoolpy\esptool.py',
                '--port', 'COM9', '--after', 'hard_reset', 'chip_id'],
               capture_output=True, text=True, timeout=60)
time.sleep(9)
u0, r0 = uptime()
print('起始 up=%s reset=%s' % (u0, r0))

errors = []


def churn(n):
    """连上→发 status→断，循环 15 次"""
    for _ in range(15):
        try:
            s = connect()
            send(s, {'t': 'status', '_c': n})
            time.sleep(0.05)
            s.close()
        except Exception as e:
            errors.append('%s: %s' % (type(e).__name__, str(e)[:40]))
        time.sleep(0.15)


print('== 8 个线程疯狂连/断 ==')
ths = [threading.Thread(target=churn, args=(i,)) for i in range(8)]
for t in ths: t.start()

# 同时发云端对话
time.sleep(1)
try:
    s = connect()
    send(s, {'t': 'cloud_chat', 'text': '你好', 'token': 'esp32'})
    print('  云端请求已发')
    time.sleep(2)
    s.close()
except Exception as e:
    print('  云端发送失败', e)

for t in ths: t.join()

time.sleep(3)
try:
    u1, r1 = uptime()
    print('结束 up=%s reset=%s' % (u1, r1))
    print('判定:', '★ 重启了（复现 panic）' if u1 < u0 else '没重启')
    print('客户端错误数:', len(errors))
    for e in errors[:5]:
        print('  ', e)
except Exception as e:
    print('设备失联（疑似崩溃中）:', type(e).__name__, str(e)[:60])
