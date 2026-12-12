#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
fs_check.py — 通过串口 REPL 核对 LittleFS 里的前端/模型文件是否与工程一致

不需要网络通路：走 board 的 fs_list（与网页「文件」页同一接口）。
"""
import json, os, re, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
PROJ = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(HERE, 'pylibs'))
try:
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception:
    pass
sys.path.insert(0, HERE)
from repl_test import Dev   # 复用串口时序

EXPECT = {  # LittleFS 路径 -> 工程内文件
    "/index.html":       os.path.join(PROJ, "data", "index.html"),
    "/app.js":           os.path.join(PROJ, "data", "app.js"),
    "/style.css":        os.path.join(PROJ, "data", "style.css"),
    "/models/default.ain": os.path.join(PROJ, "data", "models", "default.ain"),
}


def main():
    port = sys.argv[1] if len(sys.argv) > 1 else "COM9"
    d = Dev(port)
    d.reset(wait=8)

    ok = True
    for path, localp in EXPECT.items():
        dirname = os.path.dirname(path) or "/"
        base = os.path.basename(path)
        r, _, _ = d.cmd(f'{{"t":"fs_list","dir":"{dirname}"}}', timeout=15)
        items = (r or {}).get("items", [])
        hit = [i for i in items if os.path.basename(i["name"]) == base]
        if not hit:
            print(f"  ✗ {path} 不存在于 LittleFS")
            ok = False
            continue
        want = os.path.getsize(localp)
        got = hit[0]["size"]
        flag = "✓" if got == want else "✗"
        if got != want:
            ok = False
        print(f"  {flag} {path:24s} flash={got:>7d}B  本地={want:>7d}B"
              + ("" if got == want else "   ← 不一致（data/ 改动后未 uploadfs？）"))
    print("结论:", "前端与模型完整一致" if ok else "有不一致，需 pio run -t uploadfs")
    return 0 if ok else 2


if __name__ == "__main__":
    sys.exit(main())
