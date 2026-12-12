/**
 * llm_story.cpp — 本地故事机：把上游 main.c 的推理流程包成「跑一次」的形式
 *
 * 上游（yuexiajiayan/esp32-ai-idf）在 app_main 里一次做完：mmap 模型分区 →
 * PSRAM 分配 → int8 输出头暂存（双核）→ 生成 200 token。这里拆成两步：
 *   probe()  = mmap + llm_load + 头校验（懒加载，只做一次）
 *   run()    = 复用上游生成循环，token 通过回调交给 web 层广播
 *
 * 与上游的差异：
 *  - 不再 while(1) 卡死：分配失败返回 false，让 web 层报错
 *  - IDF 4.4（Arduino 内核）的 mmap 句柄类型是 uint32，4.x/5.x 走条件编译
 *  - 输出日志用本工程的 LOGE/LOGI（logbus.h），不是 IDF 的 ESP_LOGx
 */
#include "llm_story.h"
#include "../config.h"

#if CFG_SOC_S3

#include "llm.h"
#include "vocab.h"
#include "../logbus.h"
#include <esp_partition.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <esp_task_wdt.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

// ---- mmap 兼容：IDF 5 才有 esp_partition_mmap_handle_t / ESP_PARTITION_MMAP_DATA
#include <esp_idf_version.h>
#if ESP_IDF_VERSION_MAJOR < 5
typedef spi_flash_mmap_handle_t esp_partition_mmap_handle_t;
#define ESP_PARTITION_MMAP_DATA SPI_FLASH_MMAP_DATA
#endif

// ---- 模型状态（懒加载一次，进程内常驻）------------------------------------
static Model s_model;
static Scratch s_scratch;
static const uint8_t* s_base = nullptr;
static uint8_t* s_psCopy = nullptr;             // 模型在 PSRAM 里的副本（非空则用的是副本）
static esp_partition_mmap_handle_t s_map = 0;   // 4.4 里是 uint32 句柄，不能赋 nullptr
static bool s_loaded = false;
static bool s_tried = false;
/* 最近一次 ensure_loaded() 失败的真实原因。web 层报错要拿它区分：
   以前 PSRAM 不足（seq 开太大）也报「未烧录或 PLE1 校验失败」，纯属误导（10.9 实测踩过）。 */
static const char* s_failReason = "模型未初始化";

/* 「暂停」用的停止标志。web 线程收到 llm_stop 就置 true，生成循环每次
   采样前查一次。生成一 token 约 120ms，所以最迟下一拍就停 —— 用户感知是
   "立刻停"。注意是 volatile：两个线程读写，别让编译器把它缓存在寄存器里。 */
static volatile bool s_stopReq = false;

/* 注意：这几个必须写在 namespace llmstory 里。写到文件作用域会变成
   全局的 requestStop()，和头文件里声明的 llmstory::requestStop() 对不上，
   链接期直接 undefined reference（nm 一看就露馅：符号名没有 llmstory:: 前缀）。 */
namespace llmstory {
void requestStop() { s_stopReq = true; }
void clearStop()   { s_stopReq = false; }
bool stopRequested() { return s_stopReq; }

/* 「一直写」：忽略 EOT，写到 token 上限为止。
   顺手把上一轮遗留的停止标志也清了 —— 开新模式等于是新一轮，别被上一轮的暂停带走。 */
static volatile bool s_noEot = false;
void setNoEot(bool on) { s_noEot = on; if (on) s_stopReq = false; }
bool noEot() { return s_noEot; }
} // namespace llmstory

// ---- int8 输出头（照搬上游 main.c：双核并行 matvec）-----------------------
// 注意：int8 暂存要求「输出头输入维」≤ HEAD_ACT_MAX（上游按 d_model≤128 写死）。
// 训练出来的模型若更宽，就退回 llm.h 自带的浮点 matvec，绝不让缓冲区溢出。
#define HEAD_ACT_MAX 128
static bool s_head_int8 = false;
static int8_t* s_head_w8 = nullptr;
static float* s_head_scale8 = nullptr;
static int s_head_rows = 0, s_head_cols = 0;
static int8_t s_head_actq[HEAD_ACT_MAX];
static float s_head_acts = 0.f;

