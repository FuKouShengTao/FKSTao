/**
 * device.h — 执行器 / 传感器 / I2C 扫描
 */
#pragma once
#include <Arduino.h>
#include <vector>

namespace dev {

extern String _color;
extern const int GPIO_LED_R;
extern const int GPIO_LED_G;
extern const int GPIO_LED_B;

bool  pinAllowed(int p, bool output);
void  gpioWrite(int p, int level);
void  pinInitOutput(int p, int level);   // 固件内部初始化，不标记「占用」
bool  claimed(int p);                     // 该脚是否被用户/AI 显式接管
int   gpioRead(int p);
void  pwmWrite(int p, int duty255);
void  servoWrite(int p, int degrees);
void  servoDetach();
String i2cScan();                       // 返回 "0x3c 0x68 " 形式
String stateJson();                     // 给控制台的状态快照
void  applyColor(const String& c);      // RGB 灯 / 板载 LED
String colorState();

/* 板载灯。S3 DevKitC-1 是一颗 WS2812（GRB 顺序、800kHz），digitalWrite 只会
   让它保持熄灭 —— 必须走 RMT 发 24 位波形。WROOM-32E 是普通 LED，直接电平。 */
void  ledOnboard(int r, int g, int b);
bool  ledOnboardIsRgb();
void  releaseBuiltinLed();   // 交还板载灯给「状态灯」（清掉 AI/控制台的占用标记）
void  markBuiltinLed(int on);  // 记录板载灯当前亮/灭（让 status/设备页如实反映）

/* 设备状态灯（板载 RGB）。主循环每 5ms 读一次，按状态决定颜色/动画：
     0 = 空闲 → 用连接状态色（暗青=已连网 / 暗蓝=热点 / 暗红=未连）
     1 = 云端推理中（蓝，呼吸）
     2 = 本地故事生成中（紫，呼吸）
     3 = 模型拉取/上传中（青，呼吸）
     4 = 训练中（橙，呼吸）
   由 web 工作线程/训练任务设置，主循环消费。 */
void  setBusyLed(int mode);
int   busyLed();

/* 板载 RGB 亮度（0–100%，默认 100）。是个乘在最终颜色上的百分比，
   所以对「选中颜色」「状态灯空闲色」「推理呼吸动画」全都生效。
   只在 S3（WS2812）上有效；32E 是单色 LED，只有亮/灭，此值无意义。 */
void  setLedBrightness(int pct);
int   ledBrightness();

/* 灯效主题（存 NVS，掉电保留）——只影响「生成刚结束」那 5 秒的表现：
     0 = 标准：红蓝交替闪 5 秒
     1 = 柔和：蓝灯慢闪 3 次（夜里不刺眼，默认）
     2 = 安静：不闪，直接回「已连接」色
   用户 2026-11-16 反馈红蓝交替夜里晃眼，所以默认取 1。 */
void  loadLedTheme();
void  setLedTheme(int t);
int   ledTheme();

/* 手动点灯后自动交还：超过 holdMs 没人再动它，就把控制权还给状态灯。
   返回 true 表示这一拍刚释放。兜住"点了灯就再也回不去状态灯"的坑。 */
bool  autoReleaseBuiltinLed(unsigned long holdMs);

struct PwmState { int pin; int duty; };
const std::vector<PwmState>& pwms();
const std::vector<int>& gpioStates();

} // namespace dev
