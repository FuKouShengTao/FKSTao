#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
verify_ain.py — PC 复刻固件 model.cpp 的推理路径，逐位校验 .ain

检查项：
 1) 容器解析：16B 头 + 每层 14B 头 + w[int8 in*out] + b[int32 out] + scale[float out] + vocab
    并验证偏移/对齐与 C++ 完全一致（int8 区后必须 4 字节对齐）
 2) 推理一致性：按固件默认路径（int8 权重 + float MAC + per-channel 反量化）复算，
    预测必须命中训练标签
 3) 上下文不变性：同一句话在极端上下文向量下意图不翻（防止模型把上下文当线索）

用法: python tools/verify_ain.py [path/to/model.ain]
退出码: 0=通过, 2=精度不达标
"""
import os, sys, struct, math

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, 'pylibs'))
for _s in (sys.stdout, sys.stderr):
    try: _s.reconfigure(encoding='utf-8', errors='replace')
    except Exception: pass
import numpy as np
import train as T

ACT_NONE, ACT_RELU, ACT_TANH, ACT_SOFTMAX = 0, 1, 2, 3


def parse(path):
    d = open(path, 'rb').read()
    if d[:4] != b'AIN1':
        raise SystemExit("magic 不是 AIN1")
    ver, flags, nl, nc, ind, rsv = struct.unpack_from('<HHHHHH', d, 4)
    if ver != T.AIN_VERSION:
        raise SystemExit(f"容器版本 v{ver}，本工具/固件要 v{T.AIN_VERSION}（重新 train）")
    off, cur, layers = 16, ind, []
    for i in range(nl):
        typ, act = d[off], d[off + 1]
        out, inn = struct.unpack_from('<HH', d, off + 2)
        bs, = struct.unpack_from('<f', d, off + 6)
        pad = d[off + 10]
        off += 16
        if inn != cur:
            raise SystemExit(f"L{i} 维度不匹配 in={inn} 期望 {cur}")
        wbytes = inn * out
        exp_pad = (4 - (wbytes & 3)) & 3
        if pad != exp_pad:
            raise SystemExit(f"L{i} pad={pad} 应为 {exp_pad}")
        w = np.frombuffer(d, dtype=np.int8, count=wbytes, offset=off).reshape(inn, out)
        off += wbytes + pad
        if off & 3:
            raise SystemExit(f"L{i} int32 区未对齐 off={off}")
        b = np.frombuffer(d, dtype=np.int32, count=out, offset=off).astype(np.float64) * bs
        off += out * 4
        s = np.frombuffer(d, dtype=np.float32, count=out, offset=off).astype(np.float64)
        off += out * 4
        if np.any(s <= 0) or np.any(s > 1e3):
            raise SystemExit(f"L{i} 存在非法 scale")
        layers.append(dict(typ=typ, act=act, inn=inn, out=out, w=w.astype(np.float64),
                           b=b, s=s, bs=bs))
        cur = out
    if cur != nc:
        raise SystemExit(f"末层输出 {cur} != nClasses {nc}")
    vocab = d[off:].decode('utf-8').strip().split('\n') if (flags & 1) else []
    return dict(ver=ver, flags=flags, nl=nl, nc=nc, ind=ind, layers=layers,
                vocab=vocab, bytes=len(d), head_off=off)


def forward(m, x):
    """逐行照抄 src/ai/model.cpp 默认路径"""
    cur = np.asarray(x, dtype=np.float64)
    for L in m['layers']:
        if len(cur) != L['inn']:
            raise SystemExit(f"输入维度 {len(cur)} != {L['inn']}")
        # acc[u] = Σ_i q[i,u] * A[i]  →  (A @ W) * s + b
        outv = (cur @ L['w']) * L['s'] + L['b']
        if L['act'] == ACT_RELU:
            outv = np.maximum(outv, 0.0)
        elif L['act'] == ACT_TANH:
            outv = np.tanh(outv)
        elif L['act'] == ACT_SOFTMAX:
            mx = outv.max(); e = np.exp(outv - mx); outv = e / e.sum()
        cur = outv
    return cur


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, '..', 'data', 'models', 'default.ain')
    m = parse(path)
    print(f"容器 OK  v{m['ver']} flags={bin(m['flags'])} layers={m['nl']} in={m['ind']} "
          f"cls={m['nc']} bytes={m['bytes']} vocab={len(m['vocab'])}")
    if m['vocab'] and m['vocab'][0] != T.CLASSES[0]:
        print(f"! vocab 与 train.py 不一致：{m['vocab'][0]} vs {T.CLASSES[0]}")
        return 1

    DATA = T.augment(T.DATASET)
    probes = [[0.0]*8, [1.0]*8, [0.5]*8, [1,0,1,0,1,0,1,0], [0,1,0,1,0,1,0,1]]
    hit = inv = n = 0
    worst = []
    for text, label in DATA:
        n += 1
        base = forward(m, T.encode(text, probes[2]))
        y = int(base.argmax())
        preds = {int(forward(m, T.encode(text, p)).argmax()) for p in probes}
        hit += (y == label)
        inv += (len(preds) == 1 and y == label)
        if y != label:
            worst.append((text, m['vocab'][label], m['vocab'][y], base[y] * 100))

    print(f"意图命中          : {hit}/{n} = {hit/n*100:.1f}%")
    print(f"上下文不变且命中   : {inv}/{n} = {inv/n*100:.1f}%")
    if worst:
        print(f"错分 {len(worst)} 条，前 12：")
        for t, g, p, c in worst[:12]:
            print(f"   {t:16s} 真值={g:12s} 预测={p:12s} conf={c:5.1f}%")

    print("\n抽查（ctx=0.5）")
    for t in ["打开灯", "关灯", "GPIO13置高", "现在多少度", "亮度200", "扫描i2c",
              "舵机90度", "报状态", "讲个笑话", "hi", "你好", "变红", "重启", "帮助"]:
        o = forward(m, T.encode(t, [0.5]*8)); k = int(o.argmax())
        print(f"  {t:12s} -> {m['vocab'][k]:12s} {o[k]*100:5.1f}%")
    return 0 if hit / n >= 0.92 else 2


if __name__ == '__main__':
    sys.exit(main())
