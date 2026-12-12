/**
 * features.h — 本地特征提取
 * 输入向量 = 文本哈希词袋(N-gram, 中英) + 设备上下文数值特征
 */
#pragma once
#include <Arduino.h>
#include <vector>

namespace ai {

static const int FEAT_TEXT_DIM = 256;  // 哈希词袋（实测 64 维碰撞严重，最近质心只有 71%；256 维 89%）
static const int FEAT_CTX_DIM  = 8;    // 数值上下文
static const int FEAT_DIM      = FEAT_TEXT_DIM + FEAT_CTX_DIM;   // = 264

inline float clamp01(float v) { return v < 0 ? 0 : (v > 1 ? 1 : v); }

struct Context {
  float uptimeMin = 0;
  float heapKB    = 0;
  float rssi      = 0;
  float lux       = 0;   // 若无光敏则 0
  float temp      = 0;   // 内部温度传感器 / 外接
  float motion    = 0;
  float lightOn   = 0;   // 当前 GPIO 状态反馈
  float load      = 0;   // CPU 占用估计
};

/// 把一句话编码为 FEAT_DIM 维向量
void encode(const String& text, const Context& ctx, std::vector<float>& out);

/// 简单哈希（FNV-1a）
uint32_t hashStr(const char* s, size_t n);

} // namespace ai
