#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
pack_ota.py — 把固件 firmware.bin 和前端 littlefs.bin 打包成一个全量 OTA 文件

包格式（小端）：
    "FKFS"  4 字节 magic
    u32     fwLen   固件长度
    u32     fsLen   文件系统长度
    ...     fw      固件数据
    ...     fs      前端数据

设备端用 POST /api/ota_all?token=xxx 上传，固件先写 app 分区、再写 spiffs，
然后重启。插一次 USB 之后，以后换板/升级都能纯无线。

用法：
    python tools/pack_ota.py                      # 默认 esp32dev
    python tools/pack_ota.py -e esp32s3           # S3 N16R8
    python tools/pack_ota.py -e esp32s3 -o out.bin

上限**按该环境的真实分区表算**（以前写死 app 1.5MB / fs 960KB，在 S3 上
既会误拒合法包、又验不出真超限）。
"""
import argparse
import os
import re
import struct
import sys

ROOT   = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MAGIC  = b"FKFS"
PIO_INI = os.path.join(ROOT, "platformio.ini")


def partitions_for(env_name):
    """从 platformio.ini 的 [env:xxx] 里取 board_build.partitions，找不到就按板子猜"""
    csv = None
    if os.path.isfile(PIO_INI):
        sec = None
        for ln in open(PIO_INI, encoding="utf-8", errors="replace"):
            s = ln.strip()
            m = re.match(r"^\[env:([^\]]+)\]", s)
            if m:
                sec = m.group(1)
                continue
            if sec == env_name:
                m = re.match(r"^board_build\.partitions\s*=\s*(\S+)", s)
                if m:
                    csv = m.group(1)
                    break
    if not csv:
        csv = "partitions_s3.csv" if env_name.endswith("s3") else "partitions.csv"
    return os.path.join(ROOT, csv)


def limits_from_csv(path):
    """返回 (app 槽最大值, spiffs 分区大小)；解析失败抛异常"""
    app_max, fs_size = 0, 0
    for ln in open(path, encoding="ascii", errors="replace"):
        s = ln.strip()
        if not s or s.startswith("#"):
            continue
        cols = [c.strip() for c in s.split(",")]
        if len(cols) < 5:
            continue
        name, ptype, sub, _off, size = cols[:5]
        try:
            sz = int(size, 0)
        except ValueError:
            continue
        if ptype == "app":
            app_max = max(app_max, sz)
        elif ptype == "data" and sub in ("spiffs", "littlefs"):
            fs_size = max(fs_size, sz)
    if not app_max or not fs_size:
        raise RuntimeError("分区表里没找到 app / spiffs 分区: %s" % path)
    return app_max, fs_size


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-e", "--env", default="esp32dev", help="PlatformIO 环境名（esp32dev / esp32s3）")
    ap.add_argument("--fw", default=None, help="固件路径（默认取该环境的 build 目录）")
    ap.add_argument("--fs", default=None, help="前端镜像路径")
    ap.add_argument("-o", "--out", default=None, help="输出路径")
    args = ap.parse_args()

    build = os.path.join(ROOT, ".pio", "build", args.env)
    fw = args.fw or os.path.join(build, "firmware.bin")
    fs = args.fs or os.path.join(build, "littlefs.bin")

    for p, label, tip in ((fw, "固件", "-t upload"), (fs, "前端", "-t uploadfs")):
        if not os.path.isfile(p):
            print("[pack] 找不到%s: %s" % (label, p), file=sys.stderr)
            print("[pack] 先跑：python -m platformio run -e %s %s" % (args.env, tip), file=sys.stderr)
            return 2

    p_csv = partitions_for(args.env)
    try:
        app_max, fs_max = limits_from_csv(p_csv)
    except Exception as e:
        print("[pack] 读分区表失败: %s" % e, file=sys.stderr)
        return 2

    fw_data = open(fw, "rb").read()
    fs_data = open(fs, "rb").read()

    bad = False
    if len(fw_data) > app_max:
        print("[pack] 固件 %d B 超过 app 分区 %d B (%.2f MB)"
              % (len(fw_data), app_max, app_max / 1048576.0), file=sys.stderr)
        bad = True
    if len(fs_data) > fs_max:
        print("[pack] 前端 %d B 超过 fs 分区 %d B (%.2f MB)"
              % (len(fs_data), fs_max, fs_max / 1048576.0), file=sys.stderr)
        bad = True
    if bad:
        return 3

    # 版本号：从 config.h 读，写进文件名，免得一堆 out.bin 分不清
    ver = "unknown"
    cfg = os.path.join(ROOT, "src", "config.h")
    if os.path.isfile(cfg):
        m = re.search(r'CFG_FW_VERSION\s+"([^"]+)"', open(cfg, encoding="utf-8").read())
        if m:
            ver = m.group(1).replace(" ", "_")

    out = args.out or os.path.join(ROOT, "release", "%s" % args.env,
                                   "FKSTao_%s_full_ota.bin" % ver.replace("beta_", ""))
    os.makedirs(os.path.dirname(out), exist_ok=True)

    hdr = MAGIC + struct.pack("<II", len(fw_data), len(fs_data))
    with open(out, "wb") as f:
        f.write(hdr)
        f.write(fw_data)
        f.write(fs_data)

    total = len(hdr) + len(fw_data) + len(fs_data)
    print("[pack] 环境   %s  分区表 %s" % (args.env, os.path.basename(p_csv)))
    print("[pack] 版本   %s" % ver.replace("_", " "))
    print("[pack] 固件   %9d B  (上限 %d B，占用 %.1f%%)"
          % (len(fw_data), app_max, len(fw_data) * 100.0 / app_max))
    print("[pack] 前端   %9d B  (上限 %d B，占用 %.1f%%)"
          % (len(fs_data), fs_max, len(fs_data) * 100.0 / fs_max))
    print("[pack] 包头        12 B")
    print("[pack] 总计   %9d B  (%.2f MB)" % (total, total / 1048576.0))
    print("[pack] 输出   %s" % out)
    print("[pack] 刷机   powershell -File tools/flash_full_ota.ps1 -Target <设备IP> -File %s"
          % os.path.relpath(out, ROOT))
    return 0


if __name__ == "__main__":
    sys.exit(main())
