#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
repl_test.py — 通过串口 REPL 在真实硬件上端到端验证控制台后端

板子的 WebSocket 分发函数与串口 REPL 共用（web::dispatch），所以这里跑通的
每一条 JSON 报文，等价于网页控制台发出去的那一条。无需网络通路。

用法: python tools/repl_test.py COM9 [--full]
      --full 额外跑板载训练（耗时且吃堆，失败不算致命，只报告）
"""
import json, os, re, sys, time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), 'pylibs'))
try:
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception:
    pass
import serial

PORT = sys.argv[1] if len(sys.argv) > 1 else 'COM9'
FULL = '--full' in sys.argv
RESULTS = []


class Dev:
    def __init__(self, port, baud=115200):
        self.p = serial.Serial()
        self.p.port = port
        self.p.baudrate = baud
        self.p.timeout = 0.1
        self.p.dtr = False
        self.p.rts = False
        self.p.open()
        self.boot = b''

    def reset(self, wait=6.0):
        """RTS=EN(反相)、DTR=IO0(反相)：dtr=False 保持 IO0 高 → 跑 app"""
        self.p.dtr = False
        self.p.rts = True
        time.sleep(0.08)
        self.p.rts = False
        self.boot = bytearray()
        t0 = time.time()
        while time.time() - t0 < wait:
            n = self.p.in_waiting
            if n: self.boot += self.p.read(n)
            else: time.sleep(0.01)
        return self.boot.decode('utf-8', 'replace')

    def _send_line(self, s):
        self.p.write((s + '\n').encode('utf-8'))
        self.p.flush()

    def cmd(self, line, timeout=20.0):
        """发一行，返回 (reply_json 或 None, 期间所有原始行, 耗时ms)"""
        # 清掉历史
        while self.p.in_waiting: self.p.read(self.p.in_waiting)
        t0 = time.time()
        self._send_line(line)
        raw = b''
        reply = None
        while time.time() - t0 < timeout:
            n = self.p.in_waiting
            if n:
                raw += self.p.read(n)
                txt = raw.decode('utf-8', 'replace')
                for m in re.finditer(r'^< (\{.*)$', txt, re.M):
                    try:
                        reply = json.loads(m.group(1))
                        break
                    except Exception:
                        pass
            else:
                time.sleep(0.01)
            if reply is not None:
                # 再收 150ms 把残留行读干净
                te = time.time() + 0.15
                while time.time() < te:
                    n = self.p.in_waiting
                    if n: raw += self.p.read(n)
                    else: time.sleep(0.01)
                break
        ms = (time.time() - t0) * 1000
        lines = raw.decode('utf-8', 'replace').splitlines()
        return reply, lines, ms


def check(name, cond, detail=''):
    RESULTS.append((name, bool(cond), detail))
    print(('  ✓ ' if cond else '  ✗ ') + name + (f'\n      {detail}' if detail and not cond else ''))


def main():
    d = Dev(PORT)
    print(f'== 复位 {PORT} 并抓 boot ==')
    log = d.reset(wait=8)
    for pat, label in [
        (r'ESP32-WROOM-32E · Local AI Console', '启动 banner'),
        (r'LittleFS OK', 'LittleFS 挂载'),
        (r'NN 模型就绪：(\d+) 维输入 / (\d+) 类 / (\d+) B', 'v2 模型加载'),
        (r'Web 控制台: http://', 'HTTP/WS 起来'),
        (r'空闲堆 (\d+) B / 最大可分配 (\d+) B', '内存'),
    ]:
        m = re.search(pat, log)
        check('boot: ' + label, bool(m), '' if m else log[-400:])
    nreset = log.count('ets Jul')
    check('boot: 单次启动无复位风暴', nreset <= 1, f'boot 次数={nreset}')
    if re.search(r'ERROR|Guru Meditation|abort\(\)', log):
        check('boot: 无 ERROR/崩溃', False, log[-500:])
    else:
        check('boot: 无 ERROR/崩溃', True)
    mm = re.search(r'最大可分配 (\d+) B', log)
    maxblk = int(mm.group(1)) if mm else 0
    print(f'    最大连续块 ≈ {maxblk/1024:.0f}KB')

    print('\n== REPL 基础 ==')
    r, lines, _ = d.cmd('#status', timeout=8)
    check('#status 返回 status', r and r.get('t') == 'status', json.dumps(r, ensure_ascii=False)[:200])
    if r:
        print(f"    fw={r.get('fw')} slot={r.get('slot')} modelLoaded={r.get('modelLoaded')} "
              f"cls={r.get('classes')} heap={r.get('heap',0)/1024:.0f}KB FS={r.get('fsUsed',0)/1024:.0f}/"
              f"{r.get('fsTotal',0)/1024:.0f}KB wifi={r.get('wifi')}")
        check('status 里 NN 模型已加载', r.get('modelLoaded') is True, str(r.get('model')))
        check('status 里 FS 已挂载', (r.get('fsTotal') or 0) > 100000, str(r.get('fsTotal')))

    r, _, _ = d.cmd('#list', timeout=8)
    names = [i['name'] for i in (r or {}).get('items', [])]
    check('#list 含 default.ain', 'default.ain' in names, str(names))

    print('\n== 真硬件意图路由（与 PC 校验同一批句子）==')
    CASES = [
        ('打开灯',       'gpio'),
        ('关灯',         'gpio'),
        ('亮度200',      'pwm'),
        ('变红',         'color'),
        ('现在多少度',    'sense'),
        ('报状态',       'sense'),
        ('扫描i2c',      'scan'),
        ('你好',         ''),
        ('帮助',         ''),
        ('舵机90度',     'servo'),
        ('GPIO13置高',   'gpio'),
        ('模型信息',     ''),
        ('wifi信号怎么样','sense'),
        ('几点了',       ''),
        ('看下日志',     'log'),
        ('你是谁',       ''),
    ]
    slow = []
    for text, exp in CASES:
        r, lines, ms = d.cmd('#chat ' + text, timeout=25)
        if not r or r.get('t') != 'reply':
            check(f'chat「{text}」', False, str(r)[:160] or '无回复'); continue
        act = r.get('action') or ''
        ok = (not exp) or act == exp
        check(f'chat「{text}」→ {act or "无动作"} ({ms:.0f}ms)', ok and bool(r.get('text')),
              json.dumps(r, ensure_ascii=False)[:220])
        if ms > 3000: slow.append((text, ms))
    check('所有对话 <3s', not slow, str(slow))

    # 名字必须真的出现在自称里 —— 只断言"有回复"等于没测这个功能
    for t in ['你是谁', '你叫什么名字', '自我介绍']:
        r, _, _ = d.cmd('#chat ' + t, timeout=25)
        txt = (r or {}).get('text') or ''
        check(f'「{t}」自称含「芙桃」', '芙桃' in txt, txt[:160])
    # 且 identity 是只读意图：不许顺手拨引脚
    r, _, _ = d.cmd('#gpio 2 0', timeout=10)
    r, _, _ = d.cmd('#chat 你是谁', timeout=25)
    check('「你是谁」不触发任何硬件动作',
          not (r or {}).get('exec') and (r or {}).get('action') in ('', None),
          json.dumps(r, ensure_ascii=False)[:200])
    r2, _, _ = d.cmd('#gpio 2', timeout=10)
    check('问身份后 GPIO2 仍为 0', r2 and r2.get('v') == 0, str(r2)[:120])

    print('\n== AI 真的动手了吗（exec 字段 + 硬件回读）==')
    r, _, _ = d.cmd('#gpio 2 0', timeout=10)          # 归零起点
    r, _, _ = d.cmd('#chat 打开灯', timeout=25)
    check('chat 回复带 exec（动作确实执行）', r and r.get('exec'), json.dumps(r, ensure_ascii=False)[:220])
    r2, _, _ = d.cmd('#gpio 2', timeout=10)
    check('「打开灯」之后 GPIO2 物理为 1', r2 and r2.get('v') == 1,
          f"exec={ (r or {}).get('exec') } readback={r2}")
    r, _, _ = d.cmd('#chat 关灯', timeout=25)
    r2, _, _ = d.cmd('#gpio 2', timeout=10)
    check('「关灯」之后 GPIO2 物理为 0', r2 and r2.get('v') == 0, str(r2)[:150])

    print('\n== 硬件动作真的生效？（GPIO 写回读）==')
    r, _, _ = d.cmd('#gpio 2 1', timeout=10)
    check('GPIO2 置高被接受', r and r.get('t') == 'ack', str(r)[:150])
    r, _, _ = d.cmd('#gpio 2', timeout=10)
    check('GPIO2 回读为 1（输出模式不被 pinMode(INPUT) 抹掉）',
          r and r.get('v') == 1, str(r)[:150])
    r, _, _ = d.cmd('#gpio 2 0', timeout=10)
    r, _, _ = d.cmd('#gpio 2', timeout=10)
    check('GPIO2 置低后回读为 0', r and r.get('v') == 0, str(r)[:150])

    print('\n== 危险脚位必须被拒 ==')
    for bad in (6, 7, 8, 9, 10, 11, 16, 17, 34, 35):
        r, lines, _ = d.cmd(f'#gpio {bad} 1', timeout=8)
        joined = ' '.join(lines)
        refused = ('拒绝' in joined) or ('非法' in joined) or (r and r.get('t') == 'ack' and '拒绝' in joined)
        check(f'GPIO{bad} 输出被拒', refused, joined[-200:] if not refused else '')

    print('\n== 鉴权 ==')
    r, _, _ = d.cmd('{"t":"gpio","pin":2,"level":1,"token":"WRONG"}', timeout=10)
    check('错误口令被拒', r and r.get('t') == 'error', str(r)[:180])
    r, _, _ = d.cmd('{"t":"nonexistent_cmd","token":"esp32"}', timeout=8)
    check('未知指令报错而非崩溃', r and r.get('t') == 'error', str(r)[:160])
    # 裸文本按设计走「直接对话」分支（等价 #chat），不是错误
    r, _, _ = d.cmd('这不是JSON{{{', timeout=15)
    check('裸文本走对话分支且有回复', r and r.get('t') == 'reply' and r.get('text'), str(r)[:160])
    # 坏 JSON 报文必须被拒
    r, _, _ = d.cmd('{"t":', timeout=10)
    check('半截 JSON 被拒', r and r.get('t') == 'error', str(r)[:160])
    r, _, _ = d.cmd('#status', timeout=8)
    check('坏输入后设备仍响应', r and r.get('t') == 'status', '')

    print('\n== PWM / 舵机 / 颜色 ==')
    r, _, _ = d.cmd('#pwm 26 200', timeout=10)
    check('PWM 接受', r and r.get('t') == 'ack', str(r)[:140])
    r, _, _ = d.cmd('#servo 13 90', timeout=10)
    check('舵机接受', r and r.get('t') == 'ack', str(r)[:140])
    r, _, _ = d.cmd('#color red', timeout=10)
    check('颜色接受', r and r.get('t') == 'ack', str(r)[:140])
    r, _, _ = d.cmd('#status', timeout=8)
    check('status 反映颜色', (r or {}).get('color') == 'red', str((r or {}).get('color')))

    print('\n== 模型换载 ==')
    r, _, _ = d.cmd('#unload', timeout=10)
    check('卸载模型', r and r.get('unloaded') is True, str(r)[:140])
    r, _, _ = d.cmd('#chat 打开灯', timeout=20)
    check('卸载后规则引擎仍能答', r and (r.get('action') == 'gpio'), json.dumps(r, ensure_ascii=False)[:180])
    r, _, _ = d.cmd('#model /models/default.ain', timeout=20)
    check('重新加载 v2 模型', r and r.get('ok') is True, str(r)[:200])
    # 类别数写在 firmware CONTRACT 里：CLASSES 增删必须同步这里
    # （tools/check_names.py 校验固件 RULES[] 与 train.py CLASSES 对齐）
    check('回带 in=264 / cls=20',
          r and r.get('in') == 264 and r.get('cls') == 20, str(r)[:200])

    print('\n== 越权路径保护 ==')
    r, _, _ = d.cmd('{"t":"fs_del","path":"/index.html","token":"esp32"}', timeout=8)
    check('index.html 删除保护', r and r.get('ok') is False, str(r)[:160])

    if FULL:
        print('\n== 板载训练（--full）==')
        r, _, _ = d.cmd('#train_reset light_on,light_off,greeting,help,temperature,unknown', timeout=40)
        ok_init = r and r.get('t') == 'ack'
        check('train_reset 成功', ok_init, json.dumps(r, ensure_ascii=False)[:260])
        if ok_init:
            samples = [('打开灯', 0), ('把灯打开', 0), ('开一下灯', 0), ('light on', 0),
                       ('关灯', 1), ('关闭灯', 1), ('熄灭', 1), ('light off', 1),
                       ('你好', 2), ('在吗', 2), ('hi', 2), ('hello', 2),
                       ('帮助', 3), ('怎么用', 3), ('help', 3),
                       ('多少度', 4), ('温度', 4), ('热不热', 4),
                       ('今天天气不错', 5), ('讲个笑话', 5), ('asdf', 5)]
            bad = 0
            for t, l in samples:
                rr, _, _ = d.cmd(f'#sample {l} {t}', timeout=12)
                if not rr or rr.get('t') == 'error':
                    bad += 1
                    print(f'      样本失败 {t}: {str(rr)[:140]}')
            check('样本全部入库', bad == 0, f'{bad} 条失败')
            r, lines, ms = d.cmd('#train 150 0.06', timeout=300)
            check('板载训练完成', r and r.get('t') == 'train_done',
                  json.dumps(r, ensure_ascii=False)[:260] if r else '无回复（可能超时/复位）')
            if r and r.get('t') == 'train_done':
                print(f"    acc={r.get('acc')} bytes={r.get('bytes')} path={r.get('path')}")
                check('板载模型准确率 ≥0.85', (r.get('acc') or 0) >= 0.85, str(r.get('acc')))
                for t, exp in [('打开灯', 'gpio'), ('关灯', 'gpio'), ('你好', ''), ('多少度', 'sense')]:
                    rr, _, _ = d.cmd('#chat ' + t, timeout=20)
                    a = (rr or {}).get('action') or ''
                    check(f'板载模型 chat「{t}」→ {a or "无"}',
                          (not exp) or a == exp, json.dumps(rr, ensure_ascii=False)[:180])

    print('\n== 重启后自愈 ==')
    d.cmd('#reboot', timeout=6)
    log2 = d.reset(wait=9)
    check('重启后重新拉起 Web 控制台', 'Web 控制台: http://' in log2, log2[-300:])
    check('重启后模型仍在', 'NN 模型就绪' in log2, log2[-300:])

    bad = [n for n, ok, _ in RESULTS if not ok]
    print(f'\n===== {len(RESULTS)-len(bad)}/{len(RESULTS)} 通过 =====')
    for n in bad: print('  FAIL:', n)
    return 0 if not bad else 2


if __name__ == '__main__':
    sys.exit(main())
