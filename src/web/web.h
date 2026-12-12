/**
 * web.h — AsyncWebServer + WebSocket 控制台后端
 */
#pragma once
#include <Arduino.h>
#include <memory>

class AsyncWebServer;
class AsyncWebSocket;

namespace web {

extern String _token;

bool  begin();                       // 启动 HTTP/WS，挂载 LittleFS 前端
void  loop();                        // 心跳清理等（主循环调用）
void  pollWifiScan();                // 异步 WiFi 扫描收尾（主循环调用）

/// 本地故事/云端推理「刚结束」的时刻（millis，0=从未）。
/// 状态灯靠它做「生成结束：红蓝交替闪 5 秒 → 回白灯」。
unsigned long lastGenDoneMs();
void  notifyGenDone();
void  broadcast(const String& json); // 向所有 WS 客户端推送
void  broadcastLog(const String& line);
size_t clientCount();
void  setToken(const String& t);
void  setOtaProgressCb(void (*cb)(int pct));

/// 直接跑一遍 WS 的业务分发（串口 REPL / 单元测试用）。
/// 传入一行 JSON，返回应当回给客户端的 JSON（"" 表示无回复）。
String dispatch(const String& json);

extern std::unique_ptr<AsyncWebServer>  server;
extern std::unique_ptr<AsyncWebSocket>  ws;

} // namespace web
