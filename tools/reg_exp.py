#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
reg_exp.py — 泛化实验：什么能把留出集从 ~69% 抬起来（README §7 的复现脚本）

测过的两个方向，结论都是「无效」，这正是 README 里写下那条局限的依据。

重要教训（别重犯）：这个脚本最初的版本自己重写了一份训练循环，
把 train.py 用的 Adam 换成了朴素 SGD，扫出来 train 只有 43%，
我一度据此下结论说「权重衰减让模型欠拟合」。那是我的实验代码坏了，
不是权重衰减的效果。现在必须调用 T.Net.train 的真实路径，
只把 wd 作为参数传进去。

用法: python tools/reg_exp.py
"""
import os, sys, random
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, 'pylibs'))
try:
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception:
    pass
import numpy as np
import train as T

DS = T.augment(T.DATASET)
C = T.CLASSES
ho = [i for i in range(len(DS)) if i % 5 == 4]
tr = [i for i in range(len(DS)) if i % 5 != 4]


def features(idx, rng, aug=3):
    X, Y = [], []
    for i in idx:
        t, l = DS[i]
        for _ in range(aug):
            X.append(T.encode(t, T.rand_ctx(rng))); Y.append(l)
    return np.asarray(X), np.asarray(Y)


Xt, Yt = features(tr, random.Random(7))
# 留出评估固定 ctx，把上下文抖动从指标里排除掉
Xh = np.asarray([T.encode(DS[i][0], [0.5] * 8) for i in ho])
Yh = np.asarray([DS[i][1] for i in ho])
print(f"训练句 {len(tr)}（×3 上下文 = {len(Xt)} 向量），留出 {len(ho)} 句\n")

print("A) decoupled weight decay（train.py 真实 Adam+QAT 路径，只加 wd）")
for wd in (0.0, 1e-4, 5e-4, 2e-3, 1e-2):
    net = T.Net(len(C))
    net.train(Xt, Yt, 400, 0.05, report=0, qat_from=0.30, wd=wd)
    a_tr, a_ho = net.evalq(Xt, Yt), net.evalq(Xh, Yh)
    print(f"   wd={wd:<7g} train={a_tr*100:5.1f}%  held-out={a_ho*100:5.1f}%  "
          f"gap={(a_tr-a_ho)*100:4.1f}pt  absmaxW1={np.abs(net.W1).max():.2f}  "
          f"absmaxW2={np.abs(net.W2).max():.2f}")

print("\nB) 缩隐层（降低容量，看是否缓解记忆词面）")
saved = T.HIDDEN
for hid in (12, 16, 24, 32, 48):
    T.HIDDEN = hid
    net = T.Net(len(C))
    net.train(Xt, Yt, 400, 0.05, report=0, qat_from=0.30)
    a_tr, a_ho = net.evalq(Xt, Yt), net.evalq(Xh, Yh)
    print(f"   hid={hid:3d} 参数={264*hid+hid*len(C):6d}  train={a_tr*100:5.1f}%  "
          f"held-out={a_ho*100:5.1f}%  gap={(a_tr-a_ho)*100:4.1f}pt")
T.HIDDEN = saved

print("""
结论：train 恒 100%，held-out 稳定在 63~69%，wd 与隐层宽度都不改变它。
所以瓶颈不是过拟合/容量，而是 264 维哈希词袋的表示能力 ——
留出句用的是训练中没出现过的词，模型只能整句记忆，正规化救不了表示。
要突破得换特征（子词 / embedding）或大幅增加真实句子。
也正因为这个上限不会消失，固件里的「模型 vs 规则 分歧门控」是必需项：
错误是结构性的，而模型的输出直接驱动引脚。
""")
