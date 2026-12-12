/**
 * serialrepl.cpp — 见 serialrepl.h
 */
#include "serialrepl.h"
#include "config.h"
#include "logbus.h"
#include "web/web.h"

namespace repl {

static String _line;

static String jsonEscape(const String& s) {
  String o; o.reserve(s.length() + 8);
  for (unsigned i = 0; i < s.length(); i++) {
    char c = s[i];
    switch (c) {
      case '"':  o += "\\\""; break;
      case '\\': o += "\\\\"; break;
      case '\n': o += "\\n";  break;
      case '\r': o += "\\r";  break;
      case '\t': o += "\\t";  break;
      default:
        if ((unsigned char)c < 0x20) {
          char b[8]; snprintf(b, sizeof(b), "\\u%04x", (unsigned)c); o += b;
        } else o += c;
    }
  }
  return o;
}

/// 按空白切参数；args[0]=命令本身。返回个数，内容写入 out（上限 8）
static int splitArgs(const String& s, String* out, int cap) {
  int n = 0;
  unsigned i = 0, len = s.length();
  while (i < len && n < cap) {
    while (i < len && (s[i] == ' ' || s[i] == '\t')) i++;
    unsigned start = i;
    while (i < len && s[i] != ' ' && s[i] != '\t') i++;
    if (i > start) out[n++] = s.substring(start, i);
  }
  return n;
}

static String quotedJsonArray(const String& csv) {
  String arr = "[";
  unsigned start = 0;
  bool first = true;
  while (true) {
    int c = csv.indexOf(',', start);
    String item = (c < 0) ? csv.substring(start) : csv.substring(start, c);
    item.trim();
    if (item.length()) {
      if (!first) arr += ",";
      arr += "\"" + jsonEscape(item) + "\"";
      first = false;
    }
    if (c < 0) break;
    start = c + 1;
  }
  return arr + "]";
}

static const String TOK = "\"token\":";

/// 从 pos 开始跳过空白，返回第一个非空白位置
static unsigned skipSp(const String& s, unsigned pos) {
  while (pos < s.length() && (s[pos] == ' ' || s[pos] == '\t')) pos++;
  return pos;
}

/// 返回「第 k 个参数之后剩下的整行」（保留参数内部的空格），k 从 1 计
static String restAfterArg(const String& raw, int k) {
  unsigned i = 0;
  for (int c = 0; c < k; c++) {
    i = skipSp(raw, i);
    while (i < raw.length() && raw[i] != ' ' && raw[i] != '\t') i++;
  }
  i = skipSp(raw, i);
  return raw.substring(i);
}

/// '#' 快捷命令 → JSON 报文；未知返回 ""
static String expand(const String& raw) {
  String a[8];
  int n = splitArgs(raw, a, 8);          // a[0] = "#cmd"
  if (n == 0) return "";
  String cmd = a[0]; cmd.toLowerCase();
  String tok = String(TOK) + "\"" + jsonEscape(web::_token) + "\"";
  auto num = [&](int i) -> String { return (n > i) ? a[i] : String("0"); };

  if (cmd == "#chat" || cmd == "#c") {
    String text = restAfterArg(raw, 1);
    return "{\"t\":\"chat\",\"text\":\"" + jsonEscape(text) + "\"," + tok + "}";
  }
  if (cmd == "#gpio") {                  // #gpio <pin> [<0|1>]  缺省=读
    if (n < 2) return "{\"t\":\"error\",\"msg\":\"用法 #gpio <引脚> [0|1]\"}";
    if (n >= 3) return "{\"t\":\"gpio\",\"pin\":" + a[1] + ",\"level\":" + a[2] + "," + tok + "}";
    return "{\"t\":\"gpio\",\"pin\":" + a[1] + "," + tok + "}";
  }
  if (cmd == "#pwm")
    return "{\"t\":\"pwm\",\"pin\":" + num(1) + ",\"duty\":" + num(2) + "," + tok + "}";
  if (cmd == "#servo")
    return "{\"t\":\"servo\",\"pin\":" + num(1) + ",\"deg\":" + num(2) + "," + tok + "}";
  if (cmd == "#color")
    return "{\"t\":\"color\",\"name\":\"" + jsonEscape(n > 1 ? a[1] : String("white")) + "\"," + tok + "}";
  if (cmd == "#scan")   return "{\"t\":\"scan\"," + tok + "}";
  if (cmd == "#status") return "{\"t\":\"status\"}";
  if (cmd == "#list")   return "{\"t\":\"model_list\"}";
  if (cmd == "#model")
    return "{\"t\":\"model_load\",\"path\":\"" +
           jsonEscape(n > 1 ? a[1] : String("/models/default.ain")) + "\"," + tok + "}";
  if (cmd == "#unload") return "{\"t\":\"model_unload\"," + tok + "}";
  if (cmd == "#del")
    return "{\"t\":\"model_del\",\"path\":\"" + jsonEscape(n > 1 ? a[1] : String()) + "\"," + tok + "}";
  if (cmd == "#sample") {                // #sample <序号> <句子…>  序号在前，句子可含空格
    if (n < 3) return "{\"t\":\"error\",\"msg\":\"用法 #sample <类别序号> <句子>\"}";
    String text = restAfterArg(raw, 2);
    return "{\"t\":\"add_sample\",\"text\":\"" + jsonEscape(text) + "\",\"label\":" + a[1] + "," + tok + "}";
  }
  if (cmd == "#train_reset") {           // #train_reset light_on,light_off,greeting
    if (n < 2) return "{\"t\":\"error\",\"msg\":\"用法 #train_reset 名1,名2,…\"}";
    return "{\"t\":\"train_reset\",\"classes\":" + quotedJsonArray(a[1]) + "," + tok + "}";
  }
  if (cmd == "#train")
    return "{\"t\":\"train\",\"epochs\":" + (n > 1 ? a[1] : String("120")) +
           ",\"lr\":" + (n > 2 ? a[2] : String("0.06")) + "," + tok + "}";
  if (cmd == "#cfg") {                   // #cfg <SSID> [密码]   密码可含空格
    if (n < 2) return "{\"t\":\"error\",\"msg\":\"用法 #cfg <SSID> [密码]\"}";
    String pass = (n >= 3) ? restAfterArg(raw, 2) : String();
    return "{\"t\":\"cfg\",\"ssid\":\"" + jsonEscape(a[1]) + "\",\"pass\":\"" +
           jsonEscape(pass) + "\"," + tok + ",\"reboot\":true}";
  }
  if (cmd == "#reboot") return "{\"t\":\"reboot\"," + tok + "}";
  if (cmd == "#help")   return "";        // 由调用方打印帮助
  return "";
}

static void printHelp() {
  Serial.println(F(
    "REPL 快捷命令：\n"
    "  #chat <句子>            对话（直接输文本也等价）\n"
    "  #status  #list  #scan   状态 / 模型列表 / I2C 扫描\n"
    "  #gpio <脚> [0|1]        写或读电平    #pwm <脚> <0-255>\n"
    "  #servo <脚> <角度>      #color <名字>  #unload\n"
    "  #model [路径]  #del <路径>\n"
    "  #train_reset <a,b,c>    #sample <序号> <句子>   #train [轮数] [lr]\n"
    "  #cfg <SSID> [密码]      配网并重启    #reboot\n"
    "也可以直接贴一行与 WebSocket 相同的 JSON。\n"));
}

static void runLine(String line) {
  line.trim();
  if (!line.length() || line[0] == ';') return;

  String json;
  bool plainChat = false;
  if (line[0] == '{') json = line;
  else if (line[0] == '#') {
    if (line.equalsIgnoreCase("#help")) { printHelp(); return; }
    json = expand(line);
    if (!json.length()) { Serial.println(F("? 未知快捷命令，输 #help 看列表")); return; }
  } else {
    json = "{\"t\":\"chat\",\"text\":\"" + jsonEscape(line) + "\"}";
    plainChat = true;
  }

  Serial.print(F("> ")); Serial.println(json);
  unsigned long t0 = millis();
  String reply = web::dispatch(json);
  unsigned long dt = millis() - t0;
  if (reply.length()) { Serial.print(F("< ")); Serial.println(reply); }
  if (plainChat) Serial.printf("[ %.1f ms ]\r\n", (float)dt);
  Serial.flush();
}

void poll() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n' || c == '\r') {
      if (_line.length()) { String l = _line; _line = ""; runLine(l); }
      continue;
    }
    if (_line.length() < 2048) _line += c;      // 超长丢弃，防止无界增长
    else _line = "";
  }
}

} // namespace repl
