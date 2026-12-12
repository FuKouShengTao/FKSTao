#include "ota.h"
#include "config.h"
#include "logbus.h"
#include "web/web.h"
#include <Preferences.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <vector>

namespace ota {

/* 多套 WiFi 条目（从 NVS 的 wlist JSON 解析出来，常驻内存） */
struct WifiEntry { String ssid; String pass; };
static std::vector<WifiEntry> _wifiEntries;
static String _wlistRaw;

static void parseWifiList();

static Preferences prefs;
static String _ssid, _pass, _token = DEVICE_TOKEN_DEFAULT;
static int    _led = GPIO_BUILTIN_LED;
static bool   _fallbackAp = true;
static bool   _autoexec = true;
static String _cloudBase, _cloudKey, _cloudModel = "deepseek-chat";
static bool   _cloudEnabled = false;
static String _sip, _sgw, _smask, _sdns;      // 静态 IP（空 = DHCP）
static String _providers;                     // 云端 API 预设列表（JSON 数组）
static unsigned long _rebootAt = 0;
static bool _rebootArmed = false;

bool loadConfig() {
  // 只读模式（read_only=true）在命名空间尚不存在时必然返回 ESP_ERR_NVS_NOT_FOUND，
  // 全新板子/擦除后第一次开机就是这种情况。这里用读写模式打开：命名空间不存在会
  // 自动创建，读不到 key 时 getString 仍返回默认值，语义不变。
  if (!prefs.begin(NVS_NAMESPACE, false)) {
    LOGW("NVS 打不开，用默认配置");
    prefs.end();
    return false;
  }
  _ssid   = prefs.getString("ssid",  WIFI_DEFAULT_SSID);
  _pass   = prefs.getString("pass",  WIFI_DEFAULT_PASS);
  _token  = prefs.getString("token", DEVICE_TOKEN_DEFAULT);
  _led    = prefs.getInt("led",      GPIO_BUILTIN_LED);
  _fallbackAp = prefs.getBool("fallback", true);
  _autoexec   = prefs.getBool("autoexec", true);
  _cloudBase   = prefs.getString("cb", "");
  _cloudKey    = prefs.getString("ck", "");
  _cloudModel  = prefs.getString("cm", "deepseek-chat");
  _cloudEnabled = prefs.getBool("cen", false);
  _sip   = prefs.getString("sip", "");
  _sgw   = prefs.getString("sgw", "");
  _smask = prefs.getString("smask", "");
  _sdns  = prefs.getString("sdns", "");
  _providers = prefs.getString("cprov", "");
  _wlistRaw  = prefs.getString("wlist", "");
  prefs.end();

  // 兼容旧版单条 ssid/pass：列表为空时迁移成一条
  if (!_wlistRaw.length() && _ssid.length()) {
    JsonDocument d;
    JsonArray a = d.to<JsonArray>();
    JsonObject o = a.add<JsonObject>();
    o["s"] = _ssid;
    o["p"] = _pass;
    serializeJson(a, _wlistRaw);
    if (prefs.begin(NVS_NAMESPACE, false)) {
      prefs.putString("wlist", _wlistRaw);
      prefs.end();
    }
    LOGI("已把旧的单条 WiFi 迁移到多套列表");
  }
  parseWifiList();
  LOGI("NVS: ssid=%s token=%s led=%d fallbackAp=%d autoexec=%d",
       _ssid.length() ? _ssid.c_str() : "(空)", _token.c_str(), _led, _fallbackAp, _autoexec);
  return true;
}

bool autoExecEnabled() { return _autoexec; }

void saveConfig(JsonDocument& d) {
  if (!prefs.begin(NVS_NAMESPACE, false)) { LOGE("NVS 写打开失败"); return; }
  if (d["ssid"].is<const char*>())  { _ssid  = d["ssid"].as<String>();  prefs.putString("ssid",  _ssid); }
  if (d["pass"].is<const char*>())  { _pass  = d["pass"].as<String>();  prefs.putString("pass",  _pass); }
  if (d["ssid"].is<const char*>() || d["pass"].is<const char*>())
    LOGI("WiFi 配置已更新：ssid=%s 密码%u 字符",
         _ssid.length() ? _ssid.c_str() : "(空)", (unsigned)_pass.length());
  if (d["token"].is<const char*>()) {
    _token = d["token"].as<String>();
    prefs.putString("token", _token);
    web::setToken(_token);
  }
  if (d["led"].is<int>())  { _led = d["led"].as<int>(); prefs.putInt("led", _led); }
  if (d["fallback"].is<bool>()) { _fallbackAp = d["fallback"].as<bool>(); prefs.putBool("fallback", _fallbackAp); }
  if (d["autoexec"].is<bool>()) {
    _autoexec = d["autoexec"].as<bool>();
    prefs.putBool("autoexec", _autoexec);
    LOGW("AI 自动执行硬件动作 = %d", _autoexec);
  }
  // 静态 IP：传空字符串表示恢复 DHCP
  if (d["static_ip"].is<const char*>())   { _sip   = d["static_ip"].as<String>();   prefs.putString("sip", _sip);   }
  if (d["static_gw"].is<const char*>())   { _sgw   = d["static_gw"].as<String>();   prefs.putString("sgw", _sgw);   }
  if (d["static_mask"].is<const char*>()) { _smask = d["static_mask"].as<String>(); prefs.putString("smask", _smask); }
  if (d["static_dns"].is<const char*>())  { _sdns  = d["static_dns"].as<String>();  prefs.putString("sdns", _sdns);  }
  prefs.end();
  if (_sip.length())
    LOGI("静态 IP: %s mask=%s gw=%s dns=%s", _sip.c_str(), _smask.c_str(), _sgw.c_str(), _sdns.c_str());
}

void clearWifi() {
  if (!prefs.begin(NVS_NAMESPACE, false)) { LOGE("NVS 写打开失败"); return; }
  _ssid = "";
  _pass = "";
  prefs.remove("ssid");
  prefs.remove("pass");
  prefs.end();
  LOGW("已清除 WiFi 配置，重启后回热点");
}

void saveCloudConfig(JsonDocument& d) {
  if (!prefs.begin(NVS_NAMESPACE, false)) { LOGE("NVS 写打开失败"); return; }
  if (d["cloud_base"].is<const char*>())  { _cloudBase  = d["cloud_base"].as<String>();  prefs.putString("cb", _cloudBase); }
  if (d["cloud_key"].is<const char*>())   { _cloudKey   = d["cloud_key"].as<String>();   prefs.putString("ck", _cloudKey); }
  if (d["cloud_model"].is<const char*>()) { _cloudModel = d["cloud_model"].as<String>(); prefs.putString("cm", _cloudModel); }
  if (d["cloud_enabled"].is<bool>())      { _cloudEnabled = d["cloud_enabled"].as<bool>(); prefs.putBool("cen", _cloudEnabled); }
  prefs.end();
  LOGI("云 AI 配置：base=%s model=%s enabled=%d", _cloudBase.c_str(), _cloudModel.c_str(), _cloudEnabled);
}

void scheduleReboot(unsigned long delayMs) {
  _rebootAt = millis() + delayMs;
  _rebootArmed = true;
}

void runPendingReboot() {
  if (!_rebootArmed) return;
  if (millis() < _rebootAt) return;
  LOGW("执行重启");
  _rebootArmed = false;
  delay(50);
  ESP.restart();
}

String wifiSsid()      { return _ssid; }
String wifiPass()      { return _pass; }
String deviceToken()   { return _token; }
int    ledPin()        { return _led; }
bool   staFallbackAp() { return _fallbackAp; }

/* ---- 多套 WiFi ---- */
static void parseWifiList() {
  _wifiEntries.clear();
  if (!_wlistRaw.length()) return;
  JsonDocument d;
  if (deserializeJson(d, _wlistRaw)) {
    LOGW("wlist JSON 解析失败，按空列表处理");
    return;
  }
  for (JsonObject o : d.as<JsonArray>()) {
    WifiEntry e;
    e.ssid = String(o["s"] | "");
    e.pass = String(o["p"] | "");
    if (e.ssid.length()) _wifiEntries.push_back(e);
  }
  LOGI("已保存 %u 套 WiFi", (unsigned)_wifiEntries.size());
}

static bool flushWifiList() {
  JsonDocument d;
  JsonArray a = d.to<JsonArray>();
  for (auto& e : _wifiEntries) {
    JsonObject o = a.add<JsonObject>();
    o["s"] = e.ssid;
    o["p"] = e.pass;
  }
  serializeJson(a, _wlistRaw);
  if (!prefs.begin(NVS_NAMESPACE, false)) return false;
  prefs.putString("wlist", _wlistRaw);
  // 同步旧的单条字段，让老逻辑（cloud/其他读取点）仍能拿到第一条
  if (_wifiEntries.size()) {
    _ssid = _wifiEntries[0].ssid;
    _pass = _wifiEntries[0].pass;
    prefs.putString("ssid", _ssid);
    prefs.putString("pass", _pass);
  } else {
    _ssid = ""; _pass = "";
    prefs.remove("ssid"); prefs.remove("pass");
  }
  prefs.end();
  return true;
}

int wifiCount() { return (int)_wifiEntries.size(); }

String wifiSsidAt(int i) {
  if (i < 0 || i >= (int)_wifiEntries.size()) return "";
  return _wifiEntries[i].ssid;
}
String wifiPassAt(int i) {
  if (i < 0 || i >= (int)_wifiEntries.size()) return "";
  return _wifiEntries[i].pass;
}

// 列表（不含密码，只标记有没有）
String wifiListJson() {
  JsonDocument d;
  JsonArray a = d.to<JsonArray>();
  for (auto& e : _wifiEntries) {
    JsonObject o = a.add<JsonObject>();
    o["s"] = e.ssid;
    o["hasP"] = e.pass.length() > 0;
  }
  String s; serializeJson(a, s);
  return s;
}

bool wifiAdd(const String& ssid, const String& pass) {
  if (!ssid.length()) return false;
  if (_wifiEntries.size() >= 8) {
    LOGW("WiFi 列表已满（最多 8 条）");
    return false;
  }
  for (auto& e : _wifiEntries) {
    if (e.ssid == ssid) { e.pass = pass; return flushWifiList(); }   // 同名覆盖
  }
  _wifiEntries.push_back({ssid, pass});
  LOGI("新增 WiFi「%s」（共 %u 套）", ssid.c_str(), (unsigned)_wifiEntries.size());
  return flushWifiList();
}

bool wifiDel(int index) {
  if (index < 0 || index >= (int)_wifiEntries.size()) return false;
  LOGI("删除 WiFi「%s」", _wifiEntries[index].ssid.c_str());
  _wifiEntries.erase(_wifiEntries.begin() + index);
  return flushWifiList();
}

bool wifiClearAll() {
  _wifiEntries.clear();
  LOGW("已清空全部 WiFi 配置");
  return flushWifiList();
}

/* 把实际连上的那条移到列表首位：
   下次开机会第一个尝试它，同时让 wifiSsid() / 状态里的"首选"和
   "实际连接"保持一致，避免显示的名字对不上。 */
bool wifiPromote(const String& ssid) {
  if (!ssid.length()) return false;
  for (size_t i = 0; i < _wifiEntries.size(); i++) {
    if (_wifiEntries[i].ssid != ssid) continue;
    if (i == 0) return true;                  // 已经是首位，视为成功
    WifiEntry e = _wifiEntries[i];
    _wifiEntries.erase(_wifiEntries.begin() + i);
    _wifiEntries.insert(_wifiEntries.begin(), e);
    LOGI("「%s」已调到列表首位（下次优先连）", ssid.c_str());
    return flushWifiList();
  }
  return false;                                // 列表里没这条才算失败
}

String cloudBase()     { return _cloudBase; }
String cloudKey()      { return _cloudKey; }
String cloudModel()    { return _cloudModel; }
bool   cloudEnabled()  { return _cloudEnabled; }

String staticIp()      { return _sip; }
String staticGw()      { return _sgw; }
String staticMask()    { return _smask; }
String staticDns()     { return _sdns; }

/* ---- 云端 API 预设（多套 API 配置，前端增删，固件只存一个 JSON 串） ---- */
String cloudProviders() { return _providers; }

/* 新增/覆盖一条预设。
   key 传空 → 自动继承当前生效的 Key（这样「另存为预设」不会因为
   输入框被清空而丢掉 Key）。同名条目已存在时，若本次没给新 key，
   也保留原来那条的 key。 */
bool cloudProviderAdd(const String& name, const String& base,
                      const String& model, const String& keyIn) {
  if (!base.length()) return false;

  String key = keyIn;
  if (!key.length()) key = _cloudKey;          // 继承当前生效的 Key

  JsonDocument d;
  JsonArray a;
  if (_providers.length()) {
    if (deserializeJson(d, _providers)) d.clear();
  }
  a = d.is<JsonArray>() ? d.as<JsonArray>() : d.to<JsonArray>();

  bool found = false;
  for (JsonObject p : a) {
    if (String(p["n"] | "") == name) {
      p["b"] = base;
      p["m"] = model;
      if (key.length()) p["k"] = key;          // 没给新 key 就保留旧的
      found = true;
      break;
    }
  }
  if (!found) {
    if ((int)a.size() >= 12) {
      LOGW("API 预设已满（最多 12 条）");
      return false;
    }
    JsonObject p = a.add<JsonObject>();
    p["n"] = name;
    p["b"] = base;
    p["m"] = model;
    if (key.length()) p["k"] = key;
  }

  String out;
  serializeJson(d, out);
  bool ok = saveCloudProviders(out);
  if (ok) LOGI("API 预设「%s」已保存，Key %u 字符", name.c_str(), (unsigned)key.length());
  return ok;
}

bool saveCloudProviders(const String& json) {
  // NVS 单条字符串有上限（本工程 nvs 分区 16KB），留足余量
  if (json.length() > 3000) {
    LOGW("API 预设太长（%u 字节），拒绝保存", (unsigned)json.length());
    return false;
  }
  if (!prefs.begin(NVS_NAMESPACE, false)) { LOGE("NVS 写打开失败"); return false; }
  _providers = json;
  prefs.putString("cprov", _providers);
  prefs.end();
  LOGI("API 预设已保存（%u 字节）", (unsigned)json.length());
  return true;
}

const char* runningSlot() {
  const esp_partition_t* p = esp_ota_get_running_partition();
  return p ? p->label : "?";
}

void printPartitionInfo() {
  LOGI("运行分区: %s  flash=%luKB", runningSlot(), (unsigned long)ESP.getFlashChipSize() / 1024);
  esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_APP,
                                                   ESP_PARTITION_SUBTYPE_ANY, nullptr);
  for (; it != nullptr; it = esp_partition_next(it)) {
    const esp_partition_t* p = esp_partition_get(it);
    LOGI("  part %-8s off=0x%06x size=0x%06x", p->label, p->address, p->size);
  }
  esp_partition_iterator_release(it);
  const esp_partition_t* next = esp_ota_get_next_update_partition(nullptr);
  if (next) LOGI("  下次 OTA 目标: %s (0x%06x)", next->label, next->address);
}

} // namespace ota
