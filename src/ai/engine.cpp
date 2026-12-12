/**
 * engine.cpp — 推理封装 + 规则兜底 + 槽位抽取 + 回复模板
 *
 * 板子只有 ~100KB 空闲堆，NN 只能是一张很小的 MLP。所以设计成：
 *   NN / 规则 负责「意图分类」（决定走哪个分支）
 *   确定性抽取负责「参数」（引脚号、亮度、角度、颜色）
 *   模板负责「组句」
 * 这样小模型只要分对意图，回复就永远自洽，不会一本正经胡说八道。
 */
#include "engine.h"
#include "../config.h"
#include "../banner.h"
#include "../logbus.h"
#include "../ota.h"
#include "../device/device.h"
#include <LittleFS.h>
#include <WiFi.h>
#include <math.h>
#include <driver/adc.h>

namespace ai {

Engine Ai;

/// 执行 chat() 决定的动作。这是「AI 真的能动手」的那一环：
/// 没有它，回复只是文本幻觉 —— 说「已置高 GPIO2」但 GPIO2 没被碰过。
/// 开关在 NVS（ota::autoExecEnabled），单一真相源。
String Engine::execAction(const String& action, const String& arg) {
  if (!action.length() || action == "sense") return "";
  if (!ota::autoExecEnabled()) return "(未执行：设置里 autoexec 已关闭)";

  // arg 常见形式 "pin,value"
  int comma = arg.indexOf(',');
  String a0 = comma < 0 ? arg : arg.substring(0, comma);
  String a1 = comma < 0 ? ""   : arg.substring(comma + 1);
  char buf[160];

  if (action == "gpio") {
    int p = a0.toInt(), v = a1.toInt();
    if (!dev::pinAllowed(p, true)) return "GPIO" + String(p) + " 是保留脚，已拒绝";
    dev::gpioWrite(p, v);
    snprintf(buf, sizeof(buf), "GPIO%d 实际置 %d", p, v);
    return String(buf);
  }
  if (action == "pwm") {
    int p = a0.toInt(), v = a1.toInt();
    if (!dev::pinAllowed(p, true)) return "GPIO" + String(p) + " 是保留脚，已拒绝";
    dev::pwmWrite(p, v);
    snprintf(buf, sizeof(buf), "GPIO%d PWM=%d", p, v);
    return String(buf);
  }
  if (action == "servo") {
    int p = a0.toInt(), deg = a1.toInt();
    dev::servoWrite(p, deg);
    snprintf(buf, sizeof(buf), "舵机 GPIO%d=%d°", p, deg);
    return String(buf);
  }
  if (action == "color") {
    dev::applyColor(arg);
    return "灯效 " + arg;
  }
  if (action == "scan") {
    return "I2C: " + dev::i2cScan();
  }
  if (action == "reboot") {
    ota::scheduleReboot(1500);
    return "1.5 秒后重启";
  }
  if (action == "log") return "日志已推送";
  return "未识别动作 " + action;
}

/* ---------------- 模型装载 ---------------- */
bool Engine::load(const String& path) {
  String err;
  if (!_model.loadFromPath(path, err)) {
    _model.clear();
    lastError = err;
    return false;
  }
  lastError = "";
  LOGI("NN 模型就绪：%u 维输入 / %u 类 / %lu B",
       (unsigned)_model.inDim(), (unsigned)_model.nClasses(),
       (unsigned long)_model.bytes());
  return true;
}

void Engine::unload() { _model.clear(); }

/* ---------------- 设备上下文采集 ---------------- */
void collectContext(Context& ctx) {
  ctx.uptimeMin = millis() / 60000.0f;
  ctx.heapKB    = ESP.getFreeHeap() / 1024.0f;
  ctx.rssi      = (WiFi.status() == WL_CONNECTED) ? (float)WiFi.RSSI() : -100.0f;
  // ADC1 才能和 WiFi 共存（ADC2 被射频占用）。通道映射按 SoC 走 config.h：
  // ESP32: GPIO36=ADC1_CH0 光敏 / GPIO37=ADC1_CH1 温度；
  // S3   : ADC1 只在 GPIO1-10，改用 GPIO5 光敏 / GPIO4 温度（S3 没有 GPIO37 的 ADC）。
  ctx.lux       = adc1_get_raw(CFG_ADC_LIGHT_CH) / 4095.0f * 800.0f;
  ctx.temp      = Engine::rawToTemp(adc1_get_raw(CFG_ADC_TEMP_CH));
  ctx.motion    = 0.0f;
  ctx.lightOn   = (dev::gpioStates().size() > (size_t)GPIO_BUILTIN_LED &&
                   dev::gpioStates()[GPIO_BUILTIN_LED] > 0) ? 1.0f : 0.0f;
  ctx.load      = 0.3f;   // 不做耗时空转测量，避免拖慢响应
}

/* ---------------- 规则兜底 ---------------- */
namespace {
struct Rule { const char* kws[8]; int id; const char* name; };

const Rule RULES[] = {
  {{"打开","开灯","点亮","启动","turn on", nullptr},            0, "light_on"},
  {{"关闭","关灯","熄灭","关掉","turn off", nullptr},            1, "light_off"},
  {{"亮度","调亮","调暗","bright","dim", nullptr},               2, "brightness"},
  {{"颜色","变色","rgb","color","红", "蓝"},                     3, "color"},
  {{"绿","黄","青","紫","白","magenta", nullptr},                  3, "color"},
  {{"温度","多少度","heat","temp","湿度","humid","冷", "热"},      4, "temperature"},
  {{"光照","光敏","lux","暗不暗","亮不亮", nullptr},              5, "light_level"},
  {{"状态","现在怎么样","report","status","内存", nullptr},       6, "status"},
  {{"读","电压","电平","input","volt", nullptr},                  7, "read_pin"},
  {{"置","输出","set","拉高","拉低", nullptr},                     8, "write_pin"},
  {{"重启","reboot","restart","reset", nullptr},                  9, "reboot"},
  {{"wifi","网络","信号","rss","ip", nullptr},                   10, "wifi"},
  {{"你好","hi","hello","嗨","在吗", nullptr},                    11, "greeting"},
  {{"帮助","help","能做什么","功能","怎么用", nullptr},           12, "help"},
  {{"几点","时间","多久","clock", nullptr},                      13, "time"},
  {{"舵机","servo","转到","角度", nullptr},                      14, "servo"},
  {{"扫描","scan","i2c","设备列表", nullptr},                    15, "scan"},
  {{"模型","model","训练","train","ain", nullptr},               16, "model"},
  {{"日志","log","记录", nullptr, nullptr, nullptr},             17, "log"},
  {{"你是谁","你叫什么","名字","芙桃","自我介绍", nullptr},        19, "identity"},
  {{"几岁","多大","笑话","喜欢","星期","几号"},                    20, "smalltalk"},
  {{"等于","计算","乘以","除以","加上","减去"},                    21, "calculate"},
};
const int NRULES = sizeof(RULES) / sizeof(RULES[0]);
} // namespace

IntentResult Engine::ruleFallback(const String& tRaw) {
  IntentResult r;
  String t = tRaw; t.toLowerCase();
  float best = 0; int bestId = -1; const char* bestName = "unknown";

  for (int i = 0; i < NRULES; i++) {
    float s = 0;
    for (int k = 0; k < 8; k++) {
      const char* w = RULES[i].kws[k];
      if (!w || !w[0]) continue;
      int idx = t.indexOf(w);
      if (idx >= 0) s += 1.0f / (1.0f + idx * 0.01f);   // 越靠前权重越高
    }
    if (s > best) { best = s; bestId = RULES[i].id; bestName = RULES[i].name; }
  }
  r.id   = bestId;
  r.name = bestName;
  r.conf = best > 0 ? clamp01(0.35f + best * 0.25f) : 0.0f;
  r.fromModel = false;
  return r;
}

/* ---------------- 分类 ---------------- */
IntentResult Engine::classify(const String& text) {
  IntentResult fb = ruleFallback(text);      // 独立的第二意见，后面要交叉验证

  if (_model.valid() && _model.inDim() == FEAT_DIM) {
    std::vector<float> feats, logits;
    encode(text, _ctx, feats);
    if (_model.forward(feats, logits)) {
      int   k  = _model.argmax(logits);
      // softmax 置信度
      float m = logits[0], sum = 0;
      for (size_t i = 1; i < logits.size(); i++) if (logits[i] > m) m = logits[i];
      for (size_t i = 0; i < logits.size(); i++) sum += expf(logits[i] - m);
      float conf = sum > 0 ? expf(logits[k] - m) / sum : 0.0f;

      IntentResult r;
      r.id = k;
      r.name = _model.className(k).length() ? _model.className(k) : String("cls") + k;
      r.conf = conf;
      r.fromModel = true;
      r.probs = logits;

      if (r.conf < 0.22f) {                    // 模型没把握 → 规则接管
        fb.conf *= 0.85f;
        return fb;
      }
      /* 安全判定：模型输出会直接驱动硬件，而小模型的典型失效模式是
         「自信地错」——实测留出集错例的置信度能到 1.0（它记住了词面而非模式）。
         规则引擎的关键词证据是独立信号：意图名一致就放行；
         分歧就压低置信度，让上层把动作交回给人确认，而不是拨错引脚。
         注意比较的是意图「名字」而不是 id：训练数据的类别顺序与 RULES[] 的
         id 空间是两套东西，比 id 会得出无结论的结果。 */
      if (fb.conf >= 0.45f && fb.id >= 0 && r.name != fb.name) {
        r.disagree = true;
        r.conf *= 0.35f;
      }
      r.ruleName = fb.name;            // 分歧提示要用，别在 chat() 里重算一遍
      return r;
    }
  }
  return fb;
}

/* ---------------- 槽位抽取 ---------------- */
static int extractInt(const String& t, int skipIdx, int& nextIdx) {
  int i = skipIdx;
  while (i < (int)t.length() && !isDigit(t[i])) i++;
  if (i >= (int)t.length()) { nextIdx = i; return -1; }
  int v = 0;
  while (i < (int)t.length() && isDigit(t[i])) { v = v * 10 + (t[i] - '0'); i++; }
  nextIdx = i;
  return v;
}

static int extractPin(const String& tl) {
  int i = tl.indexOf("gpio");
  if (i < 0) i = tl.indexOf("pin");
  if (i < 0) return -1;
  int j = i + 3, dummy;
  int v = extractInt(tl, j, dummy);
  return v;
}

static bool hasAny(const String& t, const char* const* kws, int n) {
  for (int i = 0; i < n; i++) if (kws[i] && t.indexOf(kws[i]) >= 0) return true;
  return false;
}

float Engine::rawToTemp(uint16_t raw) {
  if (raw == 0) return 0.0f;
  // GPIO37 上接 10k NTC + 10k 分压：R = 10000 * raw / (4095-raw)，Beta=3950
  float r = 10000.0f * raw / (4095.0f - raw + 1.0f);
  return 1.0f / ((logf(r / 10000.0f) / 3950.0f) + 1.0f / 298.15f) - 273.15f;
}

/* ADC1 通道映射（只有 ADC1 能和 WiFi 共存；ADC2 被射频占用不可用） */
static bool adc1ChannelFor(int p, adc1_channel_t& ch) {
#if CFG_SOC_S3
  // S3 的 ADC1 只落在 GPIO1-10：CH0=1 … CH9=10。其它脚没有 ADC。
  if (p >= 1 && p <= 10) { ch = (adc1_channel_t)(p - 1); return true; }
  return false;
#else
  switch (p) {
    case 36: ch = ADC1_CHANNEL_0; return true;
    case 37: ch = ADC1_CHANNEL_1; return true;
    case 38: ch = ADC1_CHANNEL_2; return true;
    case 39: ch = ADC1_CHANNEL_3; return true;
    case 32: ch = ADC1_CHANNEL_4; return true;
    case 33: ch = ADC1_CHANNEL_5; return true;
    case 34: ch = ADC1_CHANNEL_6; return true;
    case 35: ch = ADC1_CHANNEL_7; return true;
    default: return false;
  }
#endif
}

/// 该动作是否会改变硬件状态。只读意图（sense/log/scan）不在其列，
/// 分歧时对它们设门只会让用户看到莫名其妙的拒绝。
static bool actuating(const String& a) {
  return a == "gpio" || a == "pwm" || a == "servo" || a == "color" || a == "reboot";
}

/* ---------------- 组回复 ---------------- */
void Engine::chat(const String& text, String& reply, String& action, String& actionArg) {
  reply = ""; action = ""; actionArg = "";
  String t = text; t.toLowerCase();

  /* ---- 彩蛋 ---- */
  {
    String flat = t;
    flat.replace(" ", ""); flat.replace("\t", "");
    flat.replace("?", ""); flat.replace("？", ""); flat.replace("!", ""); flat.replace("！", "");

    // 1) are you ok —— 致敬小米路由器后台
    if (flat == "areyouok" || flat == "areuok" || flat == "areuokay" || t.indexOf("are you ok") >= 0) {
      String egg = "\n";
      for (int i = 0; i < EGG_BANNER_LINES; i++) { egg += EGG_BANNER[i]; egg += "\n"; }
      egg += "\nAre You OK?  —— 我很 OK，谢谢关心 :)\n";
      egg += "这句是雷军当年在小米路由器后台留下的名场面，\n";
      egg += "被我借来做开机画面和彩蛋了。\n";
      egg += String("—— ") + CFG_DEVICE_NAME + " · FKSTao " + CFG_FW_VERSION;
      reply = egg;
      action = "egg"; actionArg = "areyouok";
      return;
    }

    // 2) fkstao / 芙桃 logo（只在整句就是这个词时触发，避免抢了正常问答）
    if (flat == "fkstao" || flat == "logo" || flat == "fkstaologo" || flat == "fkstaelogo") {
      String egg = "\n";
      for (int i = 0; i < BANNER_LOGO_LINES; i++) { egg += BANNER_LOGO[i]; egg += "\n"; }
      egg += "\nFKSTao · " + String(CFG_DEVICE_NAME) + " · " + String(CFG_FW_VERSION) + "\n";
      egg += "本地意图 + 云端大模型 · 数据默认不出设备";
      reply = egg;
      action = "egg"; actionArg = "logo";
      return;
    }

    // 3) 爱心 / love / 喜欢你
    if (flat == "love" || flat == "ily" || t.indexOf("爱心") >= 0 || t.indexOf("喜欢你") >= 0) {
      String egg = "\n";
      for (int i = 0; i < EGG_HEART_LINES; i++) { egg += EGG_HEART[i]; egg += "\n"; }
      egg += "\n收到 ❤  我也很喜欢你呀。\n" + String(CFG_DEVICE_NAME) + " 会一直在这里陪你。";
      reply = egg;
      action = "egg"; actionArg = "love";
      return;
    }

    // 4) sudo / 提权梗
    if (flat == "sudo" || flat == "sudo rm -rf" || t.indexOf("sudo") >= 0) {
      reply = "\nsudo: 板子没有 root 权限，但你可以直接拔电源。\n"
              "（" CFG_BOARD_NAME " · " CFG_BOARD_SPEC " · 物理断电即最高权限）";
      action = "egg"; actionArg = "sudo";
      return;
    }

    // 5) 42 / 宇宙答案
    if (flat == "42" || t.indexOf("生命的意义") >= 0 || t.indexOf("宇宙的答案") >= 0) {
      reply = "\n答案是 42。\n——《银河系漫游指南》\n不过你问的问题得先说清楚 :)";
      action = "egg"; actionArg = "42";
      return;
    }
  }

  IntentResult r = classify(text);

  char buf[AI_MAX_REPLY];

  int dummy;
  int  num1 = extractInt(t, 0, dummy);
  int  pin  = extractPin(t);
  if (pin < 0 && num1 >= 0 && num1 <= 39 && (t.indexOf("gpio") >= 0 || t.indexOf("pin") >= 0))
    pin = num1;

  const char* ONK[]  = {"打开","开","点亮","on","turn on","启动","置高","拉高"};
  const char* OFFK[] = {"关闭","关","熄灭","off","turn off","停止","置低","拉低"};
  const char* RED[]  = {"红","red"};
  const char* GRN[]  = {"绿","green"};
  const char* BLU[]  = {"蓝","blue"};
  const char* YEL[]  = {"黄","yellow"};
  const char* CYA[]  = {"青","cyan"};
  const char* WHT[]  = {"白","white"};
  const char* MAG[]  = {"紫","magenta","purple"};

  /* 分发按意图「名字」而不是数字 id。
     数字 id 只在内置 20 类模型（tools/train.py 的 CLASSES 顺序）里与
     RULES[] 恰好同义；用户在「训练」页自定义类别顺序时，比 id 会把
     「亮度200」路由到完全不同的分支。名字才是两边的稳定契约。 */
  const String& I = r.name;

  if (I == "light_on") {
    int p = pin >= 0 ? pin : GPIO_BUILTIN_LED;
    action = "gpio"; actionArg = String(p) + ",1";
    snprintf(buf, sizeof(buf), "已置高 GPIO%d。", p); reply = buf;
  } else if (I == "light_off") {
    int p = pin >= 0 ? pin : GPIO_BUILTIN_LED;
    action = "gpio"; actionArg = String(p) + ",0";
    snprintf(buf, sizeof(buf), "已置低 GPIO%d。", p); reply = buf;
  } else if (I == "brightness") {
    int p = pin >= 0 ? pin : GPIO_BUILTIN_LED;
    int v = num1 >= 0 ? num1 : 128;
    if (hasAny(t, OFFK, 8)) v = 0;
    if (v > 255) v = 255;
    action = "pwm"; actionArg = String(p) + "," + String(v);
    snprintf(buf, sizeof(buf), "GPIO%d PWM 亮度 %d/255（约 %d%%）。", p, v, v * 100 / 255);
    reply = buf;
  } else if (I == "color") {
    const char* c = "white";
    if      (hasAny(t, RED, 2)) c = "red";
    else if (hasAny(t, GRN, 2)) c = "green";
    else if (hasAny(t, BLU, 2)) c = "blue";
    else if (hasAny(t, YEL, 2)) c = "yellow";
    else if (hasAny(t, CYA, 2)) c = "cyan";
    else if (hasAny(t, MAG, 3)) c = "magenta";
    else if (hasAny(t, WHT, 2)) c = "white";
    else if (hasAny(t, OFFK, 8)) c = "off";
    action = "color"; actionArg = c;
    snprintf(buf, sizeof(buf), "灯效切到 %s。", c); reply = buf;
  } else if (I == "temperature") {
    uint16_t raw = adc1_get_raw(CFG_ADC_TEMP_CH);     // ESP32 GPIO37 / S3 GPIO4
    float c = rawToTemp(raw);
    snprintf(buf, sizeof(buf),
             "GPIO%d 温度通道读数 raw=%u → 约 %.1f°C（10k NTC 分压；没接线时是无意义空读）。",
             CFG_ADC_TEMP_PIN, (unsigned)raw, c);
    reply = buf; action = "sense"; actionArg = "temp";
  } else if (I == "light_level") {
    int raw = adc1_get_raw(CFG_ADC_LIGHT_CH);         // ESP32 GPIO36 / S3 GPIO5（ADC1，可与 WiFi 共存）
    snprintf(buf, sizeof(buf),
             "GPIO%d 模拟读数 %d/4095 ≈ %.2fV，折算光照约 %.0f lux（需接光敏分压）。",
             CFG_ADC_LIGHT_PIN, raw, raw * 3.3f / 4095.0f, raw * 0.2f);
    reply = buf; action = "sense"; actionArg = "adc36";
  } else if (I == "status") {
    snprintf(buf, sizeof(buf),
             "运行 %.1f 分钟，空闲堆 %luKB，WiFi %s（RSSI %d），模型 %s，本次置信 %.0f%%。",
             _ctx.uptimeMin, (unsigned long)(ESP.getFreeHeap() / 1024),
             WiFi.status() == WL_CONNECTED ? WiFi.SSID().c_str() : "AP/未连",
             (int)WiFi.RSSI(),
             _model.valid() ? _model.name().c_str() : "规则引擎",
             r.conf * 100);
    reply = String("状态：") + buf; action = "sense"; actionArg = "all";
  } else if (I == "read_pin") {
    int p = pin >= 0 ? pin : CFG_ADC_LIGHT_PIN;
    adc1_channel_t ch;
    if (adc1ChannelFor(p, ch)) {
      int raw = adc1_get_raw(ch);
      snprintf(buf, sizeof(buf), "GPIO%d：模拟 %d/4095 ≈ %.2fV。",
               p, raw, raw * 3.3f / 4095.0f);
    } else {
      int v = dev::gpioRead(p);
      snprintf(buf, sizeof(buf), "GPIO%d 数字电平=%d。", p, v);
    }
    reply = buf; action = "sense"; actionArg = String("read:") + p;
  } else if (I == "write_pin") {
    int p = pin >= 0 ? pin : GPIO_BUILTIN_LED;
    int v = hasAny(t, OFFK, 8) ? 0 : 1;
    action = "gpio"; actionArg = String(p) + "," + String(v);
    snprintf(buf, sizeof(buf), "GPIO%d 置 %d。", p, v); reply = buf;
  } else if (I == "reboot") {
    reply = "收到，1.5 秒后重启，网页会自动重连。"; action = "reboot";
  } else if (I == "wifi") {
    if (WiFi.status() == WL_CONNECTED)
      snprintf(buf, sizeof(buf), "已连 %s，RSSI %d，IP %s，信道 %d，网关 %s。",
               WiFi.SSID().c_str(), (int)WiFi.RSSI(),
               WiFi.localIP().toString().c_str(), (int)WiFi.channel(),
               WiFi.gatewayIP().toString().c_str());
    else
      snprintf(buf, sizeof(buf), "STA 未连接，当前热点 http://%s（设置页可改 WiFi）。", AP_IP);
    reply = String("网络：") + buf; action = "sense"; actionArg = "wifi";
  } else if (I == "greeting") {
    reply = String("我是 ") + CFG_DEVICE_NAME + "，板载本地 AI，不联网也能应答。说「帮助」看能干什么。";
  } else if (I == "identity") {
    // 只陈述模型元数据里确实成立的事实（inDim/nClasses/bytes 都是真实字段，
    // 不编造能力）。隐层大小不报：PC 端 48、板载 32，此处拿不到可靠值。
    if (_model.valid())
      snprintf(buf, sizeof(buf),
               "我叫%s，就跑在你这块 " CFG_BOARD_NAME " 上。"
               "本地模型 %u 维输入 → %u 类意图，占 %lu 字节，推理不出网、文字不外发。"
               "想知道我能干什么，说「帮助」。",
               CFG_DEVICE_NAME, (unsigned)_model.inDim(),
               (unsigned)_model.nClasses(), (unsigned long)_model.bytes());
    else
      snprintf(buf, sizeof(buf),
               "我叫%s，跑在你这块 " CFG_BOARD_NAME " 上。"
               "现在没加载神经网络，用的是内置关键词规则引擎（%d 类意图）；"
               "上传 .ain 或在「训练」页板载训练就能切到本地模型。",
               CFG_DEVICE_NAME, NRULES);
    reply = buf;
  } else if (I == "smalltalk") {
    unsigned long s = millis() / 1000;
    if (t.indexOf("几岁") >= 0 || t.indexOf("多大") >= 0 || t.indexOf("年龄") >= 0 ||
        t.indexOf("出生") >= 0 || t.indexOf("多老") >= 0) {
      snprintf(buf, sizeof(buf), "我是块 ESP32 板子，没有生日。按上电时间算，我已经活了 %lu 分钟了。",
               (unsigned long)(s / 60));
      reply = buf;
    } else if (t.indexOf("笑话") >= 0 || t.indexOf("段子") >= 0 || t.indexOf("好笑") >= 0) {
      reply = "为什么程序员分不清万圣节和圣诞节？因为 Oct 31 == Dec 25。";
    } else if (t.indexOf("喜欢") >= 0 || t.indexOf("爱好") >= 0 || t.indexOf("兴趣") >= 0) {
      reply = "我喜欢帮你点亮灯、读传感器、在本地跑模型——全程数据不出设备。";
    } else if (t.indexOf("星期") >= 0 || t.indexOf("几号") >= 0 || t.indexOf("日期") >= 0) {
      reply = "我没有实时时钟（也没联网对时），报不了今天的日期。想知道我开了多久，说「几点了」。";
    } else if (t.indexOf("唱歌") >= 0 || t.indexOf("跳舞") >= 0 || t.indexOf("才艺") >= 0) {
      reply = "我不会唱歌跳舞，但会控制 GPIO、PWM、舵机、灯带，还能跑本地意图模型。说「帮助」看全列表。";
    } else {
      reply = "这个我还在学。说「帮助」看看我目前会什么吧。";
    }
  } else if (I == "calculate") {
    // 数学：识别 a <op> b，支持 + - * / × ÷ 及 加/减/乘/除（阿拉伯数字）
    int nums[4]; int nc = 0; int idx = 0;
    while (nc < 4) {
      int ni;
      int v = extractInt(t, idx, ni);
      if (v < 0) break;
      nums[nc++] = v;
      idx = ni;
    }
    char op = 0;
    if      (t.indexOf("乘") >= 0 || t.indexOf("*") >= 0 || t.indexOf("×") >= 0 || t.indexOf("x") >= 0) op = '*';
    else if (t.indexOf("除") >= 0 || t.indexOf("/") >= 0 || t.indexOf("÷") >= 0) op = '/';
    else if (t.indexOf("减") >= 0 || t.indexOf("-") >= 0) op = '-';
    else if (t.indexOf("加") >= 0 || t.indexOf("+") >= 0) op = '+';
    if (nc >= 2 && op) {
      int a = nums[0], b = nums[1];
      if (op == '/' && b == 0) {
        reply = "除数不能是 0。";
      } else if (op == '/') {
        snprintf(buf, sizeof(buf), "%d ÷ %d = %d", a, b, a / b); reply = buf;
      } else if (op == '*') {
        snprintf(buf, sizeof(buf), "%d × %d = %d", a, b, a * b); reply = buf;
      } else if (op == '-') {
        snprintf(buf, sizeof(buf), "%d - %d = %d", a, b, a - b); reply = buf;
      } else {
        snprintf(buf, sizeof(buf), "%d + %d = %d", a, b, a + b); reply = buf;
      }
    } else {
      reply = "没听懂要算什么，试试「3乘以5」「100除以4」「1加1」。";
    }
  } else if (I == "help") {
    reply = "指令样例：打开灯 / 关闭GPIO2 / GPIO13置高 / 亮度200 / 变红 / "
            "报状态 / 多少度 / 光照怎么样 / 读GPIO34 / 舵机90度 / "
            "扫描I2C / wifi / 重启 / 模型信息。"
            "参数类（引脚、亮度、角度）由固件正则提取，不依赖模型；"
            "想加新意图就去「训练」页喂句子，板载训完直接生效。";
  } else if (I == "time") {
    unsigned long s = millis() / 1000;
    snprintf(buf, sizeof(buf), "上电 %02lu:%02lu:%02lu。",
             (unsigned long)(s / 3600), (unsigned long)((s / 60) % 60), (unsigned long)(s % 60));
    reply = buf;
  } else if (I == "servo") {
    int p = pin >= 0 ? pin : 13;
    int a = num1 >= 0 ? num1 : 90;
    if (a > 180) a = a % 181;
    action = "servo"; actionArg = String(p) + "," + String(a);
    snprintf(buf, sizeof(buf), "舵机 GPIO%d 转到 %d°。", p, a); reply = buf;
  } else if (I == "scan") {
    action = "scan"; reply = "开始扫描 I2C 0x08–0x77，结果见日志与设备页。";
  } else if (I == "model") {
    if (_model.valid()) {
      snprintf(buf, sizeof(buf),
               "模型 %s：%u 层，输入 %u 维，%u 类，占 %luB，CRC=%08lx。",
               _model.name().c_str(), (unsigned)_model.nLayers(),
               (unsigned)_model.inDim(), (unsigned)_model.nClasses(),
               (unsigned long)_model.bytes(), (unsigned long)_model.crc32());
      reply = buf;
    } else {
      snprintf(buf, sizeof(buf), "当前没有 NN 模型，用的是内置关键词规则引擎（%d 类意图）。"
               "上传 .ain 或在「训练」页板载训练即可切换。", NRULES);
      reply = buf;
    }
  } else if (I == "log") {
    action = "log"; reply = "日志已通过 WebSocket 推给控制台，切「日志」页看。";
  } else {
    reply = "这个意图板载模型没学过（置信度低）。"
            "可以先说「帮助」看支持范围，或在训练页加一条样本重训。";
  }

  if (reply == "") reply = "（空回复，已按规则处理）";

  /* 交叉验证失败的兜底。小模型的典型失效是「自信地错」（留出集错例置信度可达 1.0），
     而这里的输出会直接驱动硬件 —— 说「已置高 GPIO13」却拨错脚比不回答更糟。
     所以只对「会改变硬件状态」的动作设门（actuating），只读意图不设门。 */
  if (r.disagree && actuating(action)) {
    lastBlockedAction = action.length() ? (action + " " + actionArg) : String();
    reply = "模型想「" + reply + "」，但规则引擎判断是另一种意图，"
            "为防拨错引脚我没有自动执行。"
            "确认无误可在「设备」页手动操作，或按建议重训一条样本。";
    action = ""; actionArg = "";
  } else {
    lastBlockedAction = "";
  }
  if (r.disagree) {
    char tag[96];
    snprintf(tag, sizeof(tag), " 〔模型 %s vs 规则 %s · 置信 %.0f%%〕",
             r.name.c_str(), r.ruleName.length() ? r.ruleName.c_str() : "?", r.conf * 100);
    reply += tag;
  } else if (r.conf < 0.55f) {
    char tag[72];
    snprintf(tag, sizeof(tag), " 〔意图 %s · 置信 %.0f%% · %s〕",
             r.name.c_str(), r.conf * 100, r.fromModel ? "NN" : "规则");
    reply += tag;
  }
}

} // namespace ai
