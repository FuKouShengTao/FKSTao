/**
 * web.cpp — 控制台后端（HTTP 静态站点 + REST + WebSocket），基于 ESP32Async/ESPAsyncWebServer 3.x
 *
 * WS 协议（JSON，客户端可用 _c 携带请求号，服务端原样回带以便配对）：
 *   → {"t":"chat","text":"打开灯"}
 *   ← {"t":"reply","text":"…","action":"gpio","arg":"2,1","ms":1.4,"heap":…,"model":true}
 *   → {"t":"gpio","pin":2,"level":1} {"t":"pwm","pin":26,"duty":200}
 *   → {"t":"servo","pin":13,"deg":90} {"t":"color","name":"red"}
 *   → {"t":"scan"} {"t":"status"} {"t":"model_list"} {"t":"fs_list","dir":"/"}
 *   → {"t":"train_reset","classes":["开灯","关灯",…]}
 *   → {"t":"add_sample","text":"开灯","label":0}
 *   → {"t":"train","epochs":40,"lr":0.06,"path":"/models/ondevice.ain"}
 *   → {"t":"model_load","path":"…"} {"t":"model_del","path":"…"} {"t":"model_unload"}
 *   → {"t":"cfg","ssid":"…","pass":"…","token":"…","reboot":true}
 *   → {"t":"reboot"}
 *   ← {"t":"train_progress","epoch":3,"loss":0.41,"acc":0.88,"heap":…}
 *   ← {"t":"train_done","acc":0.95,"bytes":14314,"path":"…"}
 *   ← {"t":"ota","pct":37,"bytes":…} {"t":"log","line":"…"} {"t":"event",…}
 *
 * REST：
 *   GET  /api/status /api/list?dir=/models /api/parts /api/dl?path=…
 *   POST /api/chat        (q=…)
 *   POST /api/cmd         (t=…&token=…&pin=…)   WS 不可用时的兜底
 *   POST /api/upload?token=…&name=…             multipart field: file
 *   POST /api/ota?token=…                       raw body = firmware.bin
 *   POST /api/write?token=…&path=/index.html    raw body = 文件内容
 */
#include "web.h"
#include "../config.h"
#include "../logbus.h"
#include "../device/device.h"
#include "../ai/engine.h"
#include "../ai/trainer.h"
#include "../ota.h"
#include "../llm/llm_story.h"
#include "../easteregg.h"      // 对话彩蛋（本地命中即回，两平台共用）

#include <ESPAsyncWebServer.h>
#include <LittleFS.h>
#include <ArduinoJson.h>
#include <Update.h>
#include <esp_system.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>

