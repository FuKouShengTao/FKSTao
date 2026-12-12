#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ctx_flip.py — 定位「同一句话在不同设备上下文翻转意图」的句子与类别

verify_ain 报出的上下文不变性下降（99.5% -> 93.1%）意味着模型把
设备上下文当成了分类线索；而真实运行时上下文一直在变（uptime/heap/RSSI
每分钟都不同），这类句子在板子上的表现就会时好时坏。
"""
import os, sys
from collections import defaultdict
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, 'pylibs'))     # 必须绝对路径：numpy 靠它定位 .libs
try: sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception: pass
import numpy as np
import train as T
import verify_ain as V

model_path = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
    HERE, '..', 'data', 'models', 'default.ain')
m = V.parse(model_path)

# 与训练端同一批分布，另外加两组更极端的
PROBES = [[0.0]*8, [1.0]*8, [0.5]*8,
          [1, 0, 1, 0, 1, 0, 1, 0], [0, 1, 0, 1, 0, 1, 0, 1]]
DATA = T.augment(T.DATASET)

flip = defaultdict(list)
hit = 0
for t, l in DATA:
    preds = {}
    for p in PROBES:
        o = V.forward(m, T.encode(t, p))
        preds[int(o.argmax())] = True
    base = int(V.forward(m, T.encode(t, PROBES[2])).argmax())
    hit += (base == l)
    if len(preds) > 1:
        flip[T.CLASSES[l]].append((t, sorted(T.CLASSES[k] for k in preds)))

print(f'句子 {len(DATA)}  基础命中 {hit} ({hit/len(DATA)*100:.1f}%)')
n = sum(len(v) for v in flip.values())
print(f'上下文抖动导致意图翻转: {n} 条 ({n/len(DATA)*100:.1f}%)\n')
for k, v in sorted(flip.items(), key=lambda kv: -len(kv[1]))[:12]:
    t, ps = v[0]
    print(f'  {k:12s} 共{len(v):3d}  例「{t}」-> {ps}')

print('\n翻转率 top 类 = 模型在该类上依赖了上下文数值特征。')
print('修法：加大 CTX_AUG（训练时每句配多份上下文）或对 ctx 维度做 masking，'
      '让文本项占据决策。')
