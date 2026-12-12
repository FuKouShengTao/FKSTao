/**
 * ota.h — NVS 配置持久化 + 延迟重启调度 + OTA 辅助
 */
#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>

namespace ota {

bool  loadConfig();                       // 开机读 NVS 到全局
void  saveConfig(JsonDocument& d);        // 从 WS 报文取 ssid/pass/token/led/autoexec 写 NVS
void  clearWifi();                        // 清空已存 WiFi，重启后回热点
void  saveCloudConfig(JsonDocument& d);   // 云 AI：base/key/model/enabled 写 NVS
bool  autoExecEnabled();                  // AI 是否可直接驱动硬件（默认 true）
void  scheduleReboot(unsigned long delayMs);
void  runPendingReboot();                 // loop 里调用

String wifiSsid();
String wifiPass();
String deviceToken();
int    ledPin();
bool   staFallbackAp();

/* ---- 多套 WiFi：开机依次轮询尝试 ---- */
int    wifiCount();                       // 已保存的条数
String wifiSsidAt(int i);
String wifiPassAt(int i);
String wifiListJson();                    // [{"s":"ssid","hasP":true},...] 不含密码
bool   wifiAdd(const String& ssid, const String& pass);   // 同名覆盖
bool   wifiDel(int index);
bool   wifiClearAll();
bool   wifiPromote(const String& ssid);   // 把该条移到列表首位（连接成功后调用）

String cloudBase();                       // 云 AI 接口地址（OpenAI 兼容）
String cloudKey();
String cloudModel();
bool   cloudEnabled();

/* ---- 静态 IP（可选）：配了就不用 DHCP，地址永久不变 ---- */
String staticIp();                        // 空 = 用 DHCP
String staticGw();
String staticMask();
String staticDns();

/* ---- 云端 API 预设：多套 API 配置（前端增删，固件只存 JSON 串） ---- */
String cloudProviders();
bool   saveCloudProviders(const String& json);
// 新增/覆盖一条预设。key 传空则自动沿用当前生效的 Key。
bool   cloudProviderAdd(const String& name, const String& base,
                        const String& model, const String& key);

void  printPartitionInfo();
const char* runningSlot();               // "ota_0" / "ota_1" / "factory"

} // namespace ota
