/**
 * main.cpp — ESP32-WROOM-32E 本地 AI + 网页控制台
 *
 * 启动顺序:
 *   LogBus → NVS → LittleFS → WiFi(STA 超时降级 AP) → AI 引擎 → Web Server → 后台循环
 *
 * 资源约束（无 PSRAM, ~100KB 空闲堆）：
 *   - 模型常驻 ≤1MB 上限，实际默认模型 ~10KB
 *   - WS 帧上限 8KB
 *   - 日志环形缓冲 4KB，通过 WS 增量推送
 */
#include <Arduino.h>
#include <WiFi.h>
#include <LittleFS.h>
#include <ESPmDNS.h>
#include <esp_system.h>
#include <esp_wifi.h>        // esp_wifi_set_bandwidth（强制 HT20，抗丢包）

#include "config.h"
#include "banner.h"
#include "logbus.h"
#include "ota.h"
#include "web/web.h"
#include "device/device.h"
#include "serialrepl.h"
#include "ai/engine.h"
#include "ai/trainer.h"

/* ---------------- WiFi ---------------- */
static bool staConnected = false;
static unsigned long staDeadline = 0;
static bool mdnsStarted = false;

// 开机自检行（定义在后面，这里先声明，方便 connectWiFi 里直接用）
static void bootStep(const char* label, const String& detail);
static void bootStepWarn(const char* label, const String& detail);

// 注册 mDNS：局域网用 http://fkstao.local/ 固定访问，不用记 IP
static void startMdns() {
  if (mdnsStarted) return;
  if (!MDNS.begin(CFG_MDNS_HOST)) {
    LOGW("mDNS 启动失败（地址 http://%s.local 不可用，改用 IP）", CFG_MDNS_HOST);
    return;
  }
  MDNS.addService("http", "tcp", WEB_PORT);
  MDNS.addServiceTxt("http", "tcp", "path", "/");
  MDNS.addServiceTxt("http", "tcp", "fw", CFG_FW_VERSION);
  mdnsStarted = true;
  LOGI("mDNS 就绪: http://%s.local/", CFG_MDNS_HOST);
}

static void startAP() {
  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_SSID, AP_PASS, 6, 0, 4);
  LOGW("热点已开: %s / %s  -> http://%s/", AP_SSID, AP_PASS, AP_IP);
  delay(100);          // softAP 起来再注册 mDNS
  startMdns();
}

/* 应用静态 IP（配了才生效） */
static void applyStaticIp() {
  String ip = ota::staticIp();
  if (!ip.length()) return;
  IPAddress a, g, m, d;
  String ms = ota::staticMask(); if (!ms.length()) ms = "255.255.255.0";
  String gs = ota::staticGw();
  String ds = ota::staticDns(); if (!ds.length()) ds = gs;
  if (a.fromString(ip) && m.fromString(ms)) {
    bool okGw = gs.length() ? g.fromString(gs) : true;
    bool okDn = ds.length() ? d.fromString(ds) : true;
    if (okGw && okDn) {
      WiFi.config(a, g, m, d);
      LOGI("静态 IP: %s mask=%s gw=%s", ip.c_str(), ms.c_str(), gs.c_str());
    } else {
      LOGW("静态 IP 网关/DNS 格式不对，改用 DHCP");
    }
  } else {
    LOGW("静态 IP 格式不对（ip=%s mask=%s），改用 DHCP", ip.c_str(), ms.c_str());
  }
}

