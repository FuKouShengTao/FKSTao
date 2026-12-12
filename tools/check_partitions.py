"""
check_partitions.py — 编译前静态校验分区表（PlatformIO extra_scripts, pre）

堵的事故：platformio.ini 声明 flash_size 与物理不符 / 分区超出 flash 末尾 /
分区重叠 → 镜像取模回绕写砸 app 分区 → 板子 30ms 一次 SW_RESET 且不打印任何东西。

规则：
  * 解析 partitions.csv，检查 app 分区的 subtype 0/1 与偏移对齐
  * 全部分区必须落在 [0, flash_size)，app 必须 0x10000 对齐
  * 分区之间不得重叠
  * LittleFS/spiffs 分区剩余空间必须容得下 data_dir 实际内容 + 安全余量
  * 顺带校验 AI_MAX_MODEL_BYTES 不超过 FS 分区大小的一半（无 PSRAM 时模型还要进 RAM）
"""
import os
import re
import sys

Import("env")  # noqa

proj = env.subst("$PROJECT_DIR")


def parse_flash_bytes():
    """board_upload.flash_size 可能是 '4MB' / '8MB' / 纯数字。返回字节数。

    必须走 BoardConfig：$BOARD_UPLOAD_FLASH_SIZE 这类 subst 变量在 extra_scripts
    pre 阶段还没注入（会一律 fallback 成 4MB）—— 表现就是编 esp32s3 时这个脚本
    拿 4MB 表去校验 16MB 的板子，守卫形同虚设还误报「占用 86.7%」。"""
    raw = ""
    try:
        board = env.BoardConfig()
        for key in ("upload.flash_size", "build.flash_size"):
            v = board.get(key, "")
            if v:
                raw = str(v).strip()
                break
    except Exception:
        pass
    if not raw:
        raw = (env.subst("$BOARD_UPLOAD_FLASH_SIZE") or
               env.subst("$BOARD_BUILD_FLASH_SIZE") or "4MB").strip()
    if not raw:
        return 4 * 1024 * 1024
    num = re.sub(r"[^\d]", "", raw) or "0"
    if "MB" in raw.upper():
        return int(num) * 1024 * 1024
    if "KB" in raw.upper():
        return int(num) * 1024
    return int(num)


FLASH = parse_flash_bytes()

CSV = os.path.join(proj, "partitions.csv")
# 多环境共用这个脚本：S3 用 partitions_s3.csv，别硬编码。
# 同样走 BoardConfig（build.partitions），subst 在 pre 阶段拿不到。
_pcsv = ""
try:
    _pcsv = str(env.BoardConfig().get("build.partitions", "") or "").strip()
except Exception:
    pass
if not _pcsv:
    _pcsv = (env.subst("$BOARD_BUILD_PARTITIONS") or "").strip()
if _pcsv:
    CSV = _pcsv if os.path.isabs(_pcsv) else os.path.join(proj, _pcsv)
DATA = os.path.join(proj, "data")


def parse_csv(path):
    parts = []
    with open(path, encoding="ascii", errors="replace") as f:
        for ln in f:
            ln = ln.strip()
            if not ln or ln.startswith("#"):
                continue
            cols = [c.strip() for c in ln.split(",")]
            if len(cols) < 5:
                continue
            name, ptype, sub, off, size = cols[:5]
            try:
                o = int(off, 0)
                s = int(size, 0)
            except ValueError:
                fail("无法解析行: %s" % ln)
            parts.append(dict(name=name, type=ptype, sub=sub, off=o, size=s))
    return parts


def fail(msg):
    print("\n[check_partitions] ✗ " + msg)
    print("[check_partitions] 已中止编译 —— 修好分区表再来，别把 flash 写坏。\n")
    env.Exit(1)


if not os.path.exists(CSV):
    fail("找不到 %s" % CSV)

parts = parse_csv(CSV)
if not parts:
    fail("partitions.csv 没有有效条目")

print("[check_partitions] flash_size = %d bytes (%.1f MB)" % (FLASH, FLASH / 1048576.0))

seen = []
for p in parts:
    end = p["off"] + p["size"]
    if end > FLASH:
        fail("分区 %s 结束于 0x%x，超出 flash 末尾 0x%x。"
             "（要么 flash 实际更小，要么该分区太大）" % (p["name"], end, FLASH))
    if p["type"] == "app" and p["off"] % 0x10000:
        fail("app 分区 %s 偏移 0x%x 未 64KB 对齐" % (p["name"], p["off"]))
    if p["type"] == "app" and p["size"] % 4:
        fail("app 分区 %s 大小必须 4 字节对齐" % p["name"])
    if p["size"] <= 0:
        fail("分区 %s 大小非法" % p["name"])
    seen.append((p["off"], end, p["name"]))

