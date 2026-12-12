/**
 * serialrepl.h — 串口 JSON REPL
 *
 * 与 WebSocket 走同一个 dispatch()，因此：
 *   - 配网失败时仍然完全可用（救命通道）
 *   - PC 端可以不开网络就端到端验证后端逻辑
 *
 * 两种输入：
 *   1) 一行 JSON，与 WS 报文完全一致
 *        {"t":"chat","text":"打开灯","token":"esp32"}
 *   2) '#' 开头的快捷命令，自动补 token、自动拼 JSON
 *        #chat 打开灯
 *        #gpio 2 1
 *        #pwm 26 200
 *        #servo 13 90
 *        #color red
 *        #scan
 *        #status
 *        #model /models/default.ain
 *        #train_reset light_on,light_off,greeting
 *        #sample 开灯 0
 *        #train 120 0.06
 *        #cfg SSID PASS
 *        #reboot
 *   3) 其它非空行 = 直接当对话文本（最省事）
 */
#pragma once
#include <Arduino.h>

namespace repl {
void poll();          // 主循环里调用；非阻塞
} // namespace repl