static void connectWiFi() {
  int n = ota::wifiCount();
  if (n == 0) {
    LOGW("没有已保存的 WiFi，直接进热点模式（用网页控制台配网）");
    startAP();
    return;
  }

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);                      // 关掉 modem sleep：WS 延迟稳定
  WiFi.persistent(false);
  // S3/新板子实测：默认 TX 功率与 40MHz 带宽在拥挤的 2.4G 环境里丢包严重
  // （ping 20% 丢包、静态文件 1~5KB/s、HTTP 偶发 IncompleteRead）。
  // 功率拉满 + 强制 HT20 明显稳；这两项对 WROOM-32E 同样安全。
  WiFi.setTxPower(WIFI_POWER_19_5dBm);
  esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);

  LOGI("共 %d 套已保存 WiFi，开始轮询（%d 轮 × 每套 %d 秒）",
       n, CFG_WIFI_ROUNDS, CFG_WIFI_ROUND_MS / 1000);

  bool connected = false;
  for (int round = 1; round <= CFG_WIFI_ROUNDS && !connected; round++) {
    for (int i = 0; i < n && !connected; i++) {
      String ssid = ota::wifiSsidAt(i);
      String pass = ota::wifiPassAt(i);
      if (!ssid.length()) continue;

      Serial.printf("\n[轮%d] 连接 %s ", round, ssid.c_str());
      LOGI("第 %d/%d 轮，尝试「%s」", round, CFG_WIFI_ROUNDS, ssid.c_str());

      WiFi.disconnect();
      delay(250);
      applyStaticIp();
      WiFi.begin(ssid.c_str(), pass.c_str());

      unsigned long deadline = millis() + CFG_WIFI_ROUND_MS;
      while (WiFi.status() != WL_CONNECTED && millis() < deadline) {
        delay(250);
        Serial.print('.');
      }
      Serial.println();

      connected = (WiFi.status() == WL_CONNECTED);
      if (!connected)
        LOGW("「%s」连不上（status=%d）", ssid.c_str(), (int)WiFi.status());
    }
  }

  if (connected) {
    staConnected = true;
    LOGI("已连上 %s  IP=%s  RSSI=%d  GW=%s",
         WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(),
         (int)WiFi.RSSI(), WiFi.gatewayIP().toString().c_str());
    // 实际连上的这条调到列表首位，下次优先尝试，也让显示的"首选"和实际一致
    ota::wifiPromote(WiFi.SSID());
    startMdns();
    {
      char b[96];
      snprintf(b, sizeof(b), "%s  %s  %ddBm",
               WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());
      bootStep("wifi", b);
    }
  } else {
    LOGW("全部 %d 套都连不上（试了 %d 轮）——降级处理", n, CFG_WIFI_ROUNDS);
    WiFi.disconnect();
    if (ota::staFallbackAp()) {
      LOGW("已切到热点模式：连 %s 打开 http://%s/", AP_SSID, AP_IP);
      LOGW("（已保存的 WiFi 都还在，下次重启会再试一遍）");
      startAP();
    } else {
      LOGW("降级热点已关闭 → 设备不可访问，长按 BOOT 5 秒可临时开热点");
    }
  }
}

/* ---------------- LittleFS ---------------- */
static void mountFS() {
  if (LittleFS.begin(true)) {
    LOGI("LittleFS OK  used=%lu / %lu KB",
         (unsigned long)(LittleFS.usedBytes() / 1024),
         (unsigned long)(LittleFS.totalBytes() / 1024));
    if (!LittleFS.exists("/index.html"))
      LOGW("LittleFS 里没有 index.html —— 前端未烧录，请跑 `pio run -t uploadfs`");
    if (!LittleFS.exists("/models")) LittleFS.mkdir("/models");
  } else {
    LOGE("LittleFS 挂载失败，网页控制台将只有 API，没有静态页面");
  }
}

/* ---------------- 板载灯自检 ----------------
   网络就绪后把板上所有灯点亮一遍，让用户一眼确认「灯和固件都在正常工作」：
     RGB：红 → 绿 → 蓝 → 白，每个 150ms
     普通 LED：逐个闪三下（引脚见 CFG_USER_LED_PINS，用 tools/led_sweep.py 扫出来）
   自检完把 RGB 交给状态灯（常亮显示网络状态），普通 LED 保持熄灭。
   12.6 曾把它挪到「网络就绪后」，实际联网要等几秒到几十秒，自检被拖太晚；
   12.7 按用户要求放回启动流程**最前面**：上电即演，不等网络。 */
static void bootLedSelfTest() {
  const int seq[4][3] = {{160, 0, 0}, {0, 160, 0}, {0, 0, 160}, {160, 160, 160}};
  for (int i = 0; i < 4; i++) {
    dev::ledOnboard(seq[i][0], seq[i][1], seq[i][2]);
    delay(150);
  }
  dev::ledOnboard(0, 0, 0);

  for (int i = 0; i < CFG_USER_LED_COUNT; i++) {
    int p = CFG_USER_LED_PINS[i];
    if (p < 0) continue;
    for (int k = 0; k < 3; k++) {
      dev::gpioWrite(p, 1); delay(110);
      dev::gpioWrite(p, 0); delay(110);
    }
    dev::releaseBuiltinLed();   // 别让自检把板载灯标记成「已占用」
  }

  /* 开发板上另外那三颗（PWR / TX / RX）是硬件直连，GPIO 点不亮：
     PWR 插上就亮；TX/RX 接在 USB 转串口的 43/44 上，只有收发数据才闪。
     自检时打一串串口，让用户也能看到 TX 灯在动（顺便证明串口链路通）。 */
  delay(120);
}

