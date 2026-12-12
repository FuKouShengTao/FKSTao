#include "logbus.h"

LogBus Log;

void LogBus::begin() {
  Serial.begin(115200);
  delay(60);
}

void LogBus::printf(const char* level, const char* fmt, ...) {
  char body[LINE];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(body, sizeof(body), fmt, ap);
  va_end(ap);

  unsigned long ms = millis();
  char line[LINE + 48];
  int n = snprintf(line, sizeof(line), "[%8lu.%03lu] %-5s %s\r\n",
                   ms / 1000UL, (ms % 1000UL), level, body);
  if (n <= 0) return;
  if ((size_t)n > sizeof(line)) n = sizeof(line) - 1;

  Serial.print(line);

  for (int i = 0; i < n; i++) {
    size_t nw = (_w + 1) % CAP;
    if (nw == _r) { _r = (_r + 1) % CAP; }   // 满了就丢最老的
    _buf[_w] = line[i];
    _w = nw;
  }
  _lines++;

  if (_sink) _sink(String(body));
}

void LogBus::raw(const char* line) {
  // 原样输出（用于开机 ASCII 画面）：UART 直接打印，同时写入环形缓冲，
  // 这样网页「日志」页也能看到对齐的画面。不加 [时间] 级别 前缀。
  Serial.print(line);
  Serial.print("\r\n");
  const char* p = line;
  for (; *p; ++p) {
    size_t nw = (_w + 1) % CAP;
    if (nw == _r) { _r = (_r + 1) % CAP; }   // 满了就丢最老的
    _buf[_w] = *p;
    _w = nw;
  }
  // 补一个换行进缓冲，让 readAll/pumpLogs 能按行切开
  const char* nl = "\r\n";
  for (int i = 0; i < 2; i++) {
    size_t nw = (_w + 1) % CAP;
    if (nw == _r) { _r = (_r + 1) % CAP; }
    _buf[_w] = nl[i];
    _w = nw;
  }
  _lines++;
}

void LogBus::readAll(String& out) {
  out = "";
  while (_r != _w) {
    out += _buf[_r];
    _r = (_r + 1) % CAP;
  }
}
