#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
pio_pkg_fetch.py — 手动安装 PlatformIO registry 里的包（工具链 / 框架）

为什么需要它：dl.registry.platformio.org 对非 PlatformIO 的 User-Agent 直接返回
403「This download method is not supported」，而 PIO 自己的下载器在本机网络上
会卡死不动。所以这里用 PlatformIO 的 UA 复刻它的下载动作：
  查 registry 列表端点拿 URL + sha256 → 下载 → 校验 → 解压到
  <core>/packages/<name> → 补 .piopm（PIO 靠它判断「已安装」）。

用法:
    python tools/pio_pkg_fetch.py toolchain-xtensa-esp-elf 13.2.0+20240530
    python tools/pio_pkg_fetch.py framework-espidf ~3.50301.0
    python tools/pio_pkg_fetch.py tool-ninja                          # 最新版
    python tools/pio_pkg_fetch.py <名字> <版本> --type framework       # 默认 tool
每装好一个包，重跑一次 pio run 看下一个缺什么（PIO 一次只抱怨一个）。
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import sys
import tarfile
import tempfile
import urllib.parse
import urllib.request

UA = 'PlatformIO/6.1.16'
CORE = os.environ.get('PLATFORMIO_CORE_DIR', r'D:\esp32\.pio-home')
PKGS = os.path.join(CORE, 'packages')
API = 'https://api.registry.platformio.org/v3/packages/{owner}/{type}/{name}'


def find_file(pkg, ver, ptype, owner=None):
    """列表端点里挑版本 + windows 包（深链 /packages/.../<ver> 返回 405，不能用）。
    owner 不确定时按 espressif → platformio 顺序试（tool-cmake/tool-ninja 是
    platformio 官方包，工具链/框架是 espressif 的）。"""
    owners = [owner] if owner else ['espressif', 'platformio']
    data = None
    for own in owners:
        try:
            req = urllib.request.Request(API.format(owner=own, type=ptype, name=pkg),
                                         headers={'User-Agent': UA})
            data = json.load(urllib.request.urlopen(req, timeout=60))
            data['_owner'] = own
            break
        except Exception as e:
            print('   owner=%s 不可用: %s' % (own, e))
    if not data:
        raise SystemExit('registry 里找不到 %s（试过 owner: %s）' % (pkg, owners))
    vers = data.get('versions', [])
    # 版本匹配：精确 → 按前缀（~3.16 匹配 3.16.x）
    chosen = None
    if ver:
        want = ver.lstrip('~^ ').strip()
        exact = [v for v in vers if v['name'] == want]
        if exact:
            chosen = exact
        else:
            chosen = [v for v in vers if v['name'].startswith(want)]
    else:
        chosen = vers
    if not chosen:
        raise SystemExit('registry 里没有 %s 匹配 %s（可用: %s）'
                         % (pkg, ver, [v['name'] for v in vers][:8]))
    for v in chosen:
        for f in v.get('files', []):
            sysf = f.get('system', [])
            if 'windows_amd64' in sysf or 'windows_x86' in sysf:
                return v, f
    raise SystemExit('registry 里找不到 %s@%s 的 windows 包' % (pkg, ver))


def download(url, dest):
    # GitHub release 资产时不时 RST，用 curl 带重试和断点续传，比纯 python 稳
    import subprocess
    r = subprocess.run(['curl.exe', '-sS', '-L', '-A', UA, '--retry', '6',
                        '--retry-delay', '2', '--retry-all-errors',
                        '-o', dest, url], capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit('curl 下载失败: %s' % (r.stderr or r.stdout))
    if not os.path.isfile(dest) or os.path.getsize(dest) == 0:
        raise SystemExit('curl 下载产物为空')
    return os.path.getsize(dest)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('pkg')
    ap.add_argument('ver', nargs='?')
    ap.add_argument('--type', default='tool', choices=['tool', 'framework'])
    ap.add_argument('--owner', default=None, help='registry owner，默认自动试 espressif → platformio')
    args = ap.parse_args()

    pkg, ver, ptype = args.pkg, args.ver, args.type
    v, f, owner = None, None, None
    # find_file 现在返回 (v, f)，owner 附在调用里 —— 重新取
    owners = [args.owner] if args.owner else ['espressif', 'platformio']
    hit = None
    for own in owners:
        try:
            req = urllib.request.Request(API.format(owner=own, type=ptype, name=pkg),
                                         headers={'User-Agent': UA})
            hit = (own, json.load(urllib.request.urlopen(req, timeout=60)))
            break
        except Exception as e:
            print('   owner=%s 不可用: %s' % (own, e))
    if not hit:
        raise SystemExit('registry 里找不到 %s（试过 owner: %s）' % (pkg, owners))
    owner, data = hit
    vers = data.get('versions', [])
    chosen = None
    if ver:
        want = ver.lstrip('~^ ').strip()
        exact = [x for x in vers if x['name'] == want]
        chosen = exact if exact else [x for x in vers if x['name'].startswith(want)]
    else:
        chosen = vers
    if not chosen:
        raise SystemExit('registry 里没有 %s 匹配 %s（可用: %s）'
                         % (pkg, ver, [x['name'] for x in vers][:8]))
    v = f = None
    for x in chosen:
        for ff in x.get('files', []):
            if 'windows_amd64' in ff.get('system', []) or 'windows_x86' in ff.get('system', []):
                v, f = x, ff
                break
        if f:
            break
    if not f:
        raise SystemExit('registry 里找不到 %s@%s 的 windows 包' % (pkg, ver))
    print('[pkg] %s (%s) @ %s  id=%s  %.1f MB'
          % (pkg, ptype, ver, v.get('id'), f['size'] / 1048576.0))

    fd, tmp = tempfile.mkstemp(suffix='.tar.gz', dir=CORE)
    os.close(fd)
    try:
        n = download(f['download_url'], tmp)
        print('[pkg] 下载完成 %.1f MB' % (n / 1048576.0))
        h = hashlib.sha256()
        with open(tmp, 'rb') as fh:
            for b in iter(lambda: fh.read(1 << 20), b''):
                h.update(b)
        digest = h.hexdigest()
        if digest != f['checksum']['sha256']:
            raise SystemExit('sha256 不符\n  期望 %s\n  实际 %s' % (f['checksum']['sha256'], digest))
        print('[pkg] sha256 ✓')

        dst = os.path.join(PKGS, pkg)
        if os.path.isdir(dst):
            print('[pkg] 已存在，先删除旧目录…')
            shutil.rmtree(dst)
        os.makedirs(dst)
        print('[pkg] 解压中（大包要几分钟）…')
        with tarfile.open(tmp, 'r:gz') as tf:
            tf.extractall(dst)
        print('[pkg] 解压到', dst)

        # PIO 用它认「已安装」；缺了会重新下载
        with open(os.path.join(dst, '.piopm'), 'w', encoding='utf-8') as fh:
            json.dump({'type': ptype, 'name': pkg, 'version': ver,
                       'spec': {'owner': 'espressif', 'id': v.get('id'),
                                'name': pkg, 'requirements': None, 'uri': None}},
                      fh, ensure_ascii=False)
        print('[pkg] 写好 .piopm —— 现在可以重跑 pio run')
    finally:
        if os.path.exists(tmp):
            os.remove(tmp)


if __name__ == '__main__':
    main()