/* ---------------- AI ---------------- */
static void bootAI() {
  // 板载灯不能被标记成「占用」，否则状态灯/心跳会误让位、再也不闪。
  // 32E 的单色灯此刻亮着（上电点亮），pinInitOutput 会强制拉低把它扑灭 ——
  // 这里只配方向、不动电平；S3 的 WS2812 走 RMT，灭一下无妨（自检随后接手）。
#if CFG_LED_WS2812
  dev::pinInitOutput(GPIO_BUILTIN_LED, LOW);
#else
  pinMode(GPIO_BUILTIN_LED, OUTPUT);
#endif

  ai::Context ctx; ai::collectContext(ctx); ai::Ai.setContext(ctx);

  // 优先加载上次用的模型
  String path = AI_DEFAULT_MODEL;
  if (!LittleFS.exists(path)) {
    File root = LittleFS.open("/models");
    if (root && root.isDirectory()) {
      for (File f = root.openNextFile(); f; f = root.openNextFile()) {
        String n = f.name();
        if (n.endsWith(".ain")) { path = n.startsWith("/") ? n : "/models/" + n; f.close(); break; }
        f.close();
      }
      root.close();
    }
  }
  if (LittleFS.exists(path)) {
    if (ai::Ai.load(path))
      LOGI("本地模型已加载: %s (%u 类, %lu B)", path.c_str(),
           ai::Ai.model().nClasses(), (unsigned long)ai::Ai.model().bytes());
    else
      LOGE("模型加载失败: %s → 用规则引擎", ai::Ai.lastError.c_str());
  } else {
    LOGI("没找到 .ain 模型，当前由内置规则引擎应答（可在「训练」页板载生成，或上传 .ain）");
  }
}

/* ---------------- 后台状态推送 ---------------- */
static void pumpLogs() {
  if (!Log.pending()) return;
  String s;
  Log.readAll(s);
  // 按行拆开广播（每行一条 WS 消息）
  int start = 0;
  for (int i = 0; i < (int)s.length(); i++) {
    char c = s[i];
    if (c == '\n') {
      int end = i;
      if (end > start && s[end - 1] == '\r') end--;
      if (end > start) web::broadcastLog(s.substring(start, end));
      start = i + 1;
    }
  }
}

/* ---------------- BOOT 键连按（临时切热点，不动已保存配置） ----------------
   原来是「按住 5 秒」；用户 2026-11-16 改成**连按 5 次**（更好按、不容易误触，
   也不用一直按着数秒）。第 3、4 下蓝灯短闪提示"还差几下"，第 5 下白灯闪一下
   确认并切到热点。计数窗口 CFG_BOOT_CLICK_WINDOW_MS，超时自动清零。 */

/* BOOT 连击的灯效反馈：loop(core1) 写，状态灯任务(core0) 读 → volatile。
   必须在 statusLedUpdate 之前声明（今天已连踩三次"声明晚于使用"的坑）。 */
static volatile unsigned long g_bootFlashUntil = 0;   // 闪到这个时刻
static volatile int           g_bootFlashKind  = 0;   // 0=无 1=进度(蓝) 2=确认(白)

static inline void bootLedFlash(int kind, unsigned int ms) {
  g_bootFlashKind  = kind;
  g_bootFlashUntil = millis() + ms;
}

