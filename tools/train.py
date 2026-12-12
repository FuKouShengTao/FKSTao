#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
train.py — PC 端训练意图分类 MLP，导出板子直读的 .ain（AIN1 容器）

与固件严格对齐（改任何一边都要重训 + 重跑 verify_ain.py）：
  * FNV-1a 32bit 哈希
  * token 规则：ASCII 连续字母数字 = 1 token；非 ASCII 每字节序列 1 token
  * 权重：unigram 1.0 / bigram 1.6，L2 归一化，再接 8 维设备上下文
  * 特征维度 FEAT = H_DIM(256) + C_DIM(8) = 264
  * AIN1 容器：16B 头 + 每层 18B 头 + int8 权重(行主序 w[i*out+u]) + Q15 偏置 + vocab

关于量化（实测结论，别退回旧方案）：
  - per-tensor int8：单个离群权重就把整张量的格点分辨率压没，float 99% 的模型
    量化后只剩 50%。
  - 所以 AIN1 v2 用 **per-output-channel** scale，每列独立 absmax。
  - 另外训练后半程开 QAT（fake-quant + STE），让权重主动适应格点。

用法:
    python tools/train.py                        # 内置模板数据集
    python tools/train.py -e 800 -o data/models/default.ain
    python tools/train.py --dataset my.jsonl     # 每行 {"text":…,"label":…}