namespace web {

String _token = DEVICE_TOKEN_DEFAULT;
std::unique_ptr<AsyncWebServer> server;
std::unique_ptr<AsyncWebSocket> ws;
static void (*_otaCb)(int) = nullptr;
static String g_scanJson;   // 最近一次 WiFi 扫描结果（扫描会中断热点，前端靠它重试拉取）

/* 生成（本地故事 / 云端推理）刚结束的时刻。状态灯要用它做「结束提示」：
   红蓝交替闪 5 秒再回白灯，用户不看屏幕也知道写完了。0 = 从未结束过。 */
static volatile unsigned long s_genDoneAt = 0;
void notifyGenDone() { s_genDoneAt = millis(); }
unsigned long lastGenDoneMs() { return s_genDoneAt; }

void setOtaProgressCb(void (*cb)(int)) { _otaCb = cb; }
void setToken(const String& t) { _token = t; }

/* ArduinoJson 7 的 StaticJsonDocument 已标记 deprecated，但它是这里唯一
   可预测内存的选择（不占用全局分配器，尺寸按用途写死）。 */
using Doc = StaticJsonDocument<1>;      // 仅用于让 -Wno-deprecated 有对象

static const char* MIME(const String& p) {
  if (p.endsWith(".html") || p.endsWith(".htm")) return "text/html; charset=utf-8";
  if (p.endsWith(".js"))   return "application/javascript; charset=utf-8";
  if (p.endsWith(".css"))  return "text/css; charset=utf-8";
  if (p.endsWith(".json")) return "application/json";
  if (p.endsWith(".png"))  return "image/png";
  if (p.endsWith(".svg"))  return "image/svg+xml";
  if (p.endsWith(".ico"))  return "image/x-icon";
  if (p.endsWith(".woff2"))return "font/woff2";
  return "application/octet-stream";
}

size_t clientCount() { return ws ? ws->count() : 0; }

/* 出站帧队列 —— 修「一用云端就断一下」
   以前 broadcast() 直接 ws->textAll()，而调用者不一定是同一上下文：
   云端结果来自 cloudWorkerTask、训练进度来自 trainer 任务、OTA 进度来自
   HTTP 回调，同时浏览器还每 4 秒发一次 status。两个上下文同时往同一个
   WS 客户端写帧时会写失败，服务端记 `WS #N 错误` 后把客户端踢掉，浏览器
   就得分神重连一次（串口里能看到「云 AI: …」紧跟着「WS #2 错误 / 断开」）。
   改成：谁都能 broadcast（只入队），真正的写入统一在主 loop 里做，一次
   只发一帧，上下文唯一。 */
static QueueHandle_t s_outQ = nullptr;
static constexpr int OUT_Q_LEN    = 24;    // 24 帧 ≈ 够扛住一轮训练进度突发
static constexpr int OUT_PER_LOOP = 12;    // 每轮最多发这么多，别让 loop 卡住

void broadcast(const String& json) {
  if (!ws || !ws->count()) return;                 // 没客户端就别排队
  if (!s_outQ) { ws->textAll(json); return; }      // 队列还没建（启动早期）
  String* p = new (std::nothrow) String(json);
  if (!p) return;
  if (xQueueSend(s_outQ, &p, 0) != pdTRUE) delete p;   // 满了就丢，绝不阻塞调用者
}

static void flushOut() {
  if (!ws || !s_outQ) return;
  String* p = nullptr;
  int n = 0;
  while (n++ < OUT_PER_LOOP && xQueueReceive(s_outQ, &p, 0) == pdTRUE) {
    if (p) { ws->textAll(*p); delete p; }
  }
}

void broadcastLog(const String& line) {
  StaticJsonDocument<600> d;
  d["t"] = "log";
  d["line"] = line;
  char out[600];
  size_t n = serializeJson(d, out);
  if (n) broadcast(String(out, n));
}

/* ---------------- 状态快照 ---------------- */
static String statusPayload() {
  StaticJsonDocument<1400> d;
  d["t"] = "status";
  d["fw"] = CFG_FW_VERSION;
  d["app"] = CFG_APP_NAME;
  d["board"] = CFG_BOARD_NAME;
  d["spec"]  = CFG_BOARD_SPEC;              // 规格串（Flash/PSRAM 大小）
  d["up"] = millis() / 1000;
  d["heap"] = ESP.getFreeHeap();
  d["largest"] = ESP.getMaxAllocHeap();
  d["minHeap"] = ESP.getMinFreeHeap();
  d["freq"] = ESP.getCpuFreqMHz();
  /* 芯片（SoC）内置温度传感器 —— 不需要任何外接件，开机即有，和「多少度」意图
     读的外接 NTC 是两回事。Arduino 核心按芯片分支：原始 ESP32 走 ROM
     temprature_sens_read()，S3 走 IDF temp_sensor，两者都返回摄氏度。
     S3 驱动偶尔返回 NAN（传感器没起来），这里用 isfinite 挡掉，异常存 -999，
     前端据此显示「--」。注：ESP32 早期硅（rev<3）内置传感器偏低约 13°C，
     本项目 32E 是 rev v3.1，无此问题。 */
  {
    float ct = temperatureRead();
    d["chipTemp"] = isfinite(ct) ? (double)(int)(ct * 10.0f + (ct >= 0 ? 0.5f : -0.5f)) / 10.0 : -999.0;
  }
  /* 硬件详情（设备信息页展示）。ESP.getChipModel/Revision/Cores/PsramSize、
     getFlashChipMode/Speed 都在核心 Esp.h 里，32E 和 S3 通用；32E 无 PSRAM
     时 getPsramSize() 返回 0，前端据此不显示那行。 */
  d["chip"]        = ESP.getChipModel();               // "ESP32-S3" / "ESP32"
  d["chipRev"]     = ESP.getChipRevision();
  d["chipCores"]   = ESP.getChipCores();
  d["psramKB"]     = ESP.getPsramSize() / 1024;
  d["psramFreeKB"] = ESP.getFreePsram() / 1024;
  d["flashSpeedMHz"] = ESP.getFlashChipSpeed() / 1000000;
  {
    const char* fm[] = {"QIO", "QOUT", "DIO", "DOUT", "FAST", "SLOW"};
    int mi = (int)ESP.getFlashChipMode();
    d["flashMode"] = (mi >= 0 && mi < 6) ? fm[mi] : String("?");
  }
  d["model"] = ai::Ai.loaded() ? ai::Ai.modelName() : "";
  d["modelLoaded"] = ai::Ai.loaded();
  d["classes"] = ai::Ai.loaded() ? ai::Ai.model().nClasses() : 0;
  d["samples"] = ai::TrainerInstance.count();
  d["cap"] = ai::TrainerInstance.capacity();
  d["wifi"] = WiFi.status() == WL_CONNECTED ? WiFi.SSID() : String("(AP/未连)");
  d["rssi"] = (int)WiFi.RSSI();
  d["bssid"] = WiFi.BSSIDstr();             // 连的是哪个 AP 的 MAC（多 AP 时排查用）
  d["channel"] = (int)WiFi.channel();       // WiFi 信道
  d["sta"]  = WiFi.status() == WL_CONNECTED;
  d["ip"]   = WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : String(AP_IP);
  d["mac"]  = WiFi.macAddress();
  d["clients"] = clientCount();
  d["flashKB"] = ESP.getFlashChipSize() / 1024;
  d["fsUsed"] = LittleFS.usedBytes();
  d["fsTotal"] = LittleFS.totalBytes();
  d["color"] = dev::_color;
  d["ssid"]  = ota::wifiSsid();                  // NVS 里的首选（列表第一条）
  d["connectedSsid"] = WiFi.status() == WL_CONNECTED ? WiFi.SSID() : String("");
  d["autoexec"] = ota::autoExecEnabled();
  d["led"]   = ota::ledPin();
  d["cloud_base"] = ota::cloudBase();
  d["cloud_model"] = ota::cloudModel();
  d["cloud_enabled"] = ota::cloudEnabled();
  d["static_ip"]   = ota::staticIp();
  d["static_gw"]   = ota::staticGw();
  d["static_mask"] = ota::staticMask();
  d["static_dns"]  = ota::staticDns();
  d["mdns"] = String(CFG_MDNS_HOST) + ".local";
  d["cloud_has_key"] = ota::cloudKey().length() > 0;
  d["reset"] = (int)esp_reset_reason();
  d["slot"]  = ota::runningSlot();
#if CFG_LLM_STORY
  /* 本地故事模型信息。只有 S3 才有 model 分区，32E 上这段整体不编译 ——
     status 里干脆没有 llm 字段，前端据此把「本地故事」那张卡片藏掉，
     而不是显示一行"不支持"让人以为坏了。 */
  {
    llmstory::Info li = llmstory::readInfo();
    JsonObject l = d["llm"].to<JsonObject>();
    l["part"]    = li.partFound;
    l["partKB"]  = (unsigned)(li.partBytes / 1024);
    l["ok"]      = li.ok;
    l["vocab"]   = li.vocab;
    l["dim"]     = li.dim;
    l["layers"]  = li.layers;
    l["heads"]   = li.heads;
    l["ffn"]     = li.ffn;
    l["ple"]     = li.ple;
    l["seq"]     = li.seq;
    l["group"]   = li.group;
    l["loaded"]  = li.ok;
  }
#endif
  // 板载灯清单：RGB（48）先给，后面跟用户 LED（扫出来的普通 LED）
  {
    JsonArray leds = d["leds"].to<JsonArray>();
    JsonObject rgb = leds.add<JsonObject>();
    rgb["p"] = GPIO_BUILTIN_LED;
    rgb["kind"] = "rgb";
    rgb["v"] = dev::gpioStates().size() > (size_t)GPIO_BUILTIN_LED
               ? dev::gpioStates()[GPIO_BUILTIN_LED] : -1;
    rgb["color"] = dev::_color;
    rgb["bri"] = dev::ledBrightness();          // 设备页亮度滑块用它回显
    rgb["theme"] = dev::ledTheme();             // 灯效主题（「生成结束」提示样式）
    for (int i = 0; i < CFG_USER_LED_COUNT; i++) {
      int p = CFG_USER_LED_PINS[i];
      if (p < 0) continue;
      JsonObject e = leds.add<JsonObject>();
      e["p"] = p;
      e["kind"] = "led";
      e["v"] = dev::gpioStates().size() > (size_t)p ? dev::gpioStates()[p] : -1;
    }
  }
  String s; serializeJson(d, s);
  return s;
}

static String fileListPayload(const char* dir) {
  StaticJsonDocument<2048> d;
  JsonObject root = d.to<JsonObject>();
  root["t"] = "list";
  root["dir"] = String(dir);
  JsonArray a = root["items"].to<JsonArray>();
  File root_f = LittleFS.open(dir[0] ? dir : "/");
  if (root_f && root_f.isDirectory()) {
    for (File f = root_f.openNextFile(); f; f = root_f.openNextFile()) {
      if (a.size() >= 40) { f.close(); break; }
      JsonObject o = a.add<JsonObject>();
      String nm = f.name();
      while (nm.startsWith("/")) nm = nm.substring(1);
      o["name"] = nm;
      o["size"] = f.size();
      o["dir"]  = f.isDirectory();
      f.close();
    }
  } else if (root_f) root_f.close();
  String s; serializeJson(d, s);
  return s;
}

/* ---------------- 授权 ---------------- */
static bool authorized(const String& tok) {
  if (_token.length() == 0) return true;
  return tok == _token;
}

/* ---------------- 云/推理工作线程的排队结构（前向声明） ----------------
   放在 handleChat 之前：彩蛋要把任务排进同一个队列，而队列与 CloudJob 的
   定义在文件后面（踩过：不提前声明就是一串 'was not declared in this scope'）。 */
static QueueHandle_t  s_cloudQ   = nullptr;
static volatile bool  g_chatBusy = false;
struct CloudJob { uint8_t kind; String q, effort, history; bool sense; };  // kind 0=models 1=chat 3=本地故事 4=彩蛋

/* ---------------- 业务分发 ---------------- */
static String handleChat(const String& text) {
  String reply, action, arg;
  unsigned long t0 = micros();          // 计时从进函数就开始，彩蛋也要报耗时

  /* ---- 彩蛋：本地任何模式下命中关键词都直接回预设文案，不进模型 ----
     （用户 2026-11-16：叶瞬光 / 仪玄 / 蕾米艾尔 / 流萤 / 世界全剧终；
       「她本是」随机抽一段。云端模式走另一条路，不受影响。） */
  if (egg::match(text, reply)) {
    /* 命中后**不在请求里直接返回**，而是交给工作线程逐字慢放 + 亮紫灯，
       让节奏跟"生成故事"一致（用户 2026-11-16：让它慢一点、指示灯也动起来）。
       前端收到 llm_ack 就会进入"生成中"的 UI 状态，和故事机走同一条路。 */
    if (!s_cloudQ) {
      StaticJsonDocument<64> e0;
      e0["t"] = "error"; e0["msg"] = "工作线程未就绪";
      String s0; serializeJson(e0, s0); return s0;
    }
    if (g_chatBusy) {
      StaticJsonDocument<64> e0;
      e0["t"] = "error"; e0["msg"] = "正忙，稍后再试";
      String s0; serializeJson(e0, s0); return s0;
    }
    CloudJob* job = new (std::nothrow) CloudJob{4, reply, "", "", false};
    if (!job) return F("{\"t\":\"error\",\"msg\":\"内存不足\"}");
    g_chatBusy = true;
    if (xQueueSend(s_cloudQ, &job, 0) != pdTRUE) {
      delete job; g_chatBusy = false;
      return F("{\"t\":\"error\",\"msg\":\"队列满\"}");
    }
    LOGI("彩蛋命中: %s（%d 字，逐字慢放）", text.c_str(), reply.length());
    (void)t0;
    return F("{\"t\":\"llm_ack\"}");
  }
  ai::Context ctx; ai::collectContext(ctx); ai::Ai.setContext(ctx);
  ai::Ai.chat(text, reply, action, arg);

  // 真正动手：chat 只给出意图和措辞，硬件动作在这里执行。
  // 少了这一环，回复就是「说已开灯但 GPIO 从没被碰过」的幻觉。
  String did = ai::Ai.execAction(action, arg);
  float ms = (micros() - t0) / 1000.0f;

  StaticJsonDocument<1400> d;
  d["t"] = "reply";
  d["text"] = reply;
  d["action"] = action;
  d["arg"] = arg;
  if (did.length()) d["exec"] = did;
  // 门控拦下了什么 —— 没有这个字段，客户端只能靠文案猜，
  // 自动化测试的断言会退化成恒真（见 engine.h lastBlockedAction 注释）
  if (ai::Ai.lastBlockedAction.length()) d["blocked"] = ai::Ai.lastBlockedAction;
  d["ms"] = ms;
  d["heap"] = ESP.getFreeHeap();
  d["model"] = ai::Ai.loaded();
  d["autoexec"] = ota::autoExecEnabled();
  String s; serializeJson(d, s);
  LOGI("AI: %s -> %s%s", text.c_str(), reply.c_str(),
       did.length() ? (" [" + did + "]").c_str() : "");
  return s;
}

/* ---------------- 云端 LLM（OpenAI 兼容 chat/completions） ---------------- */

/* 路 A：把整机实时快照拼成一条 system prompt，让云端「读到」设备的一切
   —— 不止针脚，还有芯片、存储、网络、AI 模型、云端配置、运行状态。
   只读注入，不改变「硬件控制走本地」的分工。 */
static const char* resetReasonStr(int r) {
  switch (r) {
    case 1: return "上电"; case 2: return "外部复位"; case 3: return "看门狗";
    case 4: return "棕色掉电"; case 5: return "看门狗复位"; case 6: return "深度睡眠";
    case 7: return "重启(软件)"; default: return "未知";
  }
}

static String buildDeviceStatePrompt() {
  String s = "你是运行在 FKSTao 设备上的 AI 助手。下面是本机实时快照，回答设备相关问题时依据它（这些只是只读信息，你不能直接改硬件）：\n";
  char b[128];

  // ---- 芯片 / 固件 ----
  s += "【芯片】";
  s += ESP.getChipModel();
  snprintf(b, sizeof(b), " rev%d · %d 核 @ %dMHz · SDK %s · MAC %s\n",
           ESP.getChipRevision(), ESP.getChipCores(), ESP.getCpuFreqMHz(),
           esp_get_idf_version(), WiFi.macAddress().c_str());
  s += b;

  snprintf(b, sizeof(b), "【固件】%s · 运行分区 %s · 上次复位 %s · 已运行 %lu 分 %lu 秒\n",
           CFG_FW_VERSION, ota::runningSlot(), resetReasonStr((int)esp_reset_reason()),
           (unsigned long)(millis() / 60000), (unsigned long)((millis() / 1000) % 60));
  s += b;

  // ---- 存储 ----
  snprintf(b, sizeof(b), "【内存】空闲 %luKB / 最大块 %luKB / 历史最低 %luKB\n",
           (unsigned long)(ESP.getFreeHeap() / 1024),
           (unsigned long)(ESP.getMaxAllocHeap() / 1024),
           (unsigned long)(ESP.getMinFreeHeap() / 1024));
  s += b;
  snprintf(b, sizeof(b), "【Flash】%luMB · LittleFS %lu / %lu KB\n",
           (unsigned long)(ESP.getFlashChipSize() / 1048576),
           (unsigned long)(LittleFS.usedBytes() / 1024),
           (unsigned long)(LittleFS.totalBytes() / 1024));
  s += b;

  // ---- 网络 ----
  bool sta = (WiFi.status() == WL_CONNECTED);
  if (sta) {
    snprintf(b, sizeof(b), "【网络】已连「%s」 IP=%s 网关=%s RSSI=%d 客户端=%d\n",
             WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(),
             WiFi.gatewayIP().toString().c_str(), (int)WiFi.RSSI(), clientCount());
  } else {
    snprintf(b, sizeof(b), "【网络】热点模式 AP=%s IP=%s 客户端=%d\n",
             AP_SSID, AP_IP, clientCount());
  }
  s += b;
  {
    String ip = ota::staticIp();
    s += ip.length() ? ("【静态IP】" + ip + "\n") : "【静态IP】未配(DHCP)\n";
  }
  s += String("【mDNS】http://") + CFG_MDNS_HOST + ".local/\n";

  // ---- AI 模型 ----
  if (ai::Ai.loaded()) {
    snprintf(b, sizeof(b), "【本地AI】模型「%s」已加载 · %d 类意图 · 训练样本 %lu/%lu\n",
             ai::Ai.modelName().c_str(), ai::Ai.model().nClasses(),
             (unsigned long)ai::TrainerInstance.count(),
             (unsigned long)ai::TrainerInstance.capacity());
  } else {
    snprintf(b, sizeof(b), "【本地AI】规则引擎（未加载 .ain 模型）· 样本 %lu/%lu\n",
             (unsigned long)ai::TrainerInstance.count(),
             (unsigned long)ai::TrainerInstance.capacity());
  }
  s += b;

  // ---- 云端配置（不含 Key 明文） ----
  snprintf(b, sizeof(b), "【云端】%s · 地址 %s · 模型 %s · Key %s\n",
           ota::cloudEnabled() ? "已启用" : "未启用",
           ota::cloudBase().length() ? ota::cloudBase().c_str() : "(空)",
           ota::cloudModel().c_str(),
           ota::cloudKey().length() ? "已存" : "未存");
  s += b;

  // ---- 硬件引脚 ----
  const std::vector<int>& g = dev::gpioStates();
  String gpioLine;
  for (int p = 0; p < (int)g.size() && p < 40; p++) {
    if (g[p] < 0) continue;
    snprintf(b, sizeof(b), "GPIO%d=%s ", p, g[p] ? "高" : "低");
    gpioLine += b;
  }
  s += String("【GPIO】") + (gpioLine.length() ? gpioLine : "无已配置的 GPIO") + "\n";

  const std::vector<dev::PwmState>& pw = dev::pwms();
  if (pw.size()) {
    String pwmLine;
    for (auto& x : pw) { snprintf(b, sizeof(b), "GPIO%d=%d/255 ", x.pin, x.duty); pwmLine += b; }
    s += "【PWM】" + pwmLine + "\n";
  }
  s += String("【灯带】") + dev::colorState() + "\n";

  snprintf(b, sizeof(b), "【其它】autoexec=%d · 状态灯 GPIO%d\n",
           (int)ota::autoExecEnabled(), ota::ledPin());
  s += b;

  return s;
}

// history: 之前的对话轮（user/assistant 交替），让云端能连续对话
// outCt/outPt: 取 API 返回的 usage.completion_tokens / prompt_tokens（可能为 0）
static String callCloudLLM(const String& prompt, const String& effort = "", bool sense = false,
                           const String& history = "",
                           int* outCt = nullptr, int* outPt = nullptr) {
  String base = ota::cloudBase();
  String key  = ota::cloudKey();
  String model= ota::cloudModel();

  if (!key.length())  return "未配置 API Key（去「模型」页填）";
  if (!base.length()) return "未配置 API 地址";

  // 解析 base → host / port / path
  String host = base;
  int port = 443;
  if (host.startsWith("https://"))      { host = host.substring(8); }
  else if (host.startsWith("http://"))  { host = host.substring(7); port = 80; }
  while (host.endsWith("/")) host = host.substring(0, host.length() - 1);
  String path = "/chat/completions";
  int slash = host.indexOf('/');
  if (slash >= 0) { path = host.substring(slash) + path; host = host.substring(0, slash); }
  if (!host.length()) return "API 地址无效";

  JsonDocument req;
  req["model"] = model;
  JsonArray msgs = req["messages"].to<JsonArray>();
  // 路 A（默认关闭）：sense 打开时才注入 system，把设备实时状态告诉云端（只读）
  if (sense) {
    JsonObject sys = msgs.add<JsonObject>();
    sys["role"] = "system";
    sys["content"] = buildDeviceStatePrompt();
  }
  // 连续对话：history 是 [{"r":"user","c":"..."},...] 的 JSON 串，按序回放
  if (history.length()) {
    JsonDocument hd;
    if (!deserializeJson(hd, history) && hd.is<JsonArray>()) {
      int used = 0;
      for (JsonObject h : hd.as<JsonArray>()) {
        const char* r = h["r"] | nullptr;
        const char* c = h["c"] | nullptr;
        if (!r || !c || !*c) continue;
        JsonObject hm = msgs.add<JsonObject>();
        hm["role"] = r;
        hm["content"] = c;
        if (++used >= 12) break;            // 最多带 12 轮，控制请求体积
      }
    }
  }
  JsonObject m = msgs.add<JsonObject>();
  m["role"] = "user";
  m["content"] = prompt;
  req["max_tokens"] = 400;
  req["stream"] = false;
  if (effort.length()) req["reasoning_effort"] = effort;
  String body; serializeJson(req, body);

  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(CFG_CLOUD_CONNECT_MS / 1000);
  unsigned long tc = millis();
  if (!client.connect(host.c_str(), port)) {
    return "连接 " + host + " 失败（" + String(millis() - tc) + "ms，检查网络/地址）";
  }

  client.print("POST " + path + " HTTP/1.1\r\n");
  client.print("Host: " + host + "\r\n");
  client.print("Content-Type: application/json\r\n");
  client.print("Authorization: Bearer " + key + "\r\n");
  client.print("Content-Length: " + String(body.length()) + "\r\n");
  client.print("Connection: close\r\n\r\n");
  client.print(body);

  // 慢 API 友好：总等待放宽到 CFG_CLOUD_TIMEOUT_MS，并且只在真没数据时才超时。
  // 收到第一字节后如果连接还在传，就继续等（慢模型往往前 20 秒没响应）。
  String resp;
  resp.reserve(4096);
  unsigned long t0 = millis();
  unsigned long lastData = 0;
  bool timedOut = false;
  while (true) {
    if (client.available()) {
      int c = client.read();
      if (c >= 0) {
        if (resp.length() < CFG_CLOUD_MAX_BODY) resp += (char)c;
        lastData = millis();
      }
    } else if (!client.connected()) {
      break;
    } else {
      unsigned long now = millis();
      if (now - t0 > CFG_CLOUD_TIMEOUT_MS) { timedOut = true; break; }
      // 已经开始收数据，但卡住超过 15 秒 → 认为断了
      if (lastData && now - lastData > 15000) { timedOut = true; break; }
      delay(1);
      yield();
    }
  }
  client.stop();

  unsigned long elapsed = millis() - t0;

  if (timedOut && !resp.length()) {
    return "等待 " + String(CFG_CLOUD_TIMEOUT_MS / 1000) + " 秒无任何响应（"
           + String(elapsed) + "ms）—— 这个 API 太慢或不可达，换一个试试";
  }

  int bodyStart = resp.indexOf("\r\n\r\n");
  if (bodyStart < 0) {
    return "响应异常（无 body，收到 " + String(resp.length()) + " 字节）";
  }
  String head = resp.substring(0, bodyStart);
  String json = resp.substring(bodyStart + 4);

  // HTTP 状态先判一次，比"解析失败"清楚得多
  int sp = head.indexOf(' ');
  int status = (sp > 0) ? head.substring(sp + 1).toInt() : 0;
  if (status && status != 200) {
    String snip = json; snip.replace("\n", " "); snip.replace("\r", " ");
    if (snip.length() > 140) snip = snip.substring(0, 140);
    return "HTTP " + String(status) + "：" + snip;
  }

  // 去 chunked 编码（带边界检查，慢 API 常在块中间断开）
  if (head.indexOf("chunked") >= 0) {
    String decoded;
    int pos = 0;
    int L = json.length();
    while (pos < L) {
      int nl = json.indexOf('\n', pos);
      if (nl < 0) break;
      String szStr = json.substring(pos, nl);
      szStr.trim();
      long sz = strtol(szStr.c_str(), nullptr, 16);
      if (sz <= 0) break;
      int from = nl + 1;
      if (from >= L) break;
      int to = from + (int)sz;
      if (to > L) to = L;                 // 截断保护
      decoded += json.substring(from, to);
      pos = to + 2;
    }
    json = decoded;
  }

  JsonDocument r;
  DeserializationError err = deserializeJson(r, json);
  if (err) {
    if (timedOut)
      return "响应超时被截断（收到 " + String(json.length()) + " 字节，"
             + String(elapsed) + "ms）—— 这个 API 太慢，试试更快的模型";
    String snip = json; if (snip.length() > 120) snip = snip.substring(0, 120);
    return "解析响应失败：" + String(err.c_str()) + " · " + snip;
  }

  const char* content = r["choices"][0]["message"]["content"];
  if (content && content[0]) {
    // token 用量：OpenAI 兼容接口一般都会回 usage（不是所有都回，取不到就 0）
    if (outCt) *outCt = r["usage"]["completion_tokens"] | 0;
    if (outPt) *outPt = r["usage"]["prompt_tokens"] | 0;
    return String(content);
  }

  const char* errMsg = r["error"]["message"];
  if (errMsg) return "API 错误：" + String(errMsg);

  return "API 返回为空（" + String(elapsed) + "ms）";
}

/* ---------------- 云端工作线程 ----------------
   mbedTLS 握手要 6~8KB 栈 + ~40KB TLS 缓冲。运行期堆碎片化后（空闲 50KB
   但最大块 <10KB），xTaskCreate 的动态栈会分配失败 —— 就是「建不了任务」的根因。
   改成静态任务栈（编译期放 BSS，不走堆）：开机建一次，永远可用。
   模型列表 / 云对话 / 测试连接 都排进同一个队列，由这一个线程执行。

   【栈大小是踩过的坑】原来给 3072 字（12KB），其实不够：start_ssl_client →
   mbedtls_ctr_drbg_seed → entropy_gather → sha512 这条链一路压栈，12KB 直接触发
   stack canary watchpoint 把板子打重启（现象：发 cloud_test 只拿到 cloud_ack，
   结果广播永远不来，串口里是 Guru Meditation + Reboot）。
   mbedTLS 自己要 6~8KB，Arduino ssl_client 再加几 KB，callCloudLLM 里还有 String
   与 Json 文档，24KB 才稳。BSS 静态栈不占堆，代价只是 .bss +24KB。 */
static constexpr uint32_t CLOUD_STACK_WORDS = 10240;  // 40KB：TLS + HTTP + JSON 解析实测峰值 ~34KB
static StackType_t   s_cloudStack[CLOUD_STACK_WORDS];
static StaticTask_t  s_cloudTcb;
static volatile bool g_modelsBusy = false;   // s_cloudQ / g_chatBusy / CloudJob 已前移到 handleChat 之前
// 队列只传指针（CloudJob 小堆对象 ~100B，成功建任务后必然存在）
static void cloudWorkerTask(void* arg);
static String doCloudModels();

static String handleJson(JsonDocument& d) {
  String t = d["t"] | "";
  String tok = d["token"] | "";

  /* ---- 免口令 ---- */
  if (t == "chat")       { return handleChat(String(d["text"] | "")); }
  if (t == "cloud_chat") {
    String q = String(d["text"] | "");
    if (!q.length()) return F("{\"t\":\"error\",\"msg\":\"空输入\"}");
    String effort = String(d["effort"] | "");
    // sense 兼容：WS 传布尔 true，表单传字符串 "1"/"true"
    bool sense = false;
    if (d["sense"].is<bool>()) sense = d["sense"].as<bool>();
    else {
      String sv = String(d["sense"] | "");
      sense = (sv == "1" || sv.equalsIgnoreCase("true") || sv == "on");
    }
    // 连续对话：前端把历史轮带过来（JSON 串），透传给 callCloudLLM
    String history;
    if (d["history"].is<const char*>()) history = String(d["history"].as<const char*>());

    // 排进云端工作线程（静态栈，不怕堆碎片）。慢 API 等 30~90 秒时
    // 不卡服务器，结果用 broadcast 推回，前端监听 t=="reply"&&cloud。
    if (g_chatBusy) return F("{\"t\":\"cloud_busy\",\"msg\":\"上一条云端请求还在处理，稍候…\"}");
    if (!s_cloudQ) return F("{\"t\":\"error\",\"msg\":\"云端线程未就绪\"}");
    CloudJob* job = new (std::nothrow) CloudJob{1, q, effort, history, sense};
    if (!job) return F("{\"t\":\"error\",\"msg\":\"内存不足\"}");
    g_chatBusy = true;
    if (xQueueSend(s_cloudQ, &job, 0) != pdTRUE) {
      delete job; g_chatBusy = false;
      return F("{\"t\":\"error\",\"msg\":\"云端队列满\"}");
    }
    return F("{\"t\":\"cloud_ack\"}");
  }
  if (t == "cloud_test") {
    // 模型页「测试连接」：同样排进云端线程，但结果广播为 cloud_test，
    // 不进对话历史，也不走 reply（避免污染聊天窗口）
    String q = String(d["text"] | "");
    if (!q.length()) return F("{\"t\":\"error\",\"msg\":\"空输入\"}");
    if (g_chatBusy || g_modelsBusy) return F("{\"t\":\"cloud_busy\",\"msg\":\"云端线程忙，稍候再试\"}");
    if (!s_cloudQ) return F("{\"t\":\"error\",\"msg\":\"云端线程未就绪\"}");
    CloudJob* job = new (std::nothrow) CloudJob{2, q, "", "", false};
    if (!job) return F("{\"t\":\"error\",\"msg\":\"内存不足\"}");
    g_chatBusy = true;
    if (xQueueSend(s_cloudQ, &job, 0) != pdTRUE) {
      delete job; g_chatBusy = false;
      return F("{\"t\":\"error\",\"msg\":\"云端队列满\"}");
    }
    return F("{\"t\":\"cloud_ack\"}");
  }
  if (t == "llm_gen") {
    // 本地故事机：PLE TinyLM 离线生成（仅 S3）。token 走广播 llm_tok 流式回来。
    // 注意：不在 WS 上下文里 probe()（引擎要记住调用者任务句柄喂双核 worker），
    // 校验放在云端工作线程里做。
#if CFG_SOC_S3
    if (g_chatBusy || g_modelsBusy)
      return F("{\"t\":\"cloud_busy\",\"msg\":\"生成/云端线程忙，稍候\"}");
    if (!s_cloudQ) return F("{\"t\":\"error\",\"msg\":\"工作线程未就绪\"}");
    /* q = 故事开头。触发入口只有「开头：…」（前端 parseStoryPrefix），
       **没有前缀的话根本不会走到这里**（见 renderReply：去掉了 unknown 兜底）。
       而「开头：」后面留空是合法的——按老约定回退到内置默认开头「芙桃」，
       所以这里**不能**因为 prompt 为空就报错，否则「只发『开头』→写芙桃」会失效。 */
    String prompt = String(d["text"] | "");
    prompt.trim();

    /* 彩蛋也认「开头：…」这条路（用户 2026-11-16：「输入开头也用这一些输出的
       时候让他慢一点、指示灯也动起来」）——命中就不进模型，直接排 kind=4
       走逐字慢放 + 紫灯，节奏与真生成完全一致。 */
    {
      String eggText;
      if (egg::match(prompt, eggText)) {
        CloudJob* ej = new (std::nothrow) CloudJob{4, eggText, "", "", false};
        if (!ej) return F("{\"t\":\"error\",\"msg\":\"内存不足\"}");
        g_chatBusy = true;
        if (xQueueSend(s_cloudQ, &ej, 0) != pdTRUE) {
          delete ej; g_chatBusy = false;
          return F("{\"t\":\"error\",\"msg\":\"队列满\"}");
        }
        LOGI("彩蛋（故事开头）命中: %s", prompt.c_str());
        return F("{\"t\":\"llm_ack\"}");
      }
    }

    /* 「一直写」开关：忽略 EOT 一路写到 token 上限，省得每写一小段就要用户催"继续"。
       全局标志，任务串行执行所以在这里设是安全的。 */
    llmstory::setNoEot(d["no_eot"] | false);
    // tokens = 续写 token 上限（可选）；chars = 目标字数（前端 #story-chars 传来）
    int wantChars = (int)(d["chars"] | 0);
    int wantTok   = (int)(d["tokens"] | 0);
    if (wantChars > 0) {
      /* 按字数换算 token 上限：这个 BPE 中文约 1.6 字/token（实测 118 tok ≈ 190 字），
         再乘 1.2 留余量。这里**对称**处理——用户想短（60 字）就压小，想长（600 字）
         就放大，不是只往上抬。以前 tokens:300 写死会让"设短字数"失效。 */
      int byChars = (int)(wantChars / 1.6f * 1.2f);
      if (byChars < 16) byChars = 16;
      wantTok = byChars;
    }
    if (wantTok <= 0) wantTok = 300;      // 都没给 → 默认 300
    if (wantTok > 2000) wantTok = 2000;
    if (wantTok < 16) wantTok = 16;
    String ntok = String(wantTok);
    CloudJob* job = new (std::nothrow) CloudJob{3, prompt, ntok, "", false};
    if (!job) return F("{\"t\":\"error\",\"msg\":\"内存不足\"}");
    g_chatBusy = true;
    if (xQueueSend(s_cloudQ, &job, 0) != pdTRUE) {
      delete job; g_chatBusy = false;
      return F("{\"t\":\"error\",\"msg\":\"队列满\"}");
    }
    return F("{\"t\":\"llm_ack\"}");
#else
    (void)d;
    return F("{\"t\":\"error\",\"msg\":\"这块板没有本地故事机（需要 ESP32-S3 + PSRAM）\"}");
#endif
  }
  /* 暂停/停止本地续写。只置一个标志，生成循环下一拍就收工；
     已经吐出去的字全部保留。**必须在 busy 检查之前**，否则生成中
     g_chatBusy=true 会把停止请求一起挡掉，那就永远停不下来了。 */
  if (t == "llm_stop") {
#if CFG_SOC_S3
    llmstory::requestStop();
    return F("{\"t\":\"llm_stop_ack\"}");
#else
    return F("{\"t\":\"error\",\"msg\":\"这块板没有本地故事机\"}");
#endif
  }
  if (t == "cloud_models") {
    // 排进云端工作线程（静态栈，不怕堆碎片），结果 broadcast 推回
    if (g_modelsBusy) return F("{\"t\":\"cloud_models_busy\",\"msg\":\"正在拉取，稍候\"}");
    if (!s_cloudQ) return F("{\"t\":\"error\",\"msg\":\"云端线程未就绪\"}");
    CloudJob* job = new (std::nothrow) CloudJob{0, "", "", "", false};
    if (!job) return F("{\"t\":\"error\",\"msg\":\"内存不足\"}");
    g_modelsBusy = true;
    if (xQueueSend(s_cloudQ, &job, 0) != pdTRUE) {
      delete job; g_modelsBusy = false;
      return F("{\"t\":\"error\",\"msg\":\"云端队列满\"}");
    }
    return F("{\"t\":\"cloud_models_ack\"}");
  }
  if (t == "wifi_list") {
    // 已保存的 WiFi 列表（不含密码明文）
    JsonDocument o;
    o["t"] = "wifi_list";
    String raw = ota::wifiListJson();
    JsonDocument src;
    if (!deserializeJson(src, raw)) o["list"] = src.as<JsonArray>();
    o["count"] = ota::wifiCount();
    String s; serializeJson(o, s);
    return s;
  }
  if (t == "status")     { return statusPayload(); }
  if (t == "model_list") { return fileListPayload("/models"); }
  if (t == "fs_list")    { return fileListPayload((d["dir"] | "/")); }
  if (t == "wifi_scan")  {
    /* 【必须异步】同步的 WiFi.scanNetworks() 会阻塞 2~3 秒，而这个分发函数跑在
       AsyncTCP 任务上下文（核心 0）—— 实测直接把任务看门狗踩爆：
         abort() was called at PC 0x4204274c → task_wdt_isr → panic_abort → 重启
       串口里能看到 banner 连续出现两次。改成启动异步扫描，结果由
       web::pollWifiScan() 在主循环里收集（那里栈 8KB，且不卡网络任务）。 */
    if (WiFi.scanComplete() == WIFI_SCAN_RUNNING)
      return F("{\"t\":\"error\",\"msg\":\"正在扫描，请稍候\"}");
    WiFi.scanDelete();
    g_scanJson = "";
    WiFi.scanNetworks(true /*async*/, false /*show_hidden*/);
    return F("{\"t\":\"wifi_scan_started\"}");
  }
  if (t == "wifi_scan_result") {
    if (g_scanJson.length()) return g_scanJson;
    return F("{\"t\":\"error\",\"msg\":\"还没有扫描结果\"}");
  }

  /* ---- 需口令 ---- */
  static const char* privileged[] = {
    "gpio","pwm","servo","color","led","scan","model_load","model_unload","model_del","fs_del",
    "train","train_reset","add_sample","cfg","clear_wifi","cloud_cfg","reboot",
    "cloud_provider_save","cloud_provider_add","cloud_providers","cloud_backup","cloud_restore","wifi_saved","wifi_add","wifi_del","wifi_clear","wifi_use",nullptr };
  bool priv = false;
  for (int i = 0; privileged[i]; i++) if (t == privileged[i]) priv = true;
  if (priv && !authorized(tok))
    return F("{\"t\":\"error\",\"msg\":\"口令不对：在控制台「设置」里填设备 token（默认 esp32）\"}");

  if (t == "led") {
    // 直接点板载灯：{"t":"led","r":0,"g":80,"b":90} 或 {"t":"led","mode":"auto"} 交还状态灯
    String mode = String(d["mode"] | "");
    if (mode == "auto") {
      dev::releaseBuiltinLed();
      return F("{\"t\":\"ack\",\"k\":\"led\",\"mode\":\"auto\"}");
    }
    /* 只调亮度：{"t":"led","bright":40}
       亮度是全局乘数，不改变「谁在控制灯」——状态灯照常工作，只是整体变暗。
       主循环会检测到亮度变化并重画当前颜色，所以拖动滑块立刻有反馈。 */
    if (d["bright"].is<int>() && !d["r"].is<int>()) {
      int pct = d["bright"].as<int>();
      dev::setLedBrightness(pct);
      char o[64];
      snprintf(o, sizeof(o), "{\"t\":\"ack\",\"k\":\"led\",\"bright\":%d}", dev::ledBrightness());
      return String(o);
    }
    /* 切灯效主题：{"t":"led","theme":1}  0=标准(红蓝交替) 1=柔和(蓝灯慢闪) 2=安静
       只影响「生成刚结束」那 5 秒提示，存 NVS 掉电保留。 */
    if (d["theme"].is<int>()) {
      int th = d["theme"].as<int>();
      dev::setLedTheme(th);
      char o[72];
      snprintf(o, sizeof(o), "{\"t\":\"ack\",\"k\":\"led\",\"theme\":%d}", dev::ledTheme());
      return String(o);
    }
    int r = d["r"] | 0, g = d["g"] | 0, b = d["b"] | 0;
    dev::ledOnboard(r, g, b);
    dev::markBuiltinLed((r + g + b) > 0 ? 1 : 0);   // 状态页/设备页要如实反映亮没亮
    char o[72];
    snprintf(o, sizeof(o), "{\"t\":\"ack\",\"k\":\"led\",\"r\":%d,\"g\":%d,\"b\":%d}", r, g, b);
    return String(o);
  }
  if (t == "gpio") {
    int p = d["pin"] | 2;
    if (!d["level"].is<int>()) {
      int v = dev::gpioRead(p);
      char b[96]; snprintf(b, sizeof(b), "{\"t\":\"ack\",\"k\":\"gpio\",\"pin\":%d,\"v\":%d}", p, v);
      return String(b);
    }
    dev::gpioWrite(p, d["level"].as<int>());
    return F("{\"t\":\"ack\",\"k\":\"gpio\"}");
  }
  if (t == "pwm")  { dev::pwmWrite(d["pin"] | 26, d["duty"] | 128); return F("{\"t\":\"ack\",\"k\":\"pwm\"}"); }
  if (t == "servo"){ dev::servoWrite(d["pin"] | 13, d["deg"] | 90);  return F("{\"t\":\"ack\",\"k\":\"servo\"}"); }
  if (t == "color"){ dev::applyColor(String(d["name"] | "white"));   return F("{\"t\":\"ack\",\"k\":\"color\"}"); }
  if (t == "scan") {
    String r = dev::i2cScan();
    StaticJsonDocument<512> o; o["t"] = "i2c"; o["devices"] = r;
    String s; serializeJson(o, s); return s;
  }
  if (t == "model_load") {
    String path = d["path"] | AI_DEFAULT_MODEL;
    if (ai::Ai.load(path)) {
      char b[240]; snprintf(b, sizeof(b),
        "{\"t\":\"model\",\"ok\":true,\"path\":\"%s\",\"in\":%u,\"cls\":%u,\"ver\":%u,\"bytes\":%u,\"crc\":\"%08lx\"}",
        path.c_str(), (unsigned)ai::Ai.model().inDim(), (unsigned)ai::Ai.model().nClasses(),
        (unsigned)ai::Ai.model().version(), (unsigned)ai::Ai.model().bytes(),
        (unsigned long)ai::Ai.model().crc32());
      LOGI("模型已加载 %s", path.c_str());
      return String(b);
    }
    StaticJsonDocument<600> o; o["t"]="model"; o["ok"]=false; o["msg"]=ai::Ai.lastError;
    String s; serializeJson(o, s);
    LOGE("模型加载失败: %s", ai::Ai.lastError.c_str());
    return s;
  }
  if (t == "model_unload") {
    ai::Ai.unload();
    LOGW("已卸载 NN 模型，回退规则引擎");
    return F("{\"t\":\"model\",\"ok\":false,\"unloaded\":true,\"msg\":\"已卸载，走规则引擎\"}");
  }
  if (t == "model_del" || t == "fs_del") {
    String path = d["path"] | "";
    bool ok = path.length() && path != "/index.html" && LittleFS.remove(path);
    char b[180]; snprintf(b, sizeof(b), "{\"t\":\"ack\",\"k\":\"%s\",\"ok\":%s,\"path\":\"%s\"}",
                          t.c_str(), ok ? "true" : "false", path.c_str());
    return String(b);
  }
  if (t == "add_sample") {
    std::vector<float> f;
    ai::encode(String(d["text"] | ""), ai::Ai.context(), f);
    int label = d["label"] | 0;
    if (ai::TrainerInstance.addSample(f, label)) {
      char b[120]; snprintf(b, sizeof(b), "{\"t\":\"ack\",\"k\":\"add_sample\",\"n\":%d,\"cap\":%d}",
                            ai::TrainerInstance.count(), ai::TrainerInstance.capacity());
      return String(b);
    }
    StaticJsonDocument<600> o; o["t"]="error"; o["msg"]=ai::TrainerInstance.lastError;
    String s; serializeJson(o, s); return s;
  }
  if (t == "train_reset") {
    std::vector<String> names;
    if (d["classes"].is<JsonArray>())
      for (auto v : d["classes"].as<JsonArray>()) names.push_back(String(v.as<const char*>()));
    int nc = names.size() ? (int)names.size() : (d["n"] | 8);
    if (nc > 64) nc = 64;
    if (names.size() < (size_t)nc) { names.clear(); for (int i = 0; i < nc; i++) names.push_back(String("cls") + i); }

    bool ok = ai::TrainerInstance.begin(nc, names);
    if (!ok && ai::Ai.loaded()) {
      // W1 需要连续大块，常被常驻模型挤掉：临时卸载再试
      LOGW("板载训练堆不足，临时卸载模型后重试");
      ai::Ai.unload();
      ok = ai::TrainerInstance.begin(nc, names);
    }
    if (ok) {
      char b[180]; snprintf(b, sizeof(b),
        "{\"t\":\"ack\",\"k\":\"train_reset\",\"cls\":%d,\"cap\":%d,\"hid\":%d,\"heap\":%lu}",
        nc, ai::TrainerInstance.capacity(), ai::TrainerInstance.hidden(),
        (unsigned long)ESP.getMaxAllocHeap());
      return String(b);
    }
    StaticJsonDocument<700> o; o["t"]="error"; o["msg"]=ai::TrainerInstance.lastError;
    String s; serializeJson(o, s); return s;
  }
  if (t == "train") {
    if (ai::TrainerInstance.count() < 2)
      return F("{\"t\":\"error\",\"msg\":\"样本太少：先在「训练」页设类别并添加句子\"}");
    int epochs = d["epochs"] | 60;
    float lr   = d["lr"]     | 0.06f;
    String path = String(d["path"] | "/models/ondevice.ain");
    broadcast(F("{\"t\":\"train_start\"}"));
    LOGI("板载训练开始 %d epochs lr=%.3f 样本 %d", epochs, lr, ai::TrainerInstance.count());
    dev::setBusyLed(4);          // 训练中 → 橙色呼吸

    bool ok = ai::TrainerInstance.train(epochs, lr, [](int ep, float loss, float acc) {
      char b[170];
      snprintf(b, sizeof(b), "{\"t\":\"train_progress\",\"epoch\":%d,\"loss\":%.4f,\"acc\":%.3f,\"heap\":%lu}",
               ep, loss, acc, (unsigned long)ESP.getFreeHeap());
      broadcast(b);
    });
    float acc = 0; ai::TrainerInstance.evalAcc(acc);
    long bytes = ok ? ai::TrainerInstance.exportAIN(path) : -1;
    dev::setBusyLed(0);          // 训练结束，状态灯交回连接状态
    if (bytes > 0) {
      ai::Ai.load(path);
      char b[260];
      snprintf(b, sizeof(b), "{\"t\":\"train_done\",\"acc\":%.3f,\"bytes\":%ld,\"path\":\"%s\"}",
               acc, bytes, path.c_str());
      LOGI("训练完成 acc=%.1f%% → %s (%ld B)", acc * 100, path.c_str(), bytes);
      return String(b);
    }
    StaticJsonDocument<700> o;
    o["t"] = "error";
    o["msg"] = ok ? (ai::TrainerInstance.lastError.length() ? ai::TrainerInstance.lastError : String("导出失败"))
                  : String("训练失败");
    String s; serializeJson(o, s); return s;
  }
  if (t == "cfg") {
    ota::saveConfig(d);
    LOGI("配置已写入 NVS");
    bool rb = d["reboot"] | false;
    if (rb) ota::scheduleReboot(1500);
    StaticJsonDocument<200> o; o["t"]="ack"; o["k"]="cfg"; o["rebooting"]=rb;
    String s; serializeJson(o, s); return s;
  }
  if (t == "clear_wifi") {
    ota::clearWifi();
    LOGW("已清除 WiFi 配置，回热点模式");
    ota::scheduleReboot(1500);
    return F("{\"t\":\"ack\",\"k\":\"clear_wifi\",\"rebooting\":true}");
  }
  if (t == "cloud_cfg") {
    ota::saveCloudConfig(d);
    LOGI("云 AI 配置已写入 NVS");
    StaticJsonDocument<200> o; o["t"]="ack"; o["k"]="cloud_cfg";
    String s; serializeJson(o, s); return s;
  }
  if (t == "cloud_provider_add") {
    // 新增/覆盖一条预设。key 留空就用当前生效的 Key（另存为预设时不会丢 Key）
    String name  = String(d["name"]  | "");
    String base  = String(d["base"]  | "");
    String model = String(d["model"] | "");
    String key   = String(d["key"]   | "");
    if (!base.length()) return F("{\"t\":\"error\",\"msg\":\"API 地址不能为空\"}");
    if (!name.length()) {
      int sl = base.indexOf("//");
      name = sl >= 0 ? base.substring(sl + 2) : base;
      int slash = name.indexOf('/');
      if (slash > 0) name = name.substring(0, slash);
    }
    if (!ota::cloudProviderAdd(name, base, model, key))
      return F("{\"t\":\"error\",\"msg\":\"保存失败（预设已满 12 条或 NVS 写不进去）\"}");
    // 告诉前端这条最终有没有 key、用的是不是继承来的
    JsonDocument o;
    o["t"] = "cloud_provider_add";
    o["name"] = name;
    o["hasKey"] = ota::cloudKey().length() > 0 || key.length() > 0;
    o["inherited"] = (key.length() == 0);
    String s; serializeJson(o, s);
    return s;
  }
  if (t == "cloud_provider_save") {
    // 整表覆盖保存（前端负责增删改，key 原样带回）
    String json = (d["list"] | "");
    if (!ota::saveCloudProviders(json)) {
      return F("{\"t\":\"error\",\"msg\":\"保存失败：预设太长或 NVS 写不进去\"}");
    }
    return F("{\"t\":\"ack\",\"k\":\"cloud_provider_save\"}");
  }
  if (t == "cloud_providers") {
    // API 预设列表（含 key，需口令）
    JsonDocument o;
    o["t"] = "cloud_providers";
    String raw = ota::cloudProviders();
    JsonArray out = o["list"].to<JsonArray>();
    if (raw.length()) {
      JsonDocument src;
      if (!deserializeJson(src, raw)) {
        for (JsonObject p : src.as<JsonArray>()) {
          JsonObject e = out.add<JsonObject>();
          e["n"] = p["n"] | "";
          e["b"] = p["b"] | "";
          e["m"] = p["m"] | "";
          e["k"] = p["k"] | "";
        }
      }
    }
    String s; serializeJson(o, s);
    return s;
  }
  if (t == "cloud_backup") {
    // 导出云端配置（含明文 Key，所以需要口令）：换板 / 搬机 / 重刷固件前留一份，
    // 另一块板导入后立刻可用，不用再手抄 Key。
    JsonDocument o;
    o["t"]     = "cloud_backup";
    o["v"]     = 1;
    o["at"]    = millis();          // 只作参考，导入时不使用
    o["board"] = CFG_BOARD_NAME;
    o["fw"]    = CFG_FW_VERSION;
    o["base"]  = ota::cloudBase();
    o["key"]   = ota::cloudKey();
    o["model"] = ota::cloudModel();
    o["enabled"] = ota::cloudEnabled();

    JsonArray out = o["providers"].to<JsonArray>();
    String raw = ota::cloudProviders();
    if (raw.length()) {
      JsonDocument src;
      if (!deserializeJson(src, raw)) {
        for (JsonObject p : src.as<JsonArray>()) {
          JsonObject e = out.add<JsonObject>();
          e["n"] = p["n"] | "";
          e["b"] = p["b"] | "";
          e["m"] = p["m"] | "";
          e["k"] = p["k"] | "";
        }
      }
    }
    String s; serializeJson(o, s);
    LOGI("云端配置已导出（%u 条预设，key=%u 字符）",
         (unsigned)out.size(), (unsigned)ota::cloudKey().length());
    return s;
  }
  if (t == "cloud_restore") {
    // 导入备份：base/key/model/enabled 一律覆盖（备份里没有 key 就是要清空），
    // 预设整表按备份覆盖，让两块板完全一致。
    JsonDocument d2;
    d2["cloud_base"]    = String(d["base"]  | "");
    d2["cloud_key"]     = String(d["key"]   | "");
    d2["cloud_model"]   = String(d["model"] | "");
    d2["cloud_enabled"] = d["enabled"].is<bool>() ? d["enabled"].as<bool>() : false;
    ota::saveCloudConfig(d2);

    int provN = 0;
    if (d["providers"].is<JsonArray>()) {
      String arr;
      serializeJson(d["providers"], arr);
      if (ota::saveCloudProviders(arr)) provN = d["providers"].size();
    } else if (d["providers"].is<const char*>()) {
      String arr = String(d["providers"].as<const char*>());
      if (arr.length() && ota::saveCloudProviders(arr)) provN = -1;   // -1 = 按串保存
    }

    JsonDocument o;
    o["t"] = "cloud_restore";
    o["base"]  = ota::cloudBase();
    o["model"] = ota::cloudModel();
    o["hasKey"] = ota::cloudKey().length() > 0;
    o["enabled"] = ota::cloudEnabled();
    o["providers"] = provN;
    String s; serializeJson(o, s);
    LOGI("云端配置已导入：base=%s model=%s key=%s 预设=%d",
         ota::cloudBase().c_str(), ota::cloudModel().c_str(),
         ota::cloudKey().length() ? "有" : "无", provN);
    return s;
  }
  if (t == "wifi_saved") {
    // 查看已保存的全部 WiFi（需口令，含明文密码）
    JsonDocument o;
    o["t"] = "wifi_saved";
    JsonArray arr = o["list"].to<JsonArray>();
    int n = ota::wifiCount();
    for (int i = 0; i < n; i++) {
      JsonObject e = arr.add<JsonObject>();
      e["s"] = ota::wifiSsidAt(i);
      e["p"] = ota::wifiPassAt(i);
    }
    bool sta = (WiFi.status() == WL_CONNECTED);
    o["has"]   = n > 0;
    o["count"] = n;
    o["cur"]   = sta ? WiFi.SSID() : String("");   // 实际连上的那个，不是列表第一条
    o["sta"]   = sta;
    o["ip"]    = sta ? WiFi.localIP().toString() : String(AP_IP);
    o["fallback"] = ota::staFallbackAp();
    String s; serializeJson(o, s);
    return s;
  }
  if (t == "wifi_use") {
    // 选用某套已保存 WiFi：提到列表首位（下次开机/重连优先试它），可顺带重启立即生效
    int idx = d["index"] | -1;
    if (idx < 0 || idx >= ota::wifiCount())
      return F("{\"t\":\"error\",\"msg\":\"索引无效\"}");
    String ssid = ota::wifiSsidAt(idx);
    bool reboot = d["reboot"] | false;
    if (!ota::wifiPromote(ssid))
      return F("{\"t\":\"error\",\"msg\":\"调整顺序失败（NVS 写不进去？）\"}");
    LOGI("已把「%s」设为优先连接", ssid.c_str());
    if (reboot) {
      LOGW("1.5 秒后重启，改用「%s」连接", ssid.c_str());
      ota::scheduleReboot(1500);
      JsonDocument o; o["t"]="ack"; o["k"]="wifi_use"; o["rebooting"]=true; o["ssid"]=ssid;
      String s; serializeJson(o, s); return s;
    }
    JsonDocument o; o["t"]="ack"; o["k"]="wifi_use"; o["ssid"]=ssid;
    String s; serializeJson(o, s); return s;
  }
  if (t == "wifi_add") {
    String ssid = String(d["ssid"] | "");
    String pass = String(d["pass"] | "");
    if (!ssid.length()) return F("{\"t\":\"error\",\"msg\":\"SSID 不能为空\"}");
    if (!ota::wifiAdd(ssid, pass))
      return F("{\"t\":\"error\",\"msg\":\"保存失败（列表已满或 NVS 写不进去）\"}");
    LOGI("WiFi 列表新增「%s」，共 %d 套", ssid.c_str(), ota::wifiCount());
    return F("{\"t\":\"ack\",\"k\":\"wifi_add\"}");
  }
  if (t == "wifi_del") {
    int idx = d["index"] | -1;
    if (!ota::wifiDel(idx))
      return F("{\"t\":\"error\",\"msg\":\"索引无效\"}");
    return F("{\"t\":\"ack\",\"k\":\"wifi_del\"}");
  }
  if (t == "wifi_clear") {
    ota::wifiClearAll();
    return F("{\"t\":\"ack\",\"k\":\"wifi_clear\"}");
  }
  if (t == "reboot") {
    LOGW("收到远程重启指令");
    ota::scheduleReboot(800);
    return F("{\"t\":\"rebooting\"}");
  }
  char b[160]; snprintf(b, sizeof(b), "{\"t\":\"error\",\"msg\":\"未知指令 %s\"}", t.c_str());
  return String(b);
}

String dispatch(const String& json) {
  StaticJsonDocument<2048> d;
  DeserializationError e = deserializeJson(d, json);
  if (e) {
    char b[200]; snprintf(b, sizeof(b), "{\"t\":\"error\",\"msg\":\"JSON 解析失败: %s\"}", e.c_str());
    return String(b);
  }
  return handleJson(d);
}

/* ---------------- WebSocket ---------------- */
static void onWsEvent(AsyncWebSocket* /*s*/, AsyncWebSocketClient* c,
                      AwsEventType type, void* arg, uint8_t* data, size_t len) {
  if (type == WS_EVT_CONNECT) {
    LOGI("WS #%u 接入 (%s)，共 %u 个", c->id(),
         c->remoteIP().toString().c_str(), (unsigned)ws->count());
    // 10 秒心跳：慢链路下死连接别等写失败才发现（详见 begin() 里的注释）
    c->keepAlivePeriod(10);
    StaticJsonDocument<256> h;
    h["t"] = "hello"; h["fw"] = CFG_FW_VERSION; h["board"] = CFG_BOARD_NAME;
    String hs; serializeJson(h, hs);
    c->text(hs);
    c->text(statusPayload());
  }
  else if (type == WS_EVT_DISCONNECT) {
    LOGI("WS #%u 断开", c->id());
  }
  else if (type == WS_EVT_ERROR) {
    LOGW("WS #%u 错误", c->id());
  }
  else if (type == WS_EVT_DATA) {
    AwsFrameInfo* info = (AwsFrameInfo*)arg;
    if (!(info->final && info->index == 0 && info->len == len &&
          (info->opcode == WS_TEXT || info->message_opcode == WS_TEXT))) return;

    StaticJsonDocument<2048> d;
    DeserializationError e = deserializeJson(d, data, len);
    if (e) {
      char b[200]; snprintf(b, sizeof(b), "{\"t\":\"error\",\"msg\":\"JSON 解析失败: %s\"}", e.c_str());
      c->text(b); return;
    }
    uint32_t cid = d["_c"] | 0;
    String reply = handleJson(d);
    if (reply.length()) {
      // 把客户端请求号原样带回，前端用它配对 Promise
      if (cid && reply[0] == '{') reply = "{\"_c\":" + String(cid) + "," + reply.substring(1);
      c->text(reply);
    }
  }
}

/* ---------------- 模型上传（multipart） ---------------- */
static File   g_upFile;
static String g_upName;
static size_t g_upBytes;
static bool   g_upFailed;

static void uploadChunk(AsyncWebServerRequest* req, const String& filename, size_t index,
                        uint8_t* buf, size_t len, bool final) {
  if (index == 0) {
    g_upBytes = 0; g_upFailed = false;
    if (g_upFile) { g_upFile.close(); g_upFile = File(); }
    if (!authorized(req->arg("token"))) { g_upFailed = true; LOGE("上传被拒：口令错误"); return; }
    String name = req->arg("name").length() ? req->arg("name") : (filename.length() ? filename : String("uploaded.ain"));
    name.replace("/", "_"); name.replace("\\", "_");
    if (!LittleFS.exists("/models")) LittleFS.mkdir("/models");
    g_upName = "/models/" + name;
    g_upFile = LittleFS.open(g_upName, "w");
    if (!g_upFile) { g_upFailed = true; LOGE("无法创建 %s（空间不足？）", g_upName.c_str()); return; }
    LOGI("接收模型 %s …", g_upName.c_str());
  }
  if (g_upFailed || !g_upFile) return;
  if (g_upBytes + len > AI_MAX_MODEL_BYTES) {
    g_upFailed = true; g_upFile.close(); g_upFile = File();
    LittleFS.remove(g_upName);
    LOGE("模型超过上限 %d B", AI_MAX_MODEL_BYTES);
    return;
  }
  size_t w = g_upFile.write(buf, len);
  g_upBytes += w;
  if (w != len) { g_upFailed = true; g_upFile.close(); g_upFile = File(); LOGE("写入失败"); }
  if (final && g_upFile) { g_upFile.close(); g_upFile = File(); }
}

static void uploadDone(AsyncWebServerRequest* req) {
  if (g_upFile) { g_upFile.close(); g_upFile = File(); }
  StaticJsonDocument<700> o;
  if (g_upFailed || g_upBytes == 0) {
    o["ok"] = false; o["msg"] = g_upFailed ? "上传失败（口令/空间/写入）" : "空文件";
    String s; serializeJson(o, s);
    req->send(400, "application/json; charset=utf-8", s); return;
  }
  bool ok = ai::Ai.load(g_upName);
  o["ok"] = ok; o["path"] = g_upName; o["bytes"] = g_upBytes;
  o["msg"] = ok ? "已加载并启用" : ai::Ai.lastError;
  if (ok) { o["classes"] = ai::Ai.model().nClasses(); o["in"] = ai::Ai.model().inDim(); }
  String s; serializeJson(o, s);
  req->send(200, "application/json; charset=utf-8", s);
  broadcast(String("{\"t\":\"upload_done\",\"path\":\"") + g_upName + "\",\"bytes\":" +
            String(g_upBytes) + ",\"ok\":" + (ok ? "true" : "false") + "}");
  LOGI("模型上传完成 %s %luB ok=%d", g_upName.c_str(), (unsigned long)g_upBytes, ok);
}

/* ---------------- 任意文件写入（raw body） ---------------- */
static File   g_wrFile;
static String g_wrPath;
static size_t g_wrBytes, g_wrTotal;
static bool   g_wrFailed;

static void writeChunk(AsyncWebServerRequest* req, uint8_t* buf, size_t len,
                       size_t index, size_t total) {
  if (index == 0) {
    g_wrBytes = 0; g_wrFailed = false; g_wrTotal = total;
    if (g_wrFile) { g_wrFile.close(); g_wrFile = File(); }
    if (!authorized(req->arg("token"))) { g_wrFailed = true; LOGE("写文件被拒：口令错误"); return; }
    String p = req->arg("path");
    if (!p.startsWith("/")) p = "/" + p;
    if (p.length() < 2 || p.indexOf("..") >= 0) { g_wrFailed = true; LOGE("非法路径 %s", p.c_str()); return; }
    g_wrPath = p;
    int slash = p.lastIndexOf('/');
    if (slash > 0) { String dir = p.substring(0, slash); if (dir.length() > 1 && !LittleFS.exists(dir)) LittleFS.mkdir(dir); }
    g_wrFile = LittleFS.open(p, "w");
    if (!g_wrFile) { g_wrFailed = true; LOGE("无法创建 %s", p.c_str()); return; }
    LOGI("写入文件 %s (%lu B) …", p.c_str(), (unsigned long)total);
  }
  if (g_wrFailed || !g_wrFile) return;
  if (LittleFS.usedBytes() + len > LittleFS.totalBytes() - 4096) {
    g_wrFailed = true; g_wrFile.close(); g_wrFile = File(); LittleFS.remove(g_wrPath);
    LOGE("LittleFS 空间不足"); return;
  }
  size_t w = g_wrFile.write(buf, len);
  g_wrBytes += w;
  if (w != len) { g_wrFailed = true; g_wrFile.close(); g_wrFile = File(); LOGE("写入中断"); }
  if (index + len >= total && g_wrFile) { g_wrFile.close(); g_wrFile = File(); }
}

static void writeDone(AsyncWebServerRequest* req) {
  if (g_wrFile) { g_wrFile.close(); g_wrFile = File(); }
  StaticJsonDocument<400> o;
  o["ok"] = !g_wrFailed && g_wrBytes > 0;
  o["path"] = g_wrPath; o["bytes"] = g_wrBytes;
  if (!o["ok"].as<bool>()) o["msg"] = "写入失败（口令/空间/名字非法/空）";
  String s; serializeJson(o, s);
  req->send(o["ok"].as<bool>() ? 200 : 400, "application/json; charset=utf-8", s);
  if (o["ok"].as<bool>())
    broadcast(String("{\"t\":\"fs_write\",\"path\":\"") + g_wrPath + "\",\"bytes\":" + String(g_wrBytes) + "}");
}

/* ---------------- 固件 OTA（raw body） ---------------- */
static bool   g_otaBegun = false;
static size_t g_otaWritten = 0;
static bool   g_otaErr = false;

static void otaChunk(AsyncWebServerRequest* req, uint8_t* buf, size_t len,
                     size_t index, size_t total) {
  if (index == 0) {
    g_otaWritten = 0; g_otaErr = false;
    if (!authorized(req->arg("token"))) { g_otaErr = true; LOGE("OTA 被拒：口令错误"); return; }
    if (!Update.begin(total ? total : UPDATE_SIZE_UNKNOWN, U_FLASH)) {
      g_otaErr = true; LOGE("OTA begin 失败: %s", Update.errorString()); return;
    }
    g_otaBegun = true;
    LOGI("OTA 开始 %luB → %s", (unsigned long)total, ota::runningSlot());
  }
  if (g_otaErr || !g_otaBegun) return;
  if (Update.write(buf, len) != len) {
    g_otaErr = true; g_otaBegun = false;
    LOGE("OTA 写入失败: %s", Update.errorString());
    Update.abort(); return;
  }
  g_otaWritten += len;
  int pct = total ? (int)(g_otaWritten * 100 / total) : 0;
  if (_otaCb) _otaCb(pct);
  static unsigned long lastBc = 0;
  if (millis() - lastBc > 400) {
    lastBc = millis();
    char b[90]; snprintf(b, sizeof(b), "{\"t\":\"ota\",\"pct\":%d,\"bytes\":%lu}", pct, (unsigned long)g_otaWritten);
    broadcast(b);
  }
  if (index + len >= total) {
    if (Update.end(true)) {
      g_otaBegun = false;
      broadcast(F("{\"t\":\"ota_done\",\"msg\":\"重启到新固件\"}"));
      LOGI("OTA 成功 %luB，2 秒后重启", (unsigned long)g_otaWritten);
      ota::scheduleReboot(2000);
    } else {
      g_otaErr = true; g_otaBegun = false;
      broadcast(F("{\"t\":\"ota_fail\"}"));
      LOGE("OTA 校验失败: %s", Update.errorString());
    }
  }
}

static void otaDone(AsyncWebServerRequest* req) {
  if (g_otaBegun) { Update.abort(); g_otaBegun = false; }
  bool ok = !g_otaErr && g_otaWritten > 0;
  req->send(ok ? 200 : 400, "application/json; charset=utf-8",
            ok ? F("{\"ok\":true,\"msg\":\"OTA 完成，重启中\"}")
               : F("{\"ok\":false,\"msg\":\"OTA 失败，见设备日志\"}"));
}

/* ---------------- 云端工作线程实现 ---------------- */
static String doCloudModels() {
  JsonDocument o;
  o["t"] = "cloud_models";

  String base = ota::cloudBase();
  String key  = ota::cloudKey();

  if (!key.length() || !base.length()) {
    o["msg"] = "先配好 API 地址和 Key";
    String s; serializeJson(o, s); return s;
  }

  String url = base;
  while (url.endsWith("/")) url = url.substring(0, url.length() - 1);
  url += "/models";
  o["url"] = url;

  HTTPClient http;
  /* 【踩过的坑】这里原来写的是 `new WiFiClientSecure()` + 用完 delete。
     但 HTTPClient 内部只存 client 的指针，析构时还会碰它：
        http.end(); delete sec;   // ← sec 已释放
        }                          // ← ~HTTPClient() 再访问 sec → use-after-free → panic
     现在改成栈对象，并且**先声明 sec、后声明 http**（析构顺序相反，
     http 先析构、sec 后析构），生命周期天然正确，也不用手动 delete。 */
  WiFiClientSecure sec;
  bool begun;
  if (url.startsWith("https://")) {
    sec.setInsecure();
    begun = http.begin(sec, url);
  } else {
    begun = http.begin(url);
  }
  if (!begun) {
    o["msg"] = "URL 无效";
    String s; serializeJson(o, s); return s;
  }

  http.setTimeout(12000);
  http.setConnectTimeout(10000);
  http.addHeader("Authorization", "Bearer " + key);
  http.addHeader("Accept", "application/json");
  http.setUserAgent("FKSTao-ESP32/1.0");

  LOGI("cloud_models 请求 %s", url.c_str());
  int code = http.GET();
  o["http"] = code;
  String body = (code > 0) ? http.getString() : String("");
  http.end();                 // sec 是栈对象，由作用域自动析构（顺序见上面的注释）

  LOGI("cloud_models HTTP %d, body %u B", code, (unsigned)body.length());

  if (code != 200) {
    o["msg"] = (code <= 0)
      ? String("连接失败（WiFi 是否已连？地址能否访问？）")
      : (String("HTTP ") + code + "  " + body.substring(0, 150));
    String s; serializeJson(o, s); return s;
  }

  JsonDocument md;
  DeserializationError err = deserializeJson(md, body);
  if (err) {
    o["msg"] = String("JSON 解析失败: ") + err.c_str();
    o["raw"] = body.substring(0, 150);
    String s; serializeJson(o, s); return s;
  }

  JsonArray data = md["data"].as<JsonArray>();
  if (data.isNull()) data = md.as<JsonArray>();

  size_t n = 0;
  {
    JsonArray arr = o["models"].to<JsonArray>();
    for (JsonVariant m : data) {
      const char* id = m["id"] | (const char*)nullptr;
      // 注意：ArduinoJson 对 const char* 是「存指针不复制」，而 id 指向 md 的
      // 解析缓冲。这里显式转成 String，避免序列化时踩到已失效的内存。
      if (id && *id) { arr.add(String(id)); n++; if (n >= 200) break; }
    }
  }
  if (n == 0) {
    o["msg"] = "响应里没有 data[].id";
    o["raw"] = body.substring(0, 150);
  }
  String s; serializeJson(o, s);
  {
    UBaseType_t hw = uxTaskGetStackHighWaterMark(nullptr);
    LOGI("cloud_models 完成: %u 个，序列化 %u B，栈余量 %u B",
         (unsigned)n, (unsigned)s.length(), (unsigned)(hw * 4));
  }
  return s;
}

// 本地故事机（kind 3 任务）的 token 出口：UTF-8 字节 → JSON 字符串 → 广播
//
// BPE 会把一个汉字拆到相邻两个 token（字节级切分），逐 token 直接发出去，
// 浏览器每个 llm_tok 都解到半个字符 → 显示成 �。这里做**跨 token 的 UTF-8
// 补齐**：字节先攒着，只发「结尾落在完整字符边界」的那一段，剩下的等下一批。
static uint8_t s_utfBuf[8];
static size_t  s_utfLen = 0;

/// 返回 p[0..n) 里「完整 UTF-8 字符」的字节数（末尾不完整的那截不算）
static size_t utf8CompletePrefix(const uint8_t* p, size_t n) {
  size_t i = 0, last = 0;
  while (i < n) {
    uint8_t c = p[i];
    size_t need;
    if (c < 0x80)                       need = 1;
    else if ((c & 0xE0) == 0xC0)        need = 2;
    else if ((c & 0xF0) == 0xE0)        need = 3;
    else if ((c & 0xF8) == 0xF0)        need = 4;
    else { i += 1; last = i; continue; }        // 非法首字节：当普通字节放过
    if (i + need > n) break;                     // 尾巴不完整，留着
    i += need;
    last = i;
  }
  return last;
}

static String jsonEscapeBytes(const uint8_t* p, size_t n) {
  String o; o.reserve(n + 8);
  for (size_t i = 0; i < n; i++) {
    uint8_t c = p[i];
    if (c == '"' || c == '\\') { o += '\\'; o += (char)c; }
    else if (c == '\n') { o += "\\n"; }
    else if (c == '\r') { o += "\\r"; }
    else if (c == '\t') { o += "\\t"; }
    else if (c < 0x20) { char b[8]; snprintf(b, sizeof(b), "\\u%04x", c); o += b; }
    else o += (char)c;               // ≥0x80 的 UTF-8 字节原样透传（JSON 合法）
  }
  return o;
}

static void emitUtf8(const uint8_t* p, size_t n) {
  if (!n) return;
  broadcast("{\"t\":\"llm_tok\",\"s\":\"" + jsonEscapeBytes(p, n) + "\"}");
}

static void llmEmit(const uint8_t* p, size_t n, void* /*ctx*/) {
  if (!n) return;
  // 先拼上一批剩下的半个字符
  if (s_utfLen + n <= sizeof(s_utfBuf)) {
    memcpy(s_utfBuf + s_utfLen, p, n);
    s_utfLen += n;
  } else {
    // 异常（不该发生）：把攒的原样吐掉，避免卡死
    emitUtf8(s_utfBuf, s_utfLen);
    s_utfLen = 0;
    if (n <= sizeof(s_utfBuf)) { memcpy(s_utfBuf, p, n); s_utfLen = n; }
    else { emitUtf8(p, n); return; }
  }
  size_t done = utf8CompletePrefix(s_utfBuf, s_utfLen);
  if (done) {
    emitUtf8(s_utfBuf, done);
    memmove(s_utfBuf, s_utfBuf + done, s_utfLen - done);
    s_utfLen -= done;
  }
}

/// 生成结束时把残留字节吐出去（正常应为空）
static void llmFlushUtf8() {
  if (s_utfLen) { emitUtf8(s_utfBuf, s_utfLen); s_utfLen = 0; }
}

// 常驻工作线程：从队列取任务，跑完广播结果。静态栈，开机建一次。
static void cloudWorkerTask(void* arg) {
  (void)arg;
  CloudJob* job;
  for (;;) {
    if (xQueueReceive(s_cloudQ, &job, portMAX_DELAY) != pdTRUE) continue;
    if (!job) continue;
    String out;
#if CFG_SOC_S3
    /* 新任务开跑：清掉可能残留的停止标志。
       否则「上一轮点暂停 → 标志没被 run() 消费掉 → 下一个任务刚起步就自己停了」
       （run() 开头虽然也清一次，但这里清更早、更保险）。 */
    llmstory::requestStop();
    llmstory::clearStop();
#endif
    /* 设备状态灯：按任务类型点亮（主循环负责动画），跑完统一回到空闲 */
    dev::setBusyLed(job->kind == 0 ? 3                    // 拉模型列表 → 青
                  : (job->kind == 3 || job->kind == 4) ? 2  // 本地故事 / 彩蛋 → 紫
                  : 1);                                     // 云端对话   → 蓝
    if (job->kind == 0) {
      out = doCloudModels();
      g_modelsBusy = false;
    } else if (job->kind == 4) {
      /* ---- 彩蛋：把预设文案逐字放出来 ----
         用户要求"慢一点、指示灯也动起来"：这里按 UTF-8 字符切（别把多字节
         字符劈成两半），每字 45ms ≈ 22 字/秒，期间 busyLed=2 → 状态灯紫色呼吸，
         结束后 worker 统一 setBusyLed(0) + notifyGenDone()（结束提示）。 */
      broadcast(F("{\"t\":\"llm_start\"}"));
      const String& t = job->q;
      int i = 0;
      while (i < (int)t.length()) {
        uint8_t c = (uint8_t)t[i];
        int step = (c >= 0xF0) ? 4 : (c >= 0xE0) ? 3 : (c >= 0xC0) ? 2 : 1;
        if (i + step > (int)t.length()) step = (int)t.length() - i;
        StaticJsonDocument<256> tk;
        tk["t"] = "llm_tok";
        tk["s"] = t.substring(i, i + step);
        String ts; serializeJson(tk, ts);
        broadcast(ts);
        i += step;
        vTaskDelay(pdMS_TO_TICKS(45));
      }
      broadcast(F("{\"t\":\"llm_end\",\"ok\":1,\"egg\":1}"));
      LOGI("彩蛋放完：%d 字节", (int)t.length());
      /* 【12.6 修复】kind 4 原来漏了归还 g_chatBusy —— 彩蛋放完后这个标志
         永远卡在 true，之后任何对话/云端/故事/彩蛋请求全部回「繁忙」，
         只能重启解围。kind 1/3 都各自清了，唯独这条分支漏掉。 */
      g_chatBusy = false;
    } else if (job->kind == 3) {
      // 本地故事机：PLE TinyLM 推理（仅 S3）。token 逐个广播，结束发统计。
#if CFG_SOC_S3
      int n = job->effort.toInt();
      if (n <= 0) n = 300;               // 默认给足 300，别开个头就断
      if (n > 2000) n = 2000;
      /* 字数保底：中文 1 字 = 3 字节。保底跟着本次 token 上限走 ——
         目标越长要求先写够的字数越多，否则模型写两行就"觉得写完了"。
         取 token 上限的 45%。下限/上限都**按比例随 n 缩放**：
         短目标（n≈45 → 60字）时保底也小（≈30字），不会把"我想写短点"顶回去；
         长目标时封顶 1200 字节（400 字），免得保底大到模型收不了尾。 */
      size_t minBytes = (size_t)n * 3 * 45 / 100;
      size_t hiCap = (size_t)n * 3 * 80 / 100;         // 最多要写到 token 预算的 80%
      if (minBytes > hiCap)  minBytes = hiCap;
      if (minBytes > 1200)   minBytes = 1200;
      if (minBytes < 60)     minBytes = 60;            // 20 字兜底，防 0
      if (!llmstory::probe()) {
        /* 带上真实失败原因（llmstory::failReason）：以前不管什么原因都报
           「未烧录或 PLE1 校验失败」，把 seq 开太大导致的 PSRAM 不足说成烧录
           问题，排查被带偏过（10.9）。 */
        String em = "{\"t\":\"error\",\"msg\":\"本地模型不可用：";
        em += llmstory::failReason();
        em = em + "\"}";
        broadcast(em);
        broadcast(F("{\"t\":\"llm_end\",\"ok\":0,\"ms\":0,\"toks\":0,\"tps\":0}"));  // 让前端按钮复位
      } else {
        // 开头文本 → token（设备端贪心分词）；一个都没分出来就退回内置开头
        static int pids[64];
        int pn = 0;
        if (job->q.length()) {
          pn = llmstory::tokenize(job->q.c_str(), pids, 64);
          LOGI("本地故事开头「%s」→ %d 个 token", job->q.c_str(), pn);
        }
        broadcast(F("{\"t\":\"llm_start\"}"));
        s_utfLen = 0;                      // 新一轮，清掉上次的残留
        unsigned long ms = 0; int toks = 0;
        bool ok = llmstory::run(pids, pn, n, minBytes, llmEmit, nullptr, &ms, &toks);
        llmFlushUtf8();                    // 末尾半个字符也吐掉
        char b[160];
        snprintf(b, sizeof(b),
                 "{\"t\":\"llm_end\",\"ok\":%d,\"ms\":%lu,\"toks\":%d,\"tps\":%.1f,\"pn\":%d}",
                 ok ? 1 : 0, (unsigned long)ms, toks,
                 toks * 1000.0f / (ms ? ms : 1), pn);
        broadcast(b);
        notifyGenDone();          // 状态灯：红蓝交替闪 5 秒 → 白灯
        LOGI("本地故事: %d tokens / %lums", toks, (unsigned long)ms);
      }
#else
      broadcast(F("{\"t\":\"error\",\"msg\":\"这块板没有本地故事机（需要 S3）\"}"));
#endif
      g_chatBusy = false;
    } else {
      unsigned long t0 = millis();
      int ctok = 0, ptok = 0;
      String a = callCloudLLM(job->q, job->effort, job->sense, job->history, &ctok, &ptok);
      unsigned long ms = millis() - t0;
      JsonDocument o;
      if (job->kind == 2) {
        o["t"] = "cloud_test";          // 测试连接：独立消息，不进聊天窗口
        o["text"] = a;
        o["ms"] = ms;
        o["ctok"] = ctok;
        o["ptok"] = ptok;
      } else {
        o["t"] = "reply";
        o["text"] = a;
        o["cloud"] = true;
        o["sense"] = job->sense;
        o["ms"] = ms;
        o["ctok"] = ctok;               // 云端回传的 completion_tokens（可能为 0）
        o["ptok"] = ptok;
      }
      serializeJson(o, out);
      LOGI("云 AI: %.10s... -> %.40s...  %lums ctok=%d ptok=%d kind=%d",
           job->q.c_str(), a.c_str(), ms, ctok, ptok, (int)job->kind);
      g_chatBusy = false;
    }
    delete job;
    broadcast(out);
    dev::setBusyLed(0);          // 任务结束，状态灯交回「连接状态」
    /* 云端推理也算「干完一轮」：让状态灯做结束提示。
       32E 没有本地故事机，全靠这里触发它的「连闪 3 下」。 */
    notifyGenDone();
    // 栈余量：TLS 握手那一轮是最低谷，留一行日志便于以后调栈时对照
    UBaseType_t hw = uxTaskGetStackHighWaterMark(nullptr);
    LOGI("云端线程栈余量 %u 字（%u B / %u B）",
         (unsigned)hw, (unsigned)(hw * 4), (unsigned)(CLOUD_STACK_WORDS * 4));
  }
}

/* ---------------- 全量包 OTA：固件 + LittleFS 一次传 ---------------- */
/* 包格式（小端）："FKFS" | u32 fwLen | u32 fsLen | fw 数据 | fs 数据 */
static uint8_t  g_allHdr[12];
static int      g_allHdrGot = 0;
static uint32_t g_allFwLen = 0, g_allFsLen = 0;
static uint32_t g_allFwGot = 0, g_allFsGot = 0;
static int      g_allState = 0;   // 0=头部 1=固件 2=文件系统 3=完成 9=错误
static bool     g_allOk = false;

static void otaAllChunk(AsyncWebServerRequest* req, uint8_t* buf, size_t len,
                        size_t index, size_t total) {
  if (index == 0) {
    g_allHdrGot = 0; g_allFwGot = 0; g_allFsGot = 0; g_allState = 0; g_allOk = false;
    if (!authorized(req->arg("token"))) {
      g_allState = 9; LOGE("全量 OTA 被拒：口令错误"); return;
    }
    LOGI("全量 OTA 开始 %luB", (unsigned long)total);
  }
  if (g_allState == 9) return;

  size_t off = 0;
  while (off < len && g_allState != 3 && g_allState != 9) {
    if (g_allState == 0) {
      size_t need = 12 - g_allHdrGot;
      size_t take = (len - off < need) ? (len - off) : need;
      memcpy(g_allHdr + g_allHdrGot, buf + off, take);
      g_allHdrGot += take; off += take;
      if (g_allHdrGot < 12) break;
      if (memcmp(g_allHdr, "FKFS", 4) != 0) {
        g_allState = 9; LOGE("全量 OTA 魔数错误（不是全量包）"); return;
      }
      memcpy(&g_allFwLen, g_allHdr + 4, 4);
      memcpy(&g_allFsLen, g_allHdr + 8, 4);
      LOGI("全量 OTA 头: fw=%lu fs=%lu",
           (unsigned long)g_allFwLen, (unsigned long)g_allFsLen);
      /* 上限按板子算，别写死：WROOM-32E 是 app 1.5MB / fs 960KB，
         S3 N16R8 是 app 3MB / fs 9.9MB。写死 0x180000 会让 S3 拒绝自己合法的包。 */
      if (!g_allFwLen || !g_allFsLen
#if CFG_SOC_S3
          || g_allFwLen > 0x300000 || g_allFsLen > 0x9F0000
#else
          || g_allFwLen > 0x180000 || g_allFsLen > 0xF0000
#endif
      ) {
        g_allState = 9; LOGE("全量 OTA 长度非法（fw=%lu fs=%lu，超出本板分区）",
                             (unsigned long)g_allFwLen, (unsigned long)g_allFsLen); return;
      }
      if (!Update.begin(g_allFwLen, U_FLASH)) {
        g_allState = 9; LOGE("全量 OTA 固件 begin 失败: %s", Update.errorString()); return;
      }
      g_allState = 1;
    } else if (g_allState == 1) {
      size_t remain = g_allFwLen - g_allFwGot;
      size_t take = (len - off < remain) ? (len - off) : remain;
      if (Update.write(buf + off, take) != take) {
        g_allState = 9; LOGE("全量 OTA 固件写失败: %s", Update.errorString());
        Update.abort(); return;
      }
      g_allFwGot += take; off += take;
      if (g_allFwGot == g_allFwLen) {
        if (!Update.end(true)) {
          g_allState = 9; LOGE("全量 OTA 固件 end 失败: %s", Update.errorString()); return;
        }
        LOGI("全量 OTA 固件写入完成，开始写文件系统");
        if (!Update.begin(g_allFsLen, U_SPIFFS)) {
          g_allState = 9; LOGE("全量 OTA FS begin 失败: %s", Update.errorString()); return;
        }
        g_allState = 2;
      }
    } else if (g_allState == 2) {
      size_t remain = g_allFsLen - g_allFsGot;
      size_t take = (len - off < remain) ? (len - off) : remain;
      if (Update.write(buf + off, take) != take) {
        g_allState = 9; LOGE("全量 OTA FS 写失败: %s", Update.errorString());
        Update.abort(); return;
      }
      g_allFsGot += take; off += take;
      if (g_allFsGot == g_allFsLen) {
        if (!Update.end(true)) {
          g_allState = 9; LOGE("全量 OTA FS end 失败: %s", Update.errorString()); return;
        }
        g_allState = 3; g_allOk = true;
        broadcast(F("{\"t\":\"ota_done\",\"msg\":\"固件+前端已更新，重启\"}"));
        LOGI("全量 OTA 成功：固件 %luB + 前端 %luB",
             (unsigned long)g_allFwLen, (unsigned long)g_allFsLen);
        ota::scheduleReboot(2000);
        return;
      }
    }
  }

  static unsigned long lastBc = 0;
  if (millis() - lastBc > 400) {
    lastBc = millis();
    uint32_t done = g_allFwGot + g_allFsGot;
    uint32_t all  = g_allFwLen + g_allFsLen;
    int pct = all ? (int)((uint64_t)done * 100 / all) : 0;
    char b[90]; snprintf(b, sizeof(b), "{\"t\":\"ota\",\"pct\":%d,\"bytes\":%lu}",
                         pct, (unsigned long)done);
    broadcast(b);
  }
}

static void otaAllDone(AsyncWebServerRequest* req) {
  bool ok = g_allOk;
  if (!ok && g_allState != 3) { Update.abort(); }
  req->send(ok ? 200 : 400, "application/json; charset=utf-8",
            ok ? F("{\"ok\":true,\"msg\":\"全量 OTA 完成（固件+前端），重启中\"}")
               : F("{\"ok\":false,\"msg\":\"全量 OTA 失败，见设备日志\"}"));
}

/* ---------------- 本地故事模型上传：只写 model 分区 ----------------
   和 OTA 彻底分开：模型走 /api/model_upload，只动 model 分区（0x940000 起），
   不碰 app/LittleFS/NVS。上传后调用 llmstory::reset()，下次生成重新加载。
   擦除只擦「上传长度向上取整到 4KB」，不白擦整个 6.76MB。 */
static int      g_mdlState = 0;        // 0=空闲 1=写入中 9=出错
static uint32_t g_mdlWritten = 0;      // 已落盘字节（4 字节对齐）
static uint32_t g_mdlTotal = 0;
static const esp_partition_t* g_mdlPart = nullptr;
static uint8_t  g_mdlBuf[4096];
static size_t   g_mdlLen = 0;
static char     g_mdlErr[96];

static void mdlFlush(bool pad) {
  if (!g_mdlLen) return;
  size_t n = g_mdlLen;
  if (pad && (n & 3)) {                       // 补齐到 4 字节（写 flash 要求对齐）
    size_t padN = 4 - (n & 3);
    memset(g_mdlBuf + n, 0xFF, padN);
    n += padN;
  }
  if ((n & 3) == 0 && g_mdlPart) {
    esp_err_t e = esp_partition_write(g_mdlPart, g_mdlWritten, g_mdlBuf, n);
    if (e != ESP_OK) {
      g_mdlState = 9;
      snprintf(g_mdlErr, sizeof(g_mdlErr), "写 flash 失败: %d", (int)e);
      LOGE("%s", g_mdlErr);
    }
    g_mdlWritten += n;
  }
  g_mdlLen = 0;
}

static void mdlChunk(AsyncWebServerRequest* req, uint8_t* buf, size_t len,
                     size_t index, size_t total) {
  if (index == 0) {
    g_mdlState = 1; g_mdlWritten = 0; g_mdlLen = 0; g_mdlTotal = (uint32_t)total;
    dev::setBusyLed(3);          // 模型写入中 → 青色呼吸
    g_mdlErr[0] = 0;
    if (!authorized(req->arg("token"))) {
      g_mdlState = 9; snprintf(g_mdlErr, sizeof(g_mdlErr), "口令不对"); return;
    }
    g_mdlPart = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                         (esp_partition_subtype_t)0x40, "model");
    if (!g_mdlPart) {
      g_mdlState = 9; snprintf(g_mdlErr, sizeof(g_mdlErr), "分区表里没有 model 分区"); return;
    }
    if (total < 40 || total > g_mdlPart->size) {
      g_mdlState = 9;
      snprintf(g_mdlErr, sizeof(g_mdlErr), "大小不合适（%u B，分区 %u B）",
               (unsigned)total, (unsigned)g_mdlPart->size);
      return;
    }
    uint32_t eraseLen = ((uint32_t)total + 4095u) & ~4095u;
    if (eraseLen > g_mdlPart->size) eraseLen = g_mdlPart->size;
    if (esp_partition_erase_range(g_mdlPart, 0, eraseLen) != ESP_OK) {
      g_mdlState = 9; snprintf(g_mdlErr, sizeof(g_mdlErr), "擦除 model 分区失败"); return;
    }
    LOGI("模型上传开始: %u B（擦除 %u B）", (unsigned)total, (unsigned)eraseLen);
  }
  if (g_mdlState != 1) return;

