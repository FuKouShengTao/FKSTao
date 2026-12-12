#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ple1_test_models.py — 造 PLE1 测试模型，用来摸底 ESP32-S3 的本地故事机生成极限

两种玩法：
  1) seq 版：拿一份真实权重不动，只把 PLE1 头里的 seq_len 改大（512/768/1024…），
     测「上下文 / 能写多长」的极限。固件里 run() 的循环条件是 pos < seq_len，
     所以 seq_len 直接决定一次能续多少 token；PSRAM 里 k/v cache = 2*L*S*D*4 随 S 线性涨。
  2) 规模版：合成随机权重的模型（V/D/L/F/P 可调），测「模型能有多大」的极限。

用法：
  python tools\ple1_test_models.py seq  --src release\model\story-zh-ppl8.48.bin --seq 512,768,1024 --out .tmp\limits
  python tools\ple1_test_models.py rand --dims 4096,192,8,4,640,64,256,128 --out .tmp\limits\rand_d192_l8.bin
  python tools\ple1_test_models.py calc --src release\model\story-zh-ppl8.48.bin --seq 256,512,768,1024,1536
"""
import argparse
import os
import random
import struct
import sys

try:
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception:
    pass

MAGIC = 0x504C4531
PSRAM_TOTAL = 8 * 1024 * 1024


def read_head(path):
    with open(path, 'rb') as f:
        head = f.read(40)
    if struct.unpack('<I', head[:4])[0] != MAGIC:
        raise SystemExit('不是 PLE1：%s' % path)
    dims = list(struct.unpack('<8i', head[4:36]))
    rope = struct.unpack('<f', head[36:40])[0]
    return dims, rope


def model_bytes(dims):
    """按 PLE1 排布算模型应有字节数（与固件 modelBytes() 同口径）"""
    V, D, L, H, F, P, S, G = dims

    def qt(rows, cols):
        n_groups = (cols + G - 1) // G
        row_bytes = (cols + 1) // 2
        return 4 + rows * row_bytes + rows * n_groups * 2

    n = 4 + 32 + 4
    n += qt(V, D)                 # tok_emb
    n += qt(L * P, D)             # ple_model_proj
    n += P * 4                    # ple_proj_norm
    n += qt(V, L * P)             # ple_table
    for _ in range(L):
        n += D * 4                # attn_norm
        n += qt(3 * D, D)         # qkv
        n += qt(D, D)             # attn_proj
        n += D * 4                # ffn_norm
        n += qt(F, D)             # gate
        n += qt(F, D)             # up
        n += qt(D, F)             # down
        n += qt(P, D)             # ple_gate
        n += qt(D, P)             # ple_proj
        n += D * 4                # ple_norm
    n += D * 4                    # out_norm
    return n


def psram_need(dims):
    """固件 ensure_loaded() 的 PSRAM 账：模型副本 + int8 输出头 + 推理暂存（含 k/v cache）"""
    V, D, L, H, F, P, S, G = dims
    mb = model_bytes(dims)
    head = V * D + V * 4                     # s_head_w8 + s_head_scale8
    scratch = (D * 4 + max(F, D) * 4 + 3 * D * 4 + D * 4 + F * 4 + max(P, F) * 4
               + 3 * (L * P * 4) + V * 4 + S * 4)
    kv = 2 * L * S * D * 4
    return {'model': mb, 'head': head, 'scratch': scratch, 'kv': kv, 'total': mb + head + scratch + kv}


def fmt(n):
    return '%.2f MB' % (n / 1048576.0)


def patch_seq(src, dst, seq):
    data = bytearray(open(src, 'rb').read())
    dims = list(struct.unpack('<8i', data[4:36]))
    dims[6] = seq
    data[4:36] = struct.pack('<8i', *dims)
    open(dst, 'wb').write(bytes(data))
    return dims


def gen_rand(dims, rope=10000.0, scale=0.03, seed=42, out=None):
    V, D, L, H, F, P, S, G = dims
    rng = random.Random(seed)
    buf = bytearray()
    buf += struct.pack('<I', MAGIC)
    buf += struct.pack('<8i', V, D, L, H, F, P, S, G)
    buf += struct.pack('<f', rope)

    def qt(rows, cols):
        n_groups = (cols + G - 1) // G
        row_bytes = (cols + 1) // 2
        b = bytearray()
        b += struct.pack('<i', G)
        for _ in range(rows):
            b += bytes(rng.getrandbits(8) for _ in range(row_bytes))
        for _ in range(rows * n_groups):
            b += struct.pack('<e', scale)
        return bytes(b)

    def ones(n):
        return b''.join(struct.pack('<f', 1.0) for _ in range(n))

    buf += qt(V, D)
    buf += qt(L * P, D)
    buf += ones(P)
    buf += qt(V, L * P)
    for _ in range(L):
        buf += ones(D)
        buf += qt(3 * D, D)
        buf += qt(D, D)
        buf += ones(D)
        buf += qt(F, D)
        buf += qt(F, D)
        buf += qt(D, F)
        buf += qt(P, D)
        buf += qt(D, P)
        buf += ones(D)
    buf += ones(D)
    if out:
        open(out, 'wb').write(bytes(buf))
    return len(buf)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('mode', choices=['seq', 'rand', 'calc'])
    ap.add_argument('--src', default=r'release\model\story-zh-ppl8.48.bin')
    ap.add_argument('--seq', default='512')
    ap.add_argument('--dims', default='4096,128,6,4,415,64,256,128')
    ap.add_argument('--out', default=r'.tmp\limits')
    ap.add_argument('--seed', type=int, default=42)
    a = ap.parse_args()

    if a.mode == 'calc':
        dims, rope = read_head(a.src)
        print('src: %s  dims=%s rope=%s' % (a.src, dims, rope))
        for s in [int(x) for x in a.seq.split(',')]:
            d = list(dims); d[6] = s
            n = psram_need(d)
            print('  S=%-5d 模型 %-8s 输出头 %-8s 暂存 %-8s kv %-9s 合计 %-8s %s'
                  % (s, fmt(n['model']), fmt(n['head']), fmt(n['scratch']), fmt(n['kv']),
                     fmt(n['total']), 'OK' if n['total'] < PSRAM_TOTAL else '超 8MB PSRAM'))
        return

    os.makedirs(a.out, exist_ok=True)
    if a.mode == 'seq':
        for s in [int(x) for x in a.seq.split(',')]:
            dst = os.path.join(a.out, 'test_seq%d.bin' % s)
            dims = patch_seq(a.src, dst, s)
            n = psram_need(dims)
            print('生成 %s  dims=%s' % (dst, dims))
            print('   预计 PSRAM 占用 %s（kv %s）%s'
                  % (fmt(n['total']), fmt(n['kv']), 'OK' if n['total'] < PSRAM_TOTAL else '超限'))
    else:
        dims = [int(x) for x in a.dims.split(',')]
        dst = a.out if a.out.lower().endswith('.bin') else os.path.join(a.out, 'rand.bin')
        n = gen_rand(dims, seed=a.seed, out=dst)
        print('生成 %s  dims=%s  大小 %s' % (dst, dims, fmt(n)))
        need = psram_need(dims)
        print('   预计 PSRAM 占用 %s（模型 %s / kv %s）%s'
              % (fmt(need['total']), fmt(need['model']), fmt(need['kv']),
                 'OK' if need['total'] < PSRAM_TOTAL else '超限'))


if __name__ == '__main__':
    main()
