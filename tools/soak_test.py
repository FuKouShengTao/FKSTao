# 最终稳定性验收：模型列表 + 云端对话 + 本地故事，循环 3 轮，确认不重启
import json
import subprocess
import sys
import time
import urllib.request

sys.stdout.reconfigure(encoding='utf-8', errors='replace')
IP = '192.168.0.19'


def status():
    return json.load(urllib.request.urlopen('http://%s/api/status' % IP, timeout=10))


def cmd(o, to=90):
    req = urllib.request.Request('http://%s/api/cmd' % IP,
                                 data=json.dumps(o).encode(),
                                 headers={'Content-Type': 'application/json'})
    return json.load(urllib.request.urlopen(req, timeout=to))


print('== 复位 ==')
subprocess.run([sys.executable, r'D:\esp32\.pio-home\packages\tool-esptoolpy\esptool.py',
                '--port', 'COM9', '--after', 'hard_reset', 'chip_id'],
               capture_output=True, text=True, timeout=60)
time.sleep(9)
u0 = status()['up']
print('起始 up=%s reset=%s' % (u0, status()['reset']))

for rnd in range(3):
    print('\n--- 第 %d 轮 ---' % (rnd + 1))
    # 1) 模型列表
    try:
        a = cmd({'t': 'cloud_models', 'token': 'esp32'})
        print('  cloud_models  → %s' % a.get('t'))
    except Exception as e:
        print('  cloud_models  异常 %s' % type(e).__name__)
    time.sleep(3)

    # 2) 云端对话
    try:
        b = cmd({'t': 'cloud_chat', 'text': '你好', 'token': 'esp32'})
        print('  cloud_chat    → %s' % b.get('t'))
    except Exception as e:
        print('  cloud_chat    异常 %s' % type(e).__name__)
    time.sleep(4)

    # 3) 本地故事
    try:
        c = cmd({'t': 'llm_gen', 'text': '小狗', 'tokens': 30, 'token': 'esp32'})
        print('  llm_gen       → %s' % c.get('t'))
    except Exception as e:
        print('  llm_gen       异常 %s' % type(e).__name__)
    time.sleep(4)

    try:
        s = status()
        print('  up=%s reset=%s heap=%s' % (s['up'], s['reset'], s['heap']))
    except Exception:
        print('  ★ 设备失联')

time.sleep(2)
try:
    u1 = status()['up']
    print('\n结束 up=%s（起始 %s）' % (u1, u0))
    print('判定:', '★ 中途重启过（失败）' if u1 < u0 else '✓ 三轮全过，设备稳定')
except Exception as e:
    print('设备失联:', type(e).__name__)
