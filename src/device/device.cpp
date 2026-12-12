#include "device.h"
#include "../config.h"
#include "../logbus.h"
#include <Wire.h>
#include <ArduinoJson.h>
#include <Preferences.h>   // 灯效主题持久化（与 ota.cpp 同一个 NVS 命名空间）
#include <driver/gpio.h>   // gpio_set_direction / GPIO_MODE_INPUT_OUTPUT

namespace dev {

String _color = "off";
// RGB 模拟灯：ESP32 用 26/27/14；S3 上 26/27 是 SPI Flash 脚，换成 4/5/6（避开
// PSRAM 33-37、USB 19/20、UART0 43/44）。真接了灯带就改这三行。
#if CFG_SOC_S3
const int GPIO_LED_R = 4;
const int GPIO_LED_G = 5;
const int GPIO_LED_B = 6;
#else
const int GPIO_LED_R = 26;
const int GPIO_LED_G = 27;
const int GPIO_LED_B = 14;
#endif
static std::vector<PwmState> _pwms;
static std::vector<int>      _gpioState(GPIO_MAX + 1, -1);
static std::vector<uint8_t>  _gpioMode(GPIO_MAX + 1, 0);   // 0=未配置 1=数字输出 2=输入 3=LEDC(PWM/舵机)
static std::vector<uint8_t>  _claim(GPIO_MAX + 1, 0);      // 1=被用户/AI 显式占用（心跳灯让位）

/* 最近一次手动点板载灯的时刻（0=当前归状态灯管）。markBuiltinLed 里记、
   releaseBuiltinLed 里清，autoReleaseBuiltinLed 用它做超时自动交还。
   必须声明在 SoC 分支之前：两个分支的 mark/release 都要写它。 */
static volatile unsigned long _manualLedAt = 0;

/* 设备状态灯的「忙」标记。用 volatile int 而不是原子：只写一个 int，
   读取端（主循环）拿到的值要么旧要么新，都能安全点亮对应颜色。 */
static volatile int _busy = 0;

void setBusyLed(int mode) { _busy = mode; }
int  busyLed() { return _busy; }

/* 板载 RGB 亮度百分比（0–100）。乘在最终颜色上，所以对选中颜色、状态灯
   空闲色、推理呼吸动画都生效。存 volatile：主循环和 web 线程都会读。 */
/* 默认 60（不是 100）：满亮度的 WS2812 夜里很刺眼，用户 2026-11-16 要求
   "颜色都改淡一点"。想更亮在设备页拖「板载 RGB 亮度」滑块即可，会覆盖默认。 */
static volatile int _ledBri = 60;

void setLedBrightness(int pct) {
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  _ledBri = pct;
  LOGI("板载 RGB 亮度 -> %d%%", pct);
}
int ledBrightness() { return _ledBri; }

/* 灯效主题：0=标准(红蓝交替) 1=柔和(蓝灯慢闪) 2=安静。存 NVS 掉电保留。
   默认 1：用户反馈夜里红蓝交替太晃眼。 */
static volatile int _ledTheme = 1;
static Preferences* s_ledPrefs = nullptr;

static Preferences* ledPrefs() {
  if (!s_ledPrefs) s_ledPrefs = new Preferences();
  return s_ledPrefs;
}

void loadLedTheme() {
  Preferences* p = ledPrefs();
  int v = 1;
  if (p->begin(NVS_NAMESPACE, true)) {          // 只读打开
    v = p->getInt("led_theme", 1);
    p->end();
  } else {
    LOGW("灯效主题读取失败，用默认（柔和）");
  }
  if (v < 0 || v > 2) v = 1;
  _ledTheme = v;
  LOGI("灯效主题 = %d（%s）", v, v == 0 ? "标准·红蓝交替" : v == 1 ? "柔和·蓝灯慢闪" : "安静·不闪");
}

void setLedTheme(int t) {
  if (t < 0) t = 0;
  if (t > 2) t = 2;
  _ledTheme = t;
  Preferences* p = ledPrefs();
  if (p->begin(NVS_NAMESPACE, false)) { p->putInt("led_theme", t); p->end(); }
  LOGI("灯效主题 -> %d（%s）", t, t == 0 ? "标准·红蓝交替" : t == 1 ? "柔和·蓝灯慢闪" : "安静·不闪");
}

int ledTheme() { return _ledTheme; }

String colorState() { return _color; }

/* ---------------- 板载灯 ----------------
   S3 DevKitC-1 的板载灯是 WS2812（可编程 RGB），靠 800kHz 单线时序传 24 位：
     位 1 = 高 0.8us + 低 0.45us
     位 0 = 高 0.4us + 低 0.85us
     GRB 顺序，发完要保持低电平 >50us 复位
   digitalWrite(48, HIGH) 只会把数据线拉高，芯片收不到合法时序 ⇒ 灯不亮。
   所以这里用 RMT 硬件发波形（clk_div=2 → 40MHz，1 tick = 25ns）。 */
#if CFG_LED_WS2812
#include <driver/rmt.h>

static constexpr rmt_channel_t LED_RMT_CH = RMT_CHANNEL_0;
static bool _ledInited = false;
static SemaphoreHandle_t _ledMux = nullptr;   // 云端线程/主循环都可能点灯，串行化

static void ledInit() {
  if (_ledInited) return;
  rmt_config_t cfg = RMT_DEFAULT_CONFIG_TX((gpio_num_t)GPIO_BUILTIN_LED, LED_RMT_CH);
  cfg.clk_div = 2;             // 80MHz / 2 = 40MHz
  cfg.mem_block_num = 1;       // 64 个 item，够一颗灯（24 个）
  if (rmt_config(&cfg) != ESP_OK) { LOGE("WS2812 RMT 配置失败"); return; }
  if (rmt_driver_install(LED_RMT_CH, 0, 0) != ESP_OK) { LOGE("WS2812 RMT 安装失败"); return; }
  _ledMux = xSemaphoreCreateMutex();
  _ledInited = true;
  LOGI("板载 WS2812 就绪 (GPIO%d, RMT%d)", GPIO_BUILTIN_LED, (int)LED_RMT_CH);
}

void ledOnboard(int r, int g, int b) {
  if (r < 0) r = 0; if (r > 255) r = 255;
  if (g < 0) g = 0; if (g > 255) g = 255;
  if (b < 0) b = 0; if (b > 255) b = 255;
  /* 亮度是乘数，作用在**最终**颜色上 —— 所以「选颜色」「空闲状态色」
     「推理呼吸动画」都会被统一压暗/提亮，不用每处各改一遍。 */
  int bri = _ledBri;
  if (bri < 100) {
    r = r * bri / 100; g = g * bri / 100; b = b * bri / 100;
  }
  ledInit();
  if (!_ledInited) return;
  if (_ledMux && xSemaphoreTake(_ledMux, pdMS_TO_TICKS(60)) != pdTRUE) return;
  rmt_item32_t items[24];
  const uint8_t grb[3] = {(uint8_t)g, (uint8_t)r, (uint8_t)b};   // WS2812 是 GRB
  for (int i = 0; i < 24; i++) {
    const bool bit = (grb[i / 8] >> (7 - (i % 8))) & 1;
    items[i].level0    = 1;
    items[i].duration0 = bit ? 32 : 16;   // 0.80us / 0.40us
    items[i].level1    = 0;
    items[i].duration1 = bit ? 18 : 34;   // 0.45us / 0.85us
  }
  rmt_write_items(LED_RMT_CH, items, 24, true);   // 阻塞约 30us，之后自然保持低电平
  if (_ledMux) xSemaphoreGive(_ledMux);
}

bool ledOnboardIsRgb() { return true; }

void releaseBuiltinLed() {
  _claim[GPIO_BUILTIN_LED] = 0;      // 主循环的状态灯下一拍就会重新点亮
  _gpioState[GPIO_BUILTIN_LED] = -1; // 不再对外声称「这个脚有电平状态」
  _manualLedAt = 0;
  LOGI("板载灯交还给状态灯");
}

void markBuiltinLed(int on) {
  _claim[GPIO_BUILTIN_LED] = 1;      // 谁来点灯都算「显式接管」，状态灯让位
  _gpioMode[GPIO_BUILTIN_LED] = 1;
  _gpioState[GPIO_BUILTIN_LED] = on ? 1 : 0;
  _manualLedAt = millis();
}

#else   /* 普通 LED（WROOM-32E 的 GPIO2） */

void ledOnboard(int r, int g, int b) {
  int lum = r + g + b;
  digitalWrite(GPIO_BUILTIN_LED, lum > 60 ? HIGH : LOW);
}

bool ledOnboardIsRgb() { return false; }

void releaseBuiltinLed() {
  _claim[GPIO_BUILTIN_LED] = 0;
  _gpioState[GPIO_BUILTIN_LED] = -1;
  LOGI("板载灯交还给状态灯");
}

void markBuiltinLed(int on) {
  _claim[GPIO_BUILTIN_LED] = 1;
  _gpioMode[GPIO_BUILTIN_LED] = 1;
  _gpioState[GPIO_BUILTIN_LED] = on ? 1 : 0;
  _manualLedAt = millis();
}

#endif

/* ---- 自动交还（**放在 SoC 分支之外**，两个平台共用）----
   用途：语音/指令把板载灯点成某个颜色后会一直占着、状态灯不再接管；而
   「交还状态灯」按钮在设备页，很多人找不到，慢链路下命令还可能没送到 ——
   干脆超时自动还给状态灯（用户 2026-11-16 反馈"点了变红就没法控制了"）。
   踩过：只在 S3 分支实现 → 32E 链接期报 undefined reference。 */
bool autoReleaseBuiltinLed(unsigned long holdMs) {
  if (_claim[GPIO_BUILTIN_LED] && _manualLedAt &&
      (millis() - _manualLedAt > holdMs)) {
    LOGI("手动点灯已过 %lu 秒，自动交还状态灯", (unsigned long)(holdMs / 1000));
    releaseBuiltinLed();
    return true;
  }
  return false;
}

bool pinAllowed(int p, bool output) {
  if (p < 0 || p > GPIO_MAX) return false;
#if CFG_SOC_S3
  // S3：26-32 flash、33-37 OPI PSRAM、19/20 USB、43/44 UART0、22-25 不存在
  if (p >= 26 && p <= 32) return false;
  if (p >= 33 && p <= 37) return false;
  if (p == 19 || p == 20) return false;
  if (p == 43 || p == 44) return false;
  if (p >= 22 && p <= 25) return false;
  if (output) {
    /* GPIO0 = BOOT 键：长按 5 秒临时切热点，是设备连不上时唯一的救命入口。
       一旦被配成输出，输入通路被占、digitalRead 再也读不到按键电平，这个功能
       会被**静默废掉**（实测：按了完全没反应，还找不到原因）。所以直接拒绝，
       不给"允许但提示"留后路。 */
    if (p == 0) {
      LOGW("GPIO0 是 BOOT 键，拒绝配成输出（长按 5 秒切热点要用它）");
      return false;
    }
    if (p == 3 || p == 45 || p == 46)
      LOGW("GPIO%d 是启动/JTAG strap 脚，输出可能影响复位或调试", p);
  }
  return true;
#else
  // 6-11 = SPI Flash；16/17 = UART0 TX/RX；这些绝对不能动
  if (p >= 6 && p <= 11) return false;
  if (p == 16 || p == 17) return false;
  if (output) {
    // 34/35/36/39 只有输入能力
    if (p == 34 || p == 35 || p == 36 || p == 39) return false;
    // GPIO0 = BOOT 键（长按 5 秒切热点），配成输出会让按键静默失效 → 直接拒绝
    if (p == 0) {
      LOGW("GPIO0 是 BOOT 键，拒绝配成输出（长按 5 秒切热点要用它）");
      return false;
    }
    if (p == 2 || p == 5 || p == 12 || p == 15)
      LOGW("GPIO%d 是启动 strap 脚，输出可能影响复位行为", p);
  }
  return true;
#endif
}

/// 设成「输出且仍可回读」。
/// ESP32 上 pinMode(p, OUTPUT) 会清掉输入使能(IE)，之后 digitalRead 读的是
/// 没被更新的输入寄存器，恒为 0 —— 这才是「置高后回读=0」的真正原因
/// （不是重复 pinMode(INPUT)）。GPIO_MODE_INPUT_OUTPUT 同时开 OE 和 IE，
/// 输出照常驱动，输入通路把自身信号环回，回读才诚实。
static void setOutputReadable(int p, int level) {
  digitalWrite(p, level ? HIGH : LOW);
  pinMode(p, OUTPUT);
  gpio_set_direction((gpio_num_t)p, GPIO_MODE_INPUT_OUTPUT);
}

void gpioWrite(int p, int level) {
  if (!pinAllowed(p, true)) { LOGE("拒绝操作 GPIO%d（保留脚）", p); return; }
  if (p == GPIO_BUILTIN_LED && ledOnboardIsRgb()) {
    // 板载 WS2812：电平语义映射成「亮/灭」，波形走 RMT（digitalWrite 点不亮它）
    ledOnboard(level ? 200 : 0, level ? 200 : 0, level ? 200 : 0);
    _gpioMode[p] = 1;
    _claim[p] = 1;
    _gpioState[p] = level ? 1 : 0;
    LOGI("板载灯 GPIO%d <= %s", p, level ? "亮" : "灭");
    return;
  }
  setOutputReadable(p, level);
  _gpioMode[p] = 1;
  _claim[p] = 1;                  // 用户/AI 显式操作 → 该脚算「已占用」
  _gpioState[p] = level;
  LOGI("GPIO%d <= %d", p, level);
}

/// 固件内部用：配成输出并给初始电平，但不标记为「被占用」。
/// 开机把状态灯置低走这里，心跳呼吸仍要继续，回读也不能关掉输出。
void pinInitOutput(int p, int level) {
  if (p < 0 || p > 39) return;
  if (p == GPIO_BUILTIN_LED && ledOnboardIsRgb()) {
    ledOnboard(0, 0, 0);          // 上电先灭，亮不亮交给启动状态灯
    _gpioMode[p] = 1;
    _gpioState[p] = level ? 1 : 0;
    return;
  }
  setOutputReadable(p, level);
  _gpioMode[p] = 1;
}

int gpioRead(int p) {
  if (!pinAllowed(p, false)) { LOGE("GPIO%d 不可读", p); return -1; }
  // 输出脚走 INPUT_OUTPUT（见上），可以环回读；
  // 这里绝不 pinMode(INPUT)：那会关掉输出驱动，把刚写的值当场抹掉。
  if (_gpioMode[p] == 3) {
    // LEDC（PWM/舵机）脚上是波形不是电平，digitalRead 得到的是随机 0/1，
    // 拿它当「引脚状态」骗人。直接回报我们设定的占空比等效电平。
    return _gpioState[p] >= 0 ? _gpioState[p] : 0;
  }
  if (_gpioMode[p] == 0) { pinMode(p, INPUT); _gpioMode[p] = 2; }
  else if (_gpioMode[p] == 1) gpio_set_direction((gpio_num_t)p, GPIO_MODE_INPUT_OUTPUT);
  int v = digitalRead(p);
  _gpioState[p] = v;
  return v;
}

void pwmWrite(int p, int duty255) {
  if (!pinAllowed(p, true)) { LOGE("拒绝 PWM GPIO%d", p); return; }
  if (duty255 < 0) duty255 = 0; if (duty255 > 255) duty255 = 255;
  analogWrite(p, duty255);
  _gpioMode[p] = 3;                 // LEDC 驱动：回读走占空比语义，且不许改方向
  bool found = false;
  for (auto& s : _pwms) if (s.pin == p) { s.duty = duty255; found = true; }
  if (!found) _pwms.push_back({p, duty255});
  _claim[p] = 1;                    // PWM 占用该脚，心跳灯必须让位
  _gpioState[p] = duty255 > 127 ? 1 : 0;
  LOGI("PWM GPIO%d duty=%d/255", p, duty255);
}

/* 舵机：用 LEDC 直接出 50Hz / 0.5~2.4ms 脉宽，省掉第三方库
   兼容 arduino-esp32 2.0.x（ledcSetup/ledcAttachPin）与 3.x（ledcAttach）*/
static int _servoPin = -1;
#define SERVO_CHAN 6

static void servoAttach(int p) {
  if (_servoPin == p) return;
  if (_servoPin >= 0) {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
    ledcDetach(_servoPin);
#else
    ledcDetachPin(_servoPin);
#endif
  }
  _servoPin = p;
  pinMode(p, OUTPUT);
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcAttach((uint32_t)p, 50, 10);
#else
  ledcSetup(SERVO_CHAN, 50, 10);
  ledcAttachPin((gpio_num_t)p, SERVO_CHAN);
#endif
}

static void servoDuty(int d) {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcWrite(_servoPin, d);
#else
  ledcWrite(SERVO_CHAN, d);
#endif
}

void servoWrite(int p, int degrees) {
  if (degrees < 0) degrees = 0; if (degrees > 180) degrees = 180;
  if (!pinAllowed(p, true)) { LOGE("舵机 GPIO%d 非法", p); return; }
  if (_servoPin >= 0 && _servoPin != p) _gpioMode[_servoPin] = 0;  // 旧脚交还
  _claim[p] = 1;
  servoAttach(p);
  _gpioMode[p] = 3;                  // LEDC 波形，不做电平回读
  int us = 500 + degrees * 1900 / 180;
  servoDuty(us * 1024 / 20000);
  _gpioState[p] = degrees;           // 语义：舵机脚存角度而不是 0/1
  LOGI("舵机 GPIO%d -> %d° (%dus)", p, degrees, us);
}

void servoDetach() {
  if (_servoPin >= 0) {
    int old = _servoPin;
#if ESP_ARDUINO_VERSION_MAJOR >= 3
    ledcDetach(_servoPin);
#else
    ledcDetachPin(_servoPin);
#endif
    pinMode(_servoPin, INPUT); _servoPin = -1;
  }
}

void applyColor(const String& c) {
  _color = c;
  struct T { const char* n; int r, g, b; };
  static const T tbl[] = {
    {"off",0,0,0},{"white",255,255,255},{"red",255,0,0},{"green",0,255,0},
    {"blue",0,0,255},{"yellow",255,255,0},{"cyan",0,255,255},{"magenta",255,0,255}
  };
  const T* t = &tbl[0];
  for (auto& x : tbl) if (c.equalsIgnoreCase(x.n)) t = &x;
  // 板载 WS2812 直接给真颜色（S3 上这是唯一能看见的「灯」）
  if (ledOnboardIsRgb()) ledOnboard(t->r, t->g, t->b);
  // 外接 RGB 灯带（接在三个 PWM 脚上）照旧
  pwmWrite(GPIO_LED_R, t->r > 127 ? 255 : 0);
  pwmWrite(GPIO_LED_G, t->g > 127 ? 255 : 0);
  pwmWrite(GPIO_LED_B, t->b > 127 ? 255 : 0);
  LOGI("颜色 -> %s (r=%d g=%d b=%d)", t->n, t->r, t->g, t->b);
}

String i2cScan() {
  String out;
  int found = 0;
  Wire.begin(-1, -1, 400000);           // SDA=21 SCL=22（用默认；控制台可改）
  for (uint8_t a = 0x08; a <= 0x77; a++) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) {
      char b[10]; snprintf(b, sizeof(b), "0x%02x ", a);
      out += b; found++;
    }
    yield();
  }
  if (!found) out = "未发现设备";
  LOGI("I2C 扫描完成: %d 个设备 @SDA21/SCL22", found);
  return out;
}

const std::vector<PwmState>& pwms() { return _pwms; }
const std::vector<int>& gpioStates() { return _gpioState; }
bool claimed(int p) { return p >= 0 && p <= GPIO_MAX && _claim[p] != 0; }

String stateJson() {
  StaticJsonDocument<1024> d;
  JsonArray g = d["gpio"].to<JsonArray>();
  for (int p = 0; p <= GPIO_MAX; p++) if (_gpioState[p] >= 0) g.add(_gpioState[p]);
  d["color"] = _color;
  d["heap"]  = ESP.getFreeHeap();
  String s;
  serializeJson(d, s);
  return s;
}

} // namespace dev
