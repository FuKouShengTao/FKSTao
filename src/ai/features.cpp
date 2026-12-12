/**
 * features.cpp — 文本 → 64 维哈希特征 + 8 维设备特征 = 72 维
 *
 * 与 tools/train.py 的 encode_text() 必须逐位一致：
 *   - 同一 FNV-1a(32) 哈希
 *   - 同一 token 规则（ASCII 连续字母数字 = 一个词，非 ASCII 每字符一个 token）
 *   - 同一权重（词 1.0，2字/2词 bigram 1.6）
 *   - 同一 L2 归一化 + 同一上下文归一化系数
 * 任何一边改了都要重新生成模型，否则板子的特征和训练时的特征对不上。
 */
#include "features.h"
#include <string.h>
#include <math.h>

namespace ai {

uint32_t hashStr(const char* s, size_t n) {
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < n; i++) { h ^= (uint8_t)s[i]; h *= 16777619u; }
  return h;
}

static inline unsigned charLen(unsigned char b) {
  if (b >= 0xF0) return 4;
  if (b >= 0xE0) return 3;
  if (b >= 0xC0) return 2;
  return 1;
}

static inline bool isAsciiWordChar(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

/// 切成 token 列表（每个 token 是一段字节区间）
struct Tok { uint16_t off, len; };
static int tokenize(const char* p, unsigned len, Tok* toks, int cap) {
  int n = 0;
  unsigned i = 0;
  while (i < len && n < cap) {
    unsigned char b = (unsigned char)p[i];
    if (b < 0x80) {
      if (!isAsciiWordChar((char)b)) { i++; continue; }      // 标点/空格跳过
      unsigned s = i;
      while (i < len && (unsigned char)p[i] < 0x80 && isAsciiWordChar(p[i])) i++;
      toks[n].off = (uint16_t)s; toks[n].len = (uint16_t)(i - s); n++;
    } else {
      unsigned adv = charLen(b);
      if (i + adv > len) adv = len - i;
      toks[n].off = (uint16_t)i; toks[n].len = (uint16_t)adv; n++;
      i += adv;
    }
  }
  return n;
}

void encode(const String& text, const Context& ctx, std::vector<float>& out) {
  out.assign(FEAT_DIM, 0.0f);
  const char* p = text.c_str();
  const unsigned len = text.length();

  Tok toks[64];
  int n = tokenize(p, len, toks, 64);

  // 1) unigram
  char word[24];
  for (int k = 0; k < n; k++) {
    unsigned tl = toks[k].len;
    if (tl > 23) tl = 23;
    for (unsigned q = 0; q < tl; q++) {
      char c = p[toks[k].off + q];
      if (c >= 'A' && c <= 'Z') c += 32;      // 小写化
      word[q] = c;
    }
    word[tl] = 0;
    out[hashStr(word, tl) % FEAT_TEXT_DIM] += 1.0f;
  }

  // 2) bigram（相邻 token 拼接）
  for (int k = 0; k + 1 < n; k++) {
    unsigned a = toks[k].off, blen = toks[k].len + toks[k + 1].len;
    if (blen > 23) continue;
    if (toks[k + 1].off != a + toks[k].len) continue;      // 必须相邻
    for (unsigned q = 0; q < blen; q++) {
      char c = p[a + q];
      if (c >= 'A' && c <= 'Z') c += 32;
      word[q] = c;
    }
    out[hashStr(word, blen) % FEAT_TEXT_DIM] += 1.6f;
  }

  // 3) L2 归一化
  float norm = 0;
  for (int k = 0; k < FEAT_TEXT_DIM; k++) norm += out[k] * out[k];
  norm = norm > 0 ? 1.0f / sqrtf(norm) : 1.0f;
  for (int k = 0; k < FEAT_TEXT_DIM; k++) out[k] *= norm;

  // 4) 设备上下文 8 维
  int c = FEAT_TEXT_DIM;
  out[c++] = clamp01(ctx.uptimeMin / 120.0f);
  out[c++] = clamp01(ctx.heapKB    / 160.0f);
  out[c++] = clamp01((ctx.rssi + 100.0f) / 65.0f);
  out[c++] = clamp01(ctx.lux / 800.0f);
  out[c++] = clamp01((ctx.temp - 15.0f) / 45.0f);
  out[c++] = clamp01(ctx.motion);
  out[c++] = clamp01(ctx.lightOn);
  out[c++] = clamp01(ctx.load);
}

} // namespace ai
