# -*- coding: utf-8 -*-
"""
storylab.py — FKSTao 本地故事模型 · PC 调参台

目的：在【没有设备限制】的 PC 上，把这个 1.5M 参数 PLE 模型的所有采样参数摊开，
让你拖滑块直观看"最高能写到什么样子"、什么参数组合最好。

三档权重来源（决定"看的是不是模型的天花板"）：
  · fp32 原始        —— 模型真上限：无量化损失。这是"天花板"。
  · int4 模拟        —— 把权重按设备同款 int4 group 量化再反量化、但**浮点累加**。
                         反映"量化了多少损失"，仍不等于设备 SIMD 定点路径。
  （设备真机那条 int8 定点 + seq512 bug 不在这台复现，那要靠解析 model.bin 单独做。）

上下文/长度：fp32 档直接用满模型 seq_len（zh4=512），不受设备 256 限制。

用法：
  D:\\esp32\\.venv-train\\Scripts\\python.exe  labs\\storylab\\storylab.py
纯 CPU，不占 GPU，不碰硬件。窗口关掉即退出。
"""
import os
import sys

# 【必须在任何第三方 import 之前】PyInstaller 打包成窗口程序（console=False）时，
# sys.stdout / sys.stderr 会被设成 None。而 torch 在 import 阶段就会往 stderr 写
# 警告、warnings 模块也要用 stderr —— 一写就 AttributeError，表现为"双击闪退"，
# 且看不到任何报错（连我们自己的日志都来不及写）。这里先兜一层 devnull。
# 只在确实是 None 时替换；源码运行/控制台版不受影响。
if sys.stdout is None:
    sys.stdout = open(os.devnull, 'w', encoding='utf-8')
if sys.stderr is None:
    sys.stderr = open(os.devnull, 'w', encoding='utf-8')

import threading
import queue
import tkinter as tk
from tkinter import ttk, scrolledtext

import torch
from tokenizers import Tokenizer

def _res_dir():
    """数据目录：打包成 exe 后资源解压在 sys._MEIPASS，源码运行时是脚本所在目录。
       两种情况下 tokenizer.json / model.py / ckpts 都放在这个目录下。"""
    if getattr(sys, 'frozen', False):
        return getattr(sys, '_MEIPASS', os.path.dirname(sys.executable))
    return os.path.dirname(os.path.abspath(__file__))


HERE = _res_dir()
sys.path.insert(0, HERE)
from model import Config, TinyLM      # noqa: E402  labs/storylab/model.py

CKPT_DIR = os.path.join(HERE, 'ckpts')
TOK_PATH = os.path.join(HERE, 'tokenizer.json')
GROUP = 128                            # 与固件/export 一致的 int4 分组


# ---------------- 模型加载 ----------------
def list_ckpts():
    if not os.path.isdir(CKPT_DIR):
        return []
    return sorted(f[:-3] for f in os.listdir(CKPT_DIR) if f.endswith('.pt'))


def load_fp32(tag):
    ck = torch.load(os.path.join(CKPT_DIR, tag + '.pt'),
                    map_location='cpu', weights_only=False)
    cfg = Config(**ck['cfg'])
    m = TinyLM(cfg)
    m.load_state_dict(ck['state'])
    m.eval()
    return cfg, m, ck.get('name', tag)


def int4_roundtrip(model):
    """把 2D 权重做 group-wise int4 round-trip（模拟设备存的东西，但用浮点算）。
       与固件/export 的 quant_pack 语义一致：fp16 scale、[-8,7]、(code-8)*scale。"""
    with torch.no_grad():
        sd = model.state_dict()
        for name, t in list(sd.items()):
            if t.ndim != 2:
                continue
            x = t.float().reshape(-1, t.shape[-1])
            rows, cols = x.shape
            ng = (cols + GROUP - 1) // GROUP
            dq = torch.zeros_like(x)
            for gi in range(ng):
                a, b = gi * GROUP, min((gi + 1) * GROUP, cols)
                seg = x[:, a:b]
                sc = (seg.abs().amax(dim=1, keepdim=True) / 7).clamp_min(1e-8).half().float()
                q = torch.clamp(torch.round(seg / sc), -7, 7)
                dq[:, a:b] = q * sc
            sd[name] = dq.reshape(t.shape).to(t.dtype)
        model.load_state_dict(sd)
    return model


