#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""add_identity.py — 幂等地把 identity 类接进 train.py / 前端文案（UTF-8 安全）"""
import io, re, sys
try: sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception: pass

P = 'tools/train.py'
s = io.open(P, encoding='utf-8').read()
orig = s

# 1) 把被归到 unknown(18) 的「你是谁」移到 identity(19)
s = s.replace('("blablabla", 18), ("你是谁", 18),', '("blablabla", 18),')
if '("你是谁", 19)' not in s:
    block = ('    # identity（追加类 id 19；固件 RULES[] 与 vocab 顺序以此为契约）\n'
             '    ("你是谁", 19), ("你叫什么", 19), ("你的名字", 19), ("芙桃", 19),\n'
             '    ("自我介绍", 19), ("介绍一下你自己", 19), ("who are you", 19),\n'
             '    ("你叫啥", 19), ("名字是什么", 19), ("报上名来", 19),\n')
    # 插到 DATASET 列表收尾的 "]" 之前（找 unknown 段的最后一行）
    m = re.search(r'(    \("[^\n]*", 18\)[^\n]*\n)(\])', s)
    assert m, '未找到 DATASET unknown 段结尾'
    s = s[:m.end(1)] + block + s[m.end(1):]

io.open(P, 'w', encoding='utf-8', newline='\n').write(s)
print('train.py:', 'changed' if s != orig else 'no-op')

# 2) 自检
import ast
CL = ast.literal_eval('[' + re.search(r'CLASSES = \[(.*?)\]', s, re.S).group(1) + ']')
print('CLASSES =', len(CL), CL[-3:])
ids = set(int(x) for x in re.findall(r'\(\s*"[^"]*"\s*,\s*(\d+)\s*\)', s))
print('DATASET 用到的 label:', sorted(ids))
assert max(ids) < len(CL), 'label 越界'

# 3) 前端文案：自称芙桃
ap = io.open('data/app.js', encoding='utf-8').read()
a2 = ap.replace("who === 'me' ? '你' : '板子'", "who === 'me' ? '你' : '芙桃'")
io.open('data/app.js', 'w', encoding='utf-8', newline='\n').write(a2)
print('app.js:', 'changed' if a2 != ap else 'no-op')

hp = io.open('data/index.html', encoding='utf-8').read()
h2 = hp.replace('<title>ESP32 · 本地 AI 控制台</title>',
                '<title>芙桃 · 本地 AI 控制台</title>')
h2 = h2.replace('<b>ESP32-AI</b>', '<b>芙桃</b>')
io.open('data/index.html', 'w', encoding='utf-8', newline='\n').write(h2)
print('index.html:', 'changed' if h2 != hp else 'no-op')
