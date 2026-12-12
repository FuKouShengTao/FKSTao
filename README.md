<div align="center">

# 芙桃 · FKSTao

**ESP32 本地 AI 控制台：板子上跑自己的神经网络，不联网、不调外部 API**

[![Platform](https://img.shields.io/badge/Platform-ESP32-green?style=flat-square&logo=espressif)](https://www.espressif.com)
[![Framework](https://img.shields.io/badge/Framework-PlatformIO-blue?style=flat-square&logo=platformio)](https://platformio.org)
[![Board](https://img.shields.io/badge/Boards-S3%20N16R8%20%7C%20WROOM--32E-orange?style=flat-square)](#双板差异)
[![Version](https://img.shields.io/badge/Version-beta%2013.0-blueviolet?style=flat-square)](#更新日志)
[![License](https://img.shields.io/badge/License-GPL--3.0-lightgrey?style=flat-square)](LICENSE)
[![DSH](https://img.shields.io/badge/powered_by-dsh-4D6BFE?style=flat-square&logo=deepseek&logoColor=white)](https://github.com/deepseek-ai/deepseek-harness)

</div>

芙桃是一台能装进口袋的 AI 玩偶：ESP32 上跑自训练的小模型做**离线推理**，
配一个浏览器**网页控制台**（对话、模型管理、设备信息、教程、OTA），双板同步开发发版。

### 核心功能

- **本地推理** — 板载神经网络离线生成（PSRAM 驻留权重 + 推理钉核 1，不打扰 WiFi）。
- **云端兜底** — 可配云端模型（Host + API KEY），断网时回退本地规则。
- **网页控制台** — 对话页（实时计时/模型来源双色显示）、设备信息 31 行（温度/复位原因/PSRAM…）、模型上传启用、新手教程与更新日志。
- **OTA 全量升级** — `pack_ota.py` 打全量包，`flash_full_ota.ps1` 无线刷（S3 链路 17–20KB/s）。
- **双板同步** — S3 与 32E 永远同版本号，一次修改两台生效。
- **崩溃现场保留** — coredump 分区，Guru 后能抓完整回溯（addr2line 符号化）。

### 界面预览

<p align="center">
  <img src="docs/screenshots/fkstao-chat.png" width="49%" alt="对话页：本地故事模型回复 + 推理统计"/>
  <img src="docs/screenshots/fkstao-device.png" width="49%" alt="设备信息页：身份/网络/硬件/存储/AI"/>
</p>

### 双板差异

| | ESP32-S3 N16R8 | ESP32-WROOM-32E |
|---|---|---|
| Flash / PSRAM | 16MB / 8MB OPI | 4MB / 无 |
| **本地故事模型** | ✅ 有 model 分区（0x940000），模型经网页上传启用 | ❌ 无，只有本地规则 / 云端 |
| mDNS | `fkstaos3.local` | `fkstao32e.local` |
| LittleFS 偏移 | 0x610000（768KB） | 0x310000（896KB） |
| 实测温度 | ~36°C | ~54°C（老工艺属正常） |

### StoryLab — 本地故事模型 PC 调参台

在 PC（纯 CPU）上跑 1.5M 参数 PLE 故事模型，采样参数全滑块化，fp32 / int4 量化并排对照。
独立仓库：**[FuKouShengTao/StoryLab](https://github.com/FuKouShengTao/StoryLab)**（源码 + [Releases 编译包](https://github.com/FuKouShengTao/StoryLab/releases)），调好的参数同步回设备即用。

### 固件下载（Releases）

线刷卡（bootloader + partitions + firmware + littlefs + 烧录说明）见 **[Releases · beta-13.0](https://github.com/FuKouShengTao/FKSTao/releases/tag/beta-13.0)**：
- `FKSTao_beta-13.0_esp32s3_flash.zip` — S3 N16R8（✅ 本地故事模型）
- `FKSTao_beta-13.0_esp32dev_flash.zip` — 32E WROOM-32E（❌ 本地规则 / 云端）

```bash
# S3（N16R8）
python esptool.py --chip esp32s3 --port COMx --baud 921600 \
  write_flash 0x0 bootloader.bin 0x8000 partitions.bin 0x10000 firmware.bin 0x610000 littlefs.bin
```

首次无 WiFi 会开热点（ESP32-AI / 12345678 → http://192.168.4.1/），设备口令 `esp32`。

### 从源码构建

```powershell
pio run -e esp32s3          # 编译
pio run -e esp32s3 -t upload          # 线刷固件
pio run -e esp32s3 -t uploadfs        # 线刷网页文件系统
python tools/pack_ota.py -e esp32s3   # 打全量 OTA 包
```

### 更新日志

每版改动同步写在网页控制台教程区（`data/index.html` 的 tutorial-changelog），版本号见 `src/config.h` 的 `CFG_FW_VERSION`（次版本一位小数，10 进位）。

<details>
<summary><b>完整文档（历史版本说明 / 教程规则 / 排障经验）</b></summary>

# 芙桃 · ESP32-WROOM-32E 本地 AI + 网页控制台

板子上跑自己的神经网络（不联网、不调外部 API），外加一个浏览器控制台。
设备名 **芙桃**，名字定义在 `src/config.h` 的 `CFG_DEVICE_NAME`（改一处，
AI 自称、网页标题、品牌位、对话气泡署名全跟着变）。

硬件：ESP32-D0WD-V3 rev v3.1，**4MB flash / 320KB RAM / 无 PSRAM**，MAC `b0:cb:d8:e7:eb:84`。

---

## 1. 跑起来

```bash
pio run -t upload  --upload-port COM9     # 固件
pio run -t uploadfs --upload-port COM9    # 网页 + 默认模型 → LittleFS
pio device monitor -p COM9 -b 115200      # 看日志
```

开机后没有 WiFi 配置，板子自己开热点：

| | |
|---|---|
| SSID / 密码 | `ESP32-AI` / `12345678` |
| 控制台 | http://192.168.4.1/ |
| WebSocket | `ws://192.168.4.1/ws` |
| 设备口令 | `esp32`（设置页可改，存 NVS） |

连上自己家路由：控制台「设置」页填 SSID/密码，或串口敲 `#cfg 我的WiFi 密码`。

启动日志长这样（实测）：

```
LittleFS OK  used=76 / 960 KB
NN 模型就绪：264 维输入 / 20 类 / 14379 B
Web 控制台: http://192.168.4.1/   ws://192.168.4.1/ws
空闲堆 197544 B / 最大可分配 110580 B
```

---

## 2. 本地 AI 是怎么做的

三件事分工，这是关键设计：

```
一句话 → ① 特征编码 → ② 意图分类(NN，失败退回规则) → ③ 参数抽取(正则) → ④ 模板组句 → ⑤ 执行硬件
```

- **① 特征**：`256` 维哈希词袋（FNV-1a，unigram 权重 1.0 / bigram 1.6，L2 归一化）
  \+ `8` 维设备上下文（运行时长/堆/RSSI/光照/温度/…）= **264 维**。
- **② 分类**：`264 → 48(ReLU) → 20(softmax)`，**int8 权重存储 + float MAC**，
  per-output-channel 量化。14 KB，一次推理约 220 ms（含日志/上下文采集）。
- **③ 参数**：引脚号、亮度值、角度、颜色由**确定性正则**抽取，不交给小模型猜。
- **④ 模板组句**：按意图名输出中文话术（机器名「芙桃」由 `CFG_DEVICE_NAME` 控制，改一处全栈同步）。
- **⑤ 执行**：意图 → `gpio/pwm/servo/color/scan/reboot`，真的写寄存器。

为什么这么拆：264 维的小网络不可能当语言模型用。让它只负责「分对意图」，
参数和措辞交给确定性代码，回复才永远不会自相矛盾。

### 量化：为什么不是标准 int8 推理（踩过的坑）

`per-tensor int8` 实测把 float 99% 的模型打到 **50%** —— 单个离群权重
（W2 absmax≈50）把 scale 撑到 0.39，绝对值小于 0.2 的权重全量化成 0。
改成 **per-output-channel** 后量化几乎无损。另外激活动态量化（int8 MAC）
同样亏，所以默认走 int8 权重 + float MAC（ESP32 有 FPU，4.4k MAC 就百来微秒）。
`-DAI_INT8_MAC=1` 可切回真整数 MAC，精度会掉，自己权衡。

### 分歧门控（安全项，不是可选项）

留出集实测：**模型错的时候置信度可以到 1.0**（它记词面，不学模式）。
而它的输出直接驱动引脚 —— 说「已置高 GPIO13」却拨错脚，比不回答更糟。

所以：**NN 意图名与规则引擎的关键词证据分歧时，凡会动硬件的动作一律不自动执行**，
回复里带结构化字段 `blocked` 说明拦了什么，请你在「设备」页确认后再手动做。
只读意图（查状态/扫描）不设门，拦它没有意义。

---

## 3. 控制台页面

| 页 | 内容 |
|---|---|
| 对话 | 快速指令 chip、推理耗时/堆/意图标注、`⚙ 已执行` 绿色块 |
| 设备 | GPIO 高低+回读、PWM、舵机角度、颜色、I2C 扫描 |
| 模型 | 当前模型详情、上传 `.ain`、/models 列表、卸载回规则引擎 |
| 训练 | 板载训练：类别→句子→训练→自动导出并加载 |
| 文件 | LittleFS 浏览/上传/下载/删除（index/app.js/style.css 受保护） |
| 日志 | 实时推送（环形 4KB） |
| OTA | 上传 `firmware.bin`，双分区 A/B，完成自动重启 |
| 设置 | WiFi、口令、状态灯脚、autoexec 开关 |

需要口令的操作：GPIO/PWM/舵机/颜色/扫描/模型增删/训练/配网/重启/写文件/OTA。
对话和读状态不需要。

---

## 4. 串口 REPL（配网失败时的救命通道）

串口和 WebSocket 走**同一个** `web::dispatch()`，所以板子连不上网也能被完整驱动：

```
#help                    列命令
#chat 打开灯             对话（直接输纯文本等价）
#status  #list  #scan    状态 / 模型列表 / I2C
#gpio 2 1                写电平     #gpio 2       读电平
#pwm 26 200  #servo 13 90  #color red  #unload
#model /models/default.ain   #del <路径>
#train_reset light_on,light_off,greeting
#sample 0 打开灯         类别序号在前，句子可含空格
#train 200 0.06          板载训练
#cfg 我的WiFi 密码        配网并重启
```
也可以直接粘一行 WS 用的 JSON。

---

## 5. 训练自己的模型

### PC 端（推荐，快且数据集能扩）
```bash
python -m pip install --target tools/pylibs numpy     # 已装好
python tools/train.py -e 600 --lr 0.05 -o data/models/default.ain
python tools/verify_ain.py data/models/default.ain    # 必须跑，见下
pio run -t uploadfs
```
`verify_ain.py` 在 PC 上逐行复刻固件的解析+推理路径，校验
容器偏移/4 字节对齐/int8 反量化是否和 C++ 完全一致。当前实测（375 句、20 类）：

| 指标 | 数值 | 含义 |
|---|---|---|
| 意图命中 | **374/375 = 99.7%** | 上下文固定时，模型对训练集句子的分类正确率 |
| 上下文不变且命中 | **373/375 = 99.5%** | 同一句话喂 5 组极端上下文，意图不翻转 |
| 上下文翻转率 | **2/375 = 0.5%** | 上下文抖动导致改判的句子（`tools/ctx_flip.py` 逐条列出） |
| 严格留出集 | **75 句 68.0%** | 每 5 句留 1 句完全不训练，才是真实泛化 |

前两行是「训练见过的句子」，不能当泛化水平引用；真实泛化看最后一行。
想复现这三个数字（改过 `features.cpp`/`model.cpp` 必须重跑）：
```bash
python tools/train.py -e 600 --lr 0.05 --ctx-aug 4 --ctx-mask 0.35
python tools/verify_ain.py data/models/default.ain
python tools/ctx_flip.py
pio run -t uploadfs
```

**上下文档位为什么要 masking**：`--ctx-mask 0.35` 让训练时 35% 的样本整个
上下文段清零。不加这个，样本少的类（reboot/help/time 各 10-12 条）文本信号弱，
模型会退而依赖堆/RSSI 等数值特征 —— 实测上下文翻转率 6.9%，在板子上表现为
「同一句话说两次结果不同」。加上后降到 0.5%，留出集反而从 61.3% 升到 68.0%。
改固件的 `model.cpp` 或 `features.cpp` 后一定要重跑 `verify_ain.py`。

自定义数据：`--dataset my.jsonl`，每行 `{"text":"开灯","label":"light_on"}`。

### 板载（在「训练」页或 `#train`）
隐层缩到 32，权重约 34 KB 连续块。堆不够时 `train_reset` 会直接拒绝并提示
「先卸载模型或重启，或改用 PC 训练」，不会跑一半崩掉。

### `.ain` = AIN1 v2 容器
```
16B 头：magic 'AIN1' | ver=2 | flags(bit0 vocab, bit1 per-channel) | 层数 | 类数 | 输入维 | rsvd
每层 16B 头：type | act | out | in | bScale | pad | rsvd8 | rsvd32
   数据：int8[in*out] 行主序 w[i*out+u] | pad 填充 | int32[out] 偏置 | float[out] 每通道 scale
末尾：'\n' 分隔的类别名
```
`pad` 是必需的：int8 区长度不保证 4 字节对齐，而紧随的 int32/float 在 Xtensa 上
非对齐读会直接 `LoadProhibited`。v1（per-tensor / 72 维）容器会被拒绝加载。

---

## 6. 测试

```bash
python tools/repl_test.py COM9            # 59 项：意图路由/硬件回读/鉴权/门控/重启自愈
python tools/repl_test.py COM9 --full     # 67 项：+ 板载训练端到端
python tools/disagree_test.py COM9        # 26 项：分歧门控 + GPIO 全程未被改动
python tools/verify_ain.py                # PC 侧容器与量化一致性
python tools/fs_check.py COM9             # LittleFS 内前端/模型与工程字节数一致
```
当前全绿。`repl_test.py` 里的危险脚位测试会验证 GPIO6-11/16-17（SPI Flash、UART0）
和 GPIO34/35（无输出能力）全部被固件硬拒绝。

---

## 7. 已知局限（诚实版）

- **留出集准确率 68.0%**（75 句；train 100%）。已排除原因：权重衰减 `wd=1e-4..1e-2`
  和隐层 `12..48` 都不改变留出集（`tools/reg_exp.py` 可复现）。真正瓶颈是
  **264 维哈希词袋的表示能力** —— 留出句用的是没见过的词，模型只能靠整句词面记忆。
  要突破得换特征（子词/embedding）或大幅增加句子，不是调超参。
  正因为这个上限，第 2 节的分歧门控是必需项。
- **板子不保存对话历史**。`AI_HISTORY_TURNS` 在 config.h 里是历史遗留宏、当前
  未被任何代码使用：每次 `chat` 都是独立推理，不带上下文。所以控制台的
  「清除对话」只清浏览器 DOM，不涉及固件；重连后也是全新会话。
  真要多轮上下文得在固件里加环形缓冲，且 RAM 预算要重算。
- **4MB flash**：双 OTA 各 1.5 MB（固件现占 79.9%）+ LittleFS 960 KB。
  模型上限设 256 KB 不是文件系统限制，是无 PSRAM 下「能连续分配进 RAM」的真实边界。
- **板载训练**要 ~34 KB 连续堆，加载模型后常常不够，此时应改用 PC 训练。
- 单帧 WebSocket 上限 8 KB，无 TLS（局域网用）。
- ADC2 被射频占用，温度/光照只走 ADC1；未接传感器时读数是空读，回复里已注明。

## 8. 踩过的坑（别重复）

1. **别照板名猜 flash 容量**。WROOM-32E 常见 4MB；按 8MB 配分区表 + `--flash_size 8MB`
   会让 esptool 取模回绕写，砸毁 app 分区 → 板子 30 ms 一次 `SW_RESET`
   且**串口零应用输出**。现在 `tools/check_partitions.py` 在编译前静态拦这个。
   拿不准先 `esptool.py --port COM9 flash_id` 读实际容量。
2. **LittleFS 分区标签必须是 `spiffs`**。arduino-esp32 2.0.17 的
   `LittleFS.h` 默认按标签查找：`begin(..., partitionLabel="spiffs")`，
   起名 `lfs` 会 `partition "spiffs" could not be found`。
3. **输出脚回读恒 0**：`pinMode(p, OUTPUT)` 会清掉输入使能(IE)，
   `digitalRead` 读不到自己刚写的电平。用 `GPIO_MODE_INPUT_OUTPUT` 才有诚实回读
   （见 `device.cpp:setOutputReadable`）。
4. `Preferences::begin(ns, read_only=true)` 在命名空间不存在时必返回
   `ESP_ERR_NVS_NOT_FOUND`，全新板子第一次开机就是这情况 —— 用读写模式打开
   （`ota.cpp` 里注释了原因，别改回 true）。
5. **per-tensor int8 量化会静默毁掉模型**：单个离群权重把 scale 撑大，
   小权重全量化成 0，float 99% → int8 50%，而且不报错。
   AIN1 v2 用 per-output-channel，训练后期再加 QAT 让权重适应格点。
6. ESPAsyncWebServer 原版 `me-no-dev/*` 在 registry 已装不到、GitHub master 的
   upload handler 签名又不兼容（`onUpload` 改名、参数序变）。用维护分支
   `esp32async/ESPAsyncWebServer@^3.12.1` + `esp32async/AsyncTCP@^3.5.0`，
   它需要 arduino core **2.x**，所以 platform 锁 `espressif32 @ 6.9.0`。
7. `StaticJsonDocument` 在 ArduinoJson 7 标记 deprecated 但仍可用（尺寸可预测，
   不吃全局分配器），编译加 `-Wno-deprecated-declarations`。
8. `extra_scripts` 要写在 `[env:xxx]` 里，写在 `[platformio]` 段会被忽略并报
   `Unknown configuration option`。SCons 的 post-action 用关键字参数回调，
   签名得写成 `f(target=None, source=None, env=None, **kw)`。
9. Windows 控制台（GBK）打印中文/符号会 `UnicodeEncodeError`，脚本开头
   `sys.stdout.reconfigure(encoding='utf-8')`；`partitions.csv` 的注释保持纯 ASCII，
   否则 `checkprogsize` 阶段解码失败。
10. 板子上**没装 USB 串口**这条路：WROOM-32E 靠 UART0，所以烧录后想验证只能
    `tools/monitor.py`；它的复位时序必须是 `dtr=False → rts=True → rts=False`
    （反相电路，`dtr=True` 会把 IO0 按住进下载模式，表现就是「串口一个字节都没有」）。

11. **`serveStatic()` 上挂 `setTemplateProcessor` 会静默毁掉所有 JS/CSS**。
    该库的模板语法是 `%VAR%`，对**每个**被服务的文件扫描 `%…%` 并替换。
    CSS/JS 里到处是 `%`（`height:100%`、取模 `s % 3600`），两个 `%` 之间的真实
    代码被当变量名吞掉：实测 `style.css` 7645→6077B、`app.js` 25328→24813B。
    `index.html` 恰好没有 `%` 所以完好 —— 于是**页面能正常打开、按钮都在，
    但样式和脚本已损坏，所有功能点了没反应**。排查方法不是看网络，而是
    `python tools/front_diff.py <IP>` 逐字节比对板上文件与 `data/`：字节数不等即为损坏。
    本工程不使用模板变量，已彻底移除该挂点。要注入 FW/IP 就前端 fetch `/api/status`。
    教训：给静态目录加任何「处理器/中间件」前，先确认它会不会改写响应体。

## 9. 「网页打开但全都没反应」怎么查

按这个顺序，每步都有脚本，别猜：

```bash
python tools/oneshot_status.py COM9     # ① 板子活着吗？clients 字段=浏览器WS连接数
python tools/net_probe.py 192.168.4.1   # ② 路由/TCP/HTTP/WS握手 到哪一层断
python tools/ws_probe.py 192.168.4.1    # ③ 绕过浏览器，完整跑一次 WS 数据面往返
python tools/front_diff.py 192.168.4.1  # ④ 板上 JS/CSS 是否损坏 / id 契约是否齐全
```

判读：③ 全绿而浏览器仍瘫 ⇒ 前端资源问题（看 ④ 的字节数）；
③ 卡在等 reply ⇒ 后端分发问题；② 卡在 WS ⇒ 服务端握手实现问题。
这次「功能全用不了」就是 ③ 全绿 + ④ 报 `★不一致`，直接定位到 §8 第 11 条。

浏览器里还可以按 F12 看 Console：若出现 `Unexpected token` /
`missing ) after argument list`，几乎一定是静态文件被改写坏了。

## 10. 代码结构

```
platformio.ini              依赖锁版本 + 编译前分区校验
partitions.csv              4MB 双 OTA + LittleFS(标签必须 spiffs)
src/config.h                引脚白名单/AI 参数/NVS 键
src/main.cpp                启动流程：Log→NVS→FS→WiFi(STA→AP 降级)→AI→Web→loop
src/serialrepl.*            串口 JSON REPL（与 WS 共用 dispatch）
src/ota.*                   NVS 配置、延迟重启、分区信息
src/ai/features.*           264 维编码（与 train.py 的 encode() 必须逐位一致）
src/ai/model.*              AIN1 v2 解析 + int8 权重 float MAC 推理
src/ai/engine.*             意图分类 + 规则兜底 + 分歧门控 + 参数抽取 + 模板 + 执行
src/ai/trainer.*            板载训练（稀疏样本池 + QAT + per-channel 导出）
src/device/device.*         GPIO/PWM/舵机/I2C，保留脚硬拒绝
src/web/web.*               REST + WebSocket + multipart 上传 + raw OTA
data/                       index.html / app.js / style.css / models/default.ain
tools/  train.py            PC 端训练（Adam+QAT，导出 AIN1 v2）
        verify_ain.py       复刻固件解析/推理，校验容器与量化一致性
        repl_test.py        硬件端到端回归（59 项 / --full 67 项）
        disagree_test.py    分歧门控验证（26 项，含 GPIO 未被改动证明）
        monitor.py          串口抓日志（复位时序见 §8 第 10 条）
        net_probe.py        路由/TCP/HTTP/WS 握手 分层探测
        ws_probe.py         绕过浏览器完整跑一次 WS 数据面
        front_diff.py       板上前端 vs data/ 逐字节比对 + DOM id 契约
        oneshot_status.py   不复位读一次 #status（看 clients 计数）
        fs_check.py         LittleFS 内容大小核对
        heldout.py          留出集诊断（按类分组看错误）
        reg_exp.py          泛化对照实验（wd / 隐层，结论见 §7）
        check_partitions.py 编译前分区/体积静态校验
        diag.py             esptool 读 flash 实况（容量/分区/otadata/app头）
```


</details>

## 许可

Copyright (c) 2026 FuKouShengTao

芙桃固件、网页控制台、工具脚本与 StoryLab 调参台均为自由软件，依 **GPL-3.0** 授权发布：可自由使用、修改与再分发，再分发须同样以 GPL-3.0 提供并保留版权声明；没有任何担保。完整条款见 [LICENSE](LICENSE)。