# ---------------- 采样内核（可中断）----------------
def generate(model, cfg, tok, prompt, *, temperature, top_k, top_p,
             rep_pen, rep_win, max_new, stop_at_eot, seed,
             stop_flag=None, out_q=None):
    g = torch.Generator().manual_seed(seed)
    ids = tok.encode(prompt, add_special_tokens=False).ids or [1]
    ctx, hist = list(ids), []
    sent = 0                             # 已发出的字符数（增量流式用）
    for _ in range(max_new):
        if stop_flag is not None and stop_flag.is_set():
            break
        x = torch.tensor([ctx[-cfg.seq_len:]], dtype=torch.long)
        with torch.no_grad():
            logits, _ = model(x)
            logits = logits[0, -1].float()
        for t in hist[-rep_win:]:
            logits[t] = logits[t] / rep_pen if logits[t] > 0 else logits[t] * rep_pen
        if temperature <= 1e-6:
            nt = int(torch.argmax(logits))
        else:
            k = min(top_k, logits.numel()) if top_k > 0 else logits.numel()
            tv, ti = torch.topk(logits, k)
            p = torch.softmax(tv / temperature, -1)
            if top_p and top_p < 1.0:                 # nucleus 截断
                sp, order = torch.sort(p, descending=True)
                cum = torch.cumsum(sp, dim=0)
                keep = cum <= top_p
                keep[0] = True
                mask = torch.zeros_like(p, dtype=torch.bool)
                mask[order[keep]] = True
                p = p * mask
                p = p / p.sum().clamp_min(1e-12)
            nt = int(ti[torch.multinomial(p, 1, generator=g)])
        if stop_at_eot and nt == 0:
            break
        ctx.append(nt)
        hist.append(nt)
        if out_q is not None:
            # 每次解【全段】再发新增尾部 —— 单 token 直接解会切在字节中间出半字，
            # 这正是固件用 UTF-8 缓冲解决的同一个坑，这里用"整段解码取增量"绕开。
            cur = tok.decode(ctx[len(ids):], skip_special_tokens=True)
            if len(cur) > sent:
                out_q.put(cur[sent:])
                sent = len(cur)
    return prompt + tok.decode(ctx[len(ids):], skip_special_tokens=True)


