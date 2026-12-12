#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""dom_check.py — app.js 引用的 id 是否都存在于 data/index.html（本地版，不用连板子）"""
import re, sys
try: sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception: pass

js = open('data/app.js', encoding='utf-8').read()
html = open('data/index.html', encoding='utf-8').read()

used = set(re.findall(r"""\$\(['"]#([A-Za-z0-9_\-]+)['"]\)""", js))
used |= set(re.findall(r"""\$\$\(['"]#([A-Za-z0-9_\-]+)""", js))
defined = set(re.findall(r'id="([A-Za-z0-9_\-]+)"', html))
miss = sorted(used - defined)
print('app.js 引用 id: %d  index.html 定义: %d' % (len(used), len(defined)))
print('缺失:', miss if miss else '无')

# 事件绑定完整性：每个 onclick 目标都得存在
targets = set(re.findall(r"""\$\(['"]#([A-Za-z0-9_\-]+)['"]\)\.(onclick|onchange|oninput|addEventListener)""", js))
bad = sorted({t for t, _ in targets if t not in defined})
print('绑定了不存在的元素:', bad if bad else '无')

ok = (not miss) and (not bad)
print('✓ DOM 契约通过' if ok else '✗ DOM 契约不通过')
sys.exit(0 if ok else 1)