  // 头 4 字节必须是 PLE1，否则拒绝（防止把固件/前端误写进 model 分区）
  if (index < 4 && len >= 4) {
    uint32_t magic; memcpy(&magic, buf, 4);
    if (magic != 0x504C4531u) {
      g_mdlState = 9;
      snprintf(g_mdlErr, sizeof(g_mdlErr), "不是 PLE1 模型（magic=%08x）", (unsigned)magic);
      LOGE("%s", g_mdlErr);
      return;
    }
  }

  // 攒 4KB 再写，避免碎片写拖慢 flash
  size_t off = 0;
  while (off < len && g_mdlState == 1) {
    size_t space = sizeof(g_mdlBuf) - g_mdlLen;
    size_t take = (len - off < space) ? (len - off) : space;
    memcpy(g_mdlBuf + g_mdlLen, buf + off, take);
    g_mdlLen += take; off += take;
    if (g_mdlLen == sizeof(g_mdlBuf)) {
      mdlFlush(false);
      // 进度：每写掉 1MB 报一次
      if ((g_mdlWritten & 0xFFFFF) < sizeof(g_mdlBuf) && g_mdlTotal) {
        char b[64];
        snprintf(b, sizeof(b), "{\"t\":\"mdl_prog\",\"pct\":%u}",
                 (unsigned)(g_mdlWritten * 100ull / g_mdlTotal));
        broadcast(b);
      }
    }
  }
}