# ---------------- GUI ----------------
class Lab:
    def __init__(self, root):
        self.root = root
        root.title('FKSTao · 本地故事模型 PC 调参台')
        root.geometry('980x680')
        self.tok = Tokenizer.from_file(TOK_PATH)
        self.model = None
        self.cfg = None
        self.model_name = ''
        self.stop_ev = threading.Event()
        self.busy = False
        self.q = queue.Queue()

        self._build()
        self._reload_models()
        self._drain()

    # --- 界面 ---
    def _build(self):
        top = ttk.Frame(self.root, padding=8)
        top.pack(fill='x')

        ttk.Label(top, text='权重来源').grid(row=0, column=0, sticky='w')
        self.mode = tk.StringVar(value='fp32')
        for i, (v, t) in enumerate([('fp32', 'fp32 原始（模型上限）'),
                                    ('int4', 'int4 模拟（含量化损失）')]):
            ttk.Radiobutton(top, text=t, variable=self.mode, value=v,
                            command=self._ensure_loaded).grid(row=0, column=1 + i, padx=6)

        ttk.Label(top, text='Checkpoint').grid(row=1, column=0, sticky='w', pady=(6, 0))
        self.ckpt = ttk.Combobox(top, state='readonly', width=24)
        self.ckpt.grid(row=1, column=1, sticky='w', pady=(6, 0))
        self.ckpt.bind('<<ComboboxSelected>>', lambda e: self._ensure_loaded())

        ttk.Label(top, text='设备上限').grid(row=1, column=2, columnspan=2, sticky='w', padx=12, pady=(6, 0))
        self.spec = ttk.Label(top, text='–', foreground='#666')
        self.spec.grid(row=2, column=1, columnspan=3, sticky='w')

        # 参数滑块区
        pf = ttk.LabelFrame(self.root, text='采样参数（拖了立刻生效，改完点“重新生成”）', padding=10)
        pf.pack(fill='x', padx=8, pady=4)
        self.sliders = {}
        defs = [
            ('temperature', '温度 temp', 0.0, 1.5, 0.8, 0.05,
             '0=贪心最稳，越大越随机越容易崩'),
            ('top_k', 'top-k', 0, 200, 40, 5,
             '候选数；0=不截。越小越保守'),
            ('top_p', 'top-p (核)', 0.0, 1.0, 1.0, 0.05,
             '累积概率截断；1.0=关'),
            ('rep_pen', '重复惩罚', 1.0, 1.6, 1.3, 0.05,
             '>1 惩罚已用 token，治打转'),
            ('rep_win', '重复窗口', 8, 256, 64, 8,
             '回看多少个 token 做惩罚'),
            ('max_new', '最长 token', 16, 1024, 300, 8,
             '上限；模型可能提前自然收尾'),
            ('seed', '随机种子', 0, 99999, 42, 1,
             '同参数同种子可复现同一段'),
        ]
        for r, (key, label, lo, hi, dflt, step, hint) in enumerate(defs):
            row = ttk.Frame(pf); row.pack(fill='x', pady=1)
            ttk.Label(row, text=label, width=14).pack(side='left')
            var = tk.DoubleVar(value=dflt)
            if key in ('max_new', 'seed', 'rep_win', 'top_k'):
                var = tk.IntVar(value=int(dflt))
            s = ttk.Scale(row, from_=lo, to=hi, variable=var,
                          orient='horizontal', length=360,
                          command=lambda *a, k=key: self._show_val(k))
            s.pack(side='left', padx=6)
            val = ttk.Label(row, text=str(dflt), width=7)
            val.pack(side='left')
            ttk.Label(row, text=hint, foreground='#888').pack(side='left', padx=10)
            self.sliders[key] = (var, val)
        self.stop_eot = tk.BooleanVar(value=True)
        ttk.Checkbutton(pf, text='遇结束符就收尾（关掉则强行写满 max_new）',
                        variable=self.stop_eot).pack(anchor='w', pady=(4, 0))

        # prompt + 按钮
        cf = ttk.Frame(self.root, padding=8); cf.pack(fill='x')
        ttk.Label(cf, text='故事开头').pack(side='left')
        self.prompt = ttk.Entry(cf, width=60)
        self.prompt.pack(side='left', padx=8)
        self.prompt.insert(0, '小猫在院子里')
        self.btn_gen = ttk.Button(cf, text='重新生成', command=self._start)
        self.btn_gen.pack(side='left', padx=4)
        self.btn_stop = ttk.Button(cf, text='停止', command=self.stop_ev.set, state='disabled')
        self.btn_stop.pack(side='left')

        # 输出
        self.out = scrolledtext.ScrolledText(self.root, wrap='word', font=('Microsoft YaHei', 11))
        self.out.pack(fill='both', expand=True, padx=8, pady=(4, 4))
        self.stat = ttk.Label(self.root, text='就绪', foreground='#666', padding=(8, 4))
        self.stat.pack(fill='x')

    def _reload_models(self):
        tags = list_ckpts()
        self.ckpt['values'] = tags
        if tags:
            self.ckpt.current(0)
            self._ensure_loaded()

    def _show_val(self, key):
        var, val = self.sliders[key]
        v = var.get()
        val.config(text=str(int(v)) if isinstance(v, int) else ('%.2f' % v))

    def _read_params(self):
        p = {}
        for k, (var, _) in self.sliders.items():
            p[k] = var.get()
        p['top_p'] = float(p['top_p'])
        p['stop_at_eot'] = bool(self.stop_eot.get())
        p['prompt'] = self.prompt.get().strip() or '小猫'
        return p

    def _ensure_loaded(self):
        if not self.ckpt.get():
            return
        self._params_snapshot = None
        tag = self.ckpt.get()
        try:
            cfg, model, name = load_fp32(tag)
            if self.mode.get() == 'int4':
                model = int4_roundtrip(model)
            self.cfg, self.model, self.model_name = cfg, model, name
            self.spec.config(text='%s · seq_len=%d · ffn=%d · vocab=%d · %s'
                             % (name, cfg.seq_len, cfg.ffn_hidden, cfg.vocab_size,
                                'int4' if self.mode.get() == 'int4' else 'fp32'))
        except Exception as e:
            self.spec.config(text='加载失败: %s' % e)

    # --- 生成（后台线程 + 流式回填）---
    def _start(self):
        if self.busy or not self.model:
            return
        self._ensure_loaded()
        p = self._read_params()
        self.busy = True
        self.stop_ev.clear()
        self.out.delete('1.0', 'end')
        self.out.insert('1.0', p['prompt'])
        self.btn_gen.config(state='disabled')
        self.btn_stop.config(state='normal')
        self.stat.config(text='生成中…')
        self._t0 = None
        threading.Thread(target=self._worker, args=(p,), daemon=True).start()

    def _worker(self, p):
        import time
        t0 = time.time()
        out_q = self.q
        try:
            full = generate(self.model, self.cfg, self.tok, p['prompt'],
                            temperature=p['temperature'], top_k=int(p['top_k']),
                            top_p=p['top_p'], rep_pen=p['rep_pen'],
                            rep_win=int(p['rep_win']), max_new=int(p['max_new']),
                            stop_at_eot=p['stop_at_eot'], seed=int(p['seed']),
                            stop_flag=self.stop_ev, out_q=out_q)
            out_q.put(('__DONE__', p['prompt'], full, time.time() - t0, self.stop_ev.is_set()))
        except Exception as e:
            out_q.put(('__ERR__', str(e)))

    def _drain(self):
        try:
            while True:
                item = self.q.get_nowait()
                if isinstance(item, tuple):
                    kind = item[0]
                    if kind == '__ERR__':
                        self.stat.config(text='出错：' + item[1])
                        self._finish()
                    elif kind == '__DONE__':
                        _, prompt, full, secs, stopped = item
                        body = full[len(prompt):] if full.startswith(prompt) else full
                        toks = len(self.tok.encode(body).ids)
                        cjk = sum(1 for ch in body if '\u4e00' <= ch <= '\u9fff')
                        self.stat.config(text='完成：%d token / %d 字 · 汉字 %.0f%% · %.1fs%s'
                                         % (toks, len(body), (cjk / max(1, len(body))) * 100,
                                            secs, '（已停止）' if stopped else ''))
                        self._finish()
                else:
                    self.out.insert('end', item)
                    self.out.see('end')
        except queue.Empty:
            pass
        self.root.after(60, self._drain)

    def _finish(self):
        self.busy = False
        self.btn_gen.config(state='normal')
        self.btn_stop.config(state='disabled')


