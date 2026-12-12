#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
front_diff.py — 逐字节比对板上前端文件与工程 data/，并检查 DOM id 契约

症状「页面打开但所有功能无效」的最可能成因：
app.js 引用的元素 id 在 index.html 里不存在 ⇒ $() 返回 null ⇒ 赋值 .onclick
时抛 TypeError ⇒ 脚本顶层后续语句（包括 connect()）永不执行 ⇒ 全瘫。
所以除了比字节，还要静态核对 app.js 用到的 id 是否都在 index.html 里。
"""
import re, sys, urllib.request

try: sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception: pass

IP = sys.argv[1] if len(sys.argv) > 1 else '192.168.4.1'
FILES = ['index.html', 'app.js', 'style.css']


def fetch(path):
    # 超时给足：ESP32 侧 TCP 窗口小，链路一丢包，70KB 的 app.js 能拖到几十秒
    # （10 秒会把慢链误报成「板上读取失败」）
    try:
        return urllib.request.urlopen('http://' + IP + path, timeout=90).read()
    except Exception as e:
        print('  ! 读取 %s 失败: %s' % (path, e))
        return None


def local(path):
    try:
        return open('data/' + path, 'rb').read()
    except Exception:
        return None


print('== 字节级比对（板上 LittleFS vs 工程 data/）==')
board, loc = {}, {}
for f in FILES:
    b, l = fetch('/' + f), local(f)
    board[f], loc[f] = b, l
    if b is None:
        print(f'  {f:12s} 板上读取失败'); continue
    if l is None:
        print(f'  {f:12s} 本地缺失'); continue
    same = b == l
    print(f'  {f:12s} 板上={len(b):6d}B 本地={len(l):6d}B  '
          + ('一致' if same else '★不一致 → 需要 pio run -t uploadfs'))
    if not same:
        # 找出第一处差异
        n = min(len(b), len(l))
        i = next((k for k in range(n) if b[k] != l[k]), n)
        print(f'      首个差异在字节 {i}:')
        print('      板上:', b[max(0,i-40):i+60].decode('utf-8','replace').replace('\n','⏎'))
        print('      本地:', l[max(0,i-40):i+60].decode('utf-8','replace').replace('\n','⏎'))

if board.get('index.html') is None or board.get('app.js') is None:
    sys.exit(1)

html = board['index.html'].decode('utf-8', 'replace')
js = board['app.js'].decode('utf-8', 'replace')

print('\n== DOM 契约：app.js 引用的 id 是否都存在于（板上的）index.html ==')
used = set(re.findall(r"""\$\(['"]#([A-Za-z0-9_\-]+)['"]\)""", js))
used |= set(re.findall(r"""\$\$\(['"]#([A-Za-z0-9_\-]+)""", js))
defined = set(re.findall(r'id="([A-Za-z0-9_\-]+)"', html))
missing = sorted(used - defined)
if missing:
    print('  ✗ app.js 引用但 index.html 没有的 id（会让脚本抛异常并中断后续初始化）:')
    for m in missing:
        print('      #' + m)
else:
    print('  ✓ app.js 引用的 %d 个 id 全部存在' % len(used))

print('\n== 关键元素存在性抽查 ==')
for probe in ['c-autoexec', 'chatlog', 'chatinput', 'tabs', 'logview', 'm-upload',
              'tr-start', 't-classes', 'netdot', 'o-start']:
    print('   %-12s index.html:%s' % (probe, '✓' if 'id="%s"' % probe in html else '✗ 缺失'))

print('\n== index.html 是否真的引入了 app.js/style.css ==')
print('   app.js  :', '✓' if 'app.js' in html else '✗')
print('   style.css:', '✓' if 'style.css' in html else '✗')

print('\n== 板上 app.js 是否含新代码（renderStatus 用 autoexec）==')
print('   引用 #c-autoexec :', '✓' if 'c-autoexec' in js else '✗')
print('   渲染 exec 块     :', '✓' if "m.exec" in js else '✗')
print('   connect() 被调用 :', '✓' if re.search(r'^connect\(\)', js, re.M) else '✗')
