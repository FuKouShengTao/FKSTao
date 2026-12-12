# 验证「云端 API 备份 / 导入」：从一块板导出，导进另一块板，再对比两边配置
import json
import re
import serial
import sys
import time

try:
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
except Exception:
    pass


def talk(port, payload, wait=8.0):
    """往 REPL 发一行 JSON，返回解析后的回复字典（跳过日志行）"""
    s = serial.Serial(port, 115200, timeout=0.3)
    time.sleep(0.3)
    s.reset_input_buffer()
    line = payload if isinstance(payload, str) else json.dumps(payload, ensure_ascii=False)
    s.write((line + '\n').encode('utf-8'))
    s.flush()

    buf = bytearray()
    t0 = time.time()
    while time.time() - t0 < wait:
        buf += s.read(8192)
        txt = bytes(buf).decode('utf-8', 'replace')
        if '< ' in txt:
            # 回复可能很长（备份含预设），等到不再增长
            time.sleep(0.4)
            more = s.read(65536)
            if more:
                buf += more
            break
    s.close()

    txt = bytes(buf).decode('utf-8', 'replace')
    reply = None
    for ln in txt.splitlines():
        ln = ln.strip()
        if ln.startswith('< '):
            try:
                reply = json.loads(ln[2:])
            except Exception:
                pass
    return reply, txt


A, B = 'COM7', 'COM9'      # A = WROOM-32E（有配置的旧板），B = S3（新板）

print('== 1) 两块板的版本号 ==')
sa, _ = talk(A, {'t': 'status'})
sb, _ = talk(B, {'t': 'status'})
for tag, st in (('COM7 32E', sa), ('COM9 S3 ', sb)):
    if st:
        print('   %s  fw=%-10s board=%-18s ip=%s  key=%s  模型=%s'
              % (tag, st.get('fw'), st.get('board'), st.get('ip'),
                 '有' if st.get('cloud_has_key') else '无', st.get('cloud_model')))
    else:
        print('   %s  ✗ 无回复' % tag)

print('\n== 2) 从 COM7 导出备份 ==')
bak, raw = talk(A, {'t': 'cloud_backup', 'token': 'esp32'}, wait=10)
if not bak or bak.get('t') != 'cloud_backup':
    print('   ✗ 导出失败:', raw[-300:])
    sys.exit(1)
print('   ✓ 导出成功  地址=%s  模型=%s  Key=%d 字符  预设=%d 条'
      % (bak.get('base'), bak.get('model'), len(bak.get('key') or ''),
         len(bak.get('providers') or [])))
for p in (bak.get('providers') or [])[:5]:
    print('      预设: %-22s %s  key=%s' % (p.get('n'), p.get('b'),
                                            ('%d 字符' % len(p.get('k') or '')) if p.get('k') else '无'))

print('\n== 3) 导入到 COM9（S3）==')
imp, raw = talk(B, {
    't': 'cloud_restore', 'token': 'esp32',
    'base': bak.get('base') or '', 'key': bak.get('key') or '',
    'model': bak.get('model') or '', 'enabled': bool(bak.get('enabled')),
    'providers': bak.get('providers') or [],
}, wait=12)
if not imp or imp.get('t') != 'cloud_restore':
    print('   ✗ 导入失败:', raw[-300:])
    sys.exit(1)
print('   ✓ 导入完成  base=%s  model=%s  key=%s  enabled=%s  预设=%s'
      % (imp.get('base'), imp.get('model'),
         '已写入' if imp.get('hasKey') else '无', imp.get('enabled'), imp.get('providers')))

print('\n== 4) 回读 COM9 的配置，和 COM7 对比 ==')
bak2, _ = talk(B, {'t': 'cloud_backup', 'token': 'esp32'}, wait=10)
fields = ['base', 'key', 'model', 'enabled']
ok = True
for f in fields:
    same = (bak.get(f) == (bak2 or {}).get(f))
    ok = ok and same
    v = bak2.get(f) if bak2 else None
    show = ('%d 字符' % len(v)) if f == 'key' else v
    print('   %-8s %s' % (f, ('✓ 一致：%s' % show) if same else '✗ 不一致（板上=%s）' % show))

n1 = len(bak.get('providers') or [])
n2 = len((bak2 or {}).get('providers') or [])
print('   providers %s' % ('✓ 一致：%d 条' % n2 if n1 == n2 else '✗ %d → %d' % (n1, n2)))
ok = ok and n1 == n2

print('\n== 5) 口令保护 ==')
unauth, _ = talk(B, {'t': 'cloud_backup'}, wait=6)
print('   无 token 导出: %s' % (unauth.get('msg') if unauth else '无回复'))

print('\n结论:', '✓ 备份/导入可用，两块板配置一致' if ok else '✗ 有字段没对上')
