#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""oneshot_status.py — 不复位，只从串口读一次 #status（用于旁证 clients 计数）"""
import json, os, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE); sys.path.insert(0, os.path.join(HERE, 'pylibs'))
try: sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception: pass
from repl_test import Dev

port = sys.argv[1] if len(sys.argv) > 1 else 'COM9'
d = Dev(port)                       # 不 reset，保留现场
r, lines, _ = d.cmd('#status', timeout=10)
if r:
    print('clients=%s up=%ss sta=%s heap=%s' %
          (r.get('clients'), r.get('up'), r.get('sta'), r.get('heap')))
else:
    print('无响应:', str(lines)[:200])
