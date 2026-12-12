#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
disagree_test.py — 验证「模型 vs 规则引擎分歧时不自动执行硬件」这道门真的生效

思路：先训一个故意偏窄的板载模型（只教 3 类），再问它没学过、
但规则引擎有明确关键词证据的指令。窄模型会自信地分到它认识的某一类，
与规则引擎的名字不一致 ⇒ 门控必须拦住自动执行。

要断言的性质（这才是诚实的表述）：
  对任意句子，凡 NN 与规则意图分歧，绝不自动执行硬件动作。
对照组：
  * 两边一致的指令照旧执行；
  * 规则引擎本就没有证据的句子（如「重启」「报状态」这类只有 1 个弱关键词、
    或 fb.conf < 0.45 的）不触发门控，走 default 分支 —— 这是设计内行为，
    不是漏网，因为此时没有「第二意见」可供对比。
"""
import json, os, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, 'pylibs'))
try:
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception:
    pass
from repl_test import Dev

PORT = sys.argv[1] if len(sys.argv) > 1 else "COM9"
OK = []


def chk(name, cond, detail=''):
    OK.append(bool(cond))
    print(('  ✓ ' if cond else '  ✗ ') + name + (f'\n      {detail}' if detail and not cond else ''))


d = Dev(PORT)
d.reset(wait=8)

print('== 训一个只认 3 类的窄模型 ==')
r, _, _ = d.cmd('#train_reset light_on,light_off,greeting', timeout=40)
chk('窄模型训练器就绪', r and r.get('t') == 'ack', json.dumps(r, ensure_ascii=False)[:200])
for t, l in [('打开灯',0),('把灯打开',0),('开一下灯',0),('开灯',0),
             ('关灯',1),('关闭灯',1),('熄灭',1),
             ('你好',2),('在吗',2),('hi',2)]:
    d.cmd(f'#sample {l} {t}', timeout=12)
r, _, _ = d.cmd('#train 200 0.06', timeout=300)
chk('窄模型训练完成', r and r.get('t') == 'train_done', str(r)[:200])

# 规则引擎有把握的句子（关键词证据充分，fb.conf >= 0.45）
DISAGREE_PROBES = ['扫描i2c', '亮度200', '舵机90度', '变红', '读GPIO34']
# 这些句子窄模型也可能判对（规则与模型一致），因此不断言"被拦"，
# 只断言真正的不变式：绝不允许出现「声称已执行但硬件没动 / 分歧却仍执行」。
EXTRA_PROBES = ['重启', '报状态', '现在多少度']

print('\n== 逐条探测 ==')
seen = {}
for t in DISAGREE_PROBES + EXTRA_PROBES:
    r, _, _ = d.cmd('#chat ' + t, timeout=25)
    seen[t] = r or {}
    txt = (seen[t].get('text') or '')
    print(f"  「{t:10s}」exec={str(seen[t].get('exec')):22s} | {txt[:74]}")

print('\n== 不变式：分歧时，任何"会动硬件"的动作都不得自动执行 ==')
# 断言依据必须是固件结构化字段 blocked，而不是回复文案：
# chat() 拦下动作时会清空 action，靠文案判断等于把安全契约建立在措辞上，
# 而且「模型恰好选了只读意图」和「门控真的生效」两种情况无法区分。
ACTUATING = {'gpio', 'pwm', 'servo', 'color', 'reboot'}
nblock = 0
for t in DISAGREE_PROBES + EXTRA_PROBES:
    r = seen[t]
    txt = r.get('text') or ''
    blocked = r.get('blocked') or ''
    flagged = 'vs 规则' in txt
    if blocked:
        # 门控确实拦下了一个硬件动作
        kind = blocked.split(' ')[0]
        chk(f'「{t}」拦下的确实是会动硬件的动作({kind})', kind in ACTUATING,
            f"blocked={blocked!r}")
        chk(f'「{t}」拦下后未执行（无 exec）且已告知',
            not r.get('exec') and '没有自动执行' in txt,
            f"exec={r.get('exec')!r} text={txt[:110]}")
        nblock += 1
    else:
        # 没拦：要么本轮无分歧，要么模型给的本来就是只读意图（拦它没意义）
        act = r.get('action') or ''
        chk(f'「{t}」未拦时 action({act or "无"}) 确实不动硬件',
            act not in ACTUATING or bool(r.get('exec')),
            f"action={act} exec={r.get('exec')!r}")
print(f'  门控实际拦截硬件动作 {nblock} 次（>0 才证明门控不是摆设）')
chk('至少拦下一次（否则本轮测试没测到门控）', nblock >= 1, f'nblock={nblock}')

print('\n== 不变式：任何回复都不许"声称执行了却没动硬件" ==')
# 注意：分歧/兜底文案里会以「模型想『已置低 GPIO2』」引用被拦下的原话，
# 那是引用不是声称。判定时先剥掉引用段与「没有自动执行」这类否定句。
import re
for t in DISAGREE_PROBES + EXTRA_PROBES:
    r = seen[t]
    txt = r.get('text') or ''
    stripped = re.sub(r'模型想「.*?」', '', txt)          # 去掉被拦下的引用
    claims = any(k in stripped for k in ('已置高', '已置低', '灯效切到', '转到', 'PWM 亮度'))
    chk(f'「{t}」不出现无 exec 的执行声称', (not claims) or bool(r.get('exec')),
        f"claims={claims} exec={r.get('exec')!r} text={stripped[:90]}")

print('\n== 硬件级证明：分歧探测期间 GPIO 状态完全没被动过 ==')
# 这是比读文案更强的证据：门控若失效，模型会把「报状态/舵机90度」这类
# 误判成 light_off ⇒ action=gpio ⇒ GPIO2 真的会被拉低。
PROBE_WATCH = [2, 4, 5, 13]        # 只用数字输出脚，避免和 PWM 模式互相干扰
for p in PROBE_WATCH:
    d.cmd(f'#gpio {p} 1', timeout=10)          # 全部预置为高，作为基线
base = {}
for p in PROBE_WATCH:
    rr, _, _ = d.cmd(f'#gpio {p}', timeout=10)
    base[p] = (rr or {}).get('v')
chk('基线可读且为高', all(v == 1 for v in base.values()), str(base))

for t in DISAGREE_PROBES + EXTRA_PROBES:
    d.cmd('#chat ' + t, timeout=25)            # 已在前面探测过，这里只关心副作用

after = {}
for p in PROBE_WATCH:
    rr, _, _ = d.cmd(f'#gpio {p}', timeout=10)
    after[p] = (rr or {}).get('v')
moved = [p for p in PROBE_WATCH if base[p] != after[p]]
chk('8 条分歧/陌生探测未改动任何 GPIO', not moved,
    f'被改动: {moved} base={base} after={after}')

print('\n== 对照组：模型与规则一致的指令仍应正常执行 ==')
d.cmd('#gpio 2 0', timeout=10)
r, _, _ = d.cmd('#chat 打开灯', timeout=25)
chk('一致意图照旧自动执行', bool(r.get('exec')) and '没有自动执行' not in (r.get('text') or ''),
    json.dumps(r, ensure_ascii=False)[:200])
r2, _, _ = d.cmd('#gpio 2', timeout=10)
chk('GPIO2 真的被置高', r2 and r2.get('v') == 1, str(r2)[:120])

print('\n== 恢复默认模型 ==')
r, _, _ = d.cmd('#model /models/default.ain', timeout=30)
chk('默认 v2 模型已恢复', r and r.get('ok') is True, str(r)[:160])
d.cmd('#gpio 2 0', timeout=10)

bad = OK.count(False)
print(f'\n===== {len(OK)-bad}/{len(OK)} 通过 =====')
sys.exit(0 if bad == 0 else 2)
