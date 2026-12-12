/**
 * model.cpp — AIN1 v2 解析 + 推理
 *
 * 推理默认路径：int8 权重存储 + float MAC + per-output-channel 反量化。
 * 需要真整数 MAC 时编译加 -DAI_INT8_MAC=1（会引入激活动态量化的精度损失，
 * 本任务实测不划算，仅作可选项保留）。
 */
#include "model.h"
#include "../config.h"
#include <LittleFS.h>
#include <math.h>

#ifndef AI_INT8_MAC
#define AI_INT8_MAC 0
#endif

namespace ai {

static uint32_t _crcDone = 0;
static uint32_t _crcTab[256];

uint32_t crc32(const uint8_t* data, size_t len) {
  if (!_crcDone) {
    for (uint32_t i = 0; i < 256; i++) {
      uint32_t c = i;
      for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
      _crcTab[i] = c;
    }
    _crcDone = 1;
  }
  uint32_t c = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; i++) c = _crcTab[(c ^ data[i]) & 0xFF] ^ (c >> 8);
  return c ^ 0xFFFFFFFFu;
}

static inline float clampF(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

static inline uint16_t rd16(const uint8_t* d, size_t o) { return (uint16_t)(d[o] | (d[o + 1] << 8)); }
static inline uint32_t rd32(const uint8_t* d, size_t o) {
  return (uint32_t)d[o] | ((uint32_t)d[o+1] << 8) | ((uint32_t)d[o+2] << 16) | ((uint32_t)d[o+3] << 24);
}
static inline float rdf(const uint8_t* d, size_t o) { uint32_t u = rd32(d, o); float f; memcpy(&f, &u, 4); return f; }

void Model::clear() {
  _blob.reset(); _layers.clear(); _classNames.clear();
  _a0.clear(); _a1.clear(); _q.clear();
  _valid = false; _len = 0; _ver = 0;
  _inDim = _nClasses = _nLayers = 0; _crc = 0;
}

bool Model::loadFromPath(const String& path, String& err) {
  if (!LittleFS.exists(path)) { err = "模型文件不存在: " + path; return false; }
  File f = LittleFS.open(path, "r");
  if (!f) { err = "无法打开 " + path; return false; }
  size_t sz = f.size();
  if (sz < 24) { f.close(); err = "文件太小，不是 .ain"; return false; }
  if (sz > AI_MAX_MODEL_BYTES + 65536) {
    f.close(); err = String("模型过大 ") + sz + "B > 上限 " + AI_MAX_MODEL_BYTES + "B";
    return false;
  }
  auto buf = std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[sz]);
  if (!buf) { f.close(); err = "内存不足分配 " + String(sz) + "B（试 reboot 释放碎片）"; return false; }
  size_t rd = f.read(buf.get(), sz);
  f.close();
  if (rd != sz) { err = "读取不完整"; return false; }
  String e;
  if (!loadFromBytes(buf.get(), sz, e)) { err = e; return false; }
  _name = path;
  return true;
}

bool Model::loadFromBytes(const uint8_t* data, size_t len, String& err) {
  clear();
  auto buf = std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[len]);
  if (!buf) { err = "内存不足"; return false; }
  memcpy(buf.get(), data, len);
  _blob = std::move(buf);
  _len = len;
  _crc = ai::crc32(_blob.get(), len);
  String perr;
  if (!parse(perr)) { clear(); err = perr; return false; }
  _valid = true;
  return true;
}

