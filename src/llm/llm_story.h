/**
 * llm_story.h — 本地故事机（PLE TinyLM 推理）对外的最小接口
 *
 * 仅在 ESP32-S3（CFG_SOC_S3=1）上有实现：需要 8MB OPI PSRAM（推理缓冲）
 * 和分区表里的 "model" 分区（subtype 0x40，存 PLE1 格式模型）。
 * 32E 上是空壳（probe() 恒 false），零开销。
 *
 * 模型来源：
 *  - 自检模型：tools/gen_llm_test_model.py 合成（随机权重，输出乱码故事）
 *  - 真实模型：上游 train.py --arm ple 训练 + export.py 导出（V=4096 对齐 vocab.h）
 */
#pragma once
#include <Arduino.h>
#include <stddef.h>

namespace llmstory {

/// 模型分区可 mmap 且 PLE1 头校验通过（结果缓存，首次调用后固定）
bool probe();

/// 最近一次 probe()/run() 失败的真实原因（中文，可直接上页面）。
/// 以前一律报「未烧录或 PLE1 校验失败」，把「seq 开太大导致 PSRAM 不足」
/// 说成了烧录问题，10.9 实测排查被带偏过。
const char* failReason();

/// 丢开已加载的模型（上传新模型后调用，下次生成会重新 mmap + 校验）
void reset();

/// 按 model 分区头部推算「这份模型应有的字节数」（0 = 头无法解析）。
/// 用途：上传完整性校验。**必须要有** —— readInfo() 只看前 40 字节头，
/// 所以一个被截断的模型照样报 ok=true/seq=512，而正文可能只写了一半，
/// 加载后推理输出全是碎片（踩过：误判成"引擎在 seq512 下有 bug"，查了很久）。
size_t modelBytes();

/// 只读模型分区头部，不做 mmap / 不分配 PSRAM —— 给「模型」页面显示用。
struct Info {
  bool     ok        = false;   // 分区存在 && magic == PLE1
  bool     partFound = false;   // 分区表里有 model
  unsigned partBytes = 0;       // 分区大小
  int      vocab = 0, dim = 0, layers = 0, heads = 0;
  int      ffn = 0, ple = 0, seq = 0, group = 0;
  float    rope = 0;
};
Info readInfo();

/// 把 UTF-8 文本切成词表 token（贪心最长匹配）。
/// 仓库只带解码表（vocab.h：id → 字节），没有 BPE merge 表，所以这里用
/// 「在词表里找最长的、能匹配当前位置的条目」近似 BPE —— 中文单字和常见
/// 双字词基本都在词表里，对"给个故事开头"这种用途足够。
/// 返回 token 个数（0 = 一个都没匹配上）。
int tokenize(const char* utf8, int* out, int cap);

/// 请求停止当前生成（下一次采样前生效，通常 100ms 内就停下来）。
/// 线程安全：只写一个 volatile 标志，web 线程可以直接调。
/// 停下来时 run() 正常返回，已经吐出去的字全部保留（不丢已生成的文本）。
void requestStop();

/// 清掉停止请求（新任务开跑前调一次，别让上一轮的暂停把下一轮也停了）
void clearStop();

/// 「一直写」模式：true = 忽略结束符，一路写到 token 上限。
/// 为什么需要：这个模型学的是儿童小故事（100~200 字），写完就自己打 EOT，
/// 于是每次都要用户手动"继续"。打开这个开关就彻底不理 EOT，一次写到底。
/// 代价：越过它认为的"故事结尾"之后，内容会开始松散（可能另起一段/跑题）。
void setNoEot(bool on);
bool noEot();

/// 查询是否有人在请求停止（给工作线程内部用，不需要外部调）
bool stopRequested();

/// 阻塞式生成（必须在云端工作线程里调用）。
/// prompt/prompt_n：开头 token（来自 tokenize；0 个则用内置默认开头）。
/// n_tokens：最多续写多少个 token（上限）。
/// min_bytes：**字数保底**（UTF-8 字节数）。没写够之前，采样时直接排除
///            结束符，避免刚开个头就"写完"（中文 1 字 = 3 字节，
///            300 字节 ≈ 100 个汉字）。
/// on_token：每解出一个 token 回调一次（UTF-8 字节，通常整字符）。
bool run(const int* prompt, int prompt_n, int n_tokens, size_t min_bytes,
         void (*on_token)(const uint8_t* data, size_t len, void* ctx),
         void* ctx,
         unsigned long* out_ms, int* out_tokens);

} // namespace llmstory