def selftest():
    """无界面自检：加载模型 + 跑一小段生成，验证打包后引擎真能跑。返回退出码。

    【只输出 ASCII】Windows 控制台默认 GBK，打印 '✓' 这类字符会直接
    UnicodeEncodeError 崩掉（打包后的 exe 尤其明显）。自检本身是排障工具，
    不能因为一个符号就挂，所以这里一律用 [OK]/[FAIL]。
    模型生成的中文则先 encode 成 utf-8 再写 bytes，绕开控制台编码。"""
    def say(s):
        try:
            sys.stdout.buffer.write((s + '\n').encode('utf-8'))
            sys.stdout.flush()
        except Exception:
            print(s.encode('ascii', 'replace').decode('ascii'))

    tags = list_ckpts()
    say('checkpoints: %s' % tags)
    if not tags:
        say('[FAIL] ckpts 目录为空（打包没带上资源？）')
        return 1
    tok = Tokenizer.from_file(TOK_PATH)
    say('[OK] tokenizer vocab=%d' % tok.get_vocab_size())
    for mode in ('fp32', 'int4'):
        cfg, model, name = load_fp32(tags[-1])
        if mode == 'int4':
            model = int4_roundtrip(model)
        out = generate(model, cfg, tok, '小猫在院子里',
                       temperature=0.5, top_k=40, top_p=1.0, rep_pen=1.3,
                       rep_win=64, max_new=30, stop_at_eot=True, seed=1)
        say('[%s] %s -> %s' % (mode, name, out[:60]))
        if '\ufffd' in out:
            say('[FAIL] 出现半字/替换符')
            return 1
    say('SELFTEST OK')
    return 0


def main():
    if '--selftest' in sys.argv:
        sys.exit(selftest())
    root = tk.Tk()
    try:
        ttk.Style().theme_use('clam')
    except Exception:
        pass
    Lab(root)
    root.mainloop()


if __name__ == '__main__':
    main()