static TaskHandle_t s_head_worker = nullptr;
static TaskHandle_t s_infer_task = nullptr;
static float* volatile s_job_y = nullptr;
static volatile int s_job_split = 0;

static inline int32_t dot_i8(const int8_t* a, const int8_t* b, int n) {
  int32_t acc = 0;
  for (int i = 0; i < n; i++) acc += (int32_t)a[i] * (int32_t)b[i];
  return acc;
}

static void head_rows_range(float* y, int r0, int r1) {
  for (int r = r0; r < r1; r++)
    y[r] = (float)dot_i8(s_head_actq, s_head_w8 + (size_t)r * s_head_cols, s_head_cols)
           * s_head_scale8[r] * s_head_acts;
}

static void head_worker_main(void* arg) {
  (void)arg;
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    head_rows_range(s_job_y, 0, s_job_split);
    xTaskNotifyGive(s_infer_task);
    vTaskDelay(1);
  }
}

static void head_matvec_int8(const QT* t, const float* x, float* y) {
  (void)t;
  // 量化激活一次，双核各算一半行（上游原逻辑；quantize_act 来自 llm.h）
  quantize_act(x, s_head_cols, s_head_actq, &s_head_acts);
  s_job_y = y;
  s_job_split = s_head_rows / 2;
  xTaskNotifyGive(s_head_worker);
  head_rows_range(y, s_job_split, s_head_rows);
  ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
}

static void* ps_alloc(size_t n) {
  return heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
}

static float* psf(size_t bytes) {          // C++ 里 void* 不能隐式转 float*
  return (float*)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
}

/* 按 PLE1 头部算出一份模型的**精确字节数**。
   布局与 llm.h 的 llm_load 严格一致：40 字节头 + 固定顺序的张量。
     Q(rows,cols) = 4 + rows*ceil(cols/2) + rows*ceil(cols/group)*2
     F(n)        = n*4                                        */
static size_t ple1Bytes(const uint8_t* base) {
  uint32_t magic; memcpy(&magic, base, 4);
  if (magic != 0x504C4531u) return 0;
  int32_t hv[8]; memcpy(hv, base + 4, 32);
  int V = hv[0], D = hv[1], L = hv[2], F = hv[4], P = hv[5], G = hv[7];
  if (V <= 0 || D <= 0 || L <= 0 || F <= 0 || P <= 0 || G <= 0) return 0;
  size_t n = 40;
  auto q = [&](int rows, int cols) {
    size_t rowb = (size_t)(cols + 1) / 2;
    size_t grp  = (size_t)(cols + G - 1) / G;
    n += 4 + (size_t)rows * rowb + (size_t)rows * grp * 2;
  };
  auto f = [&](int cnt) { n += (size_t)cnt * 4; };
  q(V, D); q(L * P, D); f(P); q(V, L * P);
  for (int i = 0; i < L; i++) {
    f(D); q(3 * D, D); q(D, D); f(D);
    q(F, D); q(F, D); q(D, F); q(P, D); q(D, P); f(D);
  }
  f(D);
  return n;
}

