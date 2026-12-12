/**
 * engine.h — 本地 AI 引擎（模型 + 规则兜底 + 回复模板）
 */
#pragma once
#include <Arduino.h>
#include "model.h"
#include "features.h"

namespace ai {

struct IntentResult {
  int          id = -1;
  String       name = "unknown";
  float        conf = 0.0f;
  bool         fromModel = false;
  bool         disagree = false;   // 模型与规则引擎意图分歧
  String       ruleName;           // 规则引擎那份意见的名字（分歧时给用户看）
  std::vector<float> probs;
};

class Engine {
public:
  bool load(const String& path);
  void unload();
  bool loaded() const { return _model.valid(); }
  const Model& model() const { return _model; }
  String modelName() const { return _model.name(); }

  void setContext(const Context& c) { _ctx = c; }
  const Context& context() const { return _ctx; }

  IntentResult classify(const String& text);

  /// 综合回复：NN 分类 + 槽位抽取（开关/亮度/引脚号）+ 模板
  void chat(const String& text, String& reply, String& action, String& actionArg);

  /// 执行 chat 产出的动作。开关由 NVS 的 autoexec 决定（ota::autoExecEnabled），
  /// 这里是唯一真相源，不在 Engine 里再存一份布尔以免漂移。
  /// 返回执行结果描述（"" 表示无动作）。
  String execAction(const String& action, const String& arg);

  String lastError;

  /// 上一次 chat() 因「模型与规则引擎分歧」而被拦下、本来要执行的动作。
  /// 拦下后 action 会被清空（不清就等于让上层真去执行，那还拦什么），
  /// 于是客户端/日志根本看不到拦了什么 —— 实测这导致自动化测试无法区分
  /// 「门控生效」和「模型恰好选了个不动硬件的意图」，断言变成恒真。
  /// 单独报告这一个字段，门控才可被观测和验证。
  String lastBlockedAction;

  /// ADC1 原始值 → °C（10k NTC + 10k 分压，Beta=3950；未校准）
  static float rawToTemp(uint16_t raw);

private:
  Model   _model;
  Context _ctx;
  IntentResult ruleFallback(const String& text);
};

extern Engine Ai;

/// 全局：采集设备上下文
void collectContext(Context& ctx);

} // namespace ai
