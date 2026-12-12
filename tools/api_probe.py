import re, sys, glob, os

base = sys.argv[1] if len(sys.argv) > 1 else None
if not base:
    for pat in [r'.pio/libdeps/*/ESPAsyncWebServer/src',
                r'.probe/.pio/libdeps/*/ESPAsyncWebServer/src']:
        g = glob.glob(pat)
        if g: base = g[0]; break
print("SRC:", base)

ws = open(os.path.join(base, 'AsyncWebSocket.h'), encoding='utf-8', errors='replace').read()
print("\n=== AsyncWebSocket members ===")
for ln in ws.splitlines():
    s = ln.strip()
    if re.match(r'(void|size_t|bool|uint32_t|class|SendStatus|AsyncWebSocket)\b', s) and '(' in s:
        if any(k in s for k in ['set', 'get', 'max', 'enable', 'disable', 'count', 'cleanup',
                                'text', 'printf', 'availableFor', 'onEvent', 'onMessage', 'close']):
            print(' ', s[:150])

srv = open(os.path.join(base, 'ESPAsyncWebServer.h'), encoding='utf-8', errors='replace').read()
print("\n=== AsyncStaticWebHandler ===")
m = re.search(r'class AsyncStaticWebHandler.*?\n\};', srv, re.S)
seg = m.group(0) if m else ''
j2 = srv.find('class AsyncStaticWebHandler')
alt = ''
for f in glob.glob(os.path.join(base, '*.h')):
    t = open(f, encoding='utf-8', errors='replace').read()
    if 'class AsyncStaticWebHandler' in t:
        i = t.find('class AsyncStaticWebHandler')
        alt = t[i:i + 2500]
        print("  (found in", os.path.basename(f) + ")")
        break
for ln in (alt or seg).splitlines():
    s = ln.strip()
    if re.match(r'(AsyncStaticWebHandler|void|bool)\b', s) and '(' in s:
        print(' ', s[:160])

print("\n=== request->send overloads ===")
i = srv.find('class AsyncWebServerRequest')
seg = srv[i:i + 9000]
for ln in seg.splitlines():
    s = ln.strip()
    if s.startswith('void send') or s.startswith('AsyncWebServerResponse') or s.startswith('bool arg') or s.startswith('String arg') or s.startswith('const String'):
        print(' ', s[:180])