static void checkBootButton() {
  /* 自愈保险：GPIO0 只要被配成输出，digitalRead 就再也读不到按键电平，这个
     「救命入口」会被静默废掉。device 层已拒绝把 GPIO0 配成输出，这里再每秒
     纠一次方向，把历史遗留的坏状态也拉回来。 */
  static unsigned long lastPinFix = 0;
  if (millis() - lastPinFix > 1000) {
    lastPinFix = millis();
    pinMode(0, INPUT_PULLUP);
  }

  static bool          stableDown = false;   // 去抖后的稳定状态
  static unsigned long lastChange = 0;       // 上次电平变化
  static int           clicks     = 0;       // 本窗口内已按次数
  static unsigned long lastClick  = 0;       // 上次有效点击时刻
  static bool          fired      = false;   // 本窗口是否已触发过

  bool down = (digitalRead(0) == LOW);       // GPIO0 = BOOT 键，按下拉低

  /* 去抖：要连续 CFG_BOOT_DEBOUNCE_MS 保持同一电平才认。 */
  if (down != stableDown && millis() - lastChange > CFG_BOOT_DEBOUNCE_MS) {
    lastChange = millis();
    stableDown = down;
    if (down) {                              // —— 按下沿：记一次点击
      if (fired || (lastClick && millis() - lastClick > CFG_BOOT_CLICK_WINDOW_MS)) {
        clicks = 0; fired = false;           // 窗口过期 / 上轮已触发 → 重新计数
      }
      lastClick = millis();
      clicks++;
      LOGI("BOOT 连击 %d/%d", clicks, CFG_BOOT_CLICK_COUNT);

      if (clicks >= CFG_BOOT_CLICK_COUNT) {
        fired = true;
        clicks = 0;
        bootLedFlash(2, 700);                // 白灯确认：要切了
        LOGW("BOOT 键连按 %d 次：临时切到热点模式（已保存的 WiFi 配置保留）",
             CFG_BOOT_CLICK_COUNT);
        WiFi.disconnect(false, false);        // 断开连接，不改 NVS
        WiFi.mode(WIFI_AP);
        startAP();
        if (staConnected) {
          LOGW("原 WiFi「%s」的连接已断开，重启后会自动恢复", ota::wifiSsid().c_str());
          staConnected = false;
        }
      } else if (clicks >= CFG_BOOT_CLICK_FEEDBACK_FROM) {
        bootLedFlash(1, 220);                // 蓝色短闪：还差几下
      }
    }
  }
}

static void feedWDT() {
  // 本固件故意不给 loopTask 挂任务看门狗：板载训练 / 大模型加载是长循环，
  // 挂了 WDT 会在训练中途把板子复位。Web 侧靠 delay(5) 主动让出 CPU。
}

/* ---------------- 开机画面 ---------------- */
// 等宽 ASCII logo（BANNER_LOGO，每行补齐到 BANNER_WIDTH=42）+ 同宽分隔线，全部顶格打印。
// 手机串口终端约 54 列，顶格不带时间戳前缀，42 宽不折行；每行等宽 → 右边缘对齐不错位。
static void bootBanner() {
  char rule[BANNER_WIDTH + 1];
  for (int i = 0; i < BANNER_WIDTH; i++) rule[i] = '=';
  rule[BANNER_WIDTH] = '\0';

  Log.raw("");
  for (int i = 0; i < BANNER_LOGO_LINES; i++) {
    Log.raw(BANNER_LOGO[i]);
    delay(30);
  }
  Log.raw(rule);
  Log.raw("FKSTao  ·  Local AI Console");
  Log.raw(CFG_BOARD_NAME);
  { char v[24]; snprintf(v, sizeof(v), "%s", CFG_FW_VERSION); Log.raw(v); }
  Log.raw(rule);
  delay(60);
}

// 自检行：[ OK ] 标签 详情（detail 接受 String，方便拼动态内容）
static void bootStep(const char* label, const String& detail) {
  Serial.printf("  [ OK ] %-9s %s\n", label, detail.c_str());
}
static void bootStepWarn(const char* label, const String& detail) {
  Serial.printf("  [ -- ] %-9s %s\n", label, detail.c_str());
}

static void pushTelemetry() {
  static unsigned long last = 0;
  if (!web::clientCount()) return;
  if (millis() - last < 2000) return;
  last = millis();
  char b[220];
  snprintf(b, sizeof(b),
    "{\"t\":\"event\",\"k\":\"telemetry\",\"heap\":%lu,\"largest\":%lu,\"up\":%lu,"
    "\"rssi\":%d,\"sta\":%s,\"min\":%lu}",
    (unsigned long)ESP.getFreeHeap(), (unsigned long)ESP.getMaxAllocHeap(),
    (unsigned long)(millis() / 1000), (int)WiFi.RSSI(),
    WiFi.status() == WL_CONNECTED ? "true" : "false",
    (unsigned long)ESP.getMinFreeHeap());
  web::broadcast(b);
}

/* ---------------- 运行期 WiFi 断线重连 ----------------
   开机连上后如果路由器重启 / 信号丢了，依次尝试其它已保存的 WiFi；
   全部失败再切热点模式。做成状态机，不阻塞 Web 服务。 */
static bool rcActive   = false;
static int  rcIdx      = 0;
static int  rcRound    = 0;
static unsigned long rcDeadline = 0;
static unsigned long rcDownAt   = 0;

static void wifiGiveUp() {
  rcActive = false;
  rcDownAt = 0;
  staConnected = false;
  LOGW("所有已保存的 WiFi 都连不上 —— 切到热点模式");
  LOGW("连 %s 打开 http://%s/ 重新配网（配置都还在，重启会再试）", AP_SSID, AP_IP);
  WiFi.disconnect(true, false);
  startAP();
}

