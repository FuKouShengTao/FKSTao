/**
 * logbus.h — 环形日志总线
 * 同时输出到 UART0 和网页控制台（WebSocket 广播）
 */
#pragma once
#include <Arduino.h>
#include <stdarg.h>
#include <functional>

class LogBus {
public:
  static const size_t CAP = 4096;         // 环形缓冲字节数
  static const size_t LINE = 200;         // 单行最大

  void begin();
  void printf(const char* level, const char* fmt, ...);
  void raw(const char* line);              // 原样写入 UART + 缓冲，不加时间戳/级别前缀（用于 ASCII 对齐画面）
  void readAll(String& out);               // 取出尚未发送的日志
  bool pending() const { return _w != _r; }
  uint32_t totalLines() const { return _lines; }

  using Sink = std::function<void(const String&)>;
  void onLine(Sink s) { _sink = s; }

private:
  char   _buf[CAP];
  size_t _r = 0, _w = 0;
  uint32_t _lines = 0;
  Sink _sink = nullptr;
};

extern LogBus Log;

#define LOGI(...) Log.printf("INFO", __VA_ARGS__)
#define LOGW(...) Log.printf("WARN", __VA_ARGS__)
#define LOGE(...) Log.printf("ERROR", __VA_ARGS__)
#define LOGD(...) Log.printf("DEBUG", __VA_ARGS__)
