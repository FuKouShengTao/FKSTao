# 反复复现「切云端模式 → 拉模型列表」这条崩溃路径
import json
import subprocess
import sys
import time
import urllib.request

sys.stdout.reconfigure(encoding='utf-8', errors='replace')
IP = '192.168.0.19'


def cmd(o, to=90):
    req = urllib.request.Request('http://%s/api/cmd' % IP,
                                 data=json.dumps(o).encode(),
                                 headers={'Content-Type': 'application/json'})
    return json.load(urllib.request.urlopen(req, timeout=to))


def status():
    return json.load(urllib.request.urlopen('http://%s/api/status' % IP, timeout=10))


print('== 复位 ==')
subprocess.run([sys.executable, r'D:\esp32\.pio-home\packages\tool-esptoolpy\esptool.py',
                '--port', 'COM9', '--after', 'hard_reset', 'chip_id'],
               capture_output=True, text=True, timeout=60)
time.sleep(9)
u0 = status()['up']
print('起始 up=%s' % u0)

fails = 0
for i in range(6):
    try:
        r = cmd({'t': 'cloud_models', 'token': 'esp32'}, to=60)
        n = len(r.get('models') or []) if isinstance(r, dict) else 0
        print('  第 %d 次 cloud_models → t=%s, %d 个模型' % (i + 1, r.get('t'), n))
    except Exception as e:
        print('  第 %d 次失败: %s %s' % (i + 1, type(e).__name__, str(e)[:60]))
        fails += 1
    time.sleep(1.5)

try:
    u1 = status()['up']
    print('结束 up=%s（起始 %s）' % (u1, u0))
    print('判定:', '★ 重启了（崩了）' if u1 < u0 else '全部通过，没崩')
except Exception as e:
    print('设备失联:', type(e).__name__)
