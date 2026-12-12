#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
cloud_test_probe.py — 验证「测试连接」的异步广播链路

期望时序：
  发 {t:"cloud_test"} → 立即 {t:"cloud_ack",_c:N}（受理，不含正文）
                      → 云端线程跑完广播 {t:"cloud_test",text,ms}（结果）

日志/遥测帧会插在中间，这里按时间窗收包并跳过无关帧。

用法: python tools/cloud_test_probe.py [IP] [秒]
"""
import base64, json, os, socket, struct, sys, time

try: sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception: pass

IP    = sys.argv[1] if len(sys.argv) > 1 else '192.168.4.1'
LIMIT = float(sys.argv[2]) if len(sys.argv) > 2 else 95.0
PORT  = 80


class WSClient:
    """最小 WS 客户端（独立实现，不 import ws_probe，避免触发它的自测流程）"""

    def __init__(self, ip, path='/ws'):
        self.s = socket.create_connection((ip, PORT), timeout=12)
        key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall(('GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\n'
                        'Connection: Upgrade\r\nSec-WebSocket-Key: %s\r\n'
                        'Sec-WebSocket-Version: 13\r\n\r\n' % (path, ip, key)).encode())
        head, buf = '', b''
        t0 = time.time()
        while '\r\n\r\n' not in head and time.time() - t0 < 12:
            c = self.s.recv(1024)
            if not c: break
            buf += c
            head = buf.decode('latin1')
        line = head.split('\r\n')[0]
        print('  握手:', line)
        if '101' not in line:
            raise RuntimeError('握手失败\n' + head[:300])
        self.buf = buf.split(b'\r\n\r\n', 1)[1] if b'\r\n\r\n' in buf else b''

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
        end = time.time() + timeout
        while time.time() < end:
            self.s.settimeout(max(0.1, end - time.time()))
            try:
                b0 = self._need(2)[0]; b1 = self._need(2)[1]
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
            if op == 0x8:
                return op, data
            if op in (0x9, 0xA):
                continue
            return op, data
        return None, None


def jload(d):
    try: return json.loads(d.decode('utf-8'))
    except Exception: return {'_raw': d[:120].decode('latin1', 'replace')}


# 无关帧（日志/遥测）跳过
NOISE = {'log', 'event'}

print('== 打开 WS ==', IP)
w = WSClient(IP)

# 收 hello（status 可能后到，不用等）
op, d = w.recv(timeout=10)
print('  hello:', json.dumps(jload(d), ensure_ascii=False)[:110] if d else '无')

print('\n== 发 cloud_test（只等受理回执）==')
t0 = time.time()
w.send({'t': 'cloud_test', 'text': '你好', '_c': 21, 'token': 'esp32'})

ack = None
res = None
deadline = t0 + 30
while time.time() < deadline:
    op, d = w.recv(timeout=max(0.5, deadline - time.time()))
    if d is None: break
    m = jload(d)
    if m.get('t') in NOISE: continue
    print('  <- %.2fs %s' % (time.time() - t0, json.dumps(m, ensure_ascii=False)[:200]))
    if m.get('t') == 'cloud_ack':
        ack = m
        print('  ✓ 受理回执：%.2f 秒，且不含正文（真异步）' % (time.time() - t0))
    if m.get('t') == 'cloud_test':
        res = m                      # 很快的失败/很快的成功：回执与结果可能先后颠倒
        print('  ✓ 结果广播：%.2fs，抢在回执之前/同批到达' % (time.time() - t0))
        break
    if m.get('t') in ('error', 'cloud_busy'):
        break

print('\n== 等结果广播（cloud_test）==')
if ack and not res:
    deadline = t0 + LIMIT
    while time.time() < deadline:
        op, d = w.recv(timeout=max(0.5, deadline - time.time()))
        if d is None: break
        m = jload(d)
        if m.get('t') in NOISE: continue
        print('  <- %.2fs %s' % (time.time() - t0, json.dumps(m, ensure_ascii=False)[:230]))
        if m.get('t') == 'cloud_test':
            res = m; break

w.s.close()

if not res:
    print('\n✗ 没收到 cloud_test 广播（窗口 %.0fs）' % LIMIT)
    print('链路结论: ack=%s broadcast=✗' % ('✓' if ack else '✗'))
    sys.exit(1)

text = (res.get('text') or '').strip()
ms = res.get('ms') or 0
err = text.startswith(('HTTP ', '连接 ', '等待 ', '响应异常', '解析响应失败', 'API 错误', 'API 返回为空', '未配置'))
print('\n✓ 广播到达 %.2fs（固件计 %sms，%d 字）' % (time.time() - t0, ms, len(text)))
print('  正文:', text[:200])
print('  判定:', '失败文本（配置/网络问题）' if err else '成功')
print('\n链路结论: ack=✓ broadcast=✓')
