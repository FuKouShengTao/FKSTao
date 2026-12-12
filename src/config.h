/**
 * config.h — 全局常量 / 引脚定义 / 默认参数
 * 目标板：ESP32-WROOM-32E（4MB Flash，无 PSRAM，经典双核 Xtensa）；
 *         S3（N16R8）走下面的 CFG_SOC_S3 分支。12.6 起本文件注释全部
 *         修复了历史乱码（这批中文曾被坏编码写坏，设备名「鑺欐」即由此来）。
 */
#pragma once

// ---------------- 应用元信息 ----------------
#ifndef CFG_APP_NAME
#define CFG_APP_NAME "ESP32-AI"
#endif
// 这台设备的名字：AI 自称、web 标题/品牌位都用它，改这里一处生效。
// 【12.6 修复】原来这里是坏编码的「鑺欐」，开机自我介绍全是乱码。
#ifndef CFG_DEVICE_NAME
#define CFG_DEVICE_NAME "芙桃"
#endif
#ifndef CFG_FW_VERSION
#define CFG_FW_VERSION "beta 13.0"
#endif

// ---------------- WiFi 默认（可用网页控制台覆盖，存 NVS） ----------------
#define WIFI_DEFAULT_SSID   ""            // 留空 => 首次运行开热点 ESP32-AI / 12345678
#define WIFI_DEFAULT_PASS   ""
#define AP_SSID             "ESP32-AI"
#define AP_PASS             "12345678"
#define AP_IP               "192.168.4.1"

// ---------------- Web / WS ----------------
#define WEB_PORT            80
#define WS_PATH             "/ws"
#define DEVICE_TOKEN_DEFAULT "esp32"      // OTA / 危险操作的简单口令，控制台里可改

// ---------------- 云端 AI 超时 ----------------
// 慢 API 友好：总等待放宽到 90 秒；但「连接后一直没首字节」或「开始收数据后
// 卡住」分别用两个短超时提前掐断，不会白等，也不会占死服务器。
#define CFG_CLOUD_TIMEOUT_MS   90000
#define CFG_CLOUD_IDLE_MS      25000     // 开始收到数据后，卡住 25 秒判失败
#define CFG_CLOUD_CONNECT_MS   15000
#define CFG_CLOUD_MAX_BODY     24576

// ---------------- WiFi 连接重试 ----------------
// 开机轮询：遍历所有已保存的 WiFi，每个等 CFG_WIFI_ROUND_MS；
// 重复 CFG_WIFI_ROUNDS 轮；全失败才降级热点。
// 总最长等待 ≈ ROUNDS × 条目数 × ROUND_MS
#define CFG_WIFI_ROUNDS        2
#define CFG_WIFI_ROUND_MS      10000
#define CFG_WIFI_MAX_SAVED     8

// ---------------- mDNS ----------------
// 局域网固定访问地址：手机/电脑连同一个 WiFi（或设备热点）后直接用
// http://<主机名>.local/，不用记 IP。
// 注意：Windows 需 Win10 1803+（原生 mDNS），macOS/iOS 原生支持，Android 视浏览器而定。
/* CFG_MDNS_HOST 已改为按 SoC 分支定义（见下方 SoC 选择段），避免两台板共用一个
   fkstao.local 互相抢占。 */

// ---------------- AI 参数 ----------------
// 无 PSRAM 的 WROOM-32E 上，模型要整块读进 DRAM 才能推理；实测开机后
// 最大可分配连续块约 90–120KB。上限写 1MB 是自欺（真上传 1MB 必然分配失败），
// 256KB 是「训练脚本能产出、板子能加载」的真实边界。
#define AI_MAX_MODEL_BYTES  (256 * 1024)
#define AI_DEFAULT_MODEL    "/models/default.ain"
#define AI_MAX_REPLY        512
#define AI_HISTORY_TURNS    6

// ---------------- SoC 选择 ----------------
// platformio.ini 里 env:esp32s3 会 -D CFG_SOC_S3=1，其余（WROOM-32E）不动。
// 引脚表、ADC 通道、外设能力必须按 SoC 分开写：两者的「保留脚」几乎不重叠；
// 照抄会直接驱动到 SPI Flash 或 PSRAM 上（S3 上 GPIO26/27 就是 flash 脚）。
#ifndef CFG_SOC_S3
#define CFG_SOC_S3 0
#endif
#define CFG_SOC_ESP32 (!CFG_SOC_S3)

// 板名/规格：状态页、串口横幅、AI 自我介绍都用这里，换板只改一处
#if CFG_SOC_S3
#define CFG_BOARD_NAME "ESP32-S3 N16R8"
#define CFG_MDNS_HOST "fkstaos3"
#define CFG_BOARD_SPEC "16MB Flash / 8MB PSRAM"
#else
#define CFG_BOARD_NAME "ESP32-WROOM-32E"
#define CFG_MDNS_HOST "fkstao32e"
#define CFG_BOARD_SPEC "4MB Flash / no PSRAM"
#endif

