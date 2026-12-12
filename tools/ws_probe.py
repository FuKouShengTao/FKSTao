#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ws_probe.py — 完整模拟浏览器控制台的一次 WS 会话

net_probe 只验证了 101 握手，没验证握手之后的数据面。
clients=0 说明后端从未收到过一次成功的 WS 往返，这里补上：
握手 → 收 hello/status → 发 chat（掩码文本帧）→ 等 reply → 发 status → 等回包。
任何一步卡住都能直接定位是帧解析、掩码、还是发送队列的问题。
"""
import base64, hashlib, json, os, socket, struct, sys, time

try: sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception: pass

IP = sys.argv[1] if len(sys.argv) > 1 else '192.168.4.1'
PORT = 80


class WSClient:
    def __init__(self, ip, path='/ws'):
        self.s = socket.create_connection((ip, PORT), timeout=12)
        self.key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall(('GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\n'
                        'Connection: Upgrade\r\nSec-WebSocket-Key: %s\r\n'
                        'Sec-WebSocket-Version: 13\r\n\r\n' % (path, ip, self.key)).encode())
        head, buf = '', b''
        t0 = time.time()
        while '\r\n\r\n' not in head and time.time() - t0 < 12:
            self.s.settimeout(12 - (time.time() - t0))
            try: c = self.s.recv(1024)
            except socket.timeout: break
            if not c: break
            buf += c
            head = buf.decode('latin1')
        line = head.split('\r\n')[0]
        print('  握手:', line)
        if '101' not in line:
            raise RuntimeError('握手失败\n' + head[:400])
        # 握手响应里可能已经带了服务端首帧，留在 buf 里
        self.buf = buf.split(b'\r\n\r\n', 1)[1] if b'\r\n\r\n' in buf else b''
        print('  握手响应中已附带 %d 字节的帧数据' % len(self.buf))

    def send(self, obj):
        payload = json.dumps(obj, ensure_ascii=False).encode('utf-8')
        n = len(payload)
        hdr = bytearray([0x81])
        mask = os.urandom(4)
        if n < 126: hdr.append(0x80 | n)
        elif n < 65536: hdr += bytes([0x80 | 126]) + struct.pack('>H', n)
        else: hdr += bytes([0x80 | 127]) + struct.pack('>Q', n)
        hdr += mask
        self.s.sendall(bytes(hdr) + bytes(b ^ mask[i % 4] for i, b in enumerate(payload)))

    def _need(self, k):
        while len(self.buf) < k:
            c = self.s.recv(4096)
            if not c: raise ConnectionError('服务端关闭连接')
            self.buf += c
        return self.buf[:k]

    def recv(self, timeout=15):
        """返回 (opcode, payload)；处理分片长度扩展与掩码"""
        end = time.time() + timeout
        while time.time() < end:
            self.s.settimeout(max(0.1, end - time.time()))
            try:
                b0, b1 = self._need(2)[0], self._need(2)[1]
            except socket.timeout:
                return None, None
            op = b0 & 0x0F
            ln = b1 & 0x7F
            masked = b1 & 0x80
            hdr = 2
            if ln == 126:
                ln = struct.unpack('>H', self._need(4)[2:4])[0]; hdr = 4
            elif ln == 127:
                ln = struct.unpack('>Q', self._need(10)[2:10])[0]; hdr = 10
            if masked:
                mask = self._need(hdr + 4)[hdr:hdr + 4]; hdr += 4
            else:
                mask = None
            data = self._need(hdr + ln)[hdr:hdr + ln]
            self.buf = self.buf[hdr + ln:]
            if mask:
                data = bytes(b ^ mask[i % 4] for i, b in enumerate(data))
            if op in (0x8,):
                return op, data
            if op in (0x9, 0xA):
                continue
            return op, data
        return None, None


def jload(d):
    try: return json.loads(d.decode('utf-8'))
    except Exception: return {'_raw': d[:120].decode('latin1')}


print('== 打开 WS ==')
w = WSClient(IP)

print('\n== 服务端主动推的两帧（hello / status）==')
got = []
for _ in range(2):
    op, d = w.recv(timeout=12)
    if d is None:
        print('  ✗ 超时：握手后服务端一帧都没推'); break
    m = jload(d)
    got.append(m)
    print('  <- op=%s %s' % (hex(op), json.dumps(m, ensure_ascii=False)[:150]))

print('\n== 发 chat（带 _c 请求号）==')
w.send({'t': 'chat', 'text': '打开灯', '_c': 11, 'token': 'esp32'})
seen = []
ok = None
for _ in range(8):
    op, d = w.recv(timeout=12)
    if d is None:
        print('  ✗ 等待 reply 超时'); break
    m = jload(d)
    seen.append(m)
    print('  <- op=%s %s' % (hex(op), json.dumps(m, ensure_ascii=False)[:200]))
    if m.get('_c') == 11 or m.get('t') == 'reply':
        ok = m; break
print('  带 _c 回带:', '✓' if (ok or {}).get('_c') == 11 else '✗ 未回带 _c')
print('  exec 字段 :', (ok or {}).get('exec'))

print('\n== 发 status ==')
w.send({'t': 'status', '_c': 12})
op, d = w.recv(timeout=12)
if d is None:
    print('  ✗ status 无回复')
else:
    m = jload(d)
    print('  <-', json.dumps(m, ensure_ascii=False)[:200])
    print('  clients 字段 =', m.get('clients'))

print('\n== 查后端计到的客户端数（串口旁证）==')
import subprocess
r = subprocess.run([sys.executable, os.path.join('tools', 'oneshot_status.py'), 'COM9'],
                   capture_output=True, text=True, timeout=60)
print(r.stdout.strip() or r.stderr.strip()[:300])

w.s.close()
print('\n== 关闭后 1.5s，再查一次（确认能正确减计数）==')
time.sleep(1.5)
r = subprocess.run([sys.executable, os.path.join('tools', 'oneshot_status.py'), 'COM9'],
                   capture_output=True, text=True, timeout=60)
print(r.stdout.strip() or r.stderr.strip()[:300])