static bool ensure_loaded() {
  if (s_loaded) return true;
  if (s_tried) return false;
  s_tried = true;

  const esp_partition_t* part = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "model");
  if (!part) { s_failReason = "分区表里没有 model 分区"; LOGE("%s", s_failReason); return false; }

  esp_err_t err = esp_partition_mmap(part, 0, part->size,
                                     ESP_PARTITION_MMAP_DATA,
                                     (const void**)&s_base, &s_map);
  if (err != ESP_OK) { s_failReason = "model 分区 mmap 失败"; LOGE("%s: %d", s_failReason, err); return false; }

  /* 把模型从 flash **整份搬进 PSRAM**，推理期间不再走 flash。
     为什么必须这么做：原来直接 mmap 用，每个 token 要从 flash 读 ~750KB 权重，
     和 WiFi 抢同一条 MSPI 总线 —— 实测生成期间 ping 从 91ms 飙到 1346ms、
     丢包 10%、HTTP 探测超时 6 秒，表现就是"推理跑着跑着设备断了"。
     搬到 PSRAM 后 flash 总线空闲，网络栈不再被饿死。
     （上游原版就是这么设计的：weights staged in PSRAM。） */
  size_t mbytes = ple1Bytes(s_base);
  if (mbytes == 0) {
    s_failReason = "不是 PLE1（未烧模型或烧错文件）";
    LOGE("%s", s_failReason);
    return false;
  }
  if (mbytes > part->size) {
    s_failReason = "模型长度超出分区（数据损坏/截断）";
    LOGE("%s: %u > %u", s_failReason, (unsigned)mbytes, (unsigned)part->size);
    return false;
  }

  uint8_t* copy = (uint8_t*)ps_alloc(mbytes);
  if (copy) {
    memcpy(copy, s_base, mbytes);
#if ESP_IDF_VERSION_MAJOR >= 5
    esp_partition_munmap(s_map);
#else
    spi_flash_munmap(s_map);
#endif
    s_map = 0;
    s_base = copy;
    s_psCopy = copy;
    LOGI("模型已搬进 PSRAM：%u KB（推理期间不再占用 flash 总线）",
         (unsigned)(mbytes / 1024));
  } else {
    LOGW("PSRAM 不足，模型继续走 flash mmap（网络可能被拖慢）");
  }

  if (llm_load(s_base, &s_model) != 0) {
    s_failReason = "PLE1 头校验失败";
    LOGE("%s", s_failReason);
    return false;
  }

  Cfg* c = &s_model.c;
  LOGI("本地模型: V=%d D=%d L=%d H=%d F=%d P=%d S=%d",
       c->vocab, c->dim, c->n_layers, c->n_heads, c->ffn, c->ple_dim, c->seq_len);

  // 输出行数截到词表大小，int8 暂存进 PSRAM（上游 stage_head_int8 原逻辑）
  s_model.tok_emb.rows = VOCAB_N;
  s_head_rows = s_model.tok_emb.rows;
  s_head_cols = s_model.tok_emb.cols;
  if (s_head_cols <= HEAD_ACT_MAX) {
    s_head_w8 = (int8_t*)ps_alloc((size_t)s_head_rows * s_head_cols);
    s_head_scale8 = psf((size_t)s_head_rows * sizeof(float));
    if (s_head_w8 && s_head_scale8) {
      for (int r = 0; r < s_head_rows; r++) {
        const uint8_t* row = s_model.tok_emb.codes + (size_t)r * s_model.tok_emb.row_bytes;
        int8_t* dst = s_head_w8 + (size_t)r * s_head_cols;
        for (int j = 0; j < s_head_cols; j++) {
          uint8_t byte = row[j >> 1];
          int code = (j & 1) ? (byte >> 4) : (byte & 0xF);
          dst[j] = (int8_t)(code - 8);
        }
        s_head_scale8[r] = half2float(s_model.tok_emb.scales[(size_t)r * s_model.tok_emb.n_groups]);
      }
      s_head_int8 = true;
      s_model.head_matvec = head_matvec_int8;
      s_infer_task = xTaskGetCurrentTaskHandle();
      if (xTaskCreatePinnedToCore(head_worker_main, "llmhead", 4096, nullptr, 2,
                                  &s_head_worker, 1) != pdPASS) {
        LOGE("输出头工作线程创建失败");
        s_head_int8 = false;
        s_model.head_matvec = nullptr;
      }
    } else {
      LOGW("PSRAM 不够暂存 int8 输出头，改用浮点 matvec（会慢一些）");
    }
  } else {
    LOGW("输出头输入维 %d > %d，跳过 int8 暂存，用浮点 matvec", s_head_cols, HEAD_ACT_MAX);
  }

  // 推理暂存区（上游 main.c 同款，全部在 PSRAM）
  int D = c->dim, Lx = c->n_layers, P = c->ple_dim, F = c->ffn, V = c->vocab, S = c->seq_len;
  bool bad = false;
  auto need = [&](float* p) { if (!p) bad = true; return p; };
  s_scratch.x      = need(psf(D * 4));
  s_scratch.h      = need(psf((F > D ? F : D) * 4));
  s_scratch.qkv    = need(psf(3 * D * 4));
  s_scratch.att    = need(psf(D * 4));
  s_scratch.g1     = need(psf(F * 4));
  s_scratch.g2     = need(psf((P > F ? P : F) * 4));
  s_scratch.ple    = need(psf(Lx * P * 4));
  s_scratch.tmpP   = need(psf(Lx * P * 4));
  s_scratch.trow   = need(psf(Lx * P * 4));
  s_scratch.logits = need(psf(V * 4));
  s_scratch.scores = need(psf(S * 4));
  s_scratch.kcache = need(psf((size_t)Lx * S * D * 4));
  s_scratch.vcache = need(psf((size_t)Lx * S * D * 4));
  if (bad) {
    s_failReason = "PSRAM 不足（推理暂存）—— 模型 seq/维度开太大";
    LOGE("%s: S=%d L=%d D=%d，约需 kv %u KB", s_failReason, S, Lx, D,
         (unsigned)((size_t)2 * Lx * S * D * 4 / 1024));
    return false;
  }
  /* 滑动窗口 KV cache（11.0）：sink 槽固定 + 环形复用剩余槽位。
     S-K 必须 > 0，所以 seq_len <= 1 的老模型退回经典模式（kv_sink=0）。 */
  s_scratch.kv_sink = (S > CFG_LLM_KV_SINK + 1) ? CFG_LLM_KV_SINK : 0;

  s_loaded = true;
  LOGI("本地故事机就绪（PSRAM 余 %u KB）",
       (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
  return true;
}

namespace llmstory {

bool probe() { return ensure_loaded(); }

const char* failReason() { return s_failReason; }

void reset() {
  // 上传新模型后：把映射/缓存丢掉，下次 probe() 重新 mmap 并校验。
  // PSRAM 里那几块暂存直接 free（不 free 的话换尺寸的模型会越占越多）。
#if ESP_IDF_VERSION_MAJOR >= 5
  if (s_map) { esp_partition_munmap(s_map); s_map = 0; }
#else
  if (s_map) { spi_flash_munmap(s_map); s_map = 0; }   // IDF 4.4 的名字
#endif
  s_base = nullptr;
  if (s_psCopy) { free(s_psCopy); s_psCopy = nullptr; }   // 放掉 PSRAM 里的模型副本
  if (s_head_worker) { vTaskDelete(s_head_worker); s_head_worker = nullptr; }
  if (s_head_w8) { free(s_head_w8); s_head_w8 = nullptr; }
  if (s_head_scale8) { free(s_head_scale8); s_head_scale8 = nullptr; }
  float* bufs[] = {s_scratch.x, s_scratch.h, s_scratch.qkv, s_scratch.att,
                   s_scratch.g1, s_scratch.g2, s_scratch.ple, s_scratch.tmpP,
                   s_scratch.trow, s_scratch.logits, s_scratch.scores,
                   s_scratch.kcache, s_scratch.vcache};
  for (auto* b : bufs) if (b) free(b);
  memset(&s_scratch, 0, sizeof(s_scratch));
  s_head_int8 = false;
  s_loaded = false;
  s_tried = false;
  LOGI("本地故事模型已卸载缓存（下次生成重新加载）");
}

size_t modelBytes() {
  const esp_partition_t* part = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "model");
  if (!part) return 0;
  uint8_t hdr[40];
  if (esp_partition_read(part, 0, hdr, sizeof(hdr)) != ESP_OK) return 0;
  return ple1Bytes(hdr);
}

Info readInfo() {
  Info i;
  const esp_partition_t* part = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "model");
  if (!part) return i;
  i.partFound = true;
  i.partBytes = part->size;

  uint8_t hdr[40];
  if (esp_partition_read(part, 0, hdr, sizeof(hdr)) != ESP_OK) return i;
  uint32_t magic; memcpy(&magic, hdr, 4);
  if (magic != 0x504C4531u) return i;          // "PLE1"
  int32_t v[8]; memcpy(v, hdr + 4, 32);
  memcpy(&i.rope, hdr + 36, 4);
  i.vocab = v[0]; i.dim = v[1]; i.layers = v[2]; i.heads = v[3];
  i.ffn = v[4]; i.ple = v[5]; i.seq = v[6]; i.group = v[7];
  // 明显不合理的头（空分区全 0xFF 之类）也不算 ok
  i.ok = (i.vocab > 0 && i.vocab <= 65536 && i.dim > 0 && i.layers > 0 && i.seq > 0);
  return i;
}