"""
from __future__ import annotations
import argparse, json, math, os, struct, sys, random

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, 'pylibs'))
for _s in (sys.stdout, sys.stderr):
    try: _s.reconfigure(encoding='utf-8', errors='replace')
    except Exception: pass

import numpy as np

H_DIM   = 256
C_DIM   = 8
FEAT    = H_DIM + C_DIM
HIDDEN  = 48
AIN_VERSION = 2                # 2 = per-channel scales

# ============================================================ 特征编码
def fnv1a(b: bytes) -> int:
    h = 0x811C9DC5
    for x in b:
        h ^= x
        h = (h * 0x01000193) & 0xFFFFFFFF
    return h

def _is_word(c: str) -> bool:
    return ('a' <= c <= 'z') or ('A' <= c <= 'Z') or ('0' <= c <= '9')

def _char_len(b: int) -> int:
    if b >= 0xF0: return 4
    if b >= 0xE0: return 3
    if b >= 0xC0: return 2
    return 1

def tokenize(raw: bytes):
    """(offset,len) 列表，与固件 features.cpp:tokenize() 逐字节一致"""
    toks, i, n = [], 0, len(raw)
    while i < n and len(toks) < 64:
        b = raw[i]
        if b < 0x80:
            if not _is_word(chr(b)):
                i += 1; continue
            s = i
            while i < n and raw[i] < 0x80 and _is_word(chr(raw[i])): i += 1
            toks.append((s, i - s))
        else:
            adv = _char_len(b)
            if i + adv > n: adv = n - i
            toks.append((i, adv)); i += adv
    return toks

def rand_ctx(rng: random.Random, jitter=True, mask=0.0):
    """
    8 维设备上下文的采样分布，对应固件 collectContext() 的归一化结果。

    mask：以该概率把整个上下文段清零（训练时随机）。样本少的类
    （reboot/help/time 各 10-12 条）文本信号弱，模型会退而依赖上下文数值，
    实测 6.9% 的句子在不同上下文下意图翻转（tools/ctx_flip.py）。
    随机 masking 让「上下文可用」变成不可靠线索，逼模型回到文本。
    """
    base = [0.5, 0.75, 0.846, 0.375, 0.377, 0.0, 0.0, 0.3]
    if mask and rng.random() < mask:
        return [0.0] * 8
    if not jitter:
        return list(base)
    out = []
    for i, b in enumerate(base):
        if i in (5, 6):
            out.append(1.0 if rng.random() < 0.35 else 0.0)
        else:
            out.append(max(0.0, min(1.0, b + rng.uniform(-0.45, 0.45))))
    return out

def encode(text: str, ctx=None) -> list:
    raw = text.encode('utf-8')
    toks = tokenize(raw)
    v = [0.0] * FEAT
    for off, ln in toks:
        v[fnv1a(raw[off:off + ln].lower()) % H_DIM] += 1.0
    for a in range(len(toks) - 1):
        o1, l1 = toks[a]; o2, l2 = toks[a + 1]
        if o1 + l1 != o2 or l1 + l2 > 23: continue
        v[fnv1a(raw[o1:o1 + l1 + l2].lower()) % H_DIM] += 1.6
    nrm = math.sqrt(sum(x * x for x in v[:H_DIM]))
    if nrm > 0:
        for i in range(H_DIM): v[i] /= nrm
    ctx = ctx if ctx is not None else [0.5] * C_DIM
    for i in range(C_DIM):
        v[H_DIM + i] = max(0.0, min(1.0, ctx[i]))
    return v

# ============================================================ 数据集
# 顺序即契约：固件 RULES[] 与 .ain 的 vocab 都按这个下标定意图，
# 新增类别一律追加在末尾（别插中间、别按字母排序，否则板上分类全错位）。
CLASSES = ['light_on', 'light_off', 'brightness', 'color', 'temperature', 'light_level',
           'status', 'read_pin', 'write_pin', 'reboot', 'wifi', 'greeting', 'help',
           'time', 'servo', 'scan', 'model', 'log', 'unknown', 'identity', 'smalltalk',
           'calculate']

DATASET = [
    ("打开灯", 0), ("把灯打开", 0), ("开一下灯", 0), ("开灯", 0), ("点亮LED", 0),
    ("启动风扇", 0), ("light on", 0), ("turn on the light", 0), ("on", 0), ("打开GPIO2", 0),
    ("关闭灯", 1), ("把灯关掉", 1), ("关灯", 1), ("熄灭LED", 1), ("停止风扇", 1),
    ("light off", 1), ("turn off the light", 1), ("off", 1), ("关闭GPIO2", 1),
    ("亮度200", 2), ("调亮一点", 2), ("调暗一点", 2), ("brightness 128", 2),
    ("设成80", 2), ("亮度调到最高", 2), ("dim to 40", 2), ("提高亮度", 2),
    ("变成红色", 3), ("切绿色", 3), ("蓝色", 3), ("set color blue", 3),
    ("换成黄色", 3), ("青色", 3), ("变色", 3), ("红色", 3), ("绿色", 3),
    ("变红", 3), ("变绿", 3), ("变蓝", 3), ("调成红色", 3), ("来点蓝色", 3),
    ("现在多少度", 4), ("芯片温度", 4), ("热不热", 4), ("temperature", 4),
    ("多少度了", 4), ("温度如何", 4), ("冷不冷", 4),
    ("光照怎么样", 5), ("暗不暗", 5), ("读一下光敏", 5), ("lux", 5),
    ("亮不亮", 5), ("光照强度", 5),
    ("报状态", 6), ("内存还剩多少", 6), ("status", 6), ("现在怎么样", 6),
    ("设备状态", 6), ("运行状况如何", 6),
    ("读GPIO34", 7), ("电平是多少", 7), ("pin 2 状态", 7), ("volt", 7),
    ("电压多少", 7), ("读取GPIO13", 7),
    ("GPIO13置高", 8), ("pin 4 拉低", 8), ("输出1到gpio5", 8), ("set gpio 26", 8),
    ("把GPIO27置低", 8), ("输出高电平", 8),
    ("重启", 9), ("restart", 9), ("reboot now", 9), ("重新开机", 9),
    ("wifi信号怎么样", 10), ("ip地址", 10), ("网络如何", 10), ("信号强度", 10),
    ("连接正常吗", 10),
    ("你好", 11), ("在吗", 11), ("hi", 11), ("hello", 11), ("嗨", 11), ("您好", 11),
    ("帮助", 12), ("你能做什么", 12), ("help", 12), ("怎么用", 12), ("有什么功能", 12),
    ("几点了", 13), ("运行多久", 13), ("开机多长时间", 13),
    ("舵机90度", 14), ("转到45度", 14), ("servo 180", 14), ("角度120", 14),
    ("舵机归零", 14), ("转动舵机", 14),
    ("扫描i2c", 15), ("有哪些设备", 15), ("bus scan", 15), ("I2C总线上有什么", 15),
    ("模型信息", 16), ("现在用的什么模型", 16), ("训练完了吗", 16), ("model info", 16),
    ("看下日志", 17), ("最近记录", 17), ("日志内容", 17), ("tail log", 17),
    ("随便说点什么无关的话", 18), ("asdf", 18), ("今天天气不错", 18),
    ("推荐的餐厅", 18), ("blablabla", 18),
    # identity（追加类 id 19；固件 RULES[] 与 vocab 顺序以此为契约）
    ("你是谁", 19), ("你叫什么", 19), ("你的名字", 19), ("芙桃", 19),
    ("自我介绍", 19), ("介绍一下你自己", 19), ("who are you", 19),
    ("你叫啥", 19), ("名字是什么", 19), ("报上名来", 19),
    # smalltalk（追加类 id 20；固件 RULES[] 与 vocab 顺序以此为契约）
    ("你几岁", 20), ("你多大了", 20), ("你几岁了", 20), ("你今年多大", 20),
    ("年龄多大", 20), ("你出生多久了", 20), ("你多老", 20),
    ("讲个笑话", 20), ("说个笑话", 20), ("来个段子", 20), ("讲个冷笑话", 20),
    ("逗我笑", 20), ("说点好笑的", 20),
    ("你喜欢什么", 20), ("你有什么爱好", 20), ("喜欢干嘛", 20),
    ("你喜欢做什么", 20), ("你的兴趣是什么", 20),
    ("今天星期几", 20), ("今天几号", 20), ("今天日期", 20), ("现在是几号", 20),
    ("你会唱歌吗", 20), ("会跳舞吗", 20), ("你有什么才艺", 20),
    # calculate（追加类 id 21；固件 RULES[] 与 vocab 顺序以此为契约）
    ("1加1等于多少", 21), ("2加3等于多少", 21), ("一加一等于几", 21),
    ("3乘以5", 21), ("5乘6是多少", 21), ("7乘8", 21), ("3乘以5等于多少", 21),
    ("100除以4", 21), ("10除以2", 21), ("8除以2等于多少", 21), ("12除4", 21),
    ("10减3", 21), ("9减5等于几", 21), ("20减8", 21),
    ("计算12加34", 21), ("算一下5加6", 21), ("帮我算3加7", 21),
    ("1+1等于多少", 21), ("2*3", 21), ("10/2", 21), ("3×5", 21), ("9-4", 21),
    ("5加6是多少", 21), ("8加2", 21),
]

VOCAB = {
    'v_on':  ["打开", "开", "点亮", "启动", "接通"],
    'v_off': ["关闭", "关掉", "熄灭", "停止", "断开"],
    'v_bri': ["调亮", "调暗", "加大", "减小"],
    'v_lvl': ["暗", "亮"],
    'v_temp': ["热", "冷"],
    'obj':   ["灯", "LED", "风扇", "继电器", "水泵", "照明"],
    'num':   ["20", "45", "90", "120", "180", "80", "200", "128", "60", "255"],
    'bit':   ["高", "低", "1", "0"],
    'n':     ["2", "4", "5", "13", "26", "27", "32", "33", "34", "36"],
    'c':     ["红色", "绿色", "蓝色", "黄色", "青色", "紫色", "白色"],
    'cen':   ["red", "green", "blue", "yellow", "cyan", "white"],
}
V_BY_CLASS = {0: 'v_on', 1: 'v_off', 2: 'v_bri', 4: 'v_temp', 5: 'v_lvl'}

# 留出集诊断（tools/heldout.py）显示：train 100% 而 held-out 只有 65.5%，
# 且错误集中在样本数少的类（status/time/scan/log/wifi/help/model/reboot 各 7-8 条），
# 大类（light_on/light_off/read_pin 各 20 条）几乎不错。
# 这是类别不均衡 + 记忆词面，不是模型容量问题。下面补齐小类模板。
AUG = {
    0: ["{v}灯", "{v}一下{obj}", "{v}{obj}", "帮我把{obj}{v}", "{v}GPIO{n}",
        "{v}风扇", "{v}继电器", "把{obj}给我{v}", "请{v}{obj}", "现在{v}{obj}"],
    1: ["{v}灯", "{v}一下{obj}", "{v}{obj}", "帮我把{obj}{v}", "{v}GPIO{n}",
        "{v}风扇", "{v}继电器", "把{obj}给我{v}", "请{v}{obj}", "现在{v}{obj}"],
    2: ["亮度{num}", "亮度调到{num}", "{v_bri}一点", "把亮度{v_bri}", "亮度设成{num}",
        "brightness {num}", "dim to {num}", "{v_bri}亮度", "亮度{num}%", "把亮度调{v_bri}"],
    3: ["变成{c}", "切{c}", "{c}", "{c}色", "换成{c}色", "set color {cen}",
        "{cen}", "灯光{c}", "调成{c}", "显示{c}色"],
    4: ["现在多少度", "多少度了", "{v_temp}不{v_temp}", "芯片温度", "温度如何", "temperature",
        "读温度", "现在几度", "温度多少", "板子{v_temp}不{v_temp}",
        "测下温度", "温度传感器读数", "当前温度", "几度了", "degrees"],
    5: ["光照怎么样", "{v_lvl}不{v_lvl}", "读一下光敏", "lux", "光照强度", "光线如何",
        "现在{v_lvl}还是{v_lvl}", "光敏值", "环境光", "light level",
        "光敏多少", "光照读数", "光线{v_lvl}不{v_lvl}", "测光照", "亮度传感器"],
    6: ["报状态", "内存还剩多少", "status", "现在怎么样", "设备状态", "运行状况如何",
        "自我检查一下", "堆还有多大", "报告一下", "状态如何",
        "汇报状态", "现在什么状态", "运行情况", "状态报告", "自检一下",
        "state report", "整体状态", "目前状况", "空闲内存多少", "状态怎样"],
    7: ["读GPIO{n}", "电平是多少", "pin {n} 状态", "volt", "电压多少",
        "读取GPIO{n}", "测一下{n}脚", "读{n}", "GPIO{n}多少伏", "digital read {n}",
        "量一下电压", "电压读数", "电平状态", "脚{n}电平", "读下电压"],
    8: ["GPIO{n}置高", "pin {n} 拉低", "输出{bit}到gpio{n}", "set gpio {n}",
        "把GPIO{n}置{bit}", "输出高电平到{n}", "GPIO{n}设成{bit}",
        "拉高{n}", "拉低{n}", "写{bit}到{n}"],
    9: ["重启", "restart", "reboot now", "重新开机", "重启一下", "reboot",
        "复位", "重启设备", "软重启", "帮我重启",
        "重新启动", "reboot it", "复位一下", "重启板子", "系统重启"],
    10: ["wifi信号怎么样", "ip地址", "网络如何", "信号强度", "连接正常吗",
         "wifi 怎样", "多少dbm", "网速", "断网了吗", "network status",
         "无线网络", "信号多少", "ip 是多少", "联网状态", "wifi 连上了吗"],
    11: ["你好", "在吗", "hi", "hello", "嗨", "您好", "hey", "哈喽",
         "有人在吗", "good morning", "早上好", "晚上好", "你好呀", "在不在", "hi there"],
    12: ["帮助", "你能做什么", "help", "怎么用", "有什么功能", "使用说明",
         "都会些啥", "指令列表", "support", "你能干啥",
         "有什么能力", "使用方法", "能干什么", "tell me what you can do", "功能有哪些"],
    13: ["几点了", "运行多久", "开机多长时间", "跑了多久",
         "运行时间", "现在几点", "多久了", "clock", "up time",
         "上电多久了", "开了多久", "运行了多长时间", "time now", "当前时间"],
    14: ["舵机{num}度", "转到{num}度", "servo {num}", "角度{num}",
         "舵机归零", "转动舵机", "舵机{num}", "把舵机打到{num}",
         "角度调{num}", "servo angle {num}", "舵机转到{num}", "转舵机到{num}度"],
    15: ["扫描i2c", "有哪些设备", "I2C总线上有什么", "扫一下总线",
         "i2c 扫描", "有什么传感器", "列出设备", "探测 i2c", "bus scan",
         "i2c 上挂了什么", "总线扫描", "扫描下设备", "scan the bus", "查下总线"],
    16: ["模型信息", "现在用的什么模型", "训练完了吗", "上传模型",
         "模型多大", "几个类别", "模型状态", "which model", "model info",
         "模型是什么", "用的哪个模型", "模型详情", "当前模型", "推理引擎状态"],
    17: ["看下日志", "最近记录", "日志内容", "打印日志",
         "有什么报错", "日志给我", "tail log", "debug 信息", "输出日志",
         "日志里有什么", "最近的日志", "翻下日志", "log 内容", "看下报错"],
    18: ["随便说点什么无关的话", "asdf", "今天天气不错",
         "推荐的餐厅", "blablabla", "我要吃饭", "股票涨了",
         "写首诗", "明天开会", "qqq", "测试测试", "哈哈哈哈",
         "说点别的", "this is unrelated", "随便聊聊", "今天心情好", "无关输入"],
    19: ["你是谁", "你叫什么名字", "{name}是谁", "介绍下你自己", "who are you",
         "你叫啥", "你的名字是", "报上名来", "self introduce", "你是什么",
         "你是芙桃吗", "叫我怎么称呼你", "你有名字吗", "你叫{name}吗"],
}
PER_CLASS_CAP = 24

def augment(base, cap=PER_CLASS_CAP):
    from collections import Counter
    out, seen = list(base), {(t, l) for t, l in base}
    cnt = Counter(l for _, l in base)
    for cls, pats in AUG.items():
        if cnt[cls] >= cap: continue
        vk = V_BY_CLASS.get(cls)
        for pat in pats:
            pool = {}
            for token, vocab in [('v', None), ('obj', 'obj'), ('num', 'num'), ('bit', 'bit'),
                                 ('n', 'n'), ('c', 'c'), ('cen', 'cen'),
                                 ('v_bri', 'v_bri'), ('v_lvl', 'v_lvl'), ('v_temp', 'v_temp')]:
                key = '{' + token + '}'
                if key not in pat: continue
                pool[token] = (VOCAB[vk] if vk else VOCAB['v_on']) if token == 'v' else VOCAB[vocab]
            combos = [{}]
            for k, vs in pool.items():
                combos = [dict(c, **{k: v}) for c in combos for v in vs]
            picked = 0
            for c in combos:
                if cnt[cls] >= cap or picked >= 4: break
                try: s = pat.format(**c).strip()
                except (KeyError, IndexError): continue
                if not s or (s, cls) in seen: continue
                seen.add((s, cls)); out.append((s, cls)); cnt[cls] += 1; picked += 1
    return out

# ============================================================ 向量化模型
class Net:
    """numpy 全批向量化 MLP。W1:[FEAT,HID] W2:[HID,NCLS]，稀疏特征用 dense 矩阵。"""
    def __init__(self, ncls, seed=7):
        self.ncls = ncls
        r = np.random.RandomState(seed)
        self.W1 = r.uniform(-1, 1, (FEAT, HIDDEN)).astype(np.float64) * math.sqrt(2.0 / FEAT)
        self.b1 = np.zeros(HIDDEN)
        self.W2 = r.uniform(-1, 1, (HIDDEN, ncls)).astype(np.float64) * math.sqrt(2.0 / HIDDEN)
        self.b2 = np.zeros(ncls)
        self.m1 = np.zeros_like(self.W1); self.v1 = np.zeros_like(self.W1)
        self.m2 = np.zeros_like(self.W2); self.v2 = np.zeros_like(self.W2)
        self.mb1 = np.zeros(HIDDEN); self.mb2 = np.zeros(ncls)
        self.vb1 = np.zeros(HIDDEN); self.vb2 = np.zeros(ncls)
        self.qat = False
        self.s1 = None; self.s2 = None

    def _sc(self, W1, W2):
        # per-output-channel：层0 通道 = h（列），层1 通道 = c（列）
        s1 = np.maximum(np.abs(W1).max(axis=0), 1e-8) / 127.0
        s2 = np.maximum(np.abs(W2).max(axis=0), 1e-8) / 127.0
        return s1, s2

    def fq(self, W1, W2):
        s1, s2 = self._sc(W1, W2)
        if not self.qat: return W1, W2, s1, s2
        q1 = np.clip(np.round(W1 / s1), -127, 127) * s1
        q2 = np.clip(np.round(W2 / s2), -127, 127) * s2
        return q1, q2, s1, s2

    def fwd(self, X):
        W1, W2, s1, s2 = self.fq(self.W1, self.W2)
        z1 = X @ W1 + self.b1
        a1 = np.maximum(z1, 0.0)
        z2 = a1 @ W2 + self.b2
        m = z2.max(axis=1, keepdims=True)
        e = np.exp(z2 - m); p = e / e.sum(axis=1, keepdims=True)
        return z1, a1, p, s1, s2

    def train(self, X, Y, epochs, lr, report=100, qat_from=0.30,
              beta1=0.9, beta2=0.999, eps=1e-8, batch=None, wd=0.0):
        n = len(X)
        onehot = np.zeros((n, self.ncls)); onehot[np.arange(n), Y] = 1.0
        qat_start = int(epochs * qat_from)
        bs = batch or n
        self.qat = False
        for ep in range(1, epochs + 1):
            if not self.qat and ep == qat_start + 1 and qat_from < 1.0:
                self.qat = True
                _, _, s1, s2 = self.fq(self.W1, self.W2)
                print(f"  -- QAT @epoch {ep}  scale1 {s1.mean():.6f}  scale2 {s2.mean():.6f}")
            cur = lr * max(0.05, 1.0 - 0.92 * (ep - 1) / max(1, epochs - 1))
            if self.qat: cur *= 0.25
            order = np.random.RandomState(ep).permutation(n)
            tot, correct = 0.0, 0
            for st in range(0, n, bs):
                idx = order[st:st + bs]
                xb, yb = X[idx], onehot[idx]
                z1, a1, p, s1, s2 = self.fwd(xb)
                tot += (-np.log(np.maximum(p[np.arange(len(idx)), Y[idx]], 1e-12)).sum())
                correct += int((p.argmax(1) == Y[idx]).sum())
                m = len(idx)
                d2 = (p - yb) / m
                d1 = (d2 @ self.W2.T) * (z1 > 0)
                gW2 = a1.T @ d2
                gb2 = d2.sum(0)
                gW1 = xb.T @ d1
                gb1 = d1.sum(0)
                # STE：QAT 时梯度仍然作用在原始 float 权重上
                t = ep + 1
                self.m1 = beta1 * self.m1 + (1 - beta1) * gW1
                self.v1 = beta2 * self.v1 + (1 - beta2) * gW1 ** 2
                self.m2 = beta1 * self.m2 + (1 - beta1) * gW2
                self.v2 = beta2 * self.v2 + (1 - beta2) * gW2 ** 2
                self.mb1 = beta1 * self.mb1 + (1 - beta1) * gb1
                self.vb1 = beta2 * self.vb1 + (1 - beta2) * gb1 ** 2
                self.mb2 = beta1 * self.mb2 + (1 - beta1) * gb2
                self.vb2 = beta2 * self.vb2 + (1 - beta2) * gb2 ** 2
                mh1 = self.m1 / (1 - beta1 ** t); vh1 = self.v1 / (1 - beta2 ** t)
                mh2 = self.m2 / (1 - beta1 ** t); vh2 = self.v2 / (1 - beta2 ** t)
                mhb1 = self.mb1 / (1 - beta1 ** t); vhb1 = self.vb1 / (1 - beta2 ** t)
                mhb2 = self.mb2 / (1 - beta1 ** t); vhb2 = self.vb2 / (1 - beta2 ** t)
                self.W1 -= cur * mh1 / (np.sqrt(vh1) + eps)
                self.W2 -= cur * mh2 / (np.sqrt(vh2) + eps)
                # decoupled weight decay（AdamW 风格）：直接收缩权重，
                # 让 absmax 变小 ⇒ per-channel 量化格点更细，同时压制记忆词面
                if wd:
                    self.W1 -= cur * wd * self.W1
                    self.W2 -= cur * wd * self.W2
                self.b1 -= cur * mhb1 / (np.sqrt(vhb1) + eps)
                self.b2 -= cur * mhb2 / (np.sqrt(vhb2) + eps)
            acc = correct / n
            if report and (ep % report == 0 or ep == 1 or ep == epochs):
                print(f"  epoch {ep:4d}  lr {cur:.4f}  loss {tot/n:.4f}  acc {acc*100:5.1f}%"
                      + ("  [QAT]" if self.qat else ""))
        return tot / n, acc

    def evalq(self, X, Y):
        """按部署路径（fake-quant 权重）评估"""
        _, _, p, _, _ = self.fwd(X)
        return float((p.argmax(1) == Y).mean())

# ============================================================ AIN1 v2 导出
def pack(net: Net, classes, path):
    """
    与 src/ai/model.cpp:parse() / trainer.cpp:exportAIN() 严格同构：
      层头 16B = type,act,out,in, bScale, pad, rsvd8, rsvd16
      数据     = int8[in*out] + uint8[pad] + int32[out] + float[out](per-channel)
    pad 保证 int32/float 区 4 字节对齐（Xtensa 非对齐读会直接 LoadProhibited）。
    """
    s1 = np.maximum(np.abs(net.W1).max(axis=0), 1e-8) / 127.0   # [HIDDEN] 通道 = 输出神经元
    s2 = np.maximum(np.abs(net.W2).max(axis=0), 1e-8) / 127.0   # [NCLS]
    q1 = np.clip(np.round(net.W1 / s1), -127, 127).astype(np.int8)   # [FEAT][HID] = w[i*out+u]
    q2 = np.clip(np.round(net.W2 / s2), -127, 127).astype(np.int8)   # [HID][NCLS]
    b1s = max(float(np.abs(net.b1).max()), 1e-9) / 32768.0
    b2s = max(float(np.abs(net.b2).max()), 1e-9) / 32768.0
    qb1 = np.clip(np.round(net.b1 / b1s), -32768, 32767).astype(np.int32)
    qb2 = np.clip(np.round(net.b2 / b2s), -32768, 32767).astype(np.int32)

    def head(act, out_, in_, bs):
        pad = (4 - ((in_ * out_) & 3)) & 3
        # 16B: type,act | out,in | bScale | pad,rsvd8 | rsvd32
        return bytes([1, act]) + struct.pack('<HHfBBI', out_, in_, float(bs), pad, 0, 0)

    def emit(act, out_, in_, q, sc, bs, qb):
        buf = bytearray()
        buf += head(act, out_, in_, bs)
        buf += np.ascontiguousarray(q, dtype=np.int8).tobytes()
        buf += b'\0' * ((4 - ((in_ * out_) & 3)) & 3)
        buf += np.asarray(qb, dtype=np.int32).tobytes()
        buf += np.asarray(sc, dtype=np.float32).tobytes()
        return buf

    out = bytearray()
    out += b'AIN1'
    out += struct.pack('<HHHHHH', AIN_VERSION, 3, 2, net.ncls, FEAT, 0)  # flags: vocab|per-channel
    out += emit(1, HIDDEN, FEAT, q1, s1, b1s, qb1)                  # L0 relu
    out += emit(3, net.ncls, HIDDEN, q2, s2, b2s, qb2)              # L1 softmax
    out += ('\n'.join(classes) + '\n').encode('utf-8')

    os.makedirs(os.path.dirname(os.path.abspath(path)) or '.', exist_ok=True)
    with open(path, 'wb') as f: f.write(out)
    return len(out)

# ============================================================ main
def load_jsonl(p):
    ds, names = [], list(CLASSES)
    with open(p, encoding='utf-8') as f:
        for ln in f:
            ln = ln.strip()
            if not ln: continue
            o = json.loads(ln)
            lab = o['label']
            if isinstance(lab, str):
                if lab not in names: names.append(lab)
                lab = names.index(lab)
            ds.append((o['text'], lab))
    return ds, names

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('-o', '--out', default='data/models/default.ain')
    ap.add_argument('-e', '--epochs', type=int, default=600)
    ap.add_argument('--lr', type=float, default=0.05)
    ap.add_argument('--dataset', default=None)
    ap.add_argument('--qat-from', type=float, default=0.30)
    ap.add_argument('--no-aug', action='store_true')
    ap.add_argument('--ctx-aug', type=int, default=3)
    ap.add_argument('--ctx-mask', type=float, default=0.35,
                    help='训练时随机把整个上下文段清零的概率，逼模型靠文本决策')
    ap.add_argument('--report', type=int, default=50)
    a = ap.parse_args()

    if a.dataset:
        ds, classes = load_jsonl(a.dataset)
    else:
        ds, classes = (DATASET if a.no_aug else augment(DATASET)), CLASSES

    from collections import Counter
    cnt = Counter(l for _, l in ds)
    print(f"句子 {len(ds)} 条（每类 {min(cnt.values())}-{max(cnt.values())}），"
          f"类别 {len(classes)}，特征 {FEAT} 维，隐层 {HIDDEN}")

    rng = random.Random(1234)
    rows, labs = [], []
    for t, l in ds:
        for _ in range(max(1, a.ctx_aug)):
            rows.append(encode(t, rand_ctx(rng, mask=a.ctx_mask))); labs.append(l)
    X = np.asarray(rows, dtype=np.float64); Y = np.asarray(labs, dtype=np.int64)
    print(f"上下文增强 ×{a.ctx_aug} → 训练向量 {len(X)} 条")

    net = Net(len(classes))
    net.train(X, Y, a.epochs, a.lr, report=a.report, qat_from=a.qat_from)
    print(f"训练集（部署路径 fake-quant）准确率 {net.evalq(X, Y)*100:.1f}%")

    # ---- 留出集：每 5 句留 1 句不参与训练，看真实泛化 ----
    if not a.dataset and not a.no_aug:
        ho = [i for i in range(len(ds)) if i % 5 == 4]
        tr = [i for i in range(len(ds)) if i % 5 != 4]
        rng2 = random.Random(99)
        Xt = np.asarray([encode(ds[i][0], rand_ctx(rng2)) for i in tr for _ in range(max(1, a.ctx_aug))])
        Yt = np.asarray([ds[i][1] for i in tr for _ in range(max(1, a.ctx_aug))])
        netH = Net(len(classes))
        netH.train(Xt, Yt, a.epochs, a.lr, report=0, qat_from=a.qat_from)
        Xh = np.asarray([encode(ds[i][0], [0.5]*8) for i in ho])
        Yh = np.asarray([ds[i][1] for i in ho])
        accH = netH.evalq(Xh, Yh)
        print(f"留出集 {len(ho)} 句准确率 {accH*100:.1f}%  ← 这才是真实泛化水平")
        if accH < 0.75:
            print("  ! 留出集偏低：句子多样性不足，建议 --dataset 补充你自己的说法")

    # 若 QAT 后仍不达 90%，退回纯 float 再量化导出（per-channel 通常足够）
    if net.evalq(X, Y) < 0.90:
        print("QAT 未达标 → 纯 float 重训 + per-channel 量化")
        net = Net(len(classes)); net.qat = False
        net.train(X, Y, a.epochs, a.lr, report=a.report, qat_from=1.0)
        net.qat = True
        eq = net.evalq(X, Y)
        print(f"per-channel 量化后 {eq*100:.1f}%")

    size = pack(net, classes, a.out)
    print(f"✓ 写出 {a.out}  {size} B（板子上限 1MB）")
    print(f"  烧前端+模型： pio run -t uploadfs    控制台「模型」页上传也可")

    print("\n抽查（上下文全 0.5）")
    xt = np.asarray([encode(t, [0.5]*8) for t in
                     ["打开灯", "关灯", "GPIO13置高", "现在多少度", "亮度200",
                      "扫描i2c", "舵机90度", "报状态", "讲个笑话", "hi", "你好", "变红"]])
    _, _, p, _, _ = net.fwd(xt)
    for row, t in zip(p, ["打开灯", "关灯", "GPIO13置高", "现在多少度", "亮度200",
                          "扫描i2c", "舵机90度", "报状态", "讲个笑话", "hi", "你好", "变红"]):
        k = row.argmax()
        print(f"  {t:12s} -> {classes[k]:12s} {row[k]*100:5.1f}%")
    return 0

if __name__ == '__main__':
    sys.exit(main())
