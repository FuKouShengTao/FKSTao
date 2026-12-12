#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
heldout.py — 留出集诊断：按真值类分组看错误，并对比正则化设置

回答的问题：留出集 63.8% 到底是「句子多样性不足」还是「模型过拟合」。
"""
import os, sys, random, math
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, 'pylibs'))
try:
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception:
    pass
import numpy as np
import train as T
from collections import Counter, defaultdict

AUG = int(os.environ.get("CTX_AUG", "3"))
EPOCHS = int(os.environ.get("EPOCHS", "700"))


def mk(idx, r, aug=AUG):
    X, Y = [], []
    for i in idx:
        t, l = DS[i]
        for _ in range(aug):
            X.append(T.encode(t, T.rand_ctx(r))); Y.append(l)
    return np.asarray(X), np.asarray(Y)


DS = T.augment(T.DATASET)
C = T.CLASSES
ho = [i for i in range(len(DS)) if i % 5 == 4]
tr = [i for i in range(len(DS)) if i % 5 != 4]
print(f"句子 {len(DS)}  训练 {len(tr)}  留出 {len(ho)}")

Xt, Yt = mk(tr, random.Random(7))
net = T.Net(len(C))
net.train(Xt, Yt, EPOCHS, 0.05, report=0, qat_from=0.30)
a_tr = net.evalq(Xt, Yt)

# 留出集按句子（ctx 固定 0.5）评估并收集错误
errs = defaultdict(list)
for i in ho:
    t, l = DS[i]
    x = np.asarray([T.encode(t, [0.5] * 8)])
    _, _, p, _, _ = net.fwd(x)
    pr = int(p[0].argmax())
    if pr != l:
        errs[C[l]].append((t, C[pr], round(float(p[0][pr]), 3)))
a_ho = 1 - len([1 for v in errs.values() for _ in v]) / len(ho)
print(f"train {a_tr*100:.1f}%   held-out {a_ho*100:.1f}%\n")

print("留出集错误（按真值类）:")
for k, v in sorted(errs.items(), key=lambda kv: -len(kv[1])):
    print(f"  {k:12s} 错 {len(v):2d}: " + "; ".join(f"{t}→{p}({c})" for t, p, c in v[:4]))

cnt = Counter(l for i, l in [(i, DS[i][1]) for i in tr])
print("\n训练集每类句子数: " + ", ".join(f"{C[i]}:{cnt[i]}" for i in range(len(C))))

# 类名 token 是否与句子共享：故意造一个跨类共享词看是否被误分
print("\n歧义探针:")
for t in ["关闭GPIO2", "把亮度调暗", "读GPIO34", "亮度200", "变红", "灯是红色的"]:
    x = np.asarray([T.encode(t, [0.5] * 8)])
    _, _, p, _, _ = net.fwd(x)
    pr = int(p[0].argmax())
    print(f"  {t:12s} → {C[pr]:12s} {float(p[0][pr]):.3f}")
