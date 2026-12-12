/**
 * model.h — .AIN  模型容器格式（version 2）+ MLP 推理引擎
 *
 * 为什么是 per-channel：per-tensor int8 时，单个离群权重就把整张量的格点
 * 分辨率压没（实测 float 99% 的模型量化后只剩 50%）。改成每个输出通道独立
 * absmax/scale 后，量化误差跟着通道走，几乎无损。
 *
 * 文件格式（全小端）:
 *   magic   'A''I''N''1'          4B
 *   version uint16 = 2            2B
 *   flags   uint16                2B   bit0: has_vocab
 *   n_layers  uint16
 *   n_classes uint16
 *   in_dim    uint16
 *   reserved  uint16
 *   每层（头固定 16 字节）:
 *     off 0  type   uint8   1=dense
 *     off 1  act    uint8   0=none 1=relu 2=tanh 3=softmax
 *     off 2  out    uint16
 *     off 4  in     uint16
 *     off 6  bScale float32          偏置定点步长（Q15 风格）
 *     off 10 pad    uint8           权重区后的填充 = (4-(in*out)%4)%4
 *     off 11 rsvd8  uint8
 *     off 12 rsvd32 uint32
 *     ---- 数据区（紧跟 16B 头）----
 *     权重   int8 [in*out]          行主序，元素 = w[i*out + u]
 *     填充   uint8 [pad]            0，使 int32 区对齐
 *     偏置   int32[out]             定点，实际值 = b * bScale
 *     scale  float32[out]           per-output-channel 权重量化步长
 *   末尾:    类别名表（'\n' 分隔 UTF-8）
 *
 * 反量化： ŵ = round(w/scale) ≈ w ；y[u] = Σ_i x[i]*ŵ[i*out+u]*scale[u] + b[u]*bScale
 * 即 MAC 用 float，权重按 int8 存（flash/内存省 4×，精度不损）。
 */
#pragma once
#include <Arduino.h>
#include <WString.h>
#include <vector>
#include <memory>

namespace ai {

enum Act : uint8_t { ACT_NONE = 0, ACT_RELU = 1, ACT_TANH = 2, ACT_SOFTMAX = 3 };
static const uint16_t AIN_VERSION = 2;

struct Layer {
  uint8_t  type = 1;
  uint8_t  act  = 0;
  uint16_t in   = 0;
  uint16_t out  = 0;
  float    bScale = 1.0f;
  const int8_t*  w = nullptr;   // [in*out] 指向 _blob
  const int32_t* b = nullptr;   // [out]
  const float*   s = nullptr;   // [out] per-channel scale
};

class Model {
public:
  bool loadFromPath(const String& path, String& err);
  bool loadFromBytes(const uint8_t* data, size_t len, String& err);
  void clear();

  bool     valid() const { return _valid; }
  String   error() const { return _err; }
  uint16_t version() const { return _ver; }

  uint16_t inDim()    const { return _inDim; }
  uint16_t nClasses() const { return _nClasses; }
  uint16_t nLayers()  const { return _nLayers; }
  uint8_t  lastAct()  const { return _layers.empty() ? ACT_NONE : _layers.back().act; }
  size_t   bytes()    const { return _len; }
  uint32_t crc32()    const { return _crc; }
  const String& name() const { return _name; }

  const String& className(size_t i) const {
    static const String empty;
    return i < _classNames.size() ? _classNames[i] : empty;
  }

  bool forward(const float* input, float* output, int outCap);
  bool forward(const std::vector<float>& input, std::vector<float>& output);
  int  argmax(const std::vector<float>& logits) const;

private:
  std::unique_ptr<uint8_t[]> _blob;
  size_t   _len = 0;
  bool     _valid = false;
  uint16_t _ver = 0;
  String   _err, _name;
  uint32_t _crc = 0;
  uint16_t _inDim = 0, _nClasses = 0, _nLayers = 0;
  std::vector<Layer>  _layers;
  std::vector<String> _classNames;
  std::vector<float>  _a0, _a1;
  std::vector<int8_t> _q;    // 仅 AI_INT8_MAC=1 时使用

  bool parse(String& err);
};

uint32_t crc32(const uint8_t* data, size_t len);

} // namespace ai
