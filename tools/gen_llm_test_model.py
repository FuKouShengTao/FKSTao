#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
gen_llm_test_model.py — 生成一个「合法但随机」的 PLE1 测试模型

用途：yuexiajiayan/esp32-ai-idf 的固件要求 model 分区（0x210000）里有一份
PLE1 格式模型，仓库不带（要 GPU 训练）。这个脚本按 main/llm.h 的二进制格式
合成一个小模型（约 275KB，随机 int4 权重），让测试固件能跑通完整推理链路：
flash mmap → PSRAM 分配 → 双核输出头 → 贪心解码 → tok/s 统计。
输出的是乱码中文 —— 这是**硬件自检模型**，不是语言模型；
真实中文生成需要用原仓库的 train_zh 流程训练并 export model.bin 后重烧 0x210000。

格式（见 idf-test/src/llm.h llm_load）：
  "PLE1" | 8×i32 (vocab,dim,layers,heads,ffn,ple_dim,seq,group) | f32 rope_theta
  然后按固定顺序排张量，每个 int4 张量 = i32 group + rows*row_bytes nibbles
  + rows*n_groups fp16 scales；f32 张量直接排。

用法: python tools\gen_llm_test_model.py [输出路径]
"""
import math
import random
import struct
import sys

try:
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception:
    pass

# 与 vocab.h 的 VOCAB_N 对齐；维度缩小到能快速跑完（真实模型 D=128 L=6）
V, D, L, H, F, P, S, G = 4096, 64, 2, 4, 128, 16, 256, 32
ROPE = 10000.0
SCALE = 0.03          # 权重缩放：小到不炸，大到有梯度
OUT = sys.argv[1] if len(sys.argv) > 1 else r'D:\esp32\idf-test\model.bin'

rng = random.Random(42)


def fp16(x):
    return struct.pack('<e', x)


def qt(rows, cols, scale=SCALE):
    """一个 int4 张量：i32 group + nibble codes + fp16 per-group scales"""
    n_groups = (cols + G - 1) // G
    row_bytes = (cols + 1) // 2
    out = bytearray()
    out += struct.pack('<i', G)
    for _ in range(rows):
        row = bytearray(rng.getrandbits(8) for _ in range(row_bytes))
        # 让 nibble 落在 0..15（天然满足），偏置一点低值让权重均值近 0
        out += row
    for _ in range(rows * n_groups):
        out += fp16(scale)
    return bytes(out)


def fs(values):
    return b''.join(struct.pack('<f', v) for v in values)


def ones(n):
    return fs([1.0] * n)


buf = bytearray()
buf += struct.pack('<I', 0x504C4531)                      # "PLE1"
buf += struct.pack('<8i', V, D, L, H, F, P, S, G)
buf += struct.pack('<f', ROPE)

buf += qt(V, D)                                           # tok_emb [V,D]
buf += qt(L * P, D)                                       # ple_model_proj [L*P,D]
buf += ones(P)                                            # ple_proj_norm [P]
buf += qt(V, L * P)                                       # ple_table [V,L*P]
for _ in range(L):
    buf += ones(D)                                        # attn_norm
    buf += qt(3 * D, D)                                   # qkv [3D,D]
    buf += qt(D, D)                                       # attn_proj [D,D]
    buf += ones(D)                                        # ffn_norm
    buf += qt(F, D)                                       # gate [F,D]
    buf += qt(F, D)                                       # up [F,D]
    buf += qt(D, F)                                       # down [D,F]
    buf += qt(P, D)                                       # ple_gate [P,D]
    buf += qt(D, P)                                       # ple_proj [D,P]
    buf += ones(D)                                        # ple_norm
buf += ones(D)                                            # out_norm [D]

with open(OUT, 'wb') as f:
    f.write(buf)

print('模型已生成: %s' % OUT)
print('  维度: V=%d D=%d L=%d H=%d F=%d P=%d S=%d group=%d' % (V, D, L, H, F, P, S, G))
print('  大小: %d B (%.1f KB) — 放在 0x210000，不会碰芙桃的 app1/spiffs' % (len(buf), len(buf) / 1024))
print('  性质: 随机权重 → 输出乱码中文，用于验证推理链路与硬件，不是语言模型')