bool Model::parse(String& err) {
  const uint8_t* d = _blob.get();
  if (_len < 16) { err = "header too short"; return false; }
  if (!(d[0] == 'A' && d[1] == 'I' && d[2] == 'N' && d[3] == '1')) { err = "magic 不是 AIN1"; return false; }
  _ver      = rd16(d, 4);
  uint16_t flags = rd16(d, 6);
  _nLayers  = rd16(d, 8);
  _nClasses = rd16(d, 10);
  _inDim    = rd16(d, 12);
  size_t off = 16;

  if (_ver != AIN_VERSION) {
    err = String("容器版本 v") + _ver + " 不被支持，本固件要 v" + (int)AIN_VERSION +
          "（用最新 tools/train.py 重新生成 .ain）";
    return false;
  }
  if (_nLayers == 0 || _nLayers > 32)   { err = "层数异常 " + String(_nLayers); return false; }
  if (_inDim == 0 || _inDim > 4096)     { err = "输入维度异常 " + String(_inDim); return false; }
  if (_nClasses == 0 || _nClasses > 256){ err = "类别数异常 " + String(_nClasses); return false; }

  size_t curIn = _inDim;
  for (uint16_t li = 0; li < _nLayers; li++) {
    if (off + 16 > _len) { err = "层头越界"; return false; }
    Layer L;
    L.type = d[off];
    L.act  = d[off + 1];
    L.out  = rd16(d, off + 2);
    L.in   = rd16(d, off + 4);
    L.bScale = rdf(d, off + 6);
    uint8_t pad = d[off + 10];
    off += 16;

    if (L.type != 1) { err = "仅支持 dense 层，遇到 type=" + String(L.type); return false; }
    if (L.in == 0 || L.out == 0) { err = "层维度为 0"; return false; }
    if (li > 0 && L.in != curIn) {
      err = "层间维度不匹配: 需要 " + String(curIn) + " 得到 " + String(L.in); return false;
    }

    size_t wBytes = (size_t)L.in * L.out;
    size_t bBytes = (size_t)L.out * 4;
    size_t sBytes = (size_t)L.out * 4;
    if (off + wBytes + pad + bBytes + sBytes > _len) { err = "权重区越界"; return false; }

    // int8 权重按字节读，允许非对齐；紧随其后的 int32/float 必须 4 字节对齐，
    // 否则 Xtensa 直接 LoadProhibited 崩溃 —— pad 字段就是为这个存在的。
    L.w = (const int8_t*)(d + off);
    off += wBytes + pad;
    if (off & 3) {
      err = String("偏置区未对齐 (off=") + (unsigned)off + ")，容器 pad 不对";
      return false;
    }
    L.b = (const int32_t*)(d + off);  off += bBytes;
    L.s = (const float*)(d + off);    off += sBytes;

    // scale 必须为正且不太离谱
    for (uint16_t u = 0; u < L.out; u++) {
      float s = L.s[u];
      if (!(s > 0.0f) || s > 1e3f) { err = "层 " + String(li) + " 通道 " + String(u) + " scale 非法"; return false; }
    }
    if (!(L.bScale > 0.0f)) L.bScale = 1e-9f;

    curIn = L.out;
    _layers.push_back(L);
  }
  if (_nClasses == 0) _nClasses = curIn;
  if (curIn != _nClasses) {
    err = "末层输出 " + String(curIn) + " != nClasses " + String(_nClasses); return false;
  }

  if (flags & 1) {
    size_t remain = _len > off ? _len - off : 0;
    const char* s = (const char*)(d + off);
    size_t start = 0;
    for (size_t i = 0; i <= remain; i++) {
      if (i == remain || s[i] == '\n') {
        if (i > start) _classNames.push_back(String((const char*)(s + start), (unsigned)(i - start)));
        start = i + 1;
      }
    }
  }

  size_t maxDim = _inDim;
  for (auto& L : _layers) if (L.out > maxDim) maxDim = L.out;
  _a0.resize(maxDim); _a1.resize(maxDim);
  return true;
}

bool Model::forward(const float* input, float* output, int outCap) {
  if (!_valid || !input || !output) return false;

  std::vector<float>& A = _a0;
  std::vector<float>& B = _a1;
  for (uint16_t i = 0; i < _inDim; i++) A[i] = input[i];
  size_t nAct = _inDim;

  for (size_t li = 0; li < _layers.size(); li++) {
    const Layer& L = _layers[li];
    if (nAct != (size_t)L.in) return false;

#if AI_INT8_MAC
    // 可选：激活也量化，走整数 MAC（精度损失明显，默认不启用）
    float amax = 1e-6f;
    for (size_t i = 0; i < nAct; i++) amax = fmaxf(amax, fabsf(A[i]));
    const float sAct = amax / 127.0f;
    _q.resize(L.in);
    for (uint16_t i = 0; i < L.in; i++) {
      float q = A[i] / sAct; if (q > 127) q = 127; if (q < -127) q = -127;
      _q[i] = (int8_t)(q >= 0 ? q + 0.5f : q - 0.5f);
    }
    for (uint16_t u = 0; u < L.out; u++) {
      int32_t acc = 0;
      const int8_t* wp = L.w + u;
      for (uint16_t i = 0; i < L.in; i++) acc += (int32_t)_q[i] * (int32_t)wp[(size_t)i * L.out];
      B[u] = acc * sAct * L.s[u] + (float)L.b[u] * L.bScale;
    }
#else
    // 默认：int8 权重 + float MAC，per-channel 反量化
    for (uint16_t u = 0; u < L.out; u++) {
      float acc = 0.0f;
      const int8_t* wp = L.w + u;                 // 行主序 w[i*out+u]，跨距 = out
      for (uint16_t i = 0; i < L.in; i++) acc += (float)wp[(size_t)i * L.out] * A[i];
      B[u] = acc * L.s[u] + (float)L.b[u] * L.bScale;
    }
#endif

    // 激活
    switch (L.act) {
      case ACT_RELU:
        for (uint16_t u = 0; u < L.out; u++) if (B[u] < 0) B[u] = 0;
        break;
      case ACT_TANH:
        for (uint16_t u = 0; u < L.out; u++) B[u] = tanhf(B[u]);
        break;
      case ACT_SOFTMAX: {
        float m = B[0];
        for (uint16_t u = 1; u < L.out; u++) if (B[u] > m) m = B[u];
        float s = 0;
        for (uint16_t u = 0; u < L.out; u++) { B[u] = expf(B[u] - m); s += B[u]; }
        if (s < 1e-8f) s = 1e-8f;
        for (uint16_t u = 0; u < L.out; u++) B[u] /= s;
      } break;
      default: break;
    }
    A.swap(B);
    nAct = L.out;
  }

  int n = (int)nAct;
  if (outCap < n) n = outCap;
  for (int i = 0; i < n; i++) output[i] = A[i];
  return true;
}

bool Model::forward(const std::vector<float>& in, std::vector<float>& out) {
  if (in.size() != _inDim) return false;
  out.assign(_nClasses, 0.0f);
  return forward(in.data(), out.data(), (int)_nClasses);
}

int Model::argmax(const std::vector<float>& v) const {
  int best = 0;
  for (size_t i = 1; i < v.size(); i++) if (v[i] > v[best]) best = (int)i;
  return best;
}

} // namespace ai