seen.sort()
for i in range(1, len(seen)):
    if seen[i][0] < seen[i - 1][1]:
        fail("分区重叠: %s [0x%x,0x%x) 与 %s [0x%x,0x%x)" %
             (seen[i - 1][2], seen[i - 1][0], seen[i - 1][1],
              seen[i][2], seen[i][0], seen[i][1]))

apps = [p for p in parts if p["type"] == "app"]
if len(apps) < 2:
    print("[check_partitions] ! 只有 %d 个 app 分区，OTA 双槽回滚不可用" % len(apps))

fs = [p for p in parts if p["sub"] in ("spiffs", "littlefs")]
if fs:
    fsp = fs[0]
    used = 0
    for root, dirs, files in os.walk(DATA):
        dirs[:] = [d for d in dirs if not d.startswith(".")]
        for fn in files:
            if fn.startswith("."):
                continue
            used += os.path.getsize(os.path.join(root, fn))
    # littlefs 元数据开销：每文件~2块 + 目录
    nfiles = sum(1 for r, d, f in os.walk(DATA) for x in f if not x.startswith("."))
    overhead = nfiles * 8192 + 65536
    need = used + overhead
    print("[check_partitions] LittleFS 分区 %s = %d B；data/ 实际 %d B + 元数据约 %d B"
          % (fsp["name"], fsp["size"], used, overhead))
    if need > fsp["size"] * 0.94:
        fail("data/ 内容（含 littlefs 元数据）需要 %d B，分区只有 %d B，"
             "uploadfs 会在运行时报空间不足。删掉些文件或加大分区。" % (need, fsp["size"]))

    # 模型上限：单文件占 FS 的一半以内，且不超过固件 RAM 限制
    cfg = os.path.join(proj, "src", "config.h")
    if os.path.exists(cfg):
        txt = open(cfg, encoding="utf-8", errors="replace").read()
        m = re.search(r"#define\s+AI_MAX_MODEL_BYTES\s+\(?(\d+)\s*\*\s*(\d+)", txt)
        if m:
            cap = int(m.group(1)) * int(m.group(2))
            if cap > fsp["size"] * 0.6:
                print("[check_partitions] ! AI_MAX_MODEL_BYTES=%d 超过 FS 分区 60%%，"
                      "上传大模型会挤爆文件系统" % cap)
            # 只在无 PSRAM 的小 flash 板（WROOM-32E 4MB）上提醒；S3 N16R8 有 8MB PSRAM
            if cap > 600 * 1024 and FLASH < 8 * 1024 * 1024:
                print("[check_partitions] ! AI_MAX_MODEL_BYTES=%d 偏大："
                      "无 PSRAM 的 WROOM-32E 很难连续分配，训练/推理都会失败" % cap)

print("[check_partitions] ✓ 分区表自洽（%d 个分区，无重叠，未越界）" % len(parts))

# ---------- 固件体积 vs app 分区 ----------
# 事故复盘：app 分区只有 1.375MB 而固件 1.19MB（86%）时，checkprogsize 会报
# "86.1%" 却仍然通过，等到某天超 100% 才在烧录阶段炸。这里提前钉死。
# SCons 用关键字参数调用 action：target=…, source=…, env=…
def guard_program_size(target=None, source=None, env=None, **kw):
    e = env if env is not None else globals().get("env")
    binp = os.path.join(str(e.subst("$BUILD_DIR")), "firmware.bin")
    if not os.path.exists(binp) or not apps:
        return None
    sz = os.path.getsize(binp)
    smallest = min(a["size"] for a in apps)
    pct = sz * 100.0 / smallest
    print("[check_partitions] firmware.bin = %d B，app 分区 %d B（占用 %.1f%%）"
          % (sz, smallest, pct))
    if sz > smallest:
        fail("固件 %d B 超出 app 分区 %d B，板子会无限复位且不打印任何东西。"
             "裁代码，或改小 FS 分区换取更大的 app 分区。" % (sz, smallest))
    if pct > 92:
        print("[check_partitions] ! app 分区已用 %.0f%%，再加依赖就会烧不进去。" % pct)
    return None


env.AddPostAction("$BUILD_DIR/firmware.bin", guard_program_size)

