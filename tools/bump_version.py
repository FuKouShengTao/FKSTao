#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
bump_version.py — 烧录固件（-t upload）前自动递增 CFG_FW_VERSION

规则（用户 2026-11-11 定）：
  次版本号是**一位小数**，0..9；到第 10 个就往前进一位（进位到整数部分）。
    7.8 -> 7.9 -> 8.0 -> 8.1 ... -> 9.9 -> 10.0

  以前是 Y+1 无脑加，才会出现 7.10 / 7.11 这种两位小数；现在到 9 就进位。

只对含 upload 的 target 生效；uploadfs（只更新前端）和 SKIP_BUMP=1 都不递增。
"""
Import("env")

import os
import re

from SCons.Script import COMMAND_LINE_TARGETS


def next_version(major, minor):
    """次版本 0..9，超过 9 进位：7.9 -> 8.0"""
    minor += 1
    if minor > 9:
        major += 1
        minor = 0
    return major, minor


def bump_version():
    if os.environ.get("SKIP_BUMP") == "1":
        print("[bump_version] SKIP_BUMP=1，跳过本次递增")
        return
    if "upload" not in COMMAND_LINE_TARGETS:
        return
    path = os.path.join(env.subst("$PROJECT_DIR"), "src", "config.h")
    with open(path, encoding="utf-8") as f:
        src = f.read()
    m = re.search(r'#define CFG_FW_VERSION "beta (\d+)\.(\d+)"', src)
    if not m:
        print('[bump_version] 未找到 CFG_FW_VERSION "beta X.Y"，跳过')
        return
    major, minor = int(m.group(1)), int(m.group(2))
    if minor > 9:
        # 老式两位小数（7.10 这种）先归一：7.12 -> 8.2
        major, minor = major + minor // 10, minor % 10
        print("[bump_version] 归一旧式两位小数 %d.%02d -> %d.%d"
              % (int(m.group(1)), int(m.group(2)), major, minor))
    major, minor = next_version(major, minor)
    new_ver = "beta %d.%d" % (major, minor)
    src = src.replace(m.group(0), '#define CFG_FW_VERSION "%s"' % new_ver, 1)
    with open(path, "w", encoding="utf-8") as f:
        f.write(src)
    print("[bump_version] %s -> %s" % (m.group(0), new_ver))


bump_version()
