#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
smoke.py — 控制台后端冒烟测试（不需要浏览器）

覆盖：静态站点、/api/status、/api/chat 意图路由、WS 全协议往返、
      模型上传、口令鉴权、文件写入、OTA 路由存在性。

用法: python tools/smoke.py <板子IP> [token]
      例: python tools/smoke.py 192.168.1.50 esp32
"""
import base64, hashlib, json, os, socket, struct, sys, time, urllib.parse, urllib.request

try:
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception:
    pass

BASE = None
TOKEN = 'esp32'
RESULTS = []


def http(path, data=None, boundary=None, method=None, timeout=15):
    url = BASE + path
    req = urllib.request.Request(url, data=data, method=method or ('POST' if data is not None else 'GET'))
    if boundary:
        req.add_header('Content-Type', 'multipart/form-data; boundary=' + boundary)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status, r.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()
    except Exception as e:
        return -1, str(e).encode()


def check(name, cond, detail=''):
    RESULTS.append((name, bool(cond), detail))
    print(('  ✓ ' if cond else '  ✗ ') + name + (f'   [{detail}]' if detail and not cond else ''))
    return cond


# ---------------------------------------------------------------- WebSocket
class WS:
    def __init__(self, host, path='/ws', timeout=10):
        port = 80
        if ':' in host:
            host, port = host.split(':'); port = int(port)
        self.s = socket.create_connection((host, port), timeout=timeout)
        key = base64.b64encode(os.urandom(16)).decode()
        hand = (f"GET {path} HTTP/1.1\r\nHost: {host}\r\nUpgrade: websocket\r\n"
                f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n")
        self.s.sendall(hand.encode())
        buf = b''
        while b'\r\n\r\n' not in buf:
            c = self.s.recv(1)
            if not c: raise RuntimeError('握手无响应')
            buf += c
        head = buf.decode('latin1')
        if '101' not in head.split('\r\n')[0]:
            raise RuntimeError('握手失败: ' + head.split('\r\n')[0])
        self.tok = base64.b64encode(hashlib.sha1((key + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').encode()).digest()).decode()
        assert self.tok in head, 'Sec-WebSocket-Accept 不匹配（SHA1 实现有问题）'
        self.buf = b''

    def _recv_exact(self, n):
        while len(self.buf) < n:
            c = self.s.recv(4096)
            if not c: raise ConnectionError('连接关闭')
            self.buf += c
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def send(self, obj):
        payload = json.dumps(obj, ensure_ascii=False).encode('utf-8')
        n = len(payload)
        hdr = bytearray([0x81])
        mask = os.urandom(4)
        if n < 126: hdr.append(0x80 | n)
        elif n < 65536: hdr += bytes([0x80 | 126]) + struct.pack('>H', n)
        else: hdr += bytes([0x80 | 127]) + struct.pack('>Q', n)
        hdr += mask
        masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
        self.s.sendall(bytes(hdr) + masked)

    def recv(self, want_id=None, timeout=12):
        """返回 (opcode, dict)。want_id 时跳过不匹配的消息（但仍记录）"""
        self.s.settimeout(timeout)
        seen = []
        t0 = time.time()
        while time.time() - t0 < timeout:
            b0 = self._recv_exact(1)[0]
            b1 = self._recv_exact(1)[0]
            op = b0 & 0x0F
            ln = b1 & 0x7F
            if ln == 126: ln = struct.unpack('>H', self._recv_exact(2))[0]
            elif ln == 127: ln = struct.unpack('>Q', self._recv_exact(8))[0]
            if b1 & 0x80:
                mask = self._recv_exact(4)
                data = bytes(x ^ mask[i % 4] for i, x in enumerate(self._recv_exact(ln)))
            else:
                data = self._recv_exact(ln)
            if op == 0x8: raise ConnectionError('服务端关闭')
            if op in (0x9, 0xA): continue
            if op != 0x1: continue
            try: m = json.loads(data.decode('utf-8'))
            except Exception: continue
            seen.append(m)
            if want_id is None or m.get('_c') == want_id:
                return op, m
        return None, {'_seen': seen}


# ---------------------------------------------------------------- 用例
def t_static():
    st, body = http('/')
    check('GET / 返回 index.html', st == 200 and b'ESP32' in body and b'app.js' in body, f'{st} {body[:80]}')
    st, body = http('/app.js')
    check('GET /app.js', st == 200 and b'function' in body, str(st))
    st, body = http('/style.css')
    check('GET /style.css', st == 200, str(st))
    st, body = http('/api/status')
    ok = st == 200
    j = json.loads(body) if ok else {}
    check('/api/status JSON 合法且含关键字段',
          ok and all(k in j for k in ('fw', 'heap', 'fsTotal', 'slot', 'board')), str(st))
    if ok:
        print(f"    固件={j['fw']} 板={j['board']} 槽={j['slot']} 堆={j['heap']/1024:.0f}KB "
              f"最大块={j.get('largest',0)/1024:.0f}KB FS={j['fsUsed']/1024:.0f}/{j['fsTotal']/1024:.0f}KB "
              f"模型={'是' if j['modelLoaded'] else '否(规则)'}")
    st, body = http('/nope.txt')
    check('未知路径 404 兜底', st == 404, str(st))


def t_chat():
    cases = [
        ('打开灯', 'gpio'), ('关灯', 'gpio'), ('亮度200', 'pwm'), ('变红', 'color'),
        ('现在多少度', 'sense'), ('报状态', 'sense'), ('扫描i2c', 'scan'),
        ('重启', 'reboot'), ('你好', ''), ('帮助', ''), ('舵机90度', 'servo'),
        ('GPIO13置高', 'gpio'), ('模型信息', ''), ('wifi信号怎么样', 'sense'),
        ('这句话完全无关xyz', ''),
    ]
    got = {}
    for text, exp in cases:
        q = urllib.parse.urlencode({'q': text})
        st, body = http('/api/chat?' + q, timeout=25)
        if st != 200:
            check(f'chat {text}', False, str(st)); continue
        j = json.loads(body)
        got[text] = j
        ok = (not exp) or j.get('action') == exp
        check(f'chat「{text}」→ action={j.get("action") or "无"}',
              ok and bool(j.get('reply')),
              json.dumps(j, ensure_ascii=False)[:120])
    slow = {t: j['ms'] for t, j in got.items() if j.get('ms', 0) > 400}
    check('推理延迟 <400ms', not slow, str(slow))


def t_ws():
    try:
        w = WS(BASE.split('//')[1])
    except Exception as e:
        check('WS 握手', False, str(e)); return
    check('WS 握手 (101 + Accept 校验)', True)
    op, hello = w.recv(timeout=10)
    check('WS 收到 hello/status', hello.get('t') in ('hello', 'status'), json.dumps(hello)[:100])
    op, st = w.recv(timeout=10)
    check('WS 收到 status 快照', st.get('t') == 'status', json.dumps(st)[:100])

    cid = 1
    w.send({'t': 'chat', 'text': '把灯打开', '_c': cid, 'token': TOKEN})
    op, r = w.recv(want_id=cid, timeout=25)
    check('WS chat 往返', r.get('t') == 'reply' and r.get('_c') == cid, json.dumps(r)[:140])

    w.send({'t': 'gpio', 'pin': 2, 'level': 1, '_c': 2, 'token': TOKEN})
    op, r = w.recv(want_id=2, timeout=15)
    check('WS gpio 带口令被接受', r.get('t') == 'ack', json.dumps(r)[:120])

    w.send({'t': 'gpio', 'pin': 2, 'level': 0, '_c': 3, 'token': 'wrong-pass'})
    op, r = w.recv(want_id=3, timeout=15)
    check('WS 错误口令被拒', r.get('t') == 'error', json.dumps(r)[:120])

    w.send({'t': 'status', '_c': 4, 'token': TOKEN})
    op, r = w.recv(want_id=4, timeout=15)
    check('WS status', r.get('t') == 'status', '')

    w.send({'t': 'model_list', '_c': 5, 'token': TOKEN})
    op, r = w.recv(want_id=5, timeout=15)
    items = r.get('items', [])
    check('WS model_list 含 default.ain',
          any('default.ain' in i['name'] for i in items), json.dumps(r)[:140])

    w.send({'t': 'model_load', 'path': '/models/default.ain', '_c': 6, 'token': TOKEN})
    op, r = w.recv(want_id=6, timeout=30)
    check('WS 加载 v2 模型成功',
          r.get('ok') is True and r.get('in') == 264, json.dumps(r)[:200])
    w.s.close()


def t_model_upload():
    p = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'data', 'models', 'default.ain')
    blob = open(p, 'rb').read()
    B = '----smokeboundary1234'
    body = (f'--{B}\r\nContent-Disposition: form-data; name="file"; filename="smoke.ain"\r\n'
            f'Content-Type: application/octet-stream\r\n\r\n').encode() + blob + f'\r\n--{B}--\r\n'.encode()
    st, resp = http('/api/upload?token=' + TOKEN + '&name=smoke.ain', data=body,
                    boundary=B, timeout=60)
    j = json.loads(resp) if st == 200 else {}
    check('multipart 上传模型并自动加载', j.get('ok') is True, f'{st} {resp[:180]}')
    st, resp = http('/api/cmd', data=b't=model_del&path=/models/smoke.ain&token=' + TOKEN.encode(), timeout=20)
    check('删除上传的模型', b'"ok":true' in resp or b'"ok": true' in resp, resp[:120])


def t_write_route():
    payload = b'<!doctype html><title>probe</title>'
    st, resp = http('/api/write?token=' + TOKEN + '&path=/probe.html', data=payload, timeout=20)
    j = json.loads(resp) if st in (200, 400) else {}
    check('raw body 写文件 /probe.html', j.get('ok') is True, f'{st} {resp[:160]}')
    st, body = http('/probe.html')
    check('写进去的文件可被静态服务读到', st == 200 and b'probe' in body, str(st))
    st, resp = http('/api/cmd', data=b't=fs_del&path=/probe.html&token=' + TOKEN.encode(), timeout=20)
    check('删除 probe.html', b'"ok":true' in resp or b'"ok": true' in resp, resp[:100])
    st, resp = http('/api/write?token=bad&path=/x.html', data=b'zz', timeout=20)
    check('写文件错误口令被拒', st == 400, str(st))


def t_cmd_route():
    st, resp = http('/api/cmd', data=b't=scan&token=' + TOKEN.encode(), timeout=60)
    j = json.loads(resp) if st == 200 else {}
    check('REST /api/cmd t=scan', st == 200 and 'devices' in j, f'{st} {resp[:120]}')
    st, resp = http('/api/parts')
    j = json.loads(resp) if st == 200 else {}
    check('GET /api/parts 报告 OTA 槽位', st == 200 and j.get('slot', '').startswith('ota'), resp[:120])
    print(f"    运行槽={j.get('slot')} sketch={j.get('size',0)//1024}KB")


def main():
    global BASE, TOKEN
    if len(sys.argv) < 2:
        print(__doc__); return 1
    host = sys.argv[1]
    if len(sys.argv) > 2: TOKEN = sys.argv[2]
    BASE = host if host.startswith('http') else 'http://' + host
    print(f'目标 {BASE}  token={TOKEN}\n')
    print('— 静态站点 / 状态')
    t_static()
    print('— 对话意图路由')
    t_chat()
    print('— WebSocket 协议')
    t_ws()
    print('— 模型上传')
    t_model_upload()
    print('— 文件写入 / REST')
    t_write_route()
    t_cmd_route()

    bad = [n for n, ok, _ in RESULTS if not ok]
    print(f'\n===== {len(RESULTS) - len(bad)}/{len(RESULTS)} 通过 =====')
    if bad:
        print('失败：')
        for n in bad: print('  -', n)
        return 2
    return 0


if __name__ == '__main__':
    sys.exit(main())
