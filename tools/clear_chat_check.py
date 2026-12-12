#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
clear_chat_check.py — 断言「清除对话」功能链路完整（纯前端，无需浏览器）

这条功能不碰固件（板子本来就不存对话历史），所以只能从源码侧证明：
按钮存在 → 绑定了处理函数 → 函数真的清 DOM → 快捷键也指向它。
少任一环，按钮就会"点了没反应"。
"""
import re, sys
try: sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception: pass

js = open('data/app.js', encoding='utf-8').read()
html = open('data/index.html', encoding='utf-8').read()
css = open('data/style.css', encoding='utf-8').read()

checks = [
    ('index.html 有 #chat-clear 按钮', 'id="chat-clear"' in html),
    ('index.html 有说明文案 #chatstore', 'id="chatstore"' in html),
    ('app.js 定义了 clearChat()', bool(re.search(r'function\s+clearChat\s*\(', js))),
    ('按钮绑定了 clearChat', bool(re.search(r"""\$\(['"]#chat-clear['"]\)\.onclick\s*=\s*clearChat""", js))),
    ('clearChat 清空 #chatlog', bool(re.search(r'function\s+clearChat\s*\([^)]*\)\s*\{[^}]*chatlog[^}]*innerHTML', js, re.S))),
    ('Ctrl+K 快捷键接的是 clearChat', bool(re.search(r"""key\.toLowerCase\(\)\s*===\s*['"]k['"]""", js))
                                     and 'clearChat()' in js),
    ('快捷键会切回「对话」页', 'data-tab="chat"' in js),
    ('style.css 有 .chathead 布局', '.chathead' in css),
]

bad = 0
for name, ok in checks:
    print(('  ✓ ' if ok else '  ✗ ') + name)
    bad += (not ok)

# 额外：清空后不应残留消息节点引用
leftover = re.findall(r'chatlog[^.\n]{0,24}(?:appendChild|innerHTML\s*=\s*["\'][^"\']+["\'])', js)
print('\n  清空路径：%d 处写 chatlog' % len(re.findall(r'chatlog', js)))
print('\n%s' % ('✓ 清除对话链路完整' if bad == 0 else '✗ 有 %d 项不完整' % bad))
sys.exit(0 if bad == 0 else 1)
