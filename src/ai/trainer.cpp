#include "trainer.h"
#include "model.h"
#include "../config.h"
#include "../logbus.h"
#include <LittleFS.h>
#include <math.h>
#include <stdlib.h>

namespace ai {

Trainer TrainerInstance;

static inline float reluF(float v) { return v > 0 ? v : 0; }

bool Trainer::begin(int nClasses, const std::vector<String>& classNames) {
  if (nClasses < 2 || nClasses > 64) { lastError = "类别数需 2..64"; return false; }

  const int HID = AI_DEVICE_HIDDEN;
  size_t wBytes = (size_t)FEAT_DIM * HID * 4 + (size_t)HID * nClasses * 4;
  // 动量缓冲与权重同尺寸，必须在这里一起预算：中途再分配一块同样大的连续内存，
  // 在碎片化的堆上会失败（vector::assign 抛 bad_alloc 直接 abort）。
  size_t need   = wBytes * 2 + (size_t)(HID + nClasses) * 4 * 4 + 8192;
  uint32_t maxBlock = ESP.getMaxAllocHeap();
  uint32_t freeHeap = ESP.getFreeHeap();
  if (freeHeap < need + 40960 ||
      maxBlock < (size_t)FEAT_DIM * HID * 4 + 4096) {
    lastError = String("堆不足：板载训练共需约 ") + (need / 1024) +
                "KB（其中权重/动量各 " + (wBytes / 1024) + "KB），最大连续块 " +
                (maxBlock / 1024) + "KB、空闲 " + (freeHeap / 1024) + "KB。" +
                "请先「卸载模型」或重启，或改用 PC 端 tools/train.py 生成 .ain 再上传";
    LOGW("%s", lastError.c_str());
    return false;
  }
  // 样本池限量：必须在 reset() 之后算 —— reset() 会把 _cap 清零，
  // 先算后 reset 就永远是 0（实测「样本池已满(0)」就是这么来的）。
  reset();
  size_t byHeap = (freeHeap - need - 40960) / (sizeof(SparseSample) + 1024);
  _cap = (int)(byHeap < (size_t)SparseSample::MAX_POOL ? byHeap : (size_t)SparseSample::MAX_POOL);
  if (_cap < 8) { lastError = "剩余堆连 8 条样本都放不下，请重启后再训"; return false; }
  _nCls = nClasses;
  _names = classNames;
  _hid   = HID;
  _W1.assign((size_t)FEAT_DIM * _hid, 0.0f);
  _b1.assign(_hid, 0.0f);
  _W2.assign((size_t)_hid * _nCls, 0.0f);
  _b2.assign(_nCls, 0.0f);
  _s1.assign(_hid, 1.0f);
  _s2.assign(_nCls, 1.0f);
  float g1 = sqrtf(2.0f / FEAT_DIM), g2 = sqrtf(2.0f / _hid);
  for (size_t i = 0; i < _W1.size(); i++) _W1[i] = ((float)rand() / RAND_MAX * 2.0f - 1.0f) * g1;
  for (size_t i = 0; i < _W2.size(); i++) _W2[i] = ((float)rand() / RAND_MAX * 2.0f - 1.0f) * g2;
  _z1.assign(_hid, 0); _a1.assign(_hid, 0); _g1.assign(_hid, 0); _g2.assign(_nCls, 0);
  // 动量缓冲与权重同尺寸，begin() 的堆预算里已经算进去了
  _m1.assign(_W1.size(), 0.0f);
  _m2.assign(_W2.size(), 0.0f);
  _mb1.assign(_b1.size(), 0.0f);
  _mb2.assign(_b2.size(), 0.0f);
  _ord = nullptr;                       // 打乱用的序数组，train() 里按需分配
  LOGI("训练器就绪：%d 类，输入 %d 维，隐层 %d，权重+动量 %.0fKB，样本上限 %d，空闲 %.0fKB",
       _nCls, FEAT_DIM, _hid,
       (_W1.size() + _W2.size() + _m1.size() + _m2.size()) * 4 / 1024.0,
       _cap, (float)freeHeap / 1024);
  return true;
}

void Trainer::reset() {
  _data.clear(); _W1.clear(); _b1.clear(); _W2.clear(); _b2.clear();
  _s1.clear(); _s2.clear(); _z1.clear(); _a1.clear(); _g1.clear(); _g2.clear();
  _m1.clear(); _m2.clear(); _mb1.clear(); _mb2.clear();
  if (_ord) { free(_ord); _ord = nullptr; }
  _nCls = 0; _names.clear(); _qat = false; _cap = 0;
}

bool Trainer::addSample(const std::vector<float>& dense, int label) {
  if (_nCls == 0) { lastError = "先设定类别"; return false; }
  if (label < 0 || label >= _nCls) { lastError = "标签越界"; return false; }
  if ((int)_data.size() >= _cap) {
    lastError = String("样本池已满(") + _cap + ")：重启后少加，或改用 PC 训练";
    return false;
  }
  SparseSample s{};
  // 只保留幅度最大的 MAX_NZ 个非零项；溢出会截断特征，使训练输入 ≠ 推理输入，
  // 所以超出时明确告警（取值依据见 trainer.h 注释）。
  float worst = 1e30f; int worstK = 0;
  int total = 0;
  for (int i = 0; i < (int)dense.size() && i < FEAT_DIM; i++) {
    float a = fabsf(dense[i]);
    if (a <= 1e-6f) continue;
    total++;
    if (s.n < SparseSample::MAX_NZ) {
      s.idx[s.n] = (uint16_t)i; s.val[s.n] = dense[i]; s.n++;
      if (a < worst) { worst = a; worstK = s.n - 1; }
    } else if (a > worst) {
      s.idx[worstK] = (uint16_t)i; s.val[worstK] = dense[i];
      worst = 1e30f; worstK = 0;
      for (int k = 1; k < s.n; k++) if (fabsf(s.val[k]) < worst) { worst = fabsf(s.val[k]); worstK = k; }
    }
  }
  if (total > SparseSample::MAX_NZ)
    LOGW("该句有 %d 个非零特征 > MAX_NZ=%d，已按幅度截断（句子过长会略降准确率）",
         total, SparseSample::MAX_NZ);
  if (s.n == 0) { s.idx[0] = FEAT_DIM - 1; s.val[0] = 0.0f; s.n = 1; }
  s.label = (int8_t)label;
  _data.push_back(s);
  return true;
}

/// per-output-channel absmax → scale
void Trainer::refreshScales() {
  for (int h = 0; h < _hid; h++) {                       // 通道 = 输出神经元 h
    float m = 1e-8f;
    for (int i = 0; i < FEAT_DIM; i++) { float a = fabsf(_W1[(size_t)i * _hid + h]); if (a > m) m = a; }
    _s1[h] = m / 127.0f;
  }
  for (int c = 0; c < _nCls; c++) {
    float m = 1e-8f;
    for (int h = 0; h < _hid; h++) { float a = fabsf(_W2[(size_t)h * _nCls + c]); if (a > m) m = a; }
    _s2[c] = m / 127.0f;
  }
}

bool Trainer::train(int epochs, float lr, ProgressCb cb) {
  if (_nCls == 0 || _data.size() < (size_t)_nCls) { lastError = "样本不足（每类至少 1 条）"; return false; }
  const int N = (int)_data.size();
  const int qatStart = (int)(epochs * 0.30f);
  _qat = false;
  float totLoss = 0, acc = 0;
  if (_m1.size() != _W1.size() || _m2.size() != _W2.size()) {
    lastError = "动量缓冲未初始化（train_reset 未完成）";
    return false;
  }
  if (!_ord) _ord = (int*)malloc(sizeof(int) * SparseSample::MAX_POOL);
  if (!_ord) { lastError = "无法分配样本序数组"; return false; }

  for (int ep = 0; ep < epochs; ep++) {
    if (!_qat && ep == qatStart) { _qat = true; refreshScales(); LOGI("QAT 开启 @epoch %d", ep + 1); }
    if (_qat) refreshScales();                            // scale 随权重漂移
    // 逐样本更新，步长就是 lr。之前写成 cur/N 是把 minibatch 的平均约定错用到
    // 单样本上，等于把有效学习率摊薄 N 倍（N≈21），实测导致欠拟合 acc 0.57。
    float cur = lr * fmaxf(0.05f, 1.0f - 0.9f * ep / epochs) * (_qat ? 0.25f : 1.0f);

    for (int i = 0; i < N; i++) _ord[i] = i;              // 每轮打乱
    for (int i = N - 1; i > 0; i--) {
      int j = rand() % (i + 1);
      int t = _ord[i]; _ord[i] = _ord[j]; _ord[j] = t;
    }

    totLoss = 0; int correct = 0;
    for (int oi = 0; oi < N; oi++) {
      const SparseSample& s = _data[_ord[oi]];

      // ---- forward（稀疏；通道 scale 在累加时逐元素施加）----
      std::fill(_z1.begin(), _z1.end(), 0.0f);
      for (int k = 0; k < s.n; k++) {
        float xv = s.val[k];
        // 上下文维度每样本抖动：逼模型只从文本学意图。真实运行时上下文一直在变，
        // 不抖就会把某组固定上下文值当成分类线索（PC 端 rand_ctx 同理）。
        if (s.idx[k] >= FEAT_TEXT_DIM) {
          xv += ((float)(rand() & 255) / 255.0f - 0.5f) * 0.6f;
          if (xv < 0) xv = 0; if (xv > 1) xv = 1;
        }
        const float* wp = &_W1[(size_t)s.idx[k] * _hid];
        for (int h = 0; h < _hid; h++) _z1[h] += xv * fq(wp[h], _s1[h]);
      }
      for (int h = 0; h < _hid; h++) _a1[h] = reluF(_z1[h] + _b1[h]);

      std::fill(_g2.begin(), _g2.end(), 0.0f);
      for (int c = 0; c < _nCls; c++) {
        float a = _b2[c];
        for (int h = 0; h < _hid; h++) if (_a1[h] != 0) a += _a1[h] * fq(_W2[(size_t)h * _nCls + c], _s2[c]);
        _g2[c] = a;
      }
      float mx = _g2[0];
      for (int c = 1; c < _nCls; c++) if (_g2[c] > mx) mx = _g2[c];
      float sum = 0;
      for (int c = 0; c < _nCls; c++) { _g2[c] = expf(_g2[c] - mx); sum += _g2[c]; }
      if (sum < 1e-8f) sum = 1e-8f;
      for (int c = 0; c < _nCls; c++) _g2[c] /= sum;

      int pred = 0;
      for (int c = 1; c < _nCls; c++) if (_g2[c] > _g2[pred]) pred = c;
      if (pred == s.label) correct++;
      totLoss += -logf(_g2[s.label] < 1e-9f ? 1e-9f : _g2[s.label]);

      // ---- backward（STE：梯度作用在 master float 权重上）----
      for (int c = 0; c < _nCls; c++) _g2[c] -= (c == s.label ? 1.0f : 0.0f);

      std::fill(_g1.begin(), _g1.end(), 0.0f);
      for (int h = 0; h < _hid; h++) {
        if (_z1[h] + _b1[h] <= 0) continue;
        float grad = 0;
        for (int c = 0; c < _nCls; c++) if (_g2[c] != 0) grad += _g2[c] * fq(_W2[(size_t)h * _nCls + c], _s2[c]);
        _g1[h] = grad;
      }
      const float mm = _momentum;
      for (int c = 0; c < _nCls; c++) {
        _mb2[c] = mm * _mb2[c] + cur * _g2[c];
        _b2[c] -= _mb2[c];
      }
      for (int h = 0; h < _hid; h++) {
        float g = _g1[h];
        if (g == 0.0f) continue;
        for (int c = 0; c < _nCls; c++) {
          size_t k = (size_t)h * _nCls + c;
          _m2[k] = mm * _m2[k] + cur * g * _a1[h];
          _W2[k] -= _m2[k];
        }
        _mb1[h] = mm * _mb1[h] + cur * g;
        _b1[h] -= _mb1[h];
      }
      for (int k = 0; k < s.n; k++) {
        float xv = s.val[k];
        size_t base = (size_t)s.idx[k] * _hid;
        for (int h = 0; h < _hid; h++) {
          float g = _g1[h];
          if (g != 0.0f) {
            _m1[base + h] = mm * _m1[base + h] + cur * g * xv;
            _W1[base + h] -= _m1[base + h];
          }
        }
      }
    }
    acc = (float)correct / N;
    if (cb) cb(ep + 1, totLoss / N, acc);
    yield();
    if (_qat && acc >= 0.995f && totLoss / N < 0.03f) break;
  }
  return true;
}

bool Trainer::evalAcc(float& accOut) {
  if (_data.empty()) return false;
  bool saved = _qat; _qat = true; refreshScales();
  int correct = 0;
  for (auto& s : _data) {
    std::fill(_z1.begin(), _z1.end(), 0.0f);
    for (int k = 0; k < s.n; k++) {
      const float* wp = &_W1[(size_t)s.idx[k] * _hid];
      for (int h = 0; h < _hid; h++) _z1[h] += s.val[k] * fq(wp[h], _s1[h]);
    }
    for (int h = 0; h < _hid; h++) _a1[h] = reluF(_z1[h] + _b1[h]);
    int best = 0; float bv = -1e30f;
    for (int c = 0; c < _nCls; c++) {
      float a = _b2[c];
      for (int h = 0; h < _hid; h++) if (_a1[h] != 0) a += _a1[h] * fq(_W2[(size_t)h * _nCls + c], _s2[c]);
      if (a > bv) { bv = a; best = c; }
    }
    if (best == s.label) correct++;
    yield();
  }
  _qat = saved;
  accOut = (float)correct / _data.size();
  return true;
}

/* ---------------- AIN1 v2 导出 ---------------- */
static void wr16(std::vector<uint8_t>& b, uint16_t v) { b.push_back(v & 0xFF); b.push_back(v >> 8); }
static void wr32(std::vector<uint8_t>& b, uint32_t v) { for (int i = 0; i < 4; i++) b.push_back((v >> (8*i)) & 0xFF); }
static void wrf(std::vector<uint8_t>& b, float f) { uint32_t u; memcpy(&u, &f, 4); wr32(b, u); }

static int8_t qweight(float v, float sc) {
  float q = v / sc; if (q > 127) q = 127; if (q < -127) q = -127;
  return (int8_t)(q >= 0 ? q + 0.5f : q - 0.5f);
}

long Trainer::exportAIN(const String& path) {
  if (_nCls == 0 || _data.empty()) { lastError = "无训练数据"; return -1; }
  refreshScales();

  float b1s = 1e-9f, b2s = 1e-9f;
  for (auto v : _b1) { float a = fabsf(v) / 32768.0f; if (a > b1s) b1s = a; }
  for (auto v : _b2) { float a = fabsf(v) / 32768.0f; if (a > b2s) b2s = a; }

  int zeros = 0;
  for (int h = 0; h < _hid; h++)
    for (int c = 0; c < _nCls; c++)
      if (qweight(_W2[(size_t)h * _nCls + c], _s2[c]) == 0) zeros++;
  if (_hid && _nCls && (float)zeros / (_hid * _nCls) > 0.7f)
    LOGW("末层 %.0f%% 权重量化为 0，QAT 未收敛，建议增加轮数", zeros * 100.0 / (_hid * _nCls));

  std::vector<uint8_t> b;
  b.reserve(64 + (size_t)FEAT_DIM * _hid + (size_t)_hid * _nCls * 8 + _names.size() * 12 + 1024);
  b.push_back('A'); b.push_back('I'); b.push_back('N'); b.push_back('1');
  wr16(b, AIN_VERSION);
  wr16(b, 1 | 2);                 // flags: bit0 has_vocab, bit1 per-channel scales
  wr16(b, 2);                     // n_layers
  wr16(b, _nCls);
  wr16(b, FEAT_DIM);
  wr16(b, 0);                     // reserved

  auto putLayerHead = [&](uint8_t act, uint16_t out, uint16_t in_, float bs) {
    // 16B 头：type,act | out,in | bScale | pad,rsvd8 | rsvd32
    size_t wBytes = (size_t)in_ * out;
    uint8_t pad = (uint8_t)((4 - (wBytes & 3)) & 3);
    b.push_back(1); b.push_back(act);
    wr16(b, out); wr16(b, in_);
    wrf(b, bs);
    b.push_back(pad); b.push_back(0);
    wr32(b, 0);
  };
  auto putPad = [&](size_t wBytes) {
    uint8_t pad = (uint8_t)((4 - (wBytes & 3)) & 3);
    for (uint8_t i = 0; i < pad; i++) b.push_back(0);
  };

  // L0: FEAT_DIM -> hid, relu。权重按 w[i*out+u] 顺序写
  size_t w0 = (size_t)FEAT_DIM * _hid;
  putLayerHead(ACT_RELU, _hid, FEAT_DIM, b1s);
  for (int i = 0; i < FEAT_DIM; i++)
    for (int h = 0; h < _hid; h++)
      b.push_back((uint8_t)qweight(_W1[(size_t)i * _hid + h], _s1[h]));
  putPad(w0);
  for (auto v : _b1) wr32(b, (uint32_t)(int32_t)lroundf(v / b1s));
  for (auto s : _s1) wrf(b, s);

  // L1: hid -> nCls, softmax
  size_t w1 = (size_t)_hid * _nCls;
  putLayerHead(ACT_SOFTMAX, _nCls, _hid, b2s);
  for (int h = 0; h < _hid; h++)
    for (int c = 0; c < _nCls; c++)
      b.push_back((uint8_t)qweight(_W2[(size_t)h * _nCls + c], _s2[c]));
  putPad(w1);
  for (auto v : _b2) wr32(b, (uint32_t)(int32_t)lroundf(v / b2s));
  for (auto s : _s2) wrf(b, s);

  for (size_t i = 0; i < _names.size(); i++) {
    b.insert(b.end(), _names[i].begin(), _names[i].end());
    b.push_back('\n');
  }

  if (!LittleFS.exists("/models")) LittleFS.mkdir("/models");
  File f = LittleFS.open(path, "w");
  if (!f) { lastError = "无法写入 " + path + "（LittleFS 空间不足？）"; return -1; }
  size_t w = f.write(b.data(), b.size());
  f.close();
  if (w != b.size()) { lastError = "写入不完整"; return -1; }
  LOGI("模型导出 %s: %lu 字节, %d 类, 隐层 %d, %d 样本",
       path.c_str(), (unsigned long)w, _nCls, _hid, (int)_data.size());
  return (long)w;
}

} // namespace ai