static void mdlDone(AsyncWebServerRequest* req) {
  if (g_mdlState != 1) {
    char b[180];
    snprintf(b, sizeof(b), "{\"ok\":false,\"msg\":\"%s\"}", g_mdlErr[0] ? g_mdlErr : "未开始");
    req->send(400, "application/json; charset=utf-8", b);
    return;
  }
  mdlFlush(true);                     // 尾部补齐写完
  bool ok = (g_mdlState == 1);
  dev::setBusyLed(0);                 // 写完，状态灯交回连接状态
  g_mdlState = 0;

  char b[260];
  if (ok) {
#if CFG_LLM_STORY
    /* 【完整性校验】头 40 字节写好 ≠ 整个模型写好。
       上传中途连接被掐断时，分区里可能只有一个完整的头 + 半截正文，而
       readInfo() 只看头，会照样报 ok=true —— 结果就是"模型能加载、推理却吐碎片"，
       极难排查（本项目为此误判成"引擎在 seq512 下有 bug"，查了很久）。
       这里用头部推算的应有长度和实际写入字节数对比，不一致就明确报错。 */
    size_t expect = llmstory::modelBytes();
    if (expect > 0 && (size_t)g_mdlWritten != expect) {
      char msg[120];
      snprintf(msg, sizeof(msg), "模型不完整：写入 %u B，按头应为 %u B（上传被中断？请重传）",
               (unsigned)g_mdlWritten, (unsigned)expect);
      LOGE("模型上传完整性校验失败: %u != %u", (unsigned)g_mdlWritten, (unsigned)expect);
      char out[220];
      snprintf(out, sizeof(out), "{\"ok\":false,\"msg\":\"%s\"}", msg);
      broadcast(F("{\"t\":\"mdl_done\"}"));
      req->send(400, "application/json; charset=utf-8", out);
      return;
    }
    llmstory::reset();                // 让下次生成重新 mmap + 校验
    llmstory::Info li = llmstory::readInfo();
    snprintf(b, sizeof(b),
             "{\"ok\":true,\"bytes\":%u,\"expect\":%u,\"valid\":%d,"
             "\"vocab\":%d,\"dim\":%d,\"layers\":%d,\"heads\":%d,\"ffn\":%d,\"ple\":%d,\"seq\":%d}",
             (unsigned)g_mdlWritten, (unsigned)expect, li.ok ? 1 : 0,
             li.vocab, li.dim, li.layers, li.heads, li.ffn, li.ple, li.seq);
    LOGI("模型上传完成: %u B（应 %u B），头校验 %s",
         (unsigned)g_mdlWritten, (unsigned)expect, li.ok ? "通过" : "失败");
#else
    // 32E 没有 model 分区，这个端点本来就不该被用到（前端也把它藏了）
    snprintf(b, sizeof(b), "{\"ok\":true,\"bytes\":%u,\"valid\":0}", (unsigned)g_mdlWritten);
#endif
    broadcast(F("{\"t\":\"mdl_done\"}"));
  } else {
    snprintf(b, sizeof(b), "{\"ok\":false,\"msg\":\"%s\"}",
             g_mdlErr[0] ? g_mdlErr : "写入过程出错");
    LOGE("模型上传失败: %s", g_mdlErr);
  }
  req->send(ok ? 200 : 400, "application/json; charset=utf-8", b);
}