// ---------------- GPIO 控制台白名单 ----------------
#if CFG_SOC_S3
// ESP32-S3 保留脚（照抄 ESP32 的表会把灯带驱动到 flash 上）：
//   26-32  = SPI0/1 flash（固件就住这里，动它必挂）
//   33-37  = N16R8 的 8 位 OPI PSRAM 数据/时钟线
//   19/20  = 原生 USB D-/D+
//   43/44  = UART0 TX/RX（串口 REPL 走这里）
//   0 / 3 / 45 / 46 = 启动 strap / JTAG
//   22-25  = S3 上不存在
// ADC1 = GPIO1-10（与 WiFi 共存）；ADC2 = GPIO11-20（被射频占用）
static const int GPIO_SAFE_OUTPUT[]  = {1, 2, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18,
                                        21, 38, 39, 40, 41, 42, 47, 48};
static const int GPIO_INPUT_ONLY[]   = {-1};          // S3 没有纯输入脚
static const int GPIO_DAC[]          = {-1};          // S3 没有 DAC（ESP32 的 25/26 是 DAC）
static const int GPIO_BUILTIN_LED    = 48;            // DevKitC-1 板载 WS2812 在 GPIO48（部分批次 38）
#define CFG_LED_WS2812 1                              // 板载灯是一颗 WS2812（要 800kHz 时序，digitalWrite 无效）
// 板上另外几颗「普通 LED」接在哪些脚 —— 用 tools/led_sweep.py 扫出来再填。
// -1 = 还没确认；填了之后开机自检会逐个闪一下，设备页也能单独开关。
static const int CFG_USER_LED_PINS[] = {-1};
static const int CFG_USER_LED_COUNT  = (int)(sizeof(CFG_USER_LED_PINS) / sizeof(CFG_USER_LED_PINS[0]));
static const int GPIO_MAX            = 48;            // S3 编号到 48（中间 22-25 空洞）
#define CFG_ADC_TEMP_CH   ADC1_CHANNEL_3              // GPIO4
#define CFG_ADC_LIGHT_CH  ADC1_CHANNEL_4              // GPIO5
#define CFG_ADC_TEMP_PIN  4
#define CFG_ADC_LIGHT_PIN 5

// ---- 故事机滑动窗口 KV cache（beta 11.0）----------------------------------
// 以前"一次能写多长"被模型头的 seq_len 卡死（llm_story.cpp 的 pos < seq_len）。
// 现在 KV cache 按环形复用：开头 CFG_LLM_KV_SINK 个 token 永久占位（attention
// sink，StreamingLLM 的结论是丢掉它长上下文质量会崩），其余窗口随位置滚动，
// 于是可以一路写到 seq_len + CFG_LLM_KV_EXTRA。代价：超出窗口的最早内容会被遗忘。
#define CFG_LLM_KV_SINK  4
#define CFG_LLM_KV_EXTRA 1536
#define CFG_LLM_STORY 1      // S3：本地故事机（llm/ 推理引擎 + "model" 分区 + PSRAM）
#else
// WROOM-32E: 6-11 = SPI Flash；16/17 = UART0，绝对不能动
static const int GPIO_SAFE_OUTPUT[]  = {2, 4, 5, 12, 13, 14, 15, 18, 19, 21, 22, 23, 25, 26, 27, 32, 33};
static const int GPIO_INPUT_ONLY[]   = {34, 35, 36, 39};
static const int GPIO_DAC[]          = {25, 26};
static const int GPIO_BUILTIN_LED    = 2;
#define CFG_LED_WS2812 0                              // WROOM-32E 开发板是普通 LED，digitalWrite 就够
static const int CFG_USER_LED_PINS[] = {-1};          // 普通 LED 引脚（扫出来再填）
static const int CFG_USER_LED_COUNT  = (int)(sizeof(CFG_USER_LED_PINS) / sizeof(CFG_USER_LED_PINS[0]));
static const int GPIO_MAX            = 39;
#define CFG_ADC_TEMP_CH   ADC1_CHANNEL_1              // GPIO37
#define CFG_ADC_LIGHT_CH  ADC1_CHANNEL_0              // GPIO36
#define CFG_ADC_TEMP_PIN  37
#define CFG_ADC_LIGHT_PIN 36
#define CFG_LLM_STORY 0      // 32E：无 PSRAM 无 model 分区，本地故事机不可用
#endif

/* 手动点过板载灯后，多久自动交还给状态灯（毫秒）。0 = 不自动交还。
   必须放在 SoC 分支**外面**：main.cpp 两个平台都会引用它
   （踩过：放 S3 分支里 → 32E 编译报 not declared in this scope）。
   30 秒：够看清自己点了什么，又不至于"点完就再也回不去"。 */
#define CFG_LED_MANUAL_HOLD_MS 30000

/* BOOT 键连按切热点（2026-11-16 由「长按 5 秒」改成连按）。
   CLICK_COUNT       ：按几下触发
   CLICK_WINDOW_MS   ：两下之间的最大间隔，超时计数清零
   CLICK_FEEDBACK_FROM：从第几下开始给灯效提示（默认第 3 下起） */
#define CFG_BOOT_CLICK_COUNT        5
#define CFG_BOOT_CLICK_WINDOW_MS    1500
#define CFG_BOOT_CLICK_FEEDBACK_FROM 3
#define CFG_BOOT_DEBOUNCE_MS        30

// ---------------- 任务优先级 / 栈 ----------------
#define PRIO_WEB            18
#define PRIO_AI             5
#define PRIO_SENSOR         10
#define STACK_WEB           8192
#define STACK_AI            12288
#define STACK_MAIN          8192

// ---------------- NVS 命名空间 ----------------
#define NVS_NAMESPACE       "aiconsole"