// 试第 rcIdx 个；索引越界则下一轮或放弃
static void wifiTryNext() {
  int n = ota::wifiCount();
  if (n == 0) { wifiGiveUp(); return; }

  // 找到这一个有效条目（跳过空 SSID）
  while (rcIdx < n && !ota::wifiSsidAt(rcIdx).length()) rcIdx++;
  if (rcIdx >= n) {
    rcRound++;
    rcIdx = 0;
    while (rcIdx < n && !ota::wifiSsidAt(rcIdx).length()) rcIdx++;
    if (rcIdx >= n || rcRound >= CFG_WIFI_ROUNDS) { wifiGiveUp(); return; }
  }

  String s = ota::wifiSsidAt(rcIdx);
  String p = ota::wifiPassAt(rcIdx);
  LOGI("断线重连 [第 %d 轮 %d/%d] 尝试「%s」", rcRound + 1, rcIdx + 1, n, s.c_str());

  WiFi.disconnect();
  delay(150);
  WiFi.begin(s.c_str(), p.c_str());
  rcDeadline = millis() + CFG_WIFI_ROUND_MS;
  rcIdx++;                                  // 下一次从下一个开始
}

static void checkWifiHealth() {
  // 热点模式（自己就是 AP）不管重连
  if (WiFi.getMode() == WIFI_AP) return;

  // ---- 已连上：清状态 ----
  if (WiFi.status() == WL_CONNECTED) {
    if (rcActive) {
      rcActive = false;
      LOGI("重连成功：「%s」IP=%s", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
      ota::wifiPromote(WiFi.SSID());
      startMdns();
    } else if (!staConnected) {
      LOGI("WiFi 已恢复：「%s」IP=%s", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
      ota::wifiPromote(WiFi.SSID());
      startMdns();
    }
    staConnected = true;
    rcDownAt = 0;
    return;
  }

  // ---- 未连接 ----
  staConnected = false;

  if (!rcActive) {
    // 先给它自己回来的机会，掉线 8 秒后才开始挨个试
    if (!rcDownAt) rcDownAt = millis();
    if (millis() - rcDownAt < 8000) return;
    LOGW("WiFi 掉线超过 8 秒，开始依次尝试已保存的网络");
    rcActive = true; rcIdx = 0; rcRound = 0;
    wifiTryNext();
    return;
  }

  // 重连中：本个超时就换下一个
  if (millis() < rcDeadline) return;
  LOGW("这一个没连上，换下一个");
  wifiTryNext();
}

/* 状态灯独立任务（定义在文件末尾）：setup 里要创建它，先声明。 */
static void statusLedTask(void*);

/* ---------------- Arduino 生命周期 ---------------- */
void setup() {
  Log.begin();
  /* 上电先亮灯（用户 2026-11-20：原来这里把灯灭掉，接着连 WiFi 要等几十秒，
     期间全黑，看起来像没上电一样）：
       · S3  = 琥珀色待命（WS2812 走 RMT，ledOnboard 首次调用会自装驱动）
       · 32E = 单色灯直接点亮
     琥珀/常亮只存在一瞬间：自检紧接着就在最前面演（用户 2026-11-21：
     「把自检放在最前面」——不等联网，上电马上红绿蓝白）。 */
#if CFG_LED_WS2812
  dev::ledOnboard(180, 90, 0);   // 琥珀色，会再乘全局亮度（默认 60%）
#else
  pinMode(GPIO_BUILTIN_LED, OUTPUT);
  digitalWrite(GPIO_BUILTIN_LED, HIGH);
#endif
  dev::loadLedTheme();        // 灯效主题（存 NVS）：标准/柔和/安静，影响「生成结束」提示

  // 板载灯自检：放在启动流程**最前面**（用户 2026-11-21 改回）。
  // 12.6 曾把它挪到「网络就绪后」，实际联网要等好几秒甚至几十秒，
  // 自检被拖得太晚；现在上电即演，演完立刻交给状态灯（未连接=红闪）。
  bootLedSelfTest();

  /* 自检演完才建状态灯任务（核心 0、优先级 1）：它一跑起来就每 40ms
     重画状态色，抢在自检前面会把红→绿→蓝→白盖掉（2026-11-16 踩过）。 */
  xTaskCreatePinnedToCore(statusLedTask, "statusled", 3072, nullptr, 1, nullptr, 0);
  /* 状态灯任务**要等灯效自检演完再建**：它一跑起来就每 40ms 重画状态色，
     抢在自检前面会把红→绿→蓝→白盖掉，用户看到的就是"开机自检没了"
     （2026-11-16 踩到）。创建点在上面 bootLedSelfTest() 之后。 */
  pinMode(0, INPUT_PULLUP);   // GPIO0 = BOOT 键，长按 5 秒临时切热点（不清配置）

  Log.onLine([](const String& line) { /* UART 已在 LogBus 内打印 */ (void)line; });

  bootBanner();
  bootStep("firmware", CFG_FW_VERSION);

  ota::loadConfig();
  ota::printPartitionInfo();
  web::setToken(ota::deviceToken());

  mountFS();
  {
    char b[64];
    if (LittleFS.begin()) {
      snprintf(b, sizeof(b), "%lu / %lu KB",
               (unsigned long)(LittleFS.usedBytes() / 1024),
               (unsigned long)(LittleFS.totalBytes() / 1024));
      bootStep("storage", b);
    } else {
      bootStepWarn("storage", "LittleFS 未就绪");
    }
  }

  connectWiFi();

  bootAI();
  {
    char b[64];
    if (ai::Ai.loaded())
      snprintf(b, sizeof(b), "%s · %d 类", ai::Ai.modelName().c_str(), ai::Ai.model().nClasses());
    else
      snprintf(b, sizeof(b), "规则引擎（未加载模型）");
    bootStep("model", b);
  }

  if (!web::begin()) {
    LOGE("Web 服务启动失败");
    bootStepWarn("web", "启动失败");
  } else {
    bootStep("web", "http://" +
      (WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : String(AP_IP)) + "/");
  }

  char mem[64];
  snprintf(mem, sizeof(mem), "空闲 %lu KB",
           (unsigned long)(ESP.getFreeHeap() / 1024));
  bootStep("memory", mem);

  Serial.println("  ------------------------------------------------------------");
  if (mdnsStarted) {
    Serial.printf("  %s 已就绪，打开浏览器访问 http://%s.local/\n",
                  CFG_DEVICE_NAME, CFG_MDNS_HOST);
  } else {
    Serial.printf("  %s 已就绪，打开浏览器访问上面的地址\n", CFG_DEVICE_NAME);
  }
  Serial.println("  串口输 #help 看命令，网页输「are you ok」有惊喜 :)");
  Serial.println();
}

void loop() {
  feedWDT();
  checkBootButton();
  checkWifiHealth();       // 断线后依次试其它已保存网络，全失败切热点
  web::loop();
  pumpLogs();
  pushTelemetry();
  ota::runPendingReboot();
  repl::poll();            // 串口 JSON REPL（与 WS 同一分发路径）

  /* 状态灯不在这里画了 —— 已挪到核心 0 的独立任务 statusLedTask()。
     为什么必须挪：云端/推理 worker 的优先级是 4（web.cpp），而 Arduino 的
     loopTask 只有 1，两者都钉在核心 1。生成一跑起来（每 token 约 120ms 的
     重活）就把主循环抢占干净，灯效更新被饿死 —— 用户看到的就是「本地模型
     生成时灯有延时」(2026-11-16)。挪到核心 0 后核心 1 再忙也不影响它。 */
  dev::autoReleaseBuiltinLed(CFG_LED_MANUAL_HOLD_MS);   // 手动点灯兜底：超时自动交还
  delay(5);
}

static void statusLedUpdate() {
  /* 状态灯（没人显式占用板载灯时才接管）：
       · ESP32-S3：RGB(WS2812)，彩色 —— 空闲按连接状态暗色常亮，
         干活时按任务类型呼吸（蓝=云端推理 / 紫=本地故事 / 青=同步 / 橙=训练）
       · WROOM-32E：单色 LED，保持原来那套「闪烁」——连上 2.5 秒一闪、
         没连上 0.4 秒一闪。单色灯只有亮/灭，常亮容易让人以为板子卡住了。 */
  static int lastLedState = -2;

  /* BOOT 连击反馈优先：盖过一切状态色，让用户按的时候看得见"按到第几下了"。
     90ms 半周期 ≈ 5.5Hz 闪 —— 够醒目，又不至于刺眼。 */
  if (millis() < g_bootFlashUntil) {
    bool on = ((millis() / 90) & 1) != 0;
#if CFG_SOC_S3
    if (g_bootFlashKind == 2) dev::ledOnboard(on ? 255 : 0, on ? 255 : 0, on ? 255 : 0);   // 确认：白
    else                      dev::ledOnboard(0, 0, on ? 220 : 0);                          // 进度：蓝
#else
    digitalWrite(GPIO_BUILTIN_LED, on ? HIGH : LOW);
#endif
    lastLedState = -2;              // 闪完让状态灯下一拍重画，别沿用旧值
    return;
  }

  bool claimed = dev::claimed(GPIO_BUILTIN_LED);
  static bool claimedWarned = false;
  if (claimed && !claimedWarned) {
    claimedWarned = true;
    LOGI("GPIO%d 已被控制台/AI 占用，状态灯让位", GPIO_BUILTIN_LED);
  }
#if CFG_SOC_S3
  /* 亮度变了就强制重画一次：空闲态本来是「状态不变就不重画」，
     光拖亮度滑块的话画面不会更新，看起来像没反应。 */
  static int lastBri = -1;
  int bri = dev::ledBrightness();
  if (bri != lastBri) { lastBri = bri; lastLedState = -2; }
  if (!claimed) {
    int busy = dev::busyLed();
    if (busy) {
      /* 干活时的状态灯：按任务类型给不同颜色 + 呼吸动画，
         一眼就能看出板子在「云端推理 / 本地生成 / 拉模型 / 训练」。
         三角波 0→满→0 周期约 1.6 秒（40ms 一步 × 40 步）。 */
      static unsigned long ledTick = 0;
      static int phase = 0;
      if (millis() - ledTick > 40) {
        ledTick = millis();
        phase = (phase + 1) % 40;
      }
      int p = (phase < 20) ? phase : (40 - phase);      // 0..19
      int bright = 15 + p * 6;                            // 15..129（原来 25..234，调淡）
      int r = 0, g = 0, b = 0;
      switch (busy) {
        case 1: r =   0; g = 180; b = 255; break;   // 云端推理：青蓝
        case 2: r = 170; g =   0; b = 255; break;   // 本地故事生成：紫（与"已连接"的 cyan 区分）
        case 3: r =   0; g = 255; b = 200; break;   // 拉模型/上传：青
        case 4: r = 255; g = 120; b =   0; break;   // 训练中：橙
        default: r = 200; g = 200; b = 200; break;  // 未知：白
      }
      dev::ledOnboard(r * bright / 255, g * bright / 255, b * bright / 255);
      /* 注意：忙态值 1/2 与空闲态 1/2 数值相同，直接比较会漏日志
         （空闲「已连网」=1，忙「云端推理」也=1）。这里给忙态加 100 偏移，
         两种状态永不相撞。 */
      int tag = 100 + busy;
      if (tag != lastLedState) {
        lastLedState = tag;
        LOGI("状态灯：%s（呼吸）",
             busy == 1 ? "云端推理" : busy == 2 ? "本地生成" :
             busy == 3 ? "模型同步" : busy == 4 ? "训练中" : "忙");
      }
    } else {
      /* 空闲态三档（用户 2026-11-16 指定）：
           · 生成刚结束 5 秒内 → 红蓝交替闪（"写完了"一眼可见）
           · 热点模式（含 BOOT 键长按切过来）→ 红灯闪烁
           · 已连接 → 亮白灯；未连接 → 亮红灯
         注意：闪的两档必须每次 loop 都重画，不能只在状态跳变时画一次。 */
      unsigned long doneAt = web::lastGenDoneMs();
      unsigned long since  = doneAt ? (millis() - doneAt) : 0xFFFFFFFFUL;
      if (since < 5000) {
        /* 「生成结束」提示按主题走（用户 2026-11-16：红蓝交替夜里晃眼，
           做成可切换主题）：
             0 标准 = 红蓝交替闪 5 秒
             1 柔和 = 蓝灯慢闪 3 次（默认）
             2 安静 = 不闪，直接回「已连接」色 */
        int th = dev::ledTheme();
        constexpr int SL = 200;                         // 与空闲状态色同档，避免刺眼
        if (th == 1) {                                  // 柔和：cyan 慢闪
          bool on = ((millis() % 800) < 400);
          dev::ledOnboard(0, on ? SL : 0, on ? SL : 0);
        } else if (th == 2) {                           // 安静：不闪
          dev::ledOnboard(0, SL, SL);
        } else {                                        // 标准：红/cyan 交替
          bool red = ((millis() / 250) & 1) == 0;
          dev::ledOnboard(red ? SL : 0, red ? 0 : SL, red ? 0 : SL);
        }
        if (lastLedState != -100) { lastLedState = -100; LOGI("状态灯：生成结束（主题 %d）", th); }
      } else {
        /* 「已连接」判的是**设备连接**（有没有网页/客户端连着设备），不是 WiFi
           连没连路由器 —— 用户 2026-11-16 指出：设备连上路由器是常态，光看灯
           分不出"有没有人在用"。3 = 待机（网络正常但没人连）。 */
        int st = (web::clientCount() > 0) ? 1
                 : (WiFi.status() == WL_CONNECTED) ? 3
                 : (WiFi.getMode() == WIFI_AP ? 2 : 0);
        /* 满饱和的 255 夜里刺眼，状态色统一取 200 档，再乘上面的全局亮度 */
        constexpr int SL = 200;
        if (st == 2) {
          bool on = ((millis() / 400) & 1) == 0;
          dev::ledOnboard(on ? SL : 0, 0, 0);
          if (lastLedState != 2) { lastLedState = 2; LOGI("状态灯：热点模式（红灯闪烁）"); }
        } else if (st == 1) {
          if (lastLedState != 1) { lastLedState = 1; dev::ledOnboard(0, SL, SL); LOGI("状态灯：已连接（cyan·有客户端）"); }
        } else if (st == 3) {
          /* 待机：网络正常但没人连 —— 暗 cyan 慢呼吸，一眼区分"活着"和"有人在用" */
          int ph = (millis() / 60) % 40;
          int b = 25 + ((ph < 20) ? ph : (40 - ph)) * 3;      // 25..82
          dev::ledOnboard(0, b, b);
          if (lastLedState != 3) { lastLedState = 3; LOGI("状态灯：待机（暗 cyan 呼吸·无客户端）"); }
        } else {
          if (lastLedState != 0) { lastLedState = 0; dev::ledOnboard(SL, 0, 0); LOGI("状态灯：未连接（红灯）"); }
        }
      }
    }
  } else {
    lastLedState = -2;        // 交还控制权后，下次重新按状态点亮
  }
#else
  /* WROOM-32E：单色 LED，只有亮/灭 —— 没法用颜色区分状态，于是改用
     「闪烁节奏」当语言（用户 2026-11-16 要求"给 32E 的灯也添加点动作"）：
       已连接     慢闪 2.5s 一下（活着，别管我）
       未连接     快闪 0.4s
       热点模式   急促闪 0.2s（和"没连上"区分开）
       干活中     心跳双闪（短-短-停，0.1/0.1/0.1/0.7s）
       刚干完     连闪 3 下（0.15s 亮灭 ×3，对应 S3 的"生成结束"提示）
     全部都是每次 loop 重画，节奏靠 millis 取模算，不占状态。 */
  lastLedState = -2;
  if (!claimed) {
    int busy = dev::busyLed();
    unsigned long doneAt = web::lastGenDoneMs();
    unsigned long since  = doneAt ? (millis() - doneAt) : 0xFFFFFFFFUL;
    /* 与 S3 一致：1=有客户端连着设备（在用）3=待机（网络在但没人连）2=热点 0=没网 */
    int st = (web::clientCount() > 0) ? 1
             : (WiFi.status() == WL_CONNECTED) ? 3
             : (WiFi.getMode() == WIFI_AP ? 2 : 0);
    bool on;
    if (since < 3000) {                       // 刚干完：连闪 3 下
      unsigned long t = millis() - doneAt;
      on = (t % 300) < 150 && (t / 300) < 6;
    } else if (busy) {                        // 干活中：心跳双闪
      unsigned long t = millis() % 1000;
      on = (t < 100) || (t >= 200 && t < 300);
    } else if (st == 1) {                     // 有客户端在用：常亮
      on = true;
    } else if (st == 3) {                     // 待机：慢闪（原来的"已连接"节奏）
      static unsigned long ledT0 = 0;
      static bool phase = false;
      if (millis() - ledT0 > 2500) { ledT0 = millis(); phase = !phase; }
      on = phase;
    } else if (st == 2) {                     // 热点：急促闪
      on = ((millis() / 200) & 1) != 0;
    } else {                                  // 没网：快闪
      on = ((millis() / 400) & 1) != 0;
    }
    digitalWrite(GPIO_BUILTIN_LED, on ? HIGH : LOW);
  }
#endif
}

/* 状态灯任务：钉核心 0、优先级 1（最低）—— 核心 0 是网络栈的地盘，
   它忙时这个任务自然让路，但绝不会被核心 1 的推理任务饿住。
   40ms 一拍 = 25Hz，呼吸和闪烁都够顺。 */
static void statusLedTask(void*) {
  for (;;) {
    statusLedUpdate();
    vTaskDelay(pdMS_TO_TICKS(40));
  }
}