/* 贪心最长匹配分词。
   仓库只提供解码表（vocab.h: VOCAB_OFF[k]..VOCAB_OFF[k+1] 是 token k 的字节），
   没带 BPE merge 表，所以反过来用：从当前位置开始，在 4096 个条目里找**能完整
   匹配且最长**的那个，切一个出来，往后走。
   4096 条 × 最长几字节，短句（十几个字）在 240MHz 上是毫秒级，没必要建索引。 */
int tokenize(const char* utf8, int* out, int cap) {
  if (!utf8 || !out || cap <= 0) return 0;
  size_t len = strlen(utf8);
  size_t pos = 0;
  int n = 0;
  while (pos < len && n < cap) {
    int best = -1;
    size_t best_len = 0;
    for (int t = 0; t < VOCAB_N; t++) {
      size_t tlen = (size_t)(VOCAB_OFF[t + 1] - VOCAB_OFF[t]);
      if (tlen == 0 || tlen <= best_len) continue;
      if (pos + tlen > len) continue;
      if (memcmp(VOCAB_BLOB + VOCAB_OFF[t], utf8 + pos, tlen) == 0) {
        best = t; best_len = tlen;      // 记最长的
      }
    }
    if (best < 0 || best_len == 0) {
      // 词表里没有这个字节序列（罕见字/表情）：跳过 1 个字节继续，
      // 不要整体失败——能分多少算多少
      pos += 1;
      continue;
    }
    out[n++] = best;
    pos += best_len;
  }
  return n;
}

