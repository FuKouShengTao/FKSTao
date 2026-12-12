#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""probe_identity.py — 快速确认板端 identity 意图是否已生效（不复位）"""
import os, sys
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE); sys.path.insert(0, os.path.join(HERE, 'pylibs'))
try: sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception: pass
from repl_test import Dev

d = Dev(sys.argv[1] if len(sys.argv) > 1 else 'COM9')
for t in ['你是谁', '你叫什么名字', '打开灯', '关灯']:
    r, _, _ = d.cmd('#chat ' + t, timeout=25)
    r = r or {}
    print(f'「{t}」 action={r.get("action")!r} exec={r.get("exec")!r}')
    print(f'    text: {(r.get("text") or "")[:170]}')
    print()