/* ---------------- 路由注册 ---------------- */
bool begin() {
  /* 云端/推理工作线程：开机建一次（静态栈放 BSS，不占运行期堆，不怕碎片化）
     【为什么要钉核心 1】ESP32-S3 双核：核心 0 跑 WiFi/lwip/AsyncTCP，核心 1 跑
     应用。默认建的任务没钉核，可能被调度到核心 0，于是本地推理那 120ms/token
     的重活和网络栈抢同一个核 —— 实测生成期间 ping 飙到 1346ms、丢包 10%、
     HTTP 探测超时 6 秒，用户看到的就是"推理跑着跑着设备断了"。
     钉到核心 1 后核心 0 专职网络，配合模型搬 PSRAM（不抢 flash 总线），
     ping 峰值降到 ~300ms、丢包 ~3%。 */
  if (!s_cloudQ) {
    s_cloudQ = xQueueCreate(4, sizeof(CloudJob*));
    xTaskCreateStaticPinnedToCore(cloudWorkerTask, "cloud", CLOUD_STACK_WORDS,
                                  nullptr, 4, s_cloudStack, &s_cloudTcb, 1);
  }
  server.reset(new AsyncWebServer(WEB_PORT));
  ws.reset(new AsyncWebSocket(WS_PATH));
  ws->onEvent(onWsEvent);
  /* 自动 ping：每个客户端接入时设 10 秒心跳（keepAlivePeriod 是 client 级 API）。
     慢链路/路由器把 NAT 映射清了以后，socket 会变成「半死」状态 ——
     前端以为自己连着，服务端一写就报错，只能把客户端踢掉（用户看到的就是
     「用云端时断一下」）。有 ping 之后，死连接在 10 秒内就被识别并清理，
     浏览器会在 onclose 里干净地重连一次，而不是等到写失败。 */
  if (!s_outQ) s_outQ = xQueueCreate(OUT_Q_LEN, sizeof(String*));
  server->addHandler(ws.get());

  server->on("/api/status", HTTP_GET, [](AsyncWebServerRequest* r){
    r->send(200, "application/json; charset=utf-8", statusPayload()); });

  server->on("/api/list", HTTP_GET, [](AsyncWebServerRequest* r){
    String dir = r->arg("dir").length() ? r->arg("dir") : "/models";
    r->send(200, "application/json; charset=utf-8", fileListPayload(dir.c_str())); });

  server->on("/api/parts", HTTP_GET, [](AsyncWebServerRequest* r){
    StaticJsonDocument<700> d;
    d["t"] = "parts"; d["slot"] = ota::runningSlot();
    d["size"] = ESP.getSketchSize(); d["free"] = ESP.getFreeSketchSpace();
    d["reason"] = (int)esp_reset_reason();
    String s; serializeJson(d, s);
    r->send(200, "application/json; charset=utf-8", s); });

  server->on("/api/chat", HTTP_ANY, [](AsyncWebServerRequest* r){
    String q = r->arg("q").length() ? r->arg("q") : r->arg("text");
    r->send(200, "application/json; charset=utf-8", handleChat(q)); });

  // REST 兜底：优先按 JSON body 解析（前端发 application/json），
  // 这样 list / index / ssid / pass 等任意字段都能透传；
  // 没有 body 时退回老的表单格式（兼容旧缓存页面）。
  static String g_cmdBody;
  server->on("/api/cmd", HTTP_POST,
    [](AsyncWebServerRequest* r){
      String out;
      if (g_cmdBody.length()) {
        out = dispatch(g_cmdBody);
        g_cmdBody = "";
      } else {
        StaticJsonDocument<1024> d;
        d["t"] = r->arg("t");
        d["token"] = r->arg("token");
        if (r->arg("pin").length())    d["pin"]    = r->arg("pin").toInt();
        if (r->arg("level").length())  d["level"]  = r->arg("level").toInt();
        if (r->arg("duty").length())   d["duty"]   = r->arg("duty").toInt();
        if (r->arg("deg").length())    d["deg"]    = r->arg("deg").toInt();
        if (r->arg("name").length())   d["name"]   = r->arg("name");
        if (r->arg("path").length())   d["path"]   = r->arg("path");
        if (r->arg("text").length())   d["text"]   = r->arg("text");
        if (r->arg("effort").length()) d["effort"] = r->arg("effort");
        if (r->arg("sense").length())  d["sense"]  = r->arg("sense");
        if (r->arg("label").length())  d["label"]  = r->arg("label").toInt();
        if (r->arg("n").length())      d["n"]      = r->arg("n").toInt();
        if (r->arg("dir").length())    d["dir"]    = r->arg("dir");
        if (r->arg("epochs").length()) d["epochs"] = r->arg("epochs").toInt();
        if (r->arg("lr").length())     d["lr"]     = r->arg("lr").toFloat();
        out = handleJson(d);
      }
      r->send(200, "application/json; charset=utf-8", out.length() ? out : F("{\"t\":\"ack\"}"));
    },
    nullptr,
    [](AsyncWebServerRequest* r, uint8_t* data, size_t len, size_t index, size_t total){
      if (index == 0) g_cmdBody = "";
      if (g_cmdBody.length() + len > 8192) return;   // 防爆内存
      for (size_t i = 0; i < len; i++) g_cmdBody += (char)data[i];
    });

  server->on("/api/dl", HTTP_GET, [](AsyncWebServerRequest* r){
    String p = r->arg("path");
    if (!p.length() || !LittleFS.exists(p)) { r->send(404, "text/plain", "not found"); return; }
    r->send(LittleFS, p, MIME(p)); });

  // multipart 模型上传
  server->on("/api/upload", HTTP_POST, uploadDone, uploadChunk);

  // raw body 文件写入
  server->on("/api/write", HTTP_POST, writeDone, nullptr, writeChunk);

  // raw body 固件 OTA
  server->on("/api/ota", HTTP_POST, otaDone, nullptr, otaChunk);
  server->on("/api/ota_all", HTTP_POST, otaAllDone, nullptr, otaAllChunk);
  // 本地故事模型：独立入口，只写 model 分区（不跟 OTA 包混在一起）
  server->on("/api/model_upload", HTTP_POST, mdlDone, nullptr, mdlChunk);

  // 静态站点（必须在最后）
  AsyncStaticWebHandler* st = &server->serveStatic("/", LittleFS, "/");
  st->setDefaultFile("index.html");
  st->setCacheControl("no-cache");
  /* 绝对不要在这里挂 setTemplateProcessor！
     ESPAsyncWebServer 的模板占位符语法是 %VAR%，它会对**每一个**被服务的文件
     扫描 % … % 区间并用回调返回值替换。CSS/JS 里满是 `%`：
       width:50%、height:100%、以及取模运算 s % 3600
     于是两个 % 之间的真实代码被当成变量名吞掉。实测板上：
       style.css  7645B -> 6077B   （height:100%;  变成  height:100;）
       app.js    25328B -> 24813B  （s % 3600 / 60 变成  s  60）
     页面能打开（index.html 恰好没有 %），但样式与脚本双双损坏 ⇒
     所有按钮看起来正常却毫无作用。本工程不使用任何模板变量，故彻底移除。
     将来若要注入 FW/IP，改成前端 fetch /api/status 自行填充。 */

  server->onNotFound([](AsyncWebServerRequest* r){
    String path = r->url();
    int qm = path.indexOf('?'); if (qm >= 0) path = path.substring(0, qm);
    if (path == "/favicon.ico") { r->send(204); return; }
    if (LittleFS.exists(path)) { r->send(LittleFS, path, MIME(path)); return; }
    if (!path.endsWith(".js") && !path.endsWith(".css") && LittleFS.exists("/index.html")) {
      r->send(LittleFS, "/index.html", "text/html; charset=utf-8"); return;
    }
    r->send(404, "text/plain; charset=utf-8",
            "404 — LittleFS 里没有这个文件。PC 上跑 `pio run -t uploadfs` 烧前端。");
  });

  server->begin();
  LOGI("Web 控制台: http://%s/   ws://%s%s",
       (WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : String(AP_IP)).c_str(),
       (WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : String(AP_IP)).c_str(), WS_PATH);
  return true;
}