bool run(const int* prompt, int prompt_n, int n_tokens, size_t min_bytes,
         void (*on_token)(const uint8_t*, size_t, void*),
         void* ctx,
         unsigned long* out_ms, int* out_tokens) {
  *out_ms = 0; *out_tokens = 0;
  if (!ensure_loaded()) return false;
  if (n_tokens < 1) n_tokens = 1;
  if (n_tokens > 2000) n_tokens = 2000;
  /* 长度上限：10.9 及以前就是模型的 seq_len（实测 seq=896 已顶到 8MB PSRAM 天花板）。
     11.0 起 KV cache 走滑动窗口，PSRAM 占用与长度解耦，可以写到 seq_len + CFG_LLM_KV_EXTRA。
     真正的上限在下面的 maxPos（用 Cfg* c 声明后才能算）。 */
  // 字数保底不能超过上限：按中文 1 字≈3 字节、1 token 至少 1 字估算，
  // 保底最多占 n_tokens 的前 90%（留点余量给它自然收尾）
  size_t minCap = (size_t)n_tokens * 3 * 9 / 10;
  if (min_bytes > minCap) min_bytes = minCap;

  /* 解码策略：不是纯贪心。
     纯 argmax 在这个 TinyStories 模型上有三个明显毛病（实测）：
       1) 重复打转（"吃太多饼干…吃太多饼干…"）—— 没有重复惩罚
       2) 说话人错乱、句子僵 —— 永远走同一条最高概率路径
       3) 故事写完（模型输出 <|endoftext|>）后不停止，接着吐出训练集里
          下一段文本，看起来像"突然重新开头"
     所以这里用：重复惩罚 + top-k 采样 + 遇 EOT 停止。 */
  static constexpr int   EOT_ID     = 0;      // 本模型的 <|endoftext|>
  static constexpr float TEMP       = 0.8f;   // 采样温度
  static constexpr int   TOPK       = 40;     // 只在前 40 个候选里抽
  static constexpr float REP_PEN    = 1.35f;  // 重复惩罚系数
  static constexpr int   REP_WINDOW = 64;     // 看最近多少个 token

  Cfg* c = &s_model.c;
  int pos = 0, tok = 0;

  /* 滑动窗口模式（kv_sink>0）下 PSRAM 不再随长度涨，放开到 seq_len + EXTRA；
     经典模式（老模型 / seq 太小）行为完全不变。 */
  int maxPos = (s_scratch.kv_sink > 0) ? c->seq_len + CFG_LLM_KV_EXTRA : c->seq_len;

  /* 最近 token 环形缓冲，3-gram 去重要用它。定长 512：滑动窗口能写到 2000 token，
     存全量既费内存又没必要（去重只关心最近这几个字）。
     atSeq(i) 按「从最老到最新」的逻辑序取值。 */
  static int seqBuf[512];
  int sbN = 0, sbW = 0;
  auto pushSeq = [&](int t) { seqBuf[sbW] = t; sbW = (sbW + 1) & 511; if (sbN < 512) sbN++; };
  auto atSeq = [&](int i) { return seqBuf[(sbW - sbN + i + 512) & 511]; };

  /* 开头：优先用调用方给的 token。
     没有就现场分词——默认开头存的是**文本**而不是 token id：词表一旦重训，
     写死的 id 就全错了（上一版把「从前，有一个小女孩」写成 {403,262,619}，
     换词表后必然错位）。这里每次现分，永远跟当前 vocab.h 一致。 */
  static int def_ids[32];
  int ids_n = 0;
  const int* ids = prompt;
  if (prompt && prompt_n > 0) {
    ids_n = prompt_n;
  } else {
    ids_n = tokenize("芙桃", def_ids, 32);
    if (ids_n <= 0) ids_n = tokenize("从前，有一个小女孩", def_ids, 32);
    ids = def_ids;
  }
  if (ids_n > maxPos - 2) ids_n = maxPos - 2;           // 留出续写空间

  for (int i = 0; i < ids_n; i++) {
    tok = ids[i];
    if (tok < 0 || tok >= VOCAB_N) continue;
    pushSeq(tok);
    if (on_token) {
      const unsigned char* b = VOCAB_BLOB + VOCAB_OFF[tok];
      on_token(b, VOCAB_OFF[tok + 1] - VOCAB_OFF[tok], ctx);
    }
    llm_forward(&s_model, tok, pos++, &s_scratch);
  }

  // 最近 token 的环形缓冲（重复惩罚用）
  static int hist[REP_WINDOW];
  int histN = 0, histPos = 0;
  // top-k 候选
  static float topV[TOPK];
  static int   topI[TOPK];

  // 简单 xorshift：确定性（固定种子）便于复现，又比 rand() 快
  static uint32_t rngS = 0x9E3779B9u;
  auto nextRand = [&]() -> uint32_t {
    rngS ^= rngS << 13; rngS ^= rngS >> 17; rngS ^= rngS << 5; return rngS;
  };

  unsigned long t0 = millis();
  int decoded = 0;
  size_t emitted = 0;                 // 已输出字节数（字数保底用）
  /* 11.2：超长生成的「分段重启上下文」。滑窗写到 seq_len 附近会碎片化，
     与其硬滚窗口，不如收工重开：下一轮开头 token 直接续在已生成文本后，
     模型回到「短上下文」甜区质量，3-gram 去重靠 seqBuf 继续防复读。
     触发条件严格：必须开了 no_eot、确实写到窗口耗尽且还想继续。 */
  const int segBudget = c->seq_len - 2 - CFG_LLM_KV_SINK;
  static int s_restartCount = 0; s_restartCount = 0;   // 每次生成本地计数，日志核对分段次数
  bool hitEot = false;
  bool blocked = false;               // 本轮是否因保底而屏蔽过结束符
  s_stopReq = false;                  // 新一轮开始，清掉上一轮的停止请求
  bool hitStop = false;
  int segLeft = segBudget;
  for (int step = 0; step < n_tokens && pos < maxPos; step++) {
    if (s_noEot && segLeft <= 0) {      // 仅「一直写」才分段重启；普通短故事永不触发
      /* 重喂原始 prompt 当新开头（只走 forward 不重复 emit），pos 归零 →
         模型回到「短上下文」高质量区。3-gram 去重的 seqBuf 跨段保留，防复读。 */
      pos = 0;
      for (int i = 0; i < ids_n; i++) {
        if (ids[i] >= 0 && ids[i] < VOCAB_N) llm_forward(&s_model, ids[i], pos++, &s_scratch);
      }
      segLeft = segBudget;
      s_restartCount++;
      LOGI("滑窗分段重启 #%d（pos 归零重喂 prompt %d tok，sbN=%d）", s_restartCount, ids_n, sbN);
      continue;                         // 本拍只用于重启，不消耗 token 预算
    }
    segLeft--;
    // 0) 有人在点「暂停」→ 立刻收工。已经吐出去的字全部保留，不丢。
    if (s_stopReq) { hitStop = true; break; }
    float* lg = s_scratch.logits;

    // 1) 重复惩罚：最近出现过的 token 降权（正 logit 除，负 logit 乘）
    for (int k = 0; k < histN; k++) {
      int id = hist[k];
      if (id < 0 || id >= VOCAB_N) continue;
      if (lg[id] > 0) lg[id] /= REP_PEN; else lg[id] *= REP_PEN;
    }

    /* 2) 取 top-k（插入排序维护一个小表，V=4096 也就 16 万次比较，够快）。
          字数没到保底时，把结束符直接踢出候选 —— 这样模型想收尾也收不了，
          只能继续写，保证输出不会只有十几个字。 */
    // 没到保底字数、或者开了「一直写」→ 都把 EOT 踢出候选，不让它收尾
    const bool needMore = (emitted < min_bytes) || s_noEot;
    int kn = 0;
    for (int v = 0; v < VOCAB_N; v++) {
      if (needMore && v == EOT_ID) { blocked = true; continue; }
      float x = lg[v];
      if (kn < TOPK) {
        int j = kn++;
        while (j > 0 && topV[j - 1] < x) { topV[j] = topV[j - 1]; topI[j] = topI[j - 1]; j--; }
        topV[j] = x; topI[j] = v;
      } else if (x > topV[TOPK - 1]) {
        int j = TOPK - 1;
        while (j > 0 && topV[j - 1] < x) { topV[j] = topV[j - 1]; topI[j] = topI[j - 1]; j--; }
        topV[j] = x; topI[j] = v;
      }
    }

    /* 2b) 3-gram 禁止重复 —— 治「一句话打转」最有效的一招：
            某个候选会让 (前两 token + 它) 这个三连和历史里出现过的三连重合，
            就直接踢掉。放在 top-k 之后做（只看 40 个候选），
            否则 4096×512 次比较会把 7 tok/s 拖垮。 */
    if (sbN >= 2) {
      int keep = 0;
      const int a = atSeq(sbN - 2), b = atSeq(sbN - 1);
      for (int i = 0; i < kn; i++) {
        int v = topI[i];
        bool dup = false;
        for (int j = 0; j + 2 < sbN; j++) {
          if (atSeq(j) == a && atSeq(j + 1) == b && atSeq(j + 2) == v) { dup = true; break; }
        }
        if (dup) continue;                      // 会形成重复三连，丢掉
        topV[keep] = topV[i]; topI[keep] = v; keep++;
      }
      if (keep > 0) kn = keep;                  // 全被踢光就保留原候选（否则没得选）
    }

    if (kn == 0) {                   // 极端情况：退回原始 argmax（排除结束符）
      int best = 0; float bv = -1e30f;
      for (int v = 0; v < VOCAB_N; v++) {
        if (v == EOT_ID) continue;
        if (lg[v] > bv) { bv = lg[v]; best = v; }
      }
      kn = 1; topI[0] = best; topV[0] = bv;
    }

    // 3) top-k 上做 softmax（温度）后按累积概率抽样
    int pick = topI[0];
    if (kn > 1) {
      float mx = topV[0], sum = 0.f;
      for (int i = 0; i < kn; i++) { topV[i] = expf((topV[i] - mx) / TEMP); sum += topV[i]; }
      float r = (nextRand() % 1000000) / 1000000.0f * sum;
      float acc = 0.f;
      for (int i = 0; i < kn; i++) {
        acc += topV[i];
        if (r <= acc) { pick = topI[i]; break; }
      }
    }

    tok = pick;
    if (tok == EOT_ID) { hitEot = true; break; }     // 写够了才允许收尾

    size_t blen = VOCAB_OFF[tok + 1] - VOCAB_OFF[tok];
    if (tok < VOCAB_N && on_token) {
      const unsigned char* b = VOCAB_BLOB + VOCAB_OFF[tok];
      on_token(b, blen, ctx);
    }
    emitted += blen;
    pushSeq(tok);                                    // 供下一轮 3-gram 去重
    hist[histPos] = tok;
    histPos = (histPos + 1) % REP_WINDOW;
    if (histN < REP_WINDOW) histN++;

    llm_forward(&s_model, tok, pos++, &s_scratch);
    decoded++;
    vTaskDelay(pdMS_TO_TICKS(1));      // 喂看门狗（上游同款）
  }
  unsigned long ms = millis() - t0;
  *out_ms = ms;
  *out_tokens = decoded;
  s_stopReq = false;                  // 收工即清，别把标志留给下一轮
  LOGI("本地生成: prompt=%d + %d tokens / %u B / %lums（%.1f tok/s）%s%s%s",
       ids_n, decoded, (unsigned)emitted, ms, decoded * 1000.0f / (ms ? ms : 1),
       hitStop ? " [用户暂停]" : "",
       hitEot ? " [正常收尾]" : "",
       blocked ? " [保底字数生效，屏蔽过结束符]" : "");
  return true;
}

} // namespace llmstory

#else  /* !CFG_SOC_S3 —— 32E 空壳，零开销 */

namespace llmstory {
bool probe() { return false; }
void reset() {}
Info readInfo() { return Info(); }
int tokenize(const char*, int*, int) { return 0; }
void requestStop() {}
void clearStop() {}
bool stopRequested() { return false; }
void setNoEot(bool) {}
bool noEot() { return false; }
bool run(const int*, int, int, size_t, void (*)(const uint8_t*, size_t, void*), void*,
         unsigned long*, int*) { return false; }
} // namespace llmstory

#endif
