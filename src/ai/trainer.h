/**
 * trainer.h — 板载在线训练（稀疏样本池 + int8 per-channel 导出）
 *
 * 无 PSRAM 的 WROOM-32E 上，这是「锦上添花」路径：
 *   W1 = FEAT_DIM × HID × 4B，HID=32 时约 34KB 连续块。
 *   堆被碎片化吃掉时 begin() 会明确失败并提示改用 PC 端 tools/train.py，
 *   web.cpp 里会先卸载常驻模型再重试一次。
 */
#pragma once
#include <Arduino.h>
#include <vector>
#include "features.h"

namespace ai {

// 板载隐层比 PC 端小（PC=48），换堆空间；导出格式完全一致
#ifndef AI_DEVICE_HIDDEN
#define AI_DEVICE_HIDDEN 32
#endif

struct SparseSample {
  // MAX_NZ 必须 ≥ 特征非零项的最大数量，否则 addSample 会截断特征，
  // 训练时看到的输入和推理时喂给模型的输入就不一致。
  // 实测本项目 264 维编码下非零项最大 26（长句 bigram 碰撞少时更多），
  // 原值 24 会静默截断 —— 提到 32 留余量。
  // 每条 32*4+32*2+2 = 194B，260 条约 50KB，由 begin() 按空闲堆自动限量。
  static const int MAX_NZ = 32;
  static const int MAX_POOL = 260;
  float    val[MAX_NZ];
  uint16_t idx[MAX_NZ];
  uint8_t  n = 0;
  int8_t   label = -1;
};

class Trainer {
public:
  bool begin(int nClasses, const std::vector<String>& classNames);
  void reset();

  bool addSample(const std::vector<float>& dense, int label);
  int  count() const { return (int)_data.size(); }
  int  capacity() const { return _cap; }
  int  classes() const { return _nCls; }
  int  hidden()  const { return _hid; }
  const std::vector<String>& classNames() const { return _names; }

  using ProgressCb = std::function<void(int epoch, float loss, float acc)>;
  bool train(int epochs, float lr, ProgressCb cb);

  long exportAIN(const String& path);      // 返回字节数，失败 -1
  bool evalAcc(float& accOut);
  String lastError;

private:
  std::vector<SparseSample> _data;
  std::vector<String>       _names;
  int  _cap = 0;
  int  _nCls = 0;
  int  _hid  = AI_DEVICE_HIDDEN;

  std::vector<float> _W1, _b1, _W2, _b2;   // master（float）
  std::vector<float> _z1, _a1, _g1, _g2;
  std::vector<float> _m1, _m2, _mb1, _mb2; // SGD with momentum
  int* _ord = nullptr;                     // 每轮打乱用的样本序
  float _momentum = 0.85f;
  std::vector<float> _s1, _s2;             // per-output-channel scale

  bool _qat = false;
  void refreshScales();
  inline float fq(float v, float sc) const {
    if (!_qat) return v;
    float q = v / sc; if (q > 127) q = 127; if (q < -127) q = -127;
    return (q >= 0 ? floorf(q + 0.5f) : ceilf(q - 0.5f)) * sc;
  }
};

extern Trainer TrainerInstance;

} // namespace ai
