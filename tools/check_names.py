#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""check_names.py — 校验固件 RULES[] 名字/顺序 与 train.py CLASSES 逐位一致"""
import ast, re, sys
try: sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception: pass

c = open('src/ai/engine.cpp', encoding='utf-8').read()
rules = re.findall(r'\{\{[^{}]*\},\s*(\d+),\s*"(\w+)"\}', c)
cpp = {int(i): n for i, n in rules}
t = open('tools/train.py', encoding='utf-8').read()
CL = ast.literal_eval('[' + re.search(r'CLASSES = \[(.*?)\]', t, re.S).group(1) + ']')
print('RULES 条数:', len(cpp), ' id:', sorted(cpp))
print('CLASSES 条数:', len(CL))
# 约定：RULES[] 只列「有关键词证据」的意图，故意不含 unknown ——
# 规则引擎无命中时返回 id=-1 / name="unknown"，正好对上 CLASSES 里的 unknown。
# 所以 RULES 里缺失的 id 必须且只能叫 unknown，其他都算错位。
bad = []
for i in range(len(CL)):
    if cpp.get(i) is None:
        if CL[i] != 'unknown':
            bad.append((i, '<缺失>', CL[i]))
    elif cpp[i] != CL[i]:
        bad.append((i, cpp[i], CL[i]))
if bad:
    print('★ 不一致:', bad); sys.exit(1)
print('✓ 逐位一致（unknown 由 ruleFallback 的无命中分支承担）')
print('  CLASSES:', CL)
# engine.cpp 里的 I == "xxx" 分支覆盖检查
branches = set(re.findall(r'I == "(\w+)"', c))
miss = [n for n in CL if n not in branches and n != 'unknown']
print('chat() 分支缺失（除 unknown 走 default）:', miss if miss else '无')
