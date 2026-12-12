#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
bench_story_limit.py — 本地故事机生成基准 / 极限压测

发一次 llm_gen，统计：首 token 延迟、总时长、token 数、tok/s、输出字节数、
生成前后 PSRAM 余量、设备是否中途重启（reset 计数 / uptime）。

用法:
  python tools\bench_story_limit.py [ip] [prompt] [tokens] [--no-eot] [--chars N]
"""
import base64
import json
import os
import socket
import struct
import sys
import time
import urllib.request


def status(ip):
    return json.loads(urllib.request.urlopen('http://%s/api/status' % ip, timeout=10)
                      .read().decode('utf-8', 'replace'))


class WS:
    def __init__(self, ip, timeout=15):
        self.s = socket.create_connection((ip, 80), timeout=timeout)
        key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall(('GET /ws HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\n'
                        'Connection: Upgrade\r\nSec-WebSocket-Key: %s\r\n'
                        'Sec-WebSocket-Version: 13\r\n\r\n' % (ip, key)).encode())
        buf = b''
        while b'\r\n\r\n' not in buf:
            c = self.s.recv(4096)
            if not c:
                raise SystemExit('WS 握手失败')
            buf += c
        self.buf = buf.split(b'\r\n\r\n', 1)[1]
        self.closed = False

    def _pong(self, payload):
        """回 pong。设备端每个客户端都设了 10 秒 keepAlive 心跳（web.cpp 1836 行），
        不回 pong 就会被判死连接清掉 —— 之后 llm_end 永远收不到，
        表现就是压测脚本一直干等到超时（踩过）。"""
        mask = os.urandom(4)
        n = len(payload)
        hdr = bytearray([0x8A])
        if n < 126:
            hdr.append(0x80 | n)
        elif n < 65536:
            hdr += bytes([0x80 | 126]) + struct.pack('>H', n)
        else:
            hdr += bytes([0x80 | 127]) + struct.pack('>Q', n)
        hdr += mask
        try:
            self.s.sendall(bytes(hdr) + bytes(b ^ mask[i % 4] for i, b in enumerate(payload)))
        except Exception:
            self.closed = True

    def send(self, obj):
        p = json.dumps(obj, ensure_ascii=False).encode()
        hdr = bytearray([0x81]); mask = os.urandom(4); n = len(p)
        if n < 126:
            hdr.append(0x80 | n)
        elif n < 65536:
            hdr += bytes([0x80 | 126]) + struct.pack('>H', n)
        else:
            hdr += bytes([0x80 | 127]) + struct.pack('>Q', n)
        hdr += mask
        self.s.sendall(bytes(hdr) + bytes(b ^ mask[i % 4] for i, b in enumerate(p)))

    def frames(self, timeout=1.0):
        self.s.settimeout(timeout)
        try:
            chunk = self.s.recv(65536)
        except socket.timeout:
            return []
        except OSError:
            return []
        if not chunk:
            return []
        self.buf += chunk
        out = []
        while len(self.buf) >= 2:
            op = self.buf[0] & 0x0F
            ln = self.buf[1] & 0x7F
            hdr = 2
            if ln == 126:
                if len(self.buf) < 4:
                    break
                ln = struct.unpack('>H', self.buf[2:4])[0]; hdr = 4
            elif ln == 127:
                if len(self.buf) < 10:
                    break
                ln = struct.unpack('>Q', self.buf[2:10])[0]; hdr = 10
            if len(self.buf) < hdr + ln:
                break
            data = self.buf[hdr:hdr + ln]; self.buf = self.buf[hdr + ln:]
            if op == 0x9:
                self._pong(data)
                continue
            if op == 0xA:
                continue
            if op == 0x8:
                self.closed = True
                return out
            try:
                out.append(json.loads(data.decode('utf-8', 'replace')))
            except Exception:
                pass
        return out


def run(ip, prompt, tokens, no_eot=False, chars=0, budget=900, quiet=False):
    st0 = status(ip)
    llm0 = st0.get('llm') or {}
    res = {'ip': ip, 'seq': llm0.get('seq'), 'tokens_req': tokens, 'no_eot': no_eot,
           'chars_req': chars, 'psram_before': st0.get('psramFreeKB'), 'reset_before': st0.get('reset')}
    t0 = time.time()
    ws = WS(ip)
    msg = {'t': 'llm_gen', 'text': prompt, 'tokens': tokens, 'token': 'esp32'}
    if no_eot:
        msg['no_eot'] = True
    if chars:
        msg['chars'] = chars
    ws.send(msg)
    text = ''; first = None; stats = None; err = None; marks = []
    while time.time() - t0 < budget:
        for m in ws.frames(0.2):
            t = m.get('t')
            if t == 'llm_tok':
                if first is None:
                    first = time.time() - t0
                text += m.get('s', '')
                marks.append((round(time.time() - t0, 1), len(text)))
            elif t == 'llm_end':
                stats = m
            elif t == 'error':
                err = m.get('msg')
        if stats or err:
            break
        # 兜底：已经开始吐字之后 30 秒没新 token 又没等到 llm_end，就当设备收工了
        if marks and (time.time() - t0 - marks[-1][0]) > 60:
            res['end_reason'] = 'silent_timeout'
            break
    res['wall_s'] = round(time.time() - t0, 2)
    res['first_tok_s'] = round(first, 2) if first is not None else None
    res['chars'] = len(text)
    if stats:
        res['toks'] = stats.get('toks')
        res['ms'] = stats.get('ms')
        res['tps'] = stats.get('tps')
    if err:
        res['error'] = err
    if marks:
        step = max(1, len(marks) // 12)
        res['marks'] = marks[::step]
    res['text_head'] = text[:60]
    res['text_tail'] = text[-40:]
    try:
        ws.s.close()
    except Exception:
        pass
    time.sleep(2)
    try:
        st1 = status(ip)
        res['psram_after'] = st1.get('psramFreeKB')
        res['reset_after'] = st1.get('reset')
        res['up_after'] = st1.get('up')
    except Exception as e:
        res['status_after_error'] = repr(e)
    if not quiet:
        print(json.dumps(res, ensure_ascii=False))
    return res, text, marks


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    flags = [a for a in sys.argv[1:] if a.startswith('--')]
    ip = args[0] if len(args) > 0 else '192.168.0.19'
    prompt = args[1] if len(args) > 1 else '芙桃'
    tokens = int(args[2]) if len(args) > 2 else 2000
    no_eot = '--no-eot' in flags
    chars = 0
    for f in flags:
        if f.startswith('--chars='):
            chars = int(f.split('=', 1)[1])
    res, text, marks = run(ip, prompt, tokens, no_eot=no_eot, chars=chars)
    print('---- 文本 %d 字 ----' % len(text))
    print(text[:300] + ('...' if len(text) > 300 else ''))


if __name__ == '__main__':
    main()