void loop() {
  if (ws) {
    flushOut();                 // 唯一的 WS 出站口：把队列里的帧发出去
    static unsigned long lastClean = 0;
    if (millis() - lastClean > 10000) { lastClean = millis(); ws->cleanupClients(); }
  }
  pollWifiScan();               // 异步扫描收尾（见 wifi_scan 分支的说明）
}

/// 异步 WiFi 扫描收尾：扫完在这里（主循环）组 JSON 并缓存。
/// 放在主循环而不是 AsyncTCP 回调里，既避开看门狗，也避开小栈上开 JSON 文档。
void pollWifiScan() {
  int n = WiFi.scanComplete();
  if (n == WIFI_SCAN_RUNNING || n < 0) return;   // -1 还在扫，-2 失败
  JsonDocument o;                                 // 堆分配（栈上只放句柄）
  o["t"] = "wifi_scan";
  o["n"] = n;
  JsonArray a = o["nets"].to<JsonArray>();
  for (int i = 0; i < n && i < 20; i++) {
    JsonObject net = a.add<JsonObject>();
    net["ssid"] = WiFi.SSID(i);
    net["rssi"] = WiFi.RSSI(i);
    net["enc"]  = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN);
  }
  String s; serializeJson(o, s);
  g_scanJson = s;                                 // 前端轮询 wifi_scan_result 取它
  WiFi.scanDelete();
  LOGI("WiFi 扫描完成：%d 个热点", n);
}

} // namespace web
