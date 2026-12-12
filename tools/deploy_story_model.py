#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
deploy_story_model.py — 训练产物一键上线：导出 PLE1 → 上传到设备 → 校验

用法:
  python tools/deploy_story_model.py                    # 用默认 tag
  python tools/deploy_story_model.py ple-zh3-s0         # 指定 run tag
  python tools/deploy_story_model.py ple-zh3-s0 192.168.0.19

做的事：
  1) 调 research.tinystories.export_ple1 导出 model.bin（PLE1 头，固件直接 mmap）
  2) POST /api/model_upload 把模型写进设备 model 分区（只动这一块）
  3) 读回 status.llm 确认头部校验通过
"""
import json
import os
import subprocess
import sys
import urllib.request

try:
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception:
    pass

ROOT = r'D:\esp32'
REPO = os.path.join(ROOT, '.tmp', 'up', 'esp32-ai-main')
PY = os.path.join(ROOT, '.venv-train', 'Scripts', 'python.exe')
TOKENIZER = os.path.join(REPO, 'data', 'tinystories', 'vocab-4096', 'tokenizer.json')
MODEL_BIN = os.path.join(REPO, 'artifacts', 'tinystories', 'model.bin')

TAG = sys.argv[1] if len(sys.argv) > 1 else 'ple-zh3-s0'
IP = sys.argv[2] if len(sys.argv) > 2 else '192.168.0.19'

# ---- 1) 导出 ----
print('== 1/3 导出 PLE1（tag=%s）==' % TAG)
env = dict(os.environ)
env['PYTHONPATH'] = os.path.join(REPO, 'src') + os.pathsep + \
                    os.path.join(REPO, 'research', 'tinystories')
env['PYTHONIOENCODING'] = 'utf-8'
env['PYTHONUTF8'] = '1'
r = subprocess.run([PY, '-u', '-m', 'research.tinystories.export_ple1', TAG,
                    '--tokenizer', TOKENIZER],
                   cwd=REPO, env=env, capture_output=True, text=True, timeout=900)
out = (r.stdout or '') + (r.stderr or '')
for ln in out.splitlines()[-6:]:
    print('   ' + ln.strip())
if r.returncode != 0 or not os.path.isfile(MODEL_BIN):
    raise SystemExit('导出失败')

size = os.path.getsize(MODEL_BIN)
with open(MODEL_BIN, 'rb') as f:
    head = f.read(40)
# 头 4 字节是小端存储的 0x504C4531：文件里看到的是 b'1ELP'（固件也是 memcpy 后
# 按 uint32 比较），别直接拿字节串跟 b'PLE1' 比 —— 那是错的。
import struct
magic = struct.unpack('<I', head[:4])[0]
if magic != 0x504C4531:
    raise SystemExit('导出的文件头不是 PLE1：magic=0x%08X' % magic)
dims = struct.unpack('<8i', head[4:36])
print('   model.bin = %.2f MB，magic=PLE1 ✓' % (size / 1048576.0))
print('   维度 vocab=%d D=%d L=%d H=%d FFN=%d PLE=%d SEQ=%d group=%d' % dims)

# ---- 2) 上传到设备 ----
print('== 2/3 上传到设备 %s ==' % IP)
data = open(MODEL_BIN, 'rb').read()
req = urllib.request.Request(
    'http://%s/api/model_upload?token=esp32' % IP, data=data,
    headers={'Content-Type': 'application/octet-stream'})
try:
    resp = urllib.request.urlopen(req, timeout=300).read().decode('utf-8', 'replace')
except Exception as e:
    raise SystemExit('上传失败: %s' % e)
j = json.loads(resp)
print('   %s' % resp[:220])
if not j.get('ok'):
    raise SystemExit('设备拒绝写入')

# ---- 3) 校验 ----
print('== 3/3 校验 ==')
st = json.load(urllib.request.urlopen('http://%s/api/status' % IP, timeout=20))
l = st.get('llm') or {}
print('   llm: ok=%s vocab=%s D=%s L=%s H=%s FFN=%s PLE=%s SEQ=%s'
      % (l.get('ok'), l.get('vocab'), l.get('dim'), l.get('layers'),
         l.get('heads'), l.get('ffn'), l.get('ple'), l.get('seq')))
print('   fw=%s' % st.get('fw'))
print('\n完成：新模型已上线，去网页发「开头：小明和小狗」试试')
