#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
自动往 src/config.h 注入构建时间戳版本号（platformio extra_scripts）。
"""
Import("env")
Import("projenv")

BUILD = env.GetProjectOption("version", "beta 2.2")
flag = '-D CFG_FW_VERSION=\\"%s+%s\\"' % (BUILD, __import__("time").strftime("%Y%m%d-%H%M"))
for e in (env, projenv):
    if flag not in e.get("BUILD_FLAGS", []):
        e.Append(BUILD_FLAGS=[flag])
print("[gen_version] fw =", BUILD, __import__("time").strftime("%Y%m%d-%H%M"))
