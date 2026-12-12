/* ==========================================================================
 *  ESP32 本地 AI 控制台 · 前端
 *  单文件零依赖：WebSocket 指令总线 + REST 上传兜底
 * ========================================================================== */
'use strict';

const $  = (s) => document.querySelector(s);
const $$ = (s) => Array.from(document.querySelectorAll(s));
const esc = (s) => String(s == null ? '' : s).replace(/[&<>"']/g,
  c => ({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));

/* ------------------------------ 主题 ------------------------------ */
const THEME_KEY = 'esp32.theme';
const THEME_MODES = ['auto', 'light', 'dark'];
const THEME_LABEL = { auto: '◐ 自动', light: '☼ 浅色', dark: '☾ 深色' };
const darkMQ = matchMedia('(prefers-color-scheme: dark)');

let themeMode = THEME_MODES.includes(localStorage.getItem(THEME_KEY))
  ? localStorage.getItem(THEME_KEY) : 'auto';

function resolveTheme(mode) {
  return mode === 'auto' ? (darkMQ.matches ? 'dark' : 'light') : mode;
}
function applyTheme(mode) {
  themeMode = mode;
  const t = resolveTheme(mode);
  document.documentElement.setAttribute('data-theme', t);
  const meta = document.querySelector('meta[name="theme-color"]');
  if (meta) meta.setAttribute('content', t === 'dark' ? '#0b0f16' : '#f1f5f9');
  const b = $('#btn-theme');
  if (b) b.textContent = THEME_LABEL[mode];
  localStorage.setItem(THEME_KEY, mode);
  applyDarkDim(t);
}

/* 深色模式基本是夜里用 → 顺手把板载灯压暗到 15%；切回浅色还原进入前的亮度。
   （用户 2026-11-16 要求）纯前端行为：亮度是设备端运行态、不写 NVS，
   所以在深色里手动调滑块也不会污染"进入前的值"，切回浅色照旧还原。 */
let briBeforeDark = null;
function applyDarkDim(t) {
  const el = $('#led-bri');
  if (!el) return;                       // 32E 上这块整块隐藏，直接跳过
  const val = $('#led-bri-val');
  if (t === 'dark') {
    if (briBeforeDark === null) briBeforeDark = +el.value;
    if (+el.value !== 15) {
      el.value = '15';
      if (val) val.textContent = '15';
      send({ t: 'led', bright: 15 }).catch(() => {});
    }
  } else if (briBeforeDark !== null) {
    const back = briBeforeDark;
    briBeforeDark = null;
    if (+el.value !== back) {
      el.value = String(back);
      if (val) val.textContent = String(back);
      send({ t: 'led', bright: back }).catch(() => {});
    }
  }
}
$('#btn-theme').onclick = () => {
  const i = THEME_MODES.indexOf(themeMode);
  applyTheme(THEME_MODES[(i + 1) % THEME_MODES.length]);
};
const onSysTheme = () => { if (themeMode === 'auto') applyTheme('auto'); };
if (darkMQ.addEventListener) darkMQ.addEventListener('change', onSysTheme);
else darkMQ.addListener(onSysTheme);
applyTheme(themeMode);

/* ------------------------------ 连接层 ------------------------------ */
const State = {
  token:  localStorage.getItem('esp32.token') || 'esp32',
  ws:     null,
  open:   false,
  retry:  0,
  pending:new Map(),          // id -> resolve
  seq:    0,
  lastStatus: null,
  classes: [],
  logs:   [],
};

// 云端模型（全部由云端 /models 拉取，无任何本地预设）
let cloudModelList = [];
let currentModel   = '';

function wsUrl() {
  const proto = location.protocol === 'https:' ? 'wss' : 'ws';
  return `${proto}://${location.host}/ws`;
}

function connect() {
  if (State.ws && (State.ws.readyState === 0 || State.ws.readyState === 1)) return;
  setNet(false);
  try { State.ws = new WebSocket(wsUrl()); State.wsAt = Date.now(); }
  catch (e) { scheduleReconnect(); return; }

  State.ws.onopen = () => {
    State.open = true; State.retry = 0; setNet(true);
    lastRxAt = Date.now();                 // 半死 TCP 检测的基准时间
    toast('已连接 ' + location.host, 'ok');
    send({ t: 'status' });
    refreshModelList(); refreshFiles();
  };
  State.ws.onclose = () => { State.open = false; setNet(false); scheduleReconnect(); };
  State.ws.onerror = () => { setNet(false); };
  State.ws.onmessage = (ev) => {
    lastRxAt = Date.now();
    dispatch(JSON.parse(ev.data));
  };
}

/* 强制换一条新连接。
   为什么不能只调 ws.close()：链路断掉时 close() 会让 socket 卡在 CLOSING(2)
   状态，onclose 永远不触发 → scheduleReconnect 不执行 → 界面显示"已连接"
   但收发全静默（实测卡了 265 秒都没恢复）。所以这里直接丢弃旧 socket、
   建一条新的，并把回调全部摘掉避免旧对象干扰。）
   顺带修一个问题：加载后重新加电，设备重启会让旧连接变僵尸。 */
function forceReconnect() {
  const old = State.ws;
  if (old) {
    try { old.onopen = old.onclose = old.onerror = old.onmessage = null; old.close(); } catch (_) {}
  }
  State.ws = null;
  State.open = false;
  lastRxAt = 0;
  setNet(false);
  connect();
}

/* 页面从后台切回前台时复位。
   Chrome 会冻结后台标签的定时器和网络（visibilityState==='hidden'），
   期间 WS 可能断、广播可能丢、storyBusy 可能停在 true。
   切回来的第一件事应该是"重新对齐真实状态"，而不是继续等一个不会来的回调。 */
document.addEventListener('visibilitychange', () => {
  if (document.visibilityState !== 'visible') return;
  // 卡住的生成状态复位（真正的结果看对话气泡，这里只解锁界面）
  if (storyBusy) { storyBusy = false; if (storyGuard) { clearTimeout(storyGuard); storyGuard = null; } }
  if (cloudPending) cloudStopTimer(null);
  // 连接可能已经死了：超过 20 秒没帧就换新连接
  if (!lastRxAt || Date.now() - lastRxAt > 20000) {
    console.warn('[ws] 切回前台且连接已静默，强制重连');
    forceReconnect();
  } else if (State.open) {
    send({ t: 'status' });        // 顺手刷新一下顶栏数据
  }
});

/* 半死连接看门狗：设备每几秒会推遥测/日志，正常时不会长时间一片安静。
   连续 45 秒收不到任何帧，就判定这条连接已经死了，直接换新的。 */
setInterval(() => {
  // socket 处于 CLOSING/CLOSED 也视为需要重连（onclose 可能永远不来）
  if (State.ws && (State.ws.readyState === 2 || State.ws.readyState === 3)) {
    console.warn('[ws] socket 处于关闭中/已关闭，强制重连');
    forceReconnect();
    return;
  }
  /* CONNECTING(0) 盲区（12.8）：设备重启瞬间打开页面，握手可能永远挂起——
     onclose 不触发 → scheduleReconnect 不排 → 界面永远「连接中」，
     连点「重连」都救不回来（实测复现）。握手超过 10 秒就强制换新连接。 */
  if (State.ws && State.ws.readyState === 0 && Date.now() - (State.wsAt || 0) > 10000) {
    console.warn('[ws] 握手 10 秒未完成，判定卡死，强制换新连接');
    forceReconnect();
    return;
  }
  if (!State.open || !State.ws || State.ws.readyState !== 1) return;
  if (!lastRxAt) return;
  if (Date.now() - lastRxAt > 45000) {
    console.warn('[ws] 45 秒没收到任何帧，判定半死连接，强制换新连接');
    forceReconnect();
  }
}, 10000);

function scheduleReconnect() {
  State.retry = Math.min(State.retry + 1, 6);
  const ms = 500 * State.retry;
  $('#btn-reconnect').textContent = `重连(${State.retry})`;
  setTimeout(connect, ms);
}

/* 本机这条 2.4G 链路常见「半死 TCP」：readyState 仍是 OPEN、send() 也不报错，
   但收发全静默 —— 后果是每个请求都静默超时，界面像卡死一样。
   对策：① 记录最后一次收到帧的时间；② 任何请求超时就主动关掉 WS 逼它重连。 */
let lastRxAt = 0;

/** 发一条指令；返回 Promise（WS 有回包时 resolve，否则 ack 超时） */
function send(obj, timeout = 15000) {
  obj.token = obj.token ?? State.token;
  if (!State.open || State.ws.readyState !== 1) {
    // REST 兜底
    return rest(obj, timeout);
  }
  const id = ++State.seq;
  obj._c = id;
  return new Promise((resolve) => {
    const timer = setTimeout(() => {
      State.pending.delete(id);
      resolve({ t: 'timeout' });
      /* 超时说明这条 WS 大概率已经半死。主动 close → onclose → 重连，
         否则后面每个请求都会同样静默超时（踩过：故事一直"发不出去"）。 */
      try { if (State.ws && State.ws.readyState === 1) State.ws.close(); } catch (_) {}
    }, timeout);
    State.pending.set(id, (msg) => { clearTimeout(timer); State.pending.delete(id); resolve(msg); });
    try { State.ws.send(JSON.stringify(obj)); }
    catch (e) { clearTimeout(timer); State.pending.delete(id); resolve({ t: 'error', msg: 'WS 发送失败' }); }
  });
}

async function rest(obj, timeout) {
  const ctl = new AbortController();
  const to  = setTimeout(() => ctl.abort(), timeout);
  try {
    // 发 JSON body：固件按 JSON 解析，任意字段（list/index/ssid/pass…）都能透传。
    // 旧的表单格式会把这些字段丢掉，导致保存静默失败。
    const r = await fetch('/api/cmd', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(obj),
      signal: ctl.signal
    });
    return await r.json();
  } catch (e) { return { t: 'error', msg: 'REST 失败 ' + e }; }
  finally { clearTimeout(to); }
}

function setNet(ok) {
  $('#netdot').classList.toggle('on', ok);
  $('#btn-reconnect').textContent = ok ? '重连' : '重连';
}

/* ------------------------------ 消息分发 ------------------------------ */
function dispatch(m) {
  // 关联请求-响应
  if (m._c && State.pending.has(m._c)) State.pending.get(m._c)(m);

  switch (m.t) {
    case 'hello':
      // 顶部：板子型号 + 版本号（不带 fw 前缀）
      $('#fwlabel').textContent = m.fw ? `${m.board || 'ESP32'} · ${m.fw}` : (m.board || 'ESP32');
      // 教程开头那句「哪块板」跟着实际板子走（WROOM-32E / S3 N16R8 写死在 HTML 里会过时）
      { const tb = $('#tut-board'); if (tb && m.board) tb.textContent = m.board; }
      // 本地故事机只在 S3 上存在（需要 PSRAM + model 分区）；按钮已去掉，靠指令触发
      storyAvailable = /S3/i.test(m.board || '');
      // 非 S3（没有 model 分区）→ 教程里本地故事那条也藏起来，别教用不了的功能
      { const ts = $('#tut-story'); if (ts) ts.style.display = storyAvailable ? '' : 'none'; }
      { const tu = $('#tut-story-up'); if (tu) tu.style.display = storyAvailable ? '' : 'none'; }
      /* 「开头」快捷按键同样只给 S3：32E 没有故事模型，填了也用不了。
         注意「续写字数上限」输入框现在在模型页 #card-story 里，由 renderLlmInfo
         按 l.part 统一显示/隐藏，这里不用再单独控制它。 */
      { const cs = $('#chip-story'); if (cs) cs.style.display = storyAvailable ? '' : 'none'; }
      { const lb = $('#led-bri-box'); if (lb) lb.style.display = storyAvailable ? '' : 'none'; }
      // 输入框不显示任何提示文字（占位文案已按要求去掉）
      { const tv = $('#tut-ver'); if (tv && m.fw) tv.textContent = String(m.fw).replace(/^beta\s*/i, ''); }
      break;
    case 'status':      renderStatus(m); break;
    case 'reply':       m.cloud ? renderCloudReply(m) : renderReply(m); break;
    case 'log':         appendLog(m.line); break;
    case 'event':       if (m.k === 'telemetry') renderTelemetry(m); break;
    case 'i2c':         $('#i2c-out').textContent = m.devices; break;
    case 'model':       renderModel(m); break;
    case 'train_start':    trainLog('▶ 训练开始…'); break;
    case 'train_progress': trainProgress(m); break;
    case 'train_done':     trainDone(m); break;
    case 'ota':            otaProgress(m.pct, m.bytes); break;
    case 'ota_done':       otaLog('✓ OTA 成功，设备重启中，页面会自动恢复'); break;
    case 'ota_fail':       otaLog('✗ OTA 失败，见设备日志'); break;
    case 'rebooting':      toast('设备重启中…', 'warn'); break;
    case 'cloud_models':   onCloudModels(m); break;
    case 'cloud_models_busy': toast('正在拉取，稍候…', 'warn'); break;
    case 'cloud_models_ack':  break;   // 已受理，等广播结果
    case 'cloud_ack':      break;   // 已受理（对话/测试），等云端线程广播结果
    case 'cloud_busy':     toast(m.msg || '云端线程忙，稍候…', 'warn'); break;
    case 'cloud_test':     onCloudTest(m); break;   // 测试连接结果（异步广播）
    case 'llm_ack':        break;   // 本地故事已受理，等 llm_start/tok/end
    case 'llm_start':      storyStart(); break;
    case 'llm_tok':        storyAppend(m.s); break;
    case 'llm_end':        storyEnd(m); break;
    case 'upload_done':    toast(`模型 ${m.path} 已${m.ok ? '启用' : '失败'}`, m.ok ? 'ok' : 'bad');
                           refreshModelList(); break;
    case 'error':       toast(m.msg || '错误', 'bad'); break;
    default:
      // 数组（model_list / fs_list 直接回数组）
      if (Array.isArray(m)) return;
      if (m.t !== 'ack' && m.t !== 'timeout') console.log('未处理消息', m);
  }
}

/* ---------------------- 本地故事机（S3 离线 LLM） ----------------------
   固件流程：llm_gen → llm_ack → 云端线程逐个广播 llm_tok → llm_end(统计)。
   token 是词表里的原始字节，按到达顺序拼进同一个气泡；
   输出是"打碎的故事"（自检模型，随机权重），换真实模型后才有连贯故事。

   推理时间：像其他回复一样把「耗时」写进 meta ——
     · 生成中每 500ms 刷新「推理中 · 3.2s · 38 tok」
     · 结束时给「推理 22.66s · 160 tok · 7.1 tok/s · 首字 0.42s」 */
let storyEl = null, storyText = '';
let storyT0 = 0, storyFirstTok = 0, storyN = 0, storyTimer = null;
let storyBusy = false;        // 生成中（防重入；storyEnd 里解锁）
let storyGuard = null;        // 解锁安全网（广播丢失时不至于永久卡住）

/* 目标字数（用户在 #story-chars 里填的汉字数）。空/非法返回 0，
   固件那侧 0 表示"用默认 300 token"。范围夹到 [50, 800] 字。 */
function storyCharTarget() {
  const el = $('#story-chars');
  if (!el) return 0;
  const v = parseInt(el.value, 10);
  if (!v || isNaN(v)) return 0;
  return Math.max(50, Math.min(800, v));
}

/* 暂停按钮只在生成中出现；停之后由 storyEnd 收掉 */
function setStopBtn(show) {
  const b = $('#chatstop');
  if (b) b.style.display = show ? '' : 'none';
}

/* 点「暂停」→ 给固件发 llm_stop，生成循环下一拍就收工。
   这里**不直接清 storyBusy**：真正结束以固件回的 llm_end 为准（storyEnd 会解锁并
   收掉按钮）。只把按钮先变灰防止连点。如果 llm_end 迟迟不来，storyGuard 会兜底。 */
{
  const stop = $('#chatstop');
  if (stop) stop.onclick = async () => {
    if (!storyBusy) return;
    stop.disabled = true;
    try { await send({ t: 'llm_stop', token: State.token }, 8000); } catch (_) {}
    toast('已请求暂停，正在收尾…', 'warn');
    setTimeout(() => { stop.disabled = false; }, 1500);
  };
}

function storyMetaTick() {
  if (!storyEl) return;
  const sec = (performance.now() - storyT0) / 1000;
  const stats = `推理中 ${sec.toFixed(1)}s · ${storyN} tok`;
  // 发送键下方：上行耗时实时走，下行来源固定为「本地·故事模型」
  setMeta(stats, '本地·故事模型');
  const meta = storyEl.querySelector('.meta');
  if (meta) meta.textContent = `本地·故事模型 · ${stats}`;
}

function storyStart() {
  storyText = '';
  storyN = 0;
  storyFirstTok = 0;
  storyT0 = performance.now();
  storyEl = chatBubble('ai', '', '本地·故事模型 · 推理中…');
  setMeta('推理中 0.0s · 0 tok', '本地·故事模型');
  storyTimer = setInterval(storyMetaTick, 500);
}

function storyAppend(s) {
  if (!storyEl) storyStart();
  if (!storyFirstTok) storyFirstTok = performance.now();
  storyN++;
  storyText += s || '';
  const body = storyEl.querySelector('.body');
  if (body) { body.textContent = storyText; }
  const box = $('#chatlog');
  if (box) box.scrollTop = box.scrollHeight;
}

function storyEnd(m) {
  if (storyTimer) { clearInterval(storyTimer); storyTimer = null; }
  storyBusy = false;                        // 解锁，允许下一段
  setStopBtn(false);                         // 生成结束，收起暂停按钮
  if (storyGuard) { clearTimeout(storyGuard); storyGuard = null; }
  if (!storyEl) {
    // 结束后才到的统计（比如模型没加载成功，只有 error 广播）
    return;
  }
  const ttft = storyFirstTok ? (storyFirstTok - storyT0) / 1000 : 0;
  const stats = (m && m.ok)
    ? `推理 ${(m.ms / 1000).toFixed(2)}s · ${m.toks} tok · ${m.tps} tok/s`
      + (ttft ? ` · 首字 ${ttft.toFixed(2)}s` : '')
    : '本地生成失败';
  setMeta(stats, '本地·故事模型');               // 上：耗时；下：来源
  const meta = storyEl.querySelector('.meta');
  if (meta) {
    meta.textContent = (m && m.ok) ? `本地·故事模型 · ${stats}` : '芙桃讲故事失败（看「日志」页）';
  }
  if (storyText) addCopyBtn(storyEl, storyText);
  storyEl = null;
}

/* ---------------------- 故事开头识别 ----------------------
   两种触发方式（都不用手点按钮）：
     1) 显式指令前缀：「开头：小明和小狗」/「开头 小明和小狗」/「故事：…」
        —— 前缀会被剥掉，后面的文字当开头；只发前缀则用默认开头
     2) 兜底：本地意图引擎回 unknown（听不懂），且这台板子有故事模型时，
        把原句当故事开头自动续写
   云端模式下不启用（云端那是真对话，不认识的就让模型回答）。 */
const STORY_PREFIX_RE = /^\s*(?:开头|故事|story)\s*[：:]\s*([\s\S]*)$/i;
const STORY_PREFIX_RE2 = /^\s*(?:开头|故事|story)\s+([\s\S]+)$/i;

function parseStoryPrefix(text) {
  const m = STORY_PREFIX_RE.exec(text) || STORY_PREFIX_RE2.exec(text);
  if (!m) return null;
  return (m[1] || '').trim();      // 空串 = 用固件默认开头（芙桃）
}

// 这台板子有没有本地故事模型（S3 才有；靠 hello 帧 + status.llm 判断）
let storyAvailable = false;

// 真正发起一次本地故事生成；prompt 为空则用固件默认开头（芙桃）
async function startStory(prompt, echoPrompt) {
  if (!storyAvailable) {
    toast('这块板没有本地故事模型（需要 S3）', 'warn');
    return;
  }
  if (storyBusy) { toast('上一段还在生成，稍等', 'warn'); return; }
  /* prompt 为空是合法的：用户只发了「开头：」→ 固件按内置默认开头「芙桃」写。
     触发续写的前提是**走了「开头：」前缀**（doChat 的 parseStoryPrefix 判定），
     不是"必须有内容"，所以这里不拦空串。 */
  if (echoPrompt) chatBubble('me', esc(prompt), '开头 → 本地故事');
  storyBusy = true;
  setStopBtn(true);                    // 生成中才显示「暂停」
  /* 安全网：正常情况下 llm_end 广播会解锁；但广播可能因断线丢失，
     那样 storyBusy 会永久卡 true，之后再也发不出故事（踩过这个坑）。
     这里兜一个 3 分钟上限，到点强制解锁。 */
  if (storyGuard) clearTimeout(storyGuard);
  storyGuard = setTimeout(() => { storyBusy = false; setStopBtn(false); storyGuard = null; }, 180000);
  try {
    /* 目标字数由用户定（#story-chars），固件按「≈1.8 字/token」换算成 token 上限，
       并据此抬高字节保底。留空则用默认 300 token。 */
    const chars = storyCharTarget();
    /* 「一直写」勾上 → 让固件忽略结束符，一路写到字数上限，不用手动催"继续"。 */
    const noEot = !!($('#story-noeot') && $('#story-noeot').checked);
    const r = await send({ t: 'llm_gen', chars, no_eot: noEot, text: prompt }, 20000);
    if (!r || (r.t !== 'llm_ack' && r.t !== 'cloud_busy')) {
      storyBusy = false;
      toast((r && r.msg) || '本地故事发起失败', 'bad');
      return;
    }
    if (r.t === 'cloud_busy') {
      storyBusy = false;
      toast(r.msg || '忙，稍候', 'warn');
    }
  } catch (e) {
    storyBusy = false;
    toast('本地故事发起失败：' + e, 'bad');
  }
}

/* ---------------------- 本地故事模型（模型页） ----------------------
   模型信息来自 status.llm（固件读 model 分区头部，不做 mmap）；
   上传走 /api/model_upload（只写 model 分区），用 XHR 才能拿到上传进度。
   和 OTA 彻底分开：OTA 页只认固件/全量包，模型只在这里升级。 */
function renderLlmInfo(m) {
  const el = $('#llm-info');
  if (!el) return;
  const l = (m && m.llm) || null;
  /* 没有 model 分区（WROOM-32E）→ 整块卡片直接收起来。
     32E 上没有这个功能，留着只会让人以为"坏了"。 */
  const card = $('#card-story');
  if (!l || !l.part) {
    if (card) card.style.display = 'none';
    return;
  }
  if (card) card.style.display = '';
  // 这张卡片只在有 model 分区的板子（S3）上出现，所以 storyAvailable 也据此确定
  storyAvailable = true;
  if (!l.ok) {
    el.innerHTML = '<tr><td>状态</td><td class="bad">分区存在但没有合法模型（magic 不是 PLE1）</td></tr>'
      + `<tr><td>分区</td><td>${fmtBytes(l.partKB * 1024)}</td></tr>`;
    return;
  }
  el.innerHTML = [
    ['状态', '已就绪'],
    ['词表', l.vocab + ' token'],
    ['结构', `D=${l.dim} · L=${l.layers} · H=${l.heads} · FFN=${l.ffn} · PLE=${l.ple}`],
    ['上下文', l.seq + ' token'],
    ['分区', fmtBytes(l.partKB * 1024)],
  ].map(([k, v]) => `<tr><td>${esc(k)}</td><td>${esc(v)}</td></tr>`).join('');

  /* 设备页字数框旁的提示：从模型真实 seq_len 推算上限，换模型后自动更新
     （以前写死"256 token…最多400字"，换新模型就成了假信息）。
     经验换算：去掉开头约占 6 token，再按 ≈1.6 字/token（中文 BPE 实测）。 */
  {
    const note = $('#story-seq-note');
    const maxChars = Math.max(60, Math.round((l.seq - 6) * 1.6));
    if (note) note.textContent =
      `当前模型上下文 ${l.seq} token，去掉开头大约最多 ${maxChars} 字。`;
    // 字数框上限也跟着模型走，免得设个远超上下文的目标误导用户
    const sc = $('#story-chars');
    if (sc) {
      sc.max = String(Math.min(2000, Math.max(200, maxChars)));
      if (+sc.value > +sc.max) sc.value = sc.max;
    }
  }
}

$('#llm-upload').onclick = () => {
  const f = $('#llm-file').files[0];
  const out = $('#llm-out');
  if (!f) return toast('先选一个 model.bin', 'warn');
  if (f.size < 40) return toast('文件太小，不是模型', 'bad');
  $('#llm-prog').style.width = '0%';
  out.textContent = `上传 ${f.name}（${fmtBytes(f.size)}）…`;

  const xhr = new XMLHttpRequest();
  xhr.open('POST', '/api/model_upload?token=' + encodeURIComponent(State.token));
  xhr.upload.onprogress = (e) => {
    if (!e.lengthComputable) return;
    const pct = Math.round(e.loaded * 100 / e.total);
    $('#llm-prog').style.width = pct + '%';
    if (pct % 10 === 0) out.textContent = `上传中 ${pct}%  ${fmtBytes(e.loaded)}/${fmtBytes(e.total)}`;
  };
  xhr.onload = () => {
    let r = null;
    try { r = JSON.parse(xhr.responseText); } catch (_) {}
    $('#llm-prog').style.width = '100%';
    if (xhr.status === 200 && r && r.ok) {
      out.textContent = `✓ 已写入 ${fmtBytes(r.bytes)}\n`
        + `词表 ${r.vocab} · D=${r.dim} L=${r.layers} H=${r.heads} FFN=${r.ffn} PLE=${r.ple} SEQ=${r.seq}\n`
        + (r.valid ? '头部校验通过，下次「本地故事」就用它' : '⚠ 头部校验没过，可能传错文件');
      toast('模型已更新', r.valid ? 'ok' : 'warn');
      send({ t: 'status' });
    } else {
      out.textContent = '✗ 失败：' + ((r && r.msg) || xhr.responseText || ('HTTP ' + xhr.status));
      toast('模型上传失败', 'bad');
    }
  };
  xhr.onerror = () => { out.textContent = '✗ 网络错误'; toast('上传失败', 'bad'); };
  xhr.send(f);
};

$('#llm-file').onchange = () => {
  const f = $('#llm-file').files[0];
  if (f) $('#llm-out').textContent = `已选 ${f.name}（${fmtBytes(f.size)}），点「上传并启用」`;
};

/* ---------------------- 底部两行：耗时 + 模型来源 ----------------------
   #chatmeta 放推理耗时统计，#chatsrc 放「这条回复是谁给的」。
   来源统一用这个格式：本地·规则 / 本地·NN / 本地·故事模型 / 云端·<模型名>，
   云端染蓝、本地染绿，一眼能分清是走网络还是在板子上跑。 */
function setMeta(stats, src) {
  const cm = $('#chatmeta');
  if (cm && stats != null) cm.textContent = stats;
  const cs = $('#chatsrc');
  if (cs && src) {
    const cloud = /^云端/.test(src);
    cs.className = 'src ' + (cloud ? 'cloud' : 'local');
    const i = src.indexOf('·');
    if (i > 0) {
      cs.innerHTML = `<b>${esc(src.slice(0, i))}</b>${esc(src.slice(i))}`;
    } else {
      cs.innerHTML = `<b>${esc(src)}</b>`;
    }
  }
}

/* ------------------------------ 状态渲染 ------------------------------ */
function fmtBytes(n) {
  if (n == null) return '–';
  return n > 1048576 ? (n / 1048576).toFixed(2) + 'MB'
       : n > 1024   ? (n / 1024).toFixed(1) + 'KB' : n + 'B';
}
function fmtUp(s) {  const h = Math.floor(s / 3600), m = Math.floor(s % 3600 / 60), x = Math.floor(s % 60);
  return (h ? h + 'h' : '') + m + 'm' + x + 's';
}

/* 上次复位原因 esp_reset_reason_t（已核对 IDF 头：0未知 1上电 2外部 3软件 4=PANIC
   5中断看门狗 6任务看门狗 7其他看门狗 8深睡唤醒 9掉电 10SDIO）。
   排查随机重启最有用的一行 —— 4~7、9 都是异常复位。 */
function resetReason(r) {
  const map = {
    0: '未知', 1: '上电', 2: '外部复位(RESET键)', 3: '软件复位',
    4: '崩溃(PANIC)', 5: '中断看门狗', 6: '任务看门狗', 7: '其他看门狗',
    8: '深度睡眠唤醒', 9: '掉电(brownout)', 10: 'SDIO',
  };
  const name = map[r] !== undefined ? map[r] : ('代码 ' + r);
  const bad = (r >= 4 && r <= 7) || r === 9;
  return name + (bad ? ' ⚠' : '');
}

function renderStatus(m) {
  State.lastStatus = m;
  $('#s-heap').textContent    = fmtBytes(m.heap);
  $('#s-rssi').textContent    = m.sta === false ? 'AP' : (m.rssi || '--') + 'dBm';
  $('#s-up').textContent      = fmtUp(m.up || 0);
  $('#s-model').textContent   = m.modelLoaded ? (m.classes + ' 类') : '规则';
  $('#s-clients').textContent = m.clients;
  $('#s-model').title         = m.model || '未加载 NN 模型，走内置规则引擎';

  /* 亮度滑块回显设备真实值（比如换页面/重连后要跟上，而不是显示上次拖的位置） */
  {
    const rgb = (m.leds || []).find(l => l.kind === 'rgb');
    if (rgb && typeof rgb.bri === 'number') {
      const bri = $('#led-bri'), briVal = $('#led-bri-val');
      if (bri && document.activeElement !== bri) {   // 正在拖的时候别抢
        bri.value = String(rgb.bri);
      }
      if (briVal) briVal.textContent = String(rgb.bri);
      /* 深色模式还原用：只在**浅色**下记录设备真实亮度。
         否则进深色那一刻滑块还是 HTML 默认的 100，切回浅色会还原成 100 而不是
         设备原来的值（比如 60）。深色下的 15 也不会被记进来。 */
      if (document.documentElement.getAttribute('data-theme') !== 'dark') {
        briBeforeDark = rgb.bri;
      }
    }
    /* 生成结束灯效主题回显（0标准/1柔和/2安静），别覆盖用户正在选的 */
    const thSel = $('#led-theme');
    if (thSel && rgb && typeof rgb.theme === 'number' && document.activeElement !== thSel) {
      thSel.value = String(rgb.theme);
    }
  }

  const info = $('#c-info');
  /* 芯片内置温度（SoC temp sensor，非外接 NTC）。固件异常/不支持时传 -999，这里显示「--」。 */
  const chipT = (typeof m.chipTemp === 'number' && m.chipTemp > -500)
    ? m.chipTemp.toFixed(1) + ' °C' : '--';
  /* 设备信息：按 身份 / 网络 / 硬件 / 存储 / AI 模型 顺序铺开展示。
     只列固件确实返回的字段，缺的显示「–」，避免旧固件渲染成 undefined。 */
  if (info) {
    const rows = [];
    rows.push(...[
      ['设备名', m.app || '芙桃'], ['作者', 'FKSTao'], ['固件', m.fw],
      ['开发板', m.board], ['规格', m.spec || '–'],
      ['运行槽', window.__slot || '–'], ['已运行', fmtUp(m.up || 0)],
      ['上次复位', resetReason(m.reset)],
    ].map(x => x));
    rows.push(...[
      ['连接模式', m.sta ? 'STA（连路由器）' : 'AP（自身热点）'],
      ['SSID', m.wifi], ['BSSID', m.bssid || '–'],
      ['IP', m.ip], ['MAC', m.mac], ['信道', m.channel || '–'],
      ['RSSI', m.rssi + ' dBm'], ['mDNS', m.mdns || '–'],
      ['局域网 WS 客户端', m.clients],
    ]);
    if (m.static_ip) rows.push(['静态 IP', `${m.static_ip} / ${m.static_mask || '–'}`]);
    rows.push(...[
      ['芯片', (m.chip || '–') + (m.chipRev != null ? ` rev v${m.chipRev}` : '')],
      ['核心数', m.chipCores || '–'], ['主频', m.freq + ' MHz'],
      ['Flash', m.flashKB + ' KB'],
      ['Flash 速度', (m.flashSpeedMHz || '–') + ' MHz'],
      ['Flash 模式', m.flashMode || '–'],
    ]);
    if (m.psramKB > 0)
      rows.push(['PSRAM', `${(m.psramKB / 1024).toFixed(0)} MB（空闲 ${(m.psramFreeKB / 1024).toFixed(1)} MB）`]);
    rows.push(['芯片温度', chipT]);
    rows.push(...[
      ['LittleFS', fmtBytes(m.fsUsed) + ' / ' + fmtBytes(m.fsTotal)],
      ['空闲堆', fmtBytes(m.heap)], ['最大连续块', fmtBytes(m.largest)],
      ['历史最低', fmtBytes(m.minHeap)],
    ]);
    rows.push(...[
      ['意图模型', m.modelLoaded ? (m.model + ' · ' + m.classes + ' 类') : '规则引擎（未加载 NN）'],
      ['训练样本', (m.samples || 0) + ' / ' + (m.cap || 0)],
    ]);
    /* 一项一格（div.kvi）：竖屏一行一条；横屏由 CSS grid 自动排成一行两条
       （用户 2026-11-21：竖屏一条、横屏依旧两条）。不再用 JS 拼 4 列 <tr>——
       那样窄屏只能整行硬折，键值对挤在一起对不齐。 */
    info.innerHTML = rows.map(x =>
      `<div class="kvi"><span class="k">${esc(x[0])}</span><span class="v">${esc(x[1])}</span></div>`
    ).join('');
  }

  /* 固定地址提示按实际设备显示（S3=fkstaos3.local / 32E=fkstao32e.local；
     13.0 之前写死旧名 fkstao.local，分名后没跟上——用户 2026-11-21 指出）。 */
  if (m.mdns) {
    const ml = $('#c-mdns-link'), mn = $('#c-mdns-name');
    if (ml) ml.href = 'http://' + m.mdns + '/';
    if (mn) mn.textContent = m.mdns;
  }

  const parts = $('#o-parts');
  if (parts && m.flashKB) parts.innerHTML = [
    ['nvs', '0x9000 / 16KB'], ['otadata', '0xd000 / 8KB'],
    ['app0 (ota_0)', '0x10000 / 3MB'], ['app1 (ota_1)', '0x310000 / 3MB'],
    ['LittleFS', '0x610000 / 1.9MB'], ['当前运行', window.__slot || '未知'],
  ].map(([k, v]) => `<tr><td>${esc(k)}</td><td>${esc(v)}</td></tr>`).join('');

  if (m.ssid !== undefined && !$('#c-ssid').value) $('#c-ssid').value = m.ssid || '';
  // 已保存的 WiFi 网络 + 当前连接状态（用"实际连着的"那个，不是列表第一条）
  if (m.ssid !== undefined && $('#c-saved-wifi')) {
    const el = $('#c-saved-wifi');
    const conn = m.connectedSsid || (m.sta ? (m.wifi || '') : '');
    if (m.sta && conn) {
      el.textContent = `${conn}（已连接，${m.ip || ''}）`;
      el.className = 'ok';
    } else if (m.ssid) {
      el.textContent = `${m.ssid}（未连接，当前热点模式）`;
      el.className = 'note';
    } else {
      el.textContent = '未保存（开机进热点模式）';
      el.className = 'note';
    }
  }
  if (m.autoexec !== undefined && document.activeElement !== $('#c-autoexec'))
    $('#c-autoexec').checked = !!m.autoexec;
  if (m.led !== undefined && $('#c-led').value === '') $('#c-led').value = m.led;
  if (m.llm !== undefined) renderLlmInfo(m);   // 本地故事模型信息（模型页）
  if (m.cloud_base !== undefined && !$('#c-base').value) $('#c-base').value = m.cloud_base || '';
  // 静态 IP 回显
  if (m.static_ip   !== undefined && !$('#c-sip').value)   $('#c-sip').value   = m.static_ip   || '';
  if (m.static_mask !== undefined && !$('#c-smask').value)  $('#c-smask').value = m.static_mask || '255.255.255.0';
  if (m.static_gw   !== undefined && !$('#c-sgw').value)   $('#c-sgw').value   = m.static_gw   || '';
  if (m.static_dns  !== undefined && !$('#c-sdns').value)  $('#c-sdns').value  = m.static_dns  || '';
  if (m.cloud_model !== undefined && !$('#c-model').value) $('#c-model').value = m.cloud_model || '';
  // 设备当前模型 → 同步到选择器按钮（首次/刷新后能显示上次选的）
  if (m.cloud_model) {
    currentModel = m.cloud_model;
  setPickerName('model-picker-name', m.cloud_model);
    renderModelMenu();
  }
  // API 选择器标签跟着 cloud_base 走
  if (m.cloud_base !== undefined) updateApiLabel();
  if (m.cloud_enabled !== undefined) $('#c-cloud').checked = !!m.cloud_enabled;
}

function renderTelemetry(m) {
  $('#s-heap').textContent = fmtBytes(m.heap);
  $('#s-up').textContent   = fmtUp(m.up);
  $('#s-rssi').textContent = m.sta ? m.rssi + 'dBm' : 'AP';
}

/* ------------------------------ 对话 ------------------------------ */
function chatBubble(who, html, meta) {
  const box = $('#chatlog');
  const d = document.createElement('div');
  d.className = 'msg ' + who;
  d.innerHTML = `<div class="who">${who === 'me' ? '你' : '芙桃'}</div>` +
                `<div class="body">${html}</div>` +
                (meta ? `<div class="meta">${meta}</div>` : '');
  box.appendChild(d);
  box.scrollTop = box.scrollHeight;
  return d;
}

// 最近一次本地对话原句（意图听不懂时当故事开头用）
let pendingChatSrc = '';

function renderReply(m) {
  // 固件对「听不懂」的回复：action 可能为空，文本里带「没学过 / 意图 unknown」
  const txt = String(m.text || '');
  const isUnknown = (m.action === 'unknown') || (m.intent === 'unknown')
    || /没学过|意图\s*unknown|置信度低/.test(txt);

  /* 这里**故意不再**把"听不懂的话"当故事开头自动续写。
     以前那样做的结果是：随手打一句模型没学过的话，就会莫名其妙写起故事，
     用户根本分不清是在对话还是在续写。现在续写只有一个入口 ——
     必须以「开头：」开头（见 doChat 的 parseStoryPrefix）。 */
  pendingChatSrc = '';
  const meta = `${(m.ms || 0).toFixed(1)} ms · 堆 ${fmtBytes(m.heap)} · ${m.model ? 'NN 模型' : '规则引擎'}`;
  const isEgg = (m.action === 'egg');
  const d = chatBubble('ai', esc(m.text), meta);
  addCopyBtn(d, m.text);
  // 彩蛋是 ASCII 艺术，需要等宽 + 保留换行才对齐
  if (isEgg) {
    const body = d.querySelector('.body');
    if (body) body.classList.add('egg');
  }
  // 固件真的动了硬件：把执行结果单独标出来，回复不再只是文本
  if (m.exec) {
    const x = document.createElement('div');
    x.className = 'exec';
    x.innerHTML = `已执行 <code>${esc(m.action)}${m.arg ? '(' + esc(m.arg) + ')' : ''}</code> → ${esc(m.exec)}`;
    d.appendChild(x);
  } else if (m.action && m.action !== 'sense' && m.autoexec === false) {
    const x = document.createElement('div');
    x.className = 'exec off';
    x.innerHTML = `未执行（设置里 autoexec 关闭）：${esc(m.action)}`;
    d.appendChild(x);
  }
  $('#chatlog').scrollTop = $('#chatlog').scrollHeight;
  // 上：耗时+动作；下：来源（本地意图引擎是 NN 模型还是规则引擎）
  setMeta(
    `推理 ${(m.ms || 0).toFixed(1)} ms · 动作 ${m.action || '无'}${m.arg ? '(' + m.arg + ')' : ''}`,
    m.model ? '本地·NN' : '本地·规则');
  send({ t: 'status' });
}

let cloudMode = false;
// 路 A：云端读取设备状态（只读注入），默认关闭，存 localStorage 记住选择
let senseMode = localStorage.getItem('esp32.sense') === 'on';
function updateSenseBtn() {
  const b = $('#chat-sense');
  if (!b) return;
  b.textContent = '读设备:' + (senseMode ? '开' : '关');
  b.classList.toggle('on', senseMode);
}

function renderCloudReply(r) {
  const t = (r && r.text) ? r.text : ((r && r.msg) || '云端无响应');
  const ms = r && r.ms ? `云端 AI · ${(r.ms/1000).toFixed(1)}s` : '云端 AI';
  const d = chatBubble('ai', esc(t), ms);
  // 复制按钮
  addCopyBtn(d, t);
  // 记入历史（下一轮带着走），并持久化
  histPush('assistant', t);

  /* 推理耗时那行（发送键下方）：和本地故事一样给出完整指标。
     云端 token 数来自 API 的 usage.completion_tokens；有的接口不回 usage，
     那就退回按字符数估算（中文约 1.5 字/token）。 */
  if (cloudTimer) { clearInterval(cloudTimer); cloudTimer = null; }
  if (cloudGuard) { clearTimeout(cloudGuard); cloudGuard = null; }
  cloudPending = false;                    // 关键：让残留的计时器停下，别再覆盖最终统计
  const secs = r && r.ms ? r.ms / 1000 : 0;
  // 失败/错误文本（余额不足、HTTP 4xx、连接失败…）不要把「字/秒」当性能展示
  const mname = ($('#c-model') && $('#c-model').value.trim()) || currentModel || '云端模型';
  const isErr = /^(HTTP \d|连接 .*失败|等待 \d+ 秒|响应异常|解析响应失败|API 错误|API 返回为空|未配置)/.test(t || '');
  if (isErr) {
    setMeta(`请求失败 ${secs.toFixed(2)}s —— 回复里是错误信息，需充值/换 Key 见「模型」页`,
            `云端·${mname}`);
    return;
  }
  const ctok = (r && r.ctok) || 0;
  const chars = (t || '').length;
  const estTok = ctok || Math.max(1, Math.round(chars / 1.5));
  const tps = secs > 0 ? (estTok / secs).toFixed(1) : '–';
  const tokTag = ctok ? `${ctok} tok` : `≈${estTok} tok（按字数估）`;
  // 上：耗时+token 统计；下：来源（云端 + 具体模型名，蓝色）
  setMeta(
    `推理 ${secs.toFixed(2)}s · ${tokTag} · ${tps} tok/s`
      + (r && r.ptok ? ` · 提示 ${r.ptok} tok` : ''),
    `云端·${mname}`);
}

// 给气泡加「复制」小按钮
function addCopyBtn(bubble, text) {
  const body = bubble.querySelector('.body');
  if (!body) return;
  const btn = document.createElement('button');
  btn.className = 'copy-btn ghost';
  btn.textContent = '复制';
  btn.onclick = async (e) => {
    e.stopPropagation();
    let ok = false;
    try { await navigator.clipboard.writeText(text); ok = true; }
    catch (_) {
      // 非安全上下文（http://IP）兜底：临时 textarea + execCommand
      const ta = document.createElement('textarea');
      ta.value = text; ta.style.cssText = 'position:fixed;opacity:0';
      document.body.appendChild(ta); ta.select();
      try { ok = document.execCommand('copy'); } catch (__) {}
      ta.remove();
    }
    btn.textContent = ok ? '已复制' : '复制失败';
    setTimeout(() => { btn.textContent = '复制'; }, 1600);
  };
  body.appendChild(btn);
}

function updateCloudUI() {
  // 用 style.display 而不是 hidden 属性：.chips/.row 的 display:flex 会覆盖 hidden
  $('#quickchips').style.display = cloudMode ? 'none' : '';
  $('#effort-box').style.display = cloudMode ? '' : 'none';
  $('#chat-upload').style.display = cloudMode ? '' : 'none';
  $('#model-row').style.display = cloudMode ? 'flex' : 'none';
  $('#chat-sense').style.display = cloudMode ? '' : 'none';
  updateSenseBtn();
  if (!cloudMode) closeModelMenu();
}

const EFFORT_POINTS = [0, 33, 66, 100];
const EFFORT_LABELS = ['Off', 'Low', 'High', 'Max'];

function effortLevel() {
  const v = +$('#effort').value;
  if (v <= 0) return '';
  if (v <= 33) return 'low';
  return 'high';   // high 与 max 都传 high（API 上限）
}

/* ---- 对话历史（localStorage，跨刷新/重连保留，让云端对话连续） ---- */
const HIST_KEY = 'esp32.chatHist';
let chatHistory = [];
try { chatHistory = JSON.parse(localStorage.getItem(HIST_KEY) || '[]'); } catch (_) { chatHistory = []; }
function histPush(role, text) {
  chatHistory.push({ r: role, c: text });
  if (chatHistory.length > 24) chatHistory = chatHistory.slice(-24);   // 最近 12 轮
  try { localStorage.setItem(HIST_KEY, JSON.stringify(chatHistory)); } catch (_) {}
}
function histForSend() {
  // 发给固件时只带最近 12 条（固件端还会再截 12 条）
  return JSON.stringify(chatHistory.slice(-12));
}

/* 云端推理计时器：慢模型要 30~60 秒，让发送键下面那行一直在走，
   像本地故事那样能看出「在跑」还是「卡住了」。
   注意：云端结果是**广播**回来的，所以必须 WS 在线；WS 断了会退到 REST，
   而 REST 只回 cloud_ack、收不到正文 —— 那种情况直接拦掉，别让计时器空转。 */
let cloudTimer = null, cloudT0 = 0, cloudGuard = null, cloudPending = false;

function cloudStopTimer(text) {
  cloudPending = false;
  if (cloudTimer) { clearInterval(cloudTimer); cloudTimer = null; }
  if (cloudGuard) { clearTimeout(cloudGuard); cloudGuard = null; }
  if (text) setMeta(text, cloudSrcName());
}

// 云端来源名（当前配置的模型名），多处在用
function cloudSrcName() {
  const m = ($('#c-model') && $('#c-model').value.trim()) || currentModel || '云端模型';
  return '云端·' + m;
}

function cloudChat(v) {
  histPush('user', v);                     // 只有云端对话进历史，本地意图不污染
  if (!State.open) {
    cloudStopTimer('云端回复靠 WebSocket 推送，现在没连上 —— 等重连后再发');
    toast('WebSocket 未连接，云端回复会收不到', 'warn');
    return;
  }
  cloudStopTimer(null);                    // 清掉上一轮的计时/看门狗
  cloudPending = true;
  cloudT0 = performance.now();
  setMeta('推理中 0.0s…', cloudSrcName());
  cloudTimer = setInterval(() => {
    // 只有这一轮还在等回复时才更新；否则（已出结果/已超时）绝不覆盖最终统计
    if (!cloudPending) { clearInterval(cloudTimer); cloudTimer = null; return; }
    const s = (performance.now() - cloudT0) / 1000;
    setMeta(`推理中 ${s.toFixed(1)}s…（慢模型可能要 30~60 秒）`, cloudSrcName());
  }, 500);
  // 看门狗：固件 90 秒超时，这里 95 秒兜底，别让那行一直转
  cloudGuard = setTimeout(() => {
    cloudStopTimer('云端超时（95 秒没回）—— 设备可能还在等 API，看「日志」页');
  }, 95000);

  const params = { t: 'cloud_chat', text: v, history: histForSend() };
  const eff = effortLevel();
  if (eff) params.effort = eff;
  if (senseMode) params.sense = '1';       // 路 A：开关打开才让云端读设备状态
  // 固件改为后台线程处理：立即回 cloud_ack，真正回复经 WS 广播送达（case 'reply'）
  send(params, 10000).then((r) => {
    if (!r) return;
    if (r.t === 'cloud_ack') return;       // 已受理，安静等广播
    cloudStopTimer(
      r.t === 'cloud_busy' ? '云端线程忙，稍后再发'
        : r.t === 'timeout' ? '设备 10 秒没受理（可能卡住）'
          : '云端发起失败：' + (r.msg || r.t));
    if (r.t === 'cloud_busy') toast(r.msg || '云端忙', 'warn');
  }).catch((e) => {
    cloudStopTimer('云端请求失败：' + e);
    toast('云端请求失败：' + e, 'bad');
  });
}

function doChat() {
  const inp = $('#chatinput');
  const v = inp.value.trim();
  if (!v) return;
  chatBubble('me', esc(v));
  inp.value = '';

  if (cloudMode) {
    cloudChat(v);            // 云端模式：纯走云端，不回落本地
    return;
  }

  // 本地模式：先看是不是「开头：…」这类故事指令
  const storyPrompt = parseStoryPrefix(v);
  if (storyPrompt !== null && storyAvailable) {
    startStory(storyPrompt, false);   // 用户输入已回显，不再重复
    return;
  }
  // 没有故事模型（如 32E）时，「开头：…」就当普通文本交给本地引擎

  // 普通指令交给本地意图引擎；听不懂时由 renderReply 自动转到故事
  pendingChatSrc = v;
  send({ t: 'chat', text: v });
}

/* ------------------------------ 设备页 ------------------------------ */
const PINS_OUT  = [2,4,5,12,13,14,15,18,19,21,22,23,25,26,27,32,33];
const PINS_IN   = [34,35,36,39];
const PINS_ALL  = [...PINS_OUT, ...PINS_IN];
const LEDGRID   = [2,4,5,12,13,14,15,18,19,21,22,23,25,26,27,32,33];

function fillPinSelect(sel, list) {
  sel.innerHTML = list.map(p => `<option value="${p}">GPIO${p}</option>`).join('');
}

function buildDevicePage() {
  fillPinSelect($('#gpio-pin'), PINS_ALL);
  fillPinSelect($('#pwm-pin'),  PINS_OUT);
  fillPinSelect($('#sv-pin'),   PINS_OUT);

  $('#ledgrid').innerHTML = LEDGRID.map(p =>
    `<button class="led" data-p="${p}" title="GPIO${p} 点击切换">${p}</button>`).join('');
  $$('#ledgrid .led').forEach(b => b.onclick = async () => {
    const cur = b.classList.contains('hi') ? 0 : 1;
    const r = await send({ t: 'gpio', pin: +b.dataset.p, level: cur });
    b.classList.toggle('hi', cur === 1);
    $('#gpio-out').textContent = `GPIO${b.dataset.p} -> ${cur}` +
      (r && r.t === 'error' ? '（' + r.msg + '）' : '');
    if (r && r.t === 'error') toast(r.msg, 'bad');
  });

  $$('#tab-device [data-gpio]').forEach(async b => b.onclick = async () => {
    const pin = +$('#gpio-pin').value, lv = +b.dataset.gpio;
    if (lv === -1) {
      const r = await send({ t: 'gpio', pin });
      $('#gpio-out').textContent = `GPIO${pin} = ` + (r.v !== undefined ? r.v : JSON.stringify(r));
    } else {
      const r = await send({ t: 'gpio', pin, level: lv });
      $('#gpio-out').textContent = r.t === 'error' ? r.msg : `GPIO${pin} 置 ${lv}`;
    }
  });

  $('#pwm-duty').oninput  = e => $('#pwm-val').textContent = e.target.value;
  $('#sv-deg').oninput    = e => $('#sv-val').textContent  = e.target.value;
  $('#pwm-send').onclick  = () => send({ t: 'pwm',   pin: +$('#pwm-pin').value, duty: +$('#pwm-duty').value })
                            .then(r => toast(r.t === 'error' ? r.msg : 'PWM 已输出', r.t === 'error' ? 'bad' : 'ok'));
  $('#sv-send').onclick   = () => send({ t: 'servo', pin: +$('#sv-pin').value, deg: +$('#sv-deg').value })
                            .then(r => toast(r.t === 'error' ? r.msg : '舵机已动作', r.t === 'error' ? 'bad' : 'ok'));

  const COLORS = ['off','white','red','green','blue','yellow','cyan','magenta'];
  $('#swatches').innerHTML = COLORS.map(c =>
    `<button class="sw ${c}" data-c="${c}">${c}</button>`).join('');
  $$('#swatches .sw').forEach(b => b.onclick = () =>
    send({ t: 'color', name: b.dataset.c }).then(() => toast('颜色 ' + b.dataset.c, 'ok')));

  $('#i2c-scan').onclick = async () => {
    $('#i2c-out').textContent = '扫描中…';
    const r = await send({ t: 'scan' }, 20000);
    if (r.t === 'error') { $('#i2c-out').textContent = r.msg; toast(r.msg, 'bad'); }
  };
}

/* ------------------------------ 模型页 ------------------------------ */
function renderModel(m) {
  const el = $('#model-info');
  if (m.ok === false) { el.innerHTML = `<tr><td class="bad">加载失败</td><td>${esc(m.msg)}</td></tr>`; return; }
  el.innerHTML = [
    ['路径', m.path], ['输入维度', m.in], ['类别数', m.cls],
    ['字节', fmtBytes(m.bytes)], ['CRC32', m.crc], ['状态', '已启用'],
  ].map(([k, v]) => `<tr><td>${esc(k)}</td><td>${esc(v)}</td></tr>`).join('');
  send({ t: 'status' });
}

async function refreshModelList() {
  const j = await fetch('/api/list?dir=/models').then(x => x.json()).catch(() => ({ items: [] }));
  const r = j.items || [];
  const tb = $('#m-list');
  if (!tb) return;
  if (!r.length) { tb.innerHTML = '<tr><td>/models 为空 —— 用 PC 端 tools/train.py 生成，或本页板载训练</td></tr>'; return; }
  tb.innerHTML = r.map(f => `<tr>
      <td>${esc(f.name)}</td><td>${fmtBytes(f.size)}</td>
      <td><button data-load="${esc(f.name)}">加载</button>
          <button data-del="${esc(f.name)}" class="danger">删除</button></td></tr>`).join('');
  tb.querySelectorAll('[data-load]').forEach(b => b.onclick = () =>
    send({ t: 'model_load', path: '/models/' + b.dataset.load }));
  tb.querySelectorAll('[data-del]').forEach(b => b.onclick = async () => {
    if (!confirm('删除 ' + b.dataset.del + '？')) return;
    await send({ t: 'model_del', path: '/models/' + b.dataset.del }); refreshModelList();
  });
}

$('#m-reload').onclick = () => send({ t: 'model_load', path: '/models/default.ain' });
// 本地模型列表刷新（拆表后新增的按钮）
{ const b = $('#m-local-refresh'); if (b) b.onclick = () => { refreshModelList(); toast('本地模型列表已刷新', 'ok'); }; }

/* ---------------- 云端 API 预设（多套配置，存 NVS） ---------------- */
// 每条结构：{ n: 名称, b: 地址, m: 默认模型, k: API Key }
// key 随预设一起存 NVS，切换时自动用对应 key，不用重新输入。
let provList = [];

async function loadProviders() {
  const r = await send({ t: 'cloud_providers' }).catch(() => null);
  if (!r) { console.warn('[providers] 请求失败'); provList = []; }
  else if (r.t === 'error') { console.warn('[providers] 固件返回错误:', r.msg); provList = []; }
  else {
    provList = r.list || [];
    // 诊断：第一条有没有 k 字段（没有=fw 太旧），有几条带 key
    const withKey = provList.filter(p => p.k).length;
    console.log(`[providers] 共 ${provList.length} 条，${withKey} 条有 key`,
                provList[0] ? Object.keys(provList[0]) : '(空)');
  }
  renderProviders();
  updateApiLabel();
  renderApiMenu();
}

function renderProviders() {
  const tb = $('#prov-list');
  if (!tb) return;
  if (!provList.length) {
    tb.innerHTML = '<tr><td>还没有预设 —— 在下面填好地址和 Key，点「存为新预设」</td></tr>';
    return;
  }
  const curBase = ($('#c-base').value || '').trim();
  tb.innerHTML = provList.map((p, i) => {
    const cur = (p.b || '').trim() === curBase;
    const keyTag = p.k
      ? '<span class="ok">有 Key</span>'
      : '<span class="bad">未存 Key</span>';
    // 老预设（保存 Key 之前建的）给个补录入口
    const fixBtn = p.k ? '' : `<button data-fix="${i}" class="ghost">补 Key</button>`;
    return `<tr>
      <td><b>${esc(p.n || '(未命名)')}</b>${cur ? ' <span class="ok">使用中</span>' : ''} ${keyTag}<br>
          <span class="note">${esc(p.b || '')} · ${esc(p.m || '')}</span></td>
      <td>${fixBtn}<button data-use="${i}">使用</button>
          <button data-del="${i}" class="danger">删除</button></td></tr>`;
  }).join('');
  tb.querySelectorAll('[data-use]').forEach(b => b.onclick = () => useProvider(+b.dataset.use));
  tb.querySelectorAll('[data-del]').forEach(b => b.onclick = () => delProvider(+b.dataset.del));
  tb.querySelectorAll('[data-fix]').forEach(b => b.onclick = () => fixProviderKey(+b.dataset.fix));
}

// 给没存 Key 的老预设补录 Key（不重新存整条预设）
async function fixProviderKey(i) {
  const p = provList[i];
  if (!p) return;
  const k = prompt(`给「${p.n || p.b}」填 API Key\n（只更新 Key，地址和模型不变）`);
  if (k === null) return;
  const kv = k.trim();
  if (!kv) return toast('没填 Key', 'warn');
  p.k = kv;
  const r = await send({ t: 'cloud_provider_save', list: JSON.stringify(provList) });
  if (r.t === 'error') return toast(r.msg, 'bad');
  // 如果这条正在使用，顺便写进当前生效配置
  if ((p.b || '').trim() === ($('#c-base').value || '').trim()) {
    await send({ t: 'cloud_cfg', cloud_base: p.b, cloud_model: p.m, cloud_key: kv, cloud_enabled: true });
  }
  toast('已补上 Key，切换到这套时不用再输', 'ok');
  renderProviders();
  renderApiMenu();
}

async function useProvider(i) {
  const p = provList[i];
  if (!p) return;
  // 直接用预设里存的 key，不需要用户重填
  const body = {
    t: 'cloud_cfg',
    cloud_base: p.b || '',
    cloud_model: p.m || '',
    cloud_enabled: true,
  };
  if (p.k) body.cloud_key = p.k;
  const r = await send(body);
  if (r.t === 'error') return toast(r.msg, 'bad');
  $('#c-base').value = p.b || '';
  $('#c-model').value = p.m || '';
  $('#c-key').value = '';                 // 输入框留空（避免明文密码框里躺着 key）
  $('#c-cloud').checked = true;
  currentModel = p.m || '';
  setPickerName('model-picker-name', p.m);
  updateApiLabel();
  renderProviders();
  renderApiMenu();
  cloudModelList = [];
  toast('已切到「' + (p.n || p.b) + '」（含 Key），正在拉模型…', 'ok');
  fetchModelList(true);
}

async function delProvider(i) {
  const p = provList[i];
  if (!p) return;
  if (!confirm('删除预设「' + (p.n || p.b) + '」？')) return;
  provList.splice(i, 1);
  await send({ t: 'cloud_provider_save', list: JSON.stringify(provList) });
  renderProviders();
  toast('已删除预设', 'ok');
}

// 把当前配置存成一条预设。Key 留空时由固件自动沿用当前生效的 Key，
// 所以即使输入框已经被清空（Key 早已写进 NVS），也不会丢。
$('#prov-add').onclick = async () => {
  const base = $('#c-base').value.trim();
  const model = $('#c-model').value.trim();
  const key = $('#c-key').value.trim();
  if (!base) return toast('先填 API 地址', 'bad');

  let name = prompt('给这套 API 起个名字（如 DeepSeek / OpenAI / Kimi）',
                    (base.match(/\/\/([^/]+)/) || [,''])[1].replace(/^api\./, '').split('.')[0] || 'API');
  if (name === null) return;
  name = name.trim() || 'API';

  // 先把地址/模型写进当前生效配置；key 留空则固件保持原值不动
  const body = { t: 'cloud_cfg', cloud_base: base, cloud_model: model, cloud_enabled: true };
  if (key) body.cloud_key = key;
  await send(body);

  // 交给固件存预设：key 为空 → 自动继承当前生效的 Key
  const r = await send({ t: 'cloud_provider_add', name, base, model, key });
  if (r.t === 'error') return toast('保存失败：' + r.msg, 'bad');
  $('#c-key').value = '';

  // 回读验证
  await loadProviders();
  const saved = provList.find(p => p.n === name);
  if (!saved) {
    toast('保存失败：列表里找不到「' + name + '」', 'bad');
  } else if (!saved.k) {
    toast('已保存「' + name + '」，但还没有 Key —— 点「补 Key」填一次', 'warn');
  } else if (r.inherited) {
    toast('已保存「' + name + '」，Key 自动沿用当前配置', 'ok');
  } else {
    toast('已保存「' + name + '」，Key 已写入 NVS', 'ok');
  }

  $('#c-cloud').checked = true;
  updateApiLabel();
  renderProviders();
  renderApiMenu();
  cloudModelList = [];
  fetchModelList(true);
};

$('#prov-refresh').onclick = () => loadProviders();

// 云端模型目录：从云端拉取（复用统一逻辑，无预设）
$('#m-fetch-btn').onclick = () => {
  const btn = $('#m-fetch-btn');
  btn.textContent = '拉取中…'; btn.disabled = true;
  cloudModelList = [];
  fetchModelList(true);
  setTimeout(() => { btn.textContent = '从云端拉取模型列表'; btn.disabled = false; }, 1500);
};
$('#m-unload').onclick = async () => {
  const r = await send({ t: 'model_unload' });
  toast(r.msg || '已卸载', 'warn');
  send({ t: 'status' });
};

$('#m-upload').onclick = async () => {
  const f = $('#m-file').files[0];
  if (!f) return toast('先选一个 .ain 文件', 'bad');
  const name = ($('#m-name').value || f.name).replace(/[^\w.\u4e00-\u9fa5-]/g, '_');
  const fd = new FormData();
  fd.append('file', f); fd.append('name', name); fd.append('token', State.token);
  $('#m-out').textContent = `上传 ${f.name} (${f.size}B) → /models/${name}`;
  try {
    const r = await fetch('/api/upload?token=' + encodeURIComponent(State.token) +
                          '&name=' + encodeURIComponent(name), { method: 'POST', body: fd });
    const j = await r.json();
    $('#m-out').textContent = JSON.stringify(j, null, 1);
    toast(j.ok ? '模型已加载' : '模型被拒绝：' + j.msg, j.ok ? 'ok' : 'bad');
    if (j.ok) renderModel({ ok: true, path: j.path, bytes: j.bytes, cls: j.classes, in: j.in, crc: '–' });
    refreshModelList();
  } catch (e) { $('#m-out').textContent = '失败: ' + e; toast('上传失败', 'bad'); }
};

/* ------------------------------ 训练页 ------------------------------ */
function labelOptions() {
  $('#t-label').innerHTML = State.classes
    .map((c, i) => `<option value="${i}">${i} · ${esc(c)}</option>`).join('');
}

$('#t-init').onclick = async () => {
  const cs = $('#t-classes').value.split('\n').map(s => s.trim()).filter(Boolean);
  if (cs.length < 2) return toast('至少 2 个类别', 'bad');
  const r = await send({ t: 'train_reset', classes: cs });
  if (r.t === 'error') return toast(r.msg, 'bad');
  State.classes = cs; labelOptions();
  $('#t-count').textContent = '0';
  toast(`训练器就绪：${cs.length} 类`, 'ok');
};

$('#t-add').onclick = async () => {
  const txt = $('#t-text').value.trim();
  if (!txt) return toast('输入例句', 'bad');
  const r = await send({ t: 'add_sample', text: txt, label: +$('#t-label').value });
  if (r.t === 'error') return toast(r.msg, 'bad');
  $('#t-count').textContent = r.n;
  $('#t-text').value = '';
  chatBubble('ai', `样本 #${r.n}：「${esc(txt)}」→ ${esc(State.classes[+$('#t-label').value] || '?')}`, '数据集');
};

$('#t-import').onclick = async () => {
  const lines = $('#t-bulkarea').value.split('\n').map(s => s.trim()).filter(Boolean);
  let ok = 0, bad = 0;
  for (const ln of lines) {
    let parts = ln.includes('\t') ? ln.split('\t') : ln.split(/[,，]/);
    if (parts.length < 2) { bad++; continue; }
    const text = parts[0].trim();
    let label = parts[1].trim();
    let li = State.classes.indexOf(label);
    if (li < 0) li = parseInt(label, 10);
    if (isNaN(li)) { bad++; continue; }
    const r = await send({ t: 'add_sample', text, label: li });
    r.t === 'error' ? bad++ : ok++;
  }
  const c = await send({ t: 'status' });
  $('#t-count').textContent = (c.samples ?? '?');
  toast(`导入成功 ${ok} 条，失败 ${bad} 条`, ok ? 'ok' : 'bad');
};

$('#t-bulk').onclick = () => {
  const tpl = [
    ['打开灯', 0], ['把灯打开', 0], ['开一下灯', 0], ['开灯', 0], ['light on', 0], ['turn on the light', 0],
    ['关闭灯', 1], ['把灯关掉', 1], ['关灯', 1], ['熄灯', 1], ['light off', 1], ['turn off the light', 1],
    ['亮度200', 2], ['调亮一点', 2], ['调暗一点', 2], ['brightness 128', 2], ['设成80', 2],
    ['变成红色', 3], ['切绿色', 3], ['蓝色', 3], ['set color blue', 3], ['换黄色', 3],
    ['现在多少度', 4], ['芯片温度', 4], ['热不热', 4], ['temperature', 4],
    ['光照怎么样', 5], ['暗不暗', 5], ['读一下光敏', 5], ['lux', 5],
    ['报状态', 6], ['内存还剩多少', 6], ['status', 6], ['现在怎么样', 6],
    ['读GPIO34', 7], ['电平是多少', 7], ['pin 2 状态', 7], ['volt', 7],
    ['GPIO13置高', 8], ['pin 4 拉低', 8], ['输出1到gpio5', 8], ['set gpio 26', 8],
    ['重启', 9], ['restart', 9], ['reboot now', 9],
    ['wifi信号怎么样', 10], ['ip地址', 10], ['网络如何', 10], ['rss', 10],
    ['你好', 11], ['在吗', 11], ['hi', 11], ['hello', 11], ['嗨', 11],
    ['帮助', 12], ['你能做什么', 12], ['help', 12], ['怎么用', 12],
    ['几点了', 13], ['运行多久', 13], ['time', 13],
    ['舵机90度', 14], ['转到45度', 14], ['servo 180', 14], ['角度120', 14],
    ['扫描i2c', 15], ['有哪些设备', 15], ['scan', 15],
    ['模型信息', 16], ['现在用的什么模型', 16], ['训练完了吗', 16], ['model', 16],
    ['看下日志', 17], ['log', 17], ['最近记录', 17],
    ['随便说点什么无关的话', 18], ['asdf', 18], ['今天天气不错', 18],
  ];
  const cls = ['light_on','light_off','brightness','color','temperature','light_level','status',
               'read_pin','write_pin','reboot','wifi','greeting','help','time','servo','scan',
               'model','log','unknown'];
  $('#t-classes').value = cls.join('\n');
  $('#t-bulkarea').value = tpl.map(([t, l]) => `${t}\t${cls[l]}`).join('\n');
  toast('模板已填好：点「初始化训练器」→「导入上方批量文本」→「开始训练」', 'warn');
};

function trainLog(s) { $('#tr-out').textContent += '\n' + s; $('#tr-out').scrollTop = 1e9; }

let trEpochs = 60;
$('#tr-start').onclick = async () => {
  trEpochs = +$('#tr-epochs').value || 60;
  $('#tr-prog').style.width = '0%';
  $('#tr-out').textContent = '训练中…';
  const r = await send({ t: 'train', epochs: trEpochs, lr: +$('#tr-lr').value,
                         path: $('#tr-path').value || '/models/ondevice.ain' }, 300000);
  if (r.t === 'error') trainLog('× ' + r.msg);
};

function trainProgress(m) {
  $('#tr-prog').style.width = Math.min(100, m.epoch / trEpochs * 100) + '%';
  trainLog(`epoch ${m.epoch}: loss ${m.loss} acc ${(m.acc * 100).toFixed(1)}% heap ${fmtBytes(m.heap)}`);
}
function trainDone(m) {
  $('#tr-prog').style.width = '100%';
  trainLog(`✓ 完成 acc ${(m.acc * 100).toFixed(1)}%，模型 ${fmtBytes(m.bytes)} → ${m.path}（已自动加载）`);
  toast('板载模型已生成并启用', 'ok');
  refreshModelList();
}

/* ------------------------------ 文件页 ------------------------------ */
const PROTECTED = ['/index.html', '/app.js', '/style.css'];

async function refreshFiles() {
  const dir = $('#f-dir').value || '/';
  const j = await fetch('/api/list?dir=' + encodeURIComponent(dir)).then(x => x.json()).catch(() => ({ items: [] }));
  const r = j.items || [];
  const base = dir === '/' ? '/' : (dir.endsWith('/') ? dir : dir + '/');
  const tb = $('#f-list');
  if (!r.length) { tb.innerHTML = '<tr><td>空目录</td></tr>'; return; }
  tb.innerHTML = r.map(f => `<tr>
      <td>${f.dir ? '[目录]' : '[文件]'} ${esc(f.name)}</td>
      <td>${f.dir ? '–' : fmtBytes(f.size)}</td>
      <td>${f.dir
        ? `<button data-cd="${esc(f.name)}">进入</button>`
        : `<button data-dl="${esc(base + f.name)}">下载</button>
           <button data-del="${esc(base + f.name)}" class="danger">删除</button>`}</td></tr>`).join('');
  tb.querySelectorAll('[data-cd]').forEach(b => b.onclick = () => {
    $('#f-dir').value = (dir === '/' ? '' : dir) + '/' + b.dataset.cd; refreshFiles();
  });
  tb.querySelectorAll('[data-dl]').forEach(b => b.onclick = () => {
    location.href = '/api/dl?path=' + encodeURIComponent(b.dataset.dl);
  });
  tb.querySelectorAll('[data-del]').forEach(b => b.onclick = async () => {
    if (PROTECTED.some(p => b.dataset.del.startsWith(p))) return toast('该文件受保护', 'bad');
    if (!confirm('删除 ' + b.dataset.del + '？')) return;
    const r = await send({ t: 'fs_del', path: b.dataset.del });
    toast(r.ok ? '已删除' : '删除失败', r.ok ? 'ok' : 'bad');
    refreshFiles();
  });
}
$('#f-refresh').onclick = refreshFiles;
$('#f-dir').onchange    = refreshFiles;
$('#f-upload').onclick  = () => $('#f-file').click();
$('#f-file').onchange   = async () => {
  for (const f of $('#f-file').files) {
    const fd = new FormData(); fd.append('file', f);
    const r = await fetch('/api/upload?token=' + encodeURIComponent(State.token) +
                          '&name=' + encodeURIComponent($('#f-dir').value.replace(/\//g, '_') + f.name),
                          { method: 'POST', body: fd });
    const j = await r.json();
    toast(`${f.name}: ${j.ok ? 'OK' : j.msg}`, j.ok ? 'ok' : 'bad');
  }
  refreshFiles();
};

/* ------------------------------ 日志页 ------------------------------ */
function appendLog(line) {
  State.logs.push(line);
  if (State.logs.length > 1200) State.logs.splice(0, 200);
  if (!$('#tab-log').classList.contains('on')) return;   // 不在该页就不刷 DOM
  const v = $('#logview');
  v.textContent += line + '\n';
  if (v.textContent.length > 60000) v.textContent = v.textContent.slice(-40000);
  if ($('#log-follow').checked) v.scrollTop = v.scrollHeight;
}
$('#log-clear').onclick = () => { $('#logview').textContent = ''; State.logs = []; };

/* ------------------------------ OTA 页 ------------------------------ */
function otaLog(s) {
  const el = $('#o-out');
  if (!el.textContent.trim() || el.textContent.length > 4000) el.textContent = s;
  else el.textContent += '\n' + s;
}
function otaProgress(pct, bytes) {
  $('#o-prog').style.width = Math.min(100, pct) + '%';
  if (pct % 10 === 0 || pct >= 100) otaLog(`${pct}% ${fmtBytes(bytes)}`);
}

// 选完文件自动识别类型并开始上传（唯一的 OTA 上传入口）
$('#o-file').onchange = async () => {
  const f = $('#o-file').files[0];
  if (!f) return;
  $('#o-out').textContent = '';
  $('#o-prog').style.width = '0%';

  // 读前 4 字节判断类型：FKFS = 全量包；否则当普通 ESP32 固件（0xE9）
  let head = new Uint8Array(0);
  try { head = new Uint8Array(await f.slice(0, 4).arrayBuffer()); } catch (_) {}
  const isFull = head.length === 4 && head[0] === 0x46 && head[1] === 0x4B
                                 && head[2] === 0x46 && head[3] === 0x53;
  const isApp  = head.length >= 1 && head[0] === 0xE9;
  // PLE1 / PLE\0 = 本地故事模型，不该走 OTA（会写坏 app 或白传）
  const isModel = head.length === 4 && head[0] === 0x50 && head[1] === 0x4C
                                  && head[2] === 0x45;

  if (isModel) {
    otaLog(`✗ ${f.name} 是「本地故事模型」，不能在这里升级`);
    otaLog('  · 模型请到「模型」页 → 本地故事模型 → 上传并启用');
    otaLog('  · 模型只写 model 分区，和固件/全量包是两条独立的升级路径');
    return toast('模型请去模型页上传', 'warn');
  }

  if (!isFull && !isApp) {
    otaLog(`✗ ${f.name} 不是可识别的固件`);
    otaLog('  · 普通固件首字节应为 0xE9');
    otaLog('  · 全量包 magic 应为 FKFS');
    otaLog('  · 本地故事模型（PLE1 开头）请到「模型」页上传');
    return toast('文件类型不对', 'bad');
  }

  const url = isFull ? '/api/ota_all' : '/api/ota';
  otaLog(`识别为 ${isFull ? '全量包（固件+前端）' : '普通固件（仅 app 分区）'}`);
  otaLog(`文件 ${f.name}  ${fmtBytes(f.size)}`);
  otaLog('上传中…');
  toast(isFull ? '全量包上传中…' : '固件上传中…', 'warn');

  const r = await fetch(url + '?token=' + encodeURIComponent(State.token),
                        { method: 'POST', body: f })
              .then(x => x.text()).catch(e => 'ERR ' + e);
  otaLog('服务端: ' + r);
};
$('#o-reboot').onclick = () => send({ t: 'reboot' }).then(() => toast('重启中…', 'warn'));
$('#o-fs').onclick = () => alert('前端文件在工程 data/ 目录，PC 上执行：\n\n  pio run -t uploadfs\n\n即可只更新网页，不动固件。');

/* ------------------------------ 设置页 ------------------------------ */
$('#c-save').onclick = () => saveCfg(false);
$('#c-save-reboot').onclick = () => saveCfg(true);
$('#c-apply').onclick = () => saveCfg(false);

// 清空全部 WiFi：NVS 列表清掉，重启后回热点 ESP32-AI
$('#c-clear-wifi').onclick = async () => {
  if (!confirm('清空所有已保存的 WiFi？设备重启后会开热点 ESP32-AI（12345678），用它重连后台。')) return;
  const r = await send({ t: 'wifi_clear' });
  if (r.t === 'error') return toast(r.msg, 'bad');
  toast('已清空全部 WiFi，重启后回热点', 'ok');
  loadWifiList();
};

async function saveCfg(reboot) {
  const body = { t: 'cfg', reboot, autoexec: $('#c-autoexec').checked };
  // WiFi 现在由「添加到列表」独立管理（多套），这里只管其它设置
  if ($('#c-token').value) { body.token = $('#c-token').value; State.token = body.token;
                             localStorage.setItem('esp32.token', body.token); }
  if ($('#c-led').value)   body.led = +$('#c-led').value;
  body.fallback = $('#c-fb').checked;
  // 静态 IP：三个框都空就当 DHCP
  const sip = $('#c-sip').value.trim();
  if (sip) {
    body.static_ip   = sip;
    body.static_mask = $('#c-smask').value.trim() || '255.255.255.0';
    body.static_gw   = $('#c-sgw').value.trim();
    body.static_dns  = $('#c-sdns').value.trim();
  } else {
    body.static_ip = '';        // 清空 = 恢复 DHCP
  }
  const r = await send(body);
  if (r.t === 'error') return toast(r.msg, 'bad');
  toast(reboot ? '已保存，设备重启中' : '已保存到 NVS', 'ok');
}

/* ---------------- 多套 WiFi 管理 ---------------- */
let wifiList = [];

async function loadWifiList() {
  const r = await send({ t: 'wifi_list' }).catch(() => null);
  wifiList = (r && r.list) || [];
  renderWifiList();
}

function renderWifiList() {
  const tb = $('#wifi-list');
  if (!tb) return;
  if (!wifiList.length) {
    tb.innerHTML = '<tr><td>还没有保存任何 WiFi —— 开机直接进热点模式</td></tr>';
    return;
  }
  const cur = ($('#c-saved-wifi') || {}).dataset ? '' : '';
  tb.innerHTML = wifiList.map((w, i) => {
    const first = i === 0;   // 列表首位 = 优先连接
    return `<tr>
      <td>${esc(w.s)}${first ? ' <span class="ok">优先</span>' : ''}${w.hasP ? '' : ' <span class="note">(无密码)</span>'}</td>
      <td><button data-wuse="${i}"${first ? ' disabled' : ''}>${first ? '已优先' : '使用'}</button>
          <button data-wdel="${i}" class="danger">删除</button></td></tr>`;
  }).join('');
  tb.querySelectorAll('[data-wuse]').forEach(b => b.onclick = async () => {
    const w = wifiList[+b.dataset.wuse];
    if (!w) return;
    const now = confirm(`优先连接「${w.s}」？\n确定 = 立即重启连接该网络\n取消 = 只改顺序，下次重启生效`);
    const r = await send({ t: 'wifi_use', index: +b.dataset.wuse, reboot: now });
    if (r.t === 'error') return toast(r.msg, 'bad');
    toast(now ? `重启中，将连接「${w.s}」` : `「${w.s}」已设为优先，下次重启生效`, 'ok');
    loadWifiList();
  });
  tb.querySelectorAll('[data-wdel]').forEach(b => b.onclick = async () => {
    const i = +b.dataset.wdel;
    const w = wifiList[i];
    if (!w) return;
    if (!confirm(`删除 WiFi「${w.s}」？`)) return;
    const r = await send({ t: 'wifi_del', index: i });
    if (r.t === 'error') return toast(r.msg, 'bad');
    toast('已删除「' + w.s + '」', 'ok');
    loadWifiList();
  });
}

// 添加一套 WiFi 到列表
$('#c-wifi-add').onclick = async () => {
  const ssid = $('#c-ssid').value.trim();
  const pass = $('#c-pass').value;
  if (!ssid) return toast('先填 SSID', 'bad');
  const r = await send({ t: 'wifi_add', ssid, pass });
  if (r.t === 'error') return toast(r.msg, 'bad');
  $('#c-ssid').value = '';
  $('#c-pass').value = '';
  toast(`已添加「${ssid}」，下次重启会尝试连接`, 'ok');
  loadWifiList();
};
$('#c-show-wifi').onclick = async () => {
  const box = $('#c-wifi-view');
  const btn = $('#c-show-wifi');
  if (box.style.display !== 'none') {
    box.style.display = 'none';
    btn.textContent = '查看已保存的 WiFi';
    return;
  }
  const r = await send({ t: 'wifi_saved' });
  if (r.t === 'error') return toast(r.msg, 'bad');
  const list = (r && r.list) || [];
  if (!list.length) {
    box.textContent = '没有保存任何 WiFi —— 开机直接进热点模式\n热点：ESP32-AI / 12345678 → http://192.168.4.1/';
  } else {
    const cur = r.sta ? (r.cur || '') : '';
    let out = `共 ${list.length} 套已保存：`;
    list.forEach((w, i) => {
      const mark = (cur && w.s === cur) ? '  ← 当前连接' : '';
      out += `\n\n${i + 1}. ${w.s}${mark}\n   密码 ${w.p ? w.p : '(开放网络)'}`;
    });
    out += `\n\n状态     ${r.sta ? '已连接' : '未连接（当前热点模式）'}`;
    out += `\nIP       ${r.ip || '—'}`;
    out += `\n降级热点 ${r.fallback ? '开启（全连不上就开热点）' : '关闭'}`;
    box.textContent = out;
  }
  box.style.display = '';
  btn.textContent = '隐藏';
};

// 扫描附近 WiFi：扫描会短暂中断热点，所以先触发扫描，再轮询拉缓存结果
$('#c-scan').onclick = async () => {
  const btn = $('#c-scan');
  btn.textContent = '扫描中…'; btn.disabled = true;
  // 触发扫描（响应可能因热点中断丢失，固件会把结果缓存）
  try {
    const ctl = new AbortController();
    const to = setTimeout(() => ctl.abort(), 15000);
    await fetch('/api/cmd', { method: 'POST',
      body: new URLSearchParams({ t: 'wifi_scan' }), signal: ctl.signal });
    clearTimeout(to);
  } catch (e) { /* 扫描期间无线会中断，忽略 */ }
  // 轮询拉缓存结果（等热点恢复）
  let r = null;
  for (let i = 0; i < 6; i++) {
    await new Promise(res => setTimeout(res, 2000));
    try {
      r = await fetch('/api/cmd', { method: 'POST',
        body: new URLSearchParams({ t: 'wifi_scan_result' }) }).then(x => x.json());
      if (r && r.nets && r.nets.length) break;
    } catch (e) { r = null; }
  }
  btn.textContent = '扫描附近 WiFi'; btn.disabled = false;
  if (!r || r.t === 'error' || !(r.nets || []).length) {
    return toast('没扫到热点或连接中断，请重试', 'warn');
  }
  const seen = new Set();
  const nets = (r.nets || [])
    .filter(n => { if (seen.has(n.ssid)) return false; seen.add(n.ssid); return true; })
    .sort((a, b) => b.rssi - a.rssi);
  const sel = $('#c-nets');
  sel.innerHTML = '<option value="">选择热点填入 SSID…</option>' +
    nets.map(n => `<option value="${esc(n.ssid)}">${esc(n.ssid)}（${n.rssi} dBm${n.enc ? '' : ' · 开放'}）</option>`).join('');
  sel.hidden = false;
  toast(`扫到 ${nets.length} 个热点，选一个填入 SSID`, 'ok');
};
$('#c-nets').onchange = () => {
  const v = $('#c-nets').value;
  if (v) { $('#c-ssid').value = v; $('#c-pass').focus(); }
};

/* ------------------------------ Tabs ------------------------------ */
const TAB_ORDER = $$('#tabs button').map(b => b.dataset.tab);

// dir: 1 = 从右滑入（往后翻），-1 = 从左滑入（往前翻），0 = 默认
function switchTab(name, dir) {
  const b = $('#tabs button[data-tab="' + name + '"]');
  if (!b) return;
  const cur = TAB_ORDER.findIndex(n => $('#tab-' + n).classList.contains('on'));
  const next = TAB_ORDER.indexOf(name);
  const d = dir || (cur >= 0 && next >= 0 ? (next > cur ? 1 : (next < cur ? -1 : 0)) : 0);

  $$('#tabs button').forEach(x => x.classList.remove('on'));
  $$('main section').forEach(x => x.classList.remove('on'));
  b.classList.add('on');
  const sec = $('#tab-' + name);
  sec.style.setProperty('--dir', d || 1);
  // class 刚被移除再添加，浏览器会自然重播 secIn 动画，无需手动重启
  sec.classList.add('on');
  // 内容回到顶部，动画不抖
  const m = sec.closest('main');
  if (m) m.scrollTop = 0;

  b.scrollIntoView({ block:'nearest', inline:'center' });
  if (name === 'log') { $('#logview').textContent = State.logs.join('\n'); $('#logview').scrollTop = 1e9; }
  if (name === 'model') refreshModelList();
  if (name === 'files') refreshFiles();
}

$$('#tabs button').forEach(b => b.onclick = () => switchTab(b.dataset.tab));

// 手机左右滑动切换页面
(function initSwipe() {
  let x0 = 0, y0 = 0, tracking = false;
  const MIN_DX = 60;      // 横向位移阈值
  const RATIO  = 1.6;     // 横向必须明显大于纵向，避免和上下滚动打架

  document.addEventListener('touchstart', (e) => {
    if (e.touches.length !== 1) { tracking = false; return; }
    // 输入框/选择器/滑块/弹窗里不劫持手势
    const t = e.target;
    if (t.closest('input,textarea,select,.tutorial,#toast,.model-menu')) { tracking = false; return; }
    x0 = e.touches[0].clientX;
    y0 = e.touches[0].clientY;
    tracking = true;
  }, { passive: true });

  document.addEventListener('touchend', (e) => {
    if (!tracking) return;
    tracking = false;
    const t = e.changedTouches[0];
    const dx = t.clientX - x0;
    const dy = t.clientY - y0;
    if (Math.abs(dx) < MIN_DX) return;
    if (Math.abs(dx) < Math.abs(dy) * RATIO) return;   // 更像纵向滚动，忽略
    const cur = TAB_ORDER.findIndex(n => $('#tab-' + n).classList.contains('on'));
    if (cur < 0) return;
    // 左滑 → 下一页；右滑 → 上一页
    const next = dx < 0 ? cur + 1 : cur - 1;
    if (next < 0 || next >= TAB_ORDER.length) return;
    switchTab(TAB_ORDER[next]);
  }, { passive: true });
})();

/* ------------------------------ toast ------------------------------ */
let toastTimer = null;
function toast(msg, kind = 'ok') {
  const el = $('#toast');
  el.textContent = msg;
  el.className = kind;
  el.classList.add('show');
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => el.classList.remove('show'), 2600);
}

/* ------------------------------ 启动 ------------------------------ */
$('#chatsend').onclick = doChat;
$('#chatinput').addEventListener('keydown', e => { if (e.key === 'Enter') doChat(); });

// 清除对话：板子端本来就不留历史（每条独立推理），所以只需清前端 DOM。
// 不弹 confirm——误触代价几乎为零，而 Ctrl+K 也走这里。
function clearChat() {
  $('#chatlog').innerHTML = '';
  chatHistory = [];
  try { localStorage.removeItem(HIST_KEY); } catch (_) {}
  setMeta('对话已清除（历史记录也已清空）',
          cloudMode ? cloudSrcName() : '本地·规则');
  $('#chatinput').focus();
}
$('#chat-clear').onclick = clearChat;
document.addEventListener('keydown', e => {
  if ((e.ctrlKey || e.metaKey) && e.key.toLowerCase() === 'k') {
    e.preventDefault();
    $$('#tabs button').forEach(x => x.classList.remove('on'));
    $$('main section').forEach(x => x.classList.remove('on'));
    $('#tabs button[data-tab="chat"]').classList.add('on');
    $('#tab-chat').classList.add('on');
    clearChat();
  }
});
$('#quickchips').addEventListener('click', e => {
  if (e.target.tagName !== 'BUTTON') return;
  /* 「开头」是个**填空助手**，不是发送键：点一下把「开头：」塞进输入框并把光标
     放到末尾，用户接着写「小明和小狗」再回车。所以这里要提前 return，
     不能走下面那条「填入并直接发送」的路。 */
  if (e.target.id === 'chip-story') {
    const inp = $('#chatinput');
    inp.value = '开头：';
    inp.focus();
    try { inp.setSelectionRange(inp.value.length, inp.value.length); } catch (_) {}
    toast('已填入「开头：」，接着写你要的开头', 'ok');
    return;
  }
  $('#chatinput').value = e.target.textContent; doChat();
});

/* 板载 RGB 亮度滑块（S3 专属，32E 上整块被隐藏）。
   拖动时实时下发，但要做节流：滑块每像素都触发 input 事件，
   一股脑往 WS 灌会把队列塞满。 */
{
  const bri = $('#led-bri');
  const briVal = $('#led-bri-val');
  if (bri) {
    let pending = null, lastSent = 0, lastVal = -1;
    const push = () => {
      const v = +bri.value;
      if (briVal) briVal.textContent = String(v);
      lastSent = Date.now();
      lastVal = v;
      send({ t: 'led', bright: v }).catch(() => {});
    };
    bri.oninput = () => {
      if (briVal) briVal.textContent = String(bri.value);   // 数字立刻跟手
      clearTimeout(pending);
      const gap = Date.now() - lastSent;
      if (gap >= 120) push();
      else pending = setTimeout(push, 120 - gap);
    };
    // 松手时补一发，确保最终值一定送到
    bri.onchange = () => {
      if (+bri.value !== lastVal) { clearTimeout(pending); push(); }
    };
  }
}

/* 交还状态灯：语音/指令手工把板载灯点成某个颜色后，灯被"占用"、状态灯不再自动
   接管（markBuiltinLed），点这个按钮把控制权还回去（{"t":"led","mode":"auto"}）。 */
{
  const btn = $('#led-auto');
  if (btn) {
    btn.onclick = async () => {
      try {
        await send({ t: 'led', mode: 'auto' });
        toast('已交还状态灯（自动跟随连接/生成状态）', 'ok');
      } catch (e) {
        toast('交还失败，请重试', 'warn');
      }
    };
  }
}

/* 生成结束灯效主题（S3 专属）：0标准红蓝交替 / 1柔和蓝灯慢闪 / 2安静不闪。
   只影响「故事刚写完」那 5 秒提示，选择存进设备 NVS，重启也保留。 */
{
  const thSel = $('#led-theme');
  if (thSel) {
    thSel.onchange = async () => {
      const v = +thSel.value;
      try {
        await send({ t: 'led', theme: v });
        toast(v === 0 ? '结束灯效：标准（红蓝交替）'
            : v === 1 ? '结束灯效：柔和（蓝灯慢闪）'
                      : '结束灯效：安静（不闪）', 'ok');
      } catch (e) {
        toast('切换失败，请重试', 'warn');
      }
    };
  }
}
// 手动重连：用 forceReconnect（connect() 在 socket 半死时会早退，点了没反应）
$('#btn-reconnect').onclick = () => { State.retry = 0; forceReconnect(); toast('正在重连…', 'warn'); };

// 页面可见时轮询状态（WS 断了也能看到最新数据）
setInterval(() => { fetch('/api/status').then(r => r.json()).then(renderStatus).catch(() => {}); }, 4000);
// 记录当前分区标签（从 status 的 reset 字段等推断，这里用简单请求）
fetch('/api/cmd', { method: 'POST', body: new URLSearchParams({ t: 'status' }) })
  .then(r => r.json()).then(m => { window.__slot = m.slot || 'ota_0'; renderStatus(m); }).catch(() => {});

/* ------------------------------ 新手教程 ------------------------------ */
// 显示由 <html data-tutorial="1"> 控制（head 内联脚本在解析阶段就设好，弹出更快）。
const TUTORIAL_KEY = 'esp32.tutorial';
const tutorialOn = localStorage.getItem(TUTORIAL_KEY) !== 'off';
$('#c-tutorial').checked = tutorialOn;
function showTutorial()  {
  $('#tutorial').classList.remove('hidden');
  document.documentElement.setAttribute('data-tutorial', '1');
}
function hideTutorial()  {
  document.documentElement.removeAttribute('data-tutorial');
  $('#tutorial').classList.add('hidden');
}
$('#c-tutorial').onchange = () => {
  const on = $('#c-tutorial').checked;
  localStorage.setItem(TUTORIAL_KEY, on ? 'on' : 'off');
  if (!on) hideTutorial();
  toast(on ? '已开启：每次进入显示教程' : '已关闭：不再自动显示教程', 'ok');
};
$('#tutorial-close').onclick = () => hideTutorial();
$('#tutorial-never').onclick = () => {
  localStorage.setItem(TUTORIAL_KEY, 'off');
  $('#c-tutorial').checked = false;
  hideTutorial();
  toast('已关闭新手教程，可在「设置」里重新开启', 'ok');
};

// 云端 AI 切换（本地意图分类 vs 云端 LLM）
$('#chat-cloud').onclick = () => {
  cloudMode = !cloudMode;
  $('#chat-cloud').textContent = cloudMode ? '云端' : '本地';
  $('#chat-cloud').classList.toggle('on', cloudMode);
  // 输入框不显示提示文字（按要求去除）；当前模式看右上角「本地/云端」按钮即可
  updateCloudUI();
  toast(cloudMode ? '已切到云端 AI' : '已切到本地 AI', 'ok');
  if (cloudMode) fetchModelList();
};

// 路 A：云端读取设备状态开关（只读，默认关）
$('#chat-sense').onclick = () => {
  senseMode = !senseMode;
  localStorage.setItem('esp32.sense', senseMode ? 'on' : 'off');
  updateSenseBtn();
  toast(senseMode
    ? '已开启：云端会读取针脚/传感器状态（只读，不控制硬件）'
    : '已关闭：云端只看你的文字，不读设备状态', 'ok');
};

// 从云端 API 拉取模型列表。固件在独立任务里跑 TLS，结果用广播推回来，
// 所以这里只负责触发 + 等前端消息，不再依赖 send() 的 Promise。
let modelsWaitTimer = null;

function fetchModelList(force) {
  if (!force && cloudModelList.length) { renderModelMenu(); return; }
  renderModelMenu(true);
  setPickerName('model-picker-name', '拉取中…');
  if (!State.open) { toast('WebSocket 未连接', 'bad'); return; }
  send({ t: 'cloud_models' }).catch(() => {});

  clearTimeout(modelsWaitTimer);
  modelsWaitTimer = setTimeout(() => {
    if (!cloudModelList.length) {
  setPickerName('model-picker-name', '拉取失败');
      const menu = $('#model-menu');
      if (menu) menu.innerHTML =
        '<div class="mi-empty">超时无响应<br>检查 WiFi 是否连上外网<br>以及 API 地址是否可达</div>';
      toast('拉取模型超时（TLS 握手或网络太慢）', 'bad');
    }
  }, 20000);
}

// 收到固件推来的模型列表
function onCloudModels(m) {
  clearTimeout(modelsWaitTimer);
  const models = (m && m.models) || [];
  cloudModelList = models;

  if (!models.length) {
    const msg = (m && m.msg) || '没拿到模型';
  setPickerName('model-picker-name', '拉取失败');
    const menu = $('#model-menu');
    if (menu) {
      const raw = (m && m.raw) ? `<br><span style="opacity:.6">${esc(m.raw)}</span>` : '';
      const http = (m && m.http !== undefined) ? `<br>HTTP ${m.http}` : '';
      menu.innerHTML = `<div class="mi-empty">${esc(msg)}${http}${raw}</div>`;
    }
    toast('拉取失败：' + msg, 'bad');
    return;
  }

  // 自动填入：保留设备当前模型，没有就选第一个并写入 NVS
  let pick = currentModel && models.includes(currentModel) ? currentModel : '';
  if (!pick) {
    pick = models[0];
    send({ t: 'cloud_cfg', cloud_model: pick, cloud_enabled: true }).catch(() => {});
  }
  currentModel = pick;
  if ($('#c-model')) $('#c-model').value = pick;
  setPickerName('model-picker-name', pick);
  renderModelMenu();

  // 云端模型列表写进 #cm-list（专用表），别再覆盖 #m-list（那是本地 .ain 列表）
  const tb = $('#cm-list');
  if (tb) {
    tb.innerHTML = models.map(x => `<tr><td>${esc(x)}</td>
        <td><button data-pick="${esc(x)}">选用</button></td></tr>`).join('');
    tb.querySelectorAll('[data-pick]').forEach(b => b.onclick = () => pickModel(b.dataset.pick));
  }
  toast(`已从云端拉到 ${models.length} 个模型`, 'ok');
}

// 渲染 DSH 风格下拉菜单
function renderModelMenu(loading) {
  const menu = $('#model-menu');
  if (!menu) return;
  if (loading) { menu.innerHTML = '<div class="mi-load">正在从云端拉取…</div>'; return; }
  if (!cloudModelList.length) {
    menu.innerHTML = '<div class="mi-empty">没拿到模型<br>先在「模型」页配好 API 地址和 Key</div>';
    return;
  }
  menu.innerHTML = cloudModelList.map(m => {
    const on = m === currentModel ? ' on' : '';
    return `<button class="mi${on}" data-model="${esc(m)}">
      <span>${esc(m)}</span><span class="tick">✓</span></button>`;
  }).join('');
  menu.querySelectorAll('[data-model]').forEach(b =>
    b.onclick = () => pickModel(b.dataset.model));
}

// 选定模型：写 NVS + 更新所有 UI
async function pickModel(m) {
  if (!m) return;
  currentModel = m;
  setPickerName('model-picker-name', m);
  if ($('#c-model')) $('#c-model').value = m;
  renderModelMenu();
  closeModelMenu();
  await send({ t: 'cloud_cfg', cloud_model: m, cloud_enabled: true });
  toast('已切到模型：' + m, 'ok');
}

function openModelMenu() {
  $('#model-picker').classList.add('open');
  if (!cloudModelList.length) fetchModelList();
  else renderModelMenu();
}
function closeModelMenu() { $('#model-picker').classList.remove('open'); }
function toggleModelMenu() {
  if ($('#model-picker').classList.contains('open')) closeModelMenu();
  else { closeApiMenu(); openModelMenu(); }
}

/* ---------------- 对话页 API 选择器 ---------------- */
function currentApiLabel() {
  const curBase = ($('#c-base').value || '').trim();
  if (!curBase) return '未配置';
  const p = provList.find(x => (x.b || '').trim() === curBase);
  if (p) return p.n || p.b;
  return curBase.replace(/^https?:\/\//, '').split('/')[0];
}

// 设置选择器名字：超出宽度时启用跑马灯横向滚动，保证整行不撑开
function setPickerName(id, text) {
  const el = document.getElementById(id);
  if (!el) return;
  el.textContent = text;
  el.classList.remove('scroll');
  el.style.removeProperty('--shift');
  el.style.removeProperty('--dur');
  // 下一帧量宽度（等布局完成）
  requestAnimationFrame(() => {
    const clip = el.parentElement;          // .pname-clip
    const overflow = el.scrollWidth - (clip ? clip.clientWidth : el.clientWidth);
    if (overflow > 2) {
      el.style.setProperty('--shift', `-${overflow}px`);
      el.style.setProperty('--dur', `${Math.max(4, Math.min(14, overflow / 14))}s`);
      el.classList.add('scroll');
    }
  });
}

function updateApiLabel() {
  setPickerName('api-picker-name', currentApiLabel());
}

function renderApiMenu() {
  const menu = $('#api-menu');
  if (!menu) return;
  if (!provList.length) {
    menu.innerHTML = '<div class="mi-empty">还没有 API 预设<br>去「模型」页填地址 + Key<br>再点「存为新预设」</div>';
    return;
  }
  const curBase = ($('#c-base').value || '').trim();
  menu.innerHTML = provList.map((p, i) => {
    const on = (p.b || '').trim() === curBase ? ' on' : '';
    return `<button class="mi${on}" data-api="${i}">
      <span>${esc(p.n || p.b || '(未命名)')}</span><span class="tick">✓</span></button>`;
  }).join('');
  menu.querySelectorAll('[data-api]').forEach(b => b.onclick = () => {
    closeApiMenu();
    useProvider(+b.dataset.api);
  });
}

function openApiMenu() {
  $('#api-picker').classList.add('open');
  if (!provList.length) loadProviders();   // 首次打开顺便拉一次
  renderApiMenu();
}
function closeApiMenu() { $('#api-picker') && $('#api-picker').classList.remove('open'); }
function toggleApiMenu() {
  if ($('#api-picker').classList.contains('open')) closeApiMenu();
  else { closeModelMenu(); openApiMenu(); }
}

$('#api-picker-btn').onclick = (e) => { e.stopPropagation(); toggleApiMenu(); };
$('#api-menu').onclick = (e) => e.stopPropagation();

$('#model-picker-btn').onclick = (e) => { e.stopPropagation(); toggleModelMenu(); };
/* 「刷新」只重新拉云端模型列表，**不动**当前模式。
   以前这里在本地模式下会顺手把界面切到云端（理由是"拉来的模型没处用"），
   结果用户只是想刷新一下列表，模式却被改掉了 —— 现在纯粹刷新。 */
$('#model-refresh').onclick = (e) => {
  e.stopPropagation();
  cloudModelList = [];                 // 强制重新拉取
  setPickerName('model-picker-name', '拉取中…');
  fetchModelList(true);
};
// 点菜单内部不关闭，点外面关闭
$('#model-menu').onclick = (e) => e.stopPropagation();
document.addEventListener('click', () => { closeModelMenu(); closeApiMenu(); });
document.addEventListener('keydown', (e) => { if (e.key === 'Escape') { closeModelMenu(); closeApiMenu(); } });

// 推理等级滑块：吸附到固定档位 0=off / 33=low / 66=high / 100=max
const EFFORT_GRADS = {
  off:  'linear-gradient(90deg, #e5e7eb, #f3f4f6)',
  low:  'linear-gradient(90deg, #3b82f6, #93c5fd)',
  high: 'linear-gradient(90deg, #5b21b6, #7c3aed, #a78bfa, #ddd6fe)',
  max:  'linear-gradient(90deg, #4c1d95, #7c3aed, #c084fc, #e9d5ff)'
};
const EFFORT_DOT_POS = [12, 37, 62, 87];

// 轨道：档位渐变 + 只在手柄右侧（未滑过区域）显示刻度点
function updateEffortVisual(v, idx) {
  const label = EFFORT_LABELS[idx].toLowerCase();
  const dots = EFFORT_DOT_POS.filter(p => p > v)
    .map(p => `radial-gradient(circle at ${p}% 50%, #cbd5e1 2px, transparent 2.5px)`).join(', ');
  const grad = EFFORT_GRADS[label] || EFFORT_GRADS.off;
  $('#effort').style.setProperty('--effort-track', dots ? dots + ',' + grad : grad);
}

function setEffortIdx(idx) {
  const v = EFFORT_POINTS[idx];
  const label = EFFORT_LABELS[idx].toLowerCase();
  $('#effort').value = v;
  $('#effort-val').textContent = EFFORT_LABELS[idx];
  $('#effort-val').classList.remove('off', 'low', 'high', 'max');
  $('#effort-val').classList.add(label);
  $('#effort').classList.remove('off', 'low', 'high', 'max');
  $('#effort').classList.add(label);
  updateEffortVisual(v, idx);
}

$('#effort').oninput = () => {
  const v = +$('#effort').value;
  let idx = 0, best = Infinity;
  EFFORT_POINTS.forEach((p, i) => {
    const d = Math.abs(v - p);
    if (d < best) { best = d; idx = i; }
  });
  setEffortIdx(idx);
};
// 初始档位（HTML value=66 → High，idx=2）
setEffortIdx(2);

// 云端模式：输入框内上传文本文件，内容填入输入框
$('#chat-upload').onclick = () => $('#chat-file').click();
$('#chat-file').onchange = () => {
  const f = $('#chat-file').files[0];
  if (!f) return;
  if (f.size > 100 * 1024) return toast('文件太大（>100KB）', 'bad');
  const reader = new FileReader();
  reader.onload = () => {
    $('#chatinput').value = String(reader.result || '').slice(0, 2000);
    toast('已读入 ' + f.name + '（' + f.size + 'B）', 'ok');
  };
  reader.onerror = () => toast('读取失败', 'bad');
  reader.readAsText(f);
};

// 保存云 API 配置（base/key/model/enabled 写 NVS），成功后自动拉取模型列表
$('#c-cloud-save').onclick = async () => {
  const body = { t: 'cloud_cfg', cloud_base: $('#c-base').value, cloud_model: $('#c-model').value, cloud_enabled: $('#c-cloud').checked };
  if ($('#c-key').value) body.cloud_key = $('#c-key').value;
  const r = await send(body);
  const bad = r.t === 'error';
  toast(bad ? r.msg : '云 API 配置已保存，正在拉取模型列表…', bad ? 'bad' : 'ok');
  $('#c-key').value = '';
  if (!bad) {
    cloudModelList = [];           // 配置变了，旧列表作废
  setPickerName('model-picker-name', '拉取中…');
    updateApiLabel();
    fetchModelList(true);          // 保存后自动拉取 + 自动填入
  }
};

// 填完 API 地址 / Key（失焦或回车）也自动保存并拉取
async function autoSaveCloud() {
  const base = $('#c-base').value.trim();
  const key  = $('#c-key').value.trim();
  if (!base && !key) return;                 // 都没填，不动
  const body = { t: 'cloud_cfg', cloud_base: base, cloud_model: $('#c-model').value,
                 cloud_enabled: true };
  if (key) body.cloud_key = key;
  const r = await send(body);
  if (r.t === 'error') return;
  $('#c-key').value = '';
  $('#c-cloud').checked = true;
  cloudModelList = [];
  setPickerName('model-picker-name', '拉取中…');
  updateApiLabel();
  fetchModelList(true);
}
['c-base', 'c-key'].forEach(id => {
  const el = $('#' + id);
  el.addEventListener('blur', () => { if (el.value.trim()) autoSaveCloud(); });
  el.addEventListener('keydown', (e) => { if (e.key === 'Enter') { e.preventDefault(); autoSaveCloud(); } });
});

// 快速切换模型：按钮由 fetchModelList 动态生成，绑定也在那里完成（无预设）

/* 云端 API 备份 / 导入 —— 换板子、重刷固件、搬机器时的免手抄通道
   导出：cloud_backup（含明文 Key + 全部预设）→ 存成 .json 文件
   导入：读文件 → cloud_restore → 覆盖本板 base/key/model/enabled + 预设整表
   两边都走口令保护的指令，前端不必再问 token（send 会自动带上）。 */
$('#c-backup-btn').onclick = async () => {
  const out = $('#c-bak-out');
  const btn = $('#c-backup-btn');
  btn.disabled = true;
  out.textContent = '正在从设备读取云端配置…';
  let r;
  try { r = await send({ t: 'cloud_backup' }, 20000); }
  catch (e) { btn.disabled = false; out.textContent = '备份异常：' + e; return; }
  btn.disabled = false;

  if (!r || r.t !== 'cloud_backup') {
    out.textContent = '✗ 备份失败\n' + ((r && (r.msg || r.t)) || '无响应（设备可能还没升级到支持备份的固件）');
    toast('备份失败', 'bad');
    return;
  }

  const dump = {
    kind: 'esp32-cloud-api-backup',
    v: 1,
    exportedAt: new Date().toISOString(),
    from: { board: r.board || '', fw: r.fw || '' },
    base: r.base || '',
    key: r.key || '',
    model: r.model || '',
    enabled: !!r.enabled,
    providers: r.providers || [],
  };
  const text = JSON.stringify(dump, null, 2);
  const stamp = new Date().toISOString().replace(/[:]/g, '-').slice(0, 19);
  const name = 'cloud-api-' + String(r.board || 'esp32').replace(/[^\w-]+/g, '') + '-' + stamp + '.json';
  try {
    const blob = new Blob([text], { type: 'application/json' });
    const url = URL.createObjectURL(blob);
    const a = document.createElement('a');
    a.href = url; a.download = name;
    document.body.appendChild(a); a.click(); a.remove();
    setTimeout(() => URL.revokeObjectURL(url), 4000);
  } catch (e) {
    out.textContent = '✗ 生成文件失败：' + e + '\n（可直接复制下面的 JSON）\n' + text;
    return;
  }

  const n = dump.providers.length;
  out.textContent = `✓ 已备份\n来源 ${dump.from.board || '-'} · ${dump.from.fw || '-'}\n`
    + `地址 ${dump.base || '(空)'}\n模型 ${dump.model || '(空)'}\n`
    + `Key ${dump.key ? dump.key.length + ' 字符' : '（无）'} · 预设 ${n} 条\n`
    + `文件 ${name}`;
  toast(`已备份（含 Key，${n} 条预设）`, 'ok');
};

$('#c-restore-btn').onclick = () => $('#c-restore-file').click();

$('#c-restore-file').onchange = () => {
  const f = $('#c-restore-file').files[0];
  if (!f) return;
  const out = $('#c-bak-out');
  if (f.size > 64 * 1024) { out.textContent = '✗ 文件太大（>64KB），不像备份文件'; return; }
  const reader = new FileReader();
  reader.onload = async () => {
    let bak;
    try { bak = JSON.parse(String(reader.result)); }
    catch (e) { out.textContent = '✗ 不是合法 JSON：' + e; toast('导入失败', 'bad'); return; }
    if (!bak || typeof bak !== 'object' || !('base' in bak || 'key' in bak || 'model' in bak)) {
      out.textContent = '✗ 这份 JSON 里没有 base / key / model 字段，不是云端配置备份';
      toast('导入失败', 'bad'); return;
    }

    out.textContent = '正在写入设备…';
    const btn = $('#c-restore-btn');
    btn.disabled = true;
    const r = await send({
      t: 'cloud_restore',
      base: bak.base || '',
      key: bak.key || '',
      model: bak.model || '',
      enabled: !!bak.enabled,
      providers: Array.isArray(bak.providers) ? bak.providers : [],
    }, 25000);
    btn.disabled = false;
    $('#c-restore-file').value = '';

    if (!r || r.t !== 'cloud_restore') {
      out.textContent = '✗ 导入失败\n' + ((r && (r.msg || r.t)) || '无响应');
      toast('导入失败', 'bad');
      return;
    }

    // 设备侧已生效：把页面上的输入框、模型列表、预设表一起刷成新值
    $('#c-base').value  = r.base || '';
    $('#c-model').value = r.model || '';
    $('#c-key').value   = '';
    $('#c-cloud').checked = !!r.enabled;
    cloudModelList = [];
    updateApiLabel();
    if (typeof loadProviders === 'function') loadProviders();
    if (r.base && r.enabled) fetchModelList(true);

    const provN = (typeof r.providers === 'number' && r.providers >= 0) ? r.providers : 0;
    out.textContent = `✓ 已导入\n地址 ${r.base || '(空)'}\n模型 ${r.model || '(空)'}\n`
      + `Key ${r.hasKey ? '已写入' : '（备份里没有 Key）'} · 预设 ${provN} 条\n`
      + `云端对话 ${r.enabled ? '已启用' : '未启用'}\n`
      + (r.base && r.enabled ? '正在重新拉取模型列表…' : '');
    toast('云端配置已导入', 'ok');
  };
  reader.onerror = () => { $('#c-bak-out').textContent = '✗ 读取文件失败'; };
  reader.readAsText(f);
};

/* 测试云端连接 —— 异步广播模式
   旧做法是发 cloud_chat 然后 await 90 秒，可固件改成「先回 cloud_ack、结果走
   广播」之后，await 立刻拿到 ack，测试框会显示「成功 0.00 秒 · 无响应」。
   现在：cloud_test → 立即 ack → 云端线程跑完把 {t:"cloud_test",text,ms} 广播回来，
   由 onCloudTest 收尾。秒表只在本地跳，不占 WS 请求。 */
const TEST_MAX_WAIT = 120000;   // 等广播的上限（慢 API 也别无限转）
let testPending = null;         // {t0, model, timer, guard}

// API 返回的错误文本（固件把失败也放在 text 里，前端按前缀认）
const TEST_ERR_RE = /^(HTTP \d|连接 .*失败|等待 \d+ 秒|响应异常|解析响应失败|API 错误|API 返回为空|未配置)/;

function testElapsed() {
  return testPending ? (Date.now() - testPending.t0) / 1000 : 0;
}

function testBtnReset() {
  if (testPending) {
    clearInterval(testPending.timer);
    clearTimeout(testPending.guard);
    testPending = null;
  }
  const btn = $('#c-test-btn');
  if (btn) btn.disabled = false;
}

function testTick() {
  if (!testPending) return;
  const out = $('#c-test-out');
  if (!out) return;
  out.textContent = `测试中…已等待 ${Math.floor(testElapsed())}s\n`
    + `模型 ${testPending.model}\n慢 API 可能要 30~60 秒，结果由设备广播回来，别关页面`;
}

$('#c-test-btn').onclick = async () => {
  if (testPending) return;                          // 已有一轮在等，忽略连点
  if (!State.open) {                                // 广播要靠 WS 回来
    toast('WebSocket 未连接，等连上再测（结果走广播）', 'warn');
    return;
  }

  const txt   = $('#c-test-input').value.trim() || '用一句话介绍你自己';
  const out   = $('#c-test-out');
  const model = ($('#c-model').value || '').trim() || '(未指定)';

  $('#c-test-btn').disabled = true;
  out.textContent = `测试中…已等待 0s\n模型 ${model}`;
  testPending = { t0: Date.now(), model, timer: null, guard: null };
  testPending.timer = setInterval(testTick, 1000);
  testPending.guard = setTimeout(() => {
    if (!testPending) return;
    const s = testElapsed().toFixed(1);
    testBtnReset();
    out.textContent = `✗ 等了 ${s} 秒没收到设备广播\n`
      + `设备可能还在请求慢 API —— 去「日志」页看结果，或稍后重测`;
  }, TEST_MAX_WAIT);

  // 只等「受理回执」；真正的结果不在这条响应里
  let r;
  try { r = await send({ t: 'cloud_test', text: txt }, 20000); }
  catch (e) {
    if (!testPending) return;
    testBtnReset();
    out.textContent = '测试发起异常：' + e;
    return;
  }

  // 广播可能比回执先到（很快失败时），那就已经收尾了
  if (!testPending) return;
  if (r && r.t === 'cloud_ack') return;              // 已受理，安静等广播

  testBtnReset();
  if (r && r.t === 'timeout') {
    out.textContent = '✗ 设备 20 秒没受理\n指令可能没发到，检查连接后重试';
  } else if (r && r.t === 'cloud_busy') {
    out.textContent = '✗ 云端线程忙\n' + (r.msg || '上一条请求还在跑，稍后再测');
  } else {
    out.textContent = '✗ 发起失败\n' + ((r && (r.msg || r.t)) || '无响应');
  }
};

// WS 广播回执：这里才是测试结果
function onCloudTest(m) {
  const text = String(m.text || '').trim() || '无响应';
  const isErr = TEST_ERR_RE.test(text);

  // 不是本页发起的测试（另一页面/另一台手机）：只 toast，不动本页按钮和输出框
  if (!testPending) {
    toast(isErr ? '云端测试失败：' + text.slice(0, 40) : '云端测试成功（其他页面发起）',
          isErr ? 'bad' : 'ok');
    return;
  }

  const model = testPending.model;
  const local = testElapsed();
  const ms = (m.ms > 0) ? m.ms : local * 1000;
  const secs = (ms / 1000).toFixed(2);
  const cps = (ms > 0 && text.length) ? (text.length / (ms / 1000)).toFixed(1) : '–';
  testBtnReset();

  const out = $('#c-test-out');
  if (isErr) {
    out.textContent = `✗ 失败（${secs} 秒）\n${text}`;
  } else {
    out.textContent = `✓ 成功  ${secs} 秒 · ${text.length} 字 · ${cps} 字/秒\n`
      + `模型 ${model}\n` + '─'.repeat(30) + '\n' + text;
  }
}

updateCloudUI();   // 初始状态：本地模式（显示快捷 chips，隐藏推理等级）

// 恢复历史对话（localStorage），刷新/重连后对话界面连续
(function restoreChat(){
  if (!chatHistory.length) return;
  const box = $('#chatlog');
  chatHistory.forEach(h => {
    const d = chatBubble(h.r === 'user' ? 'me' : 'ai', esc(h.c), h.r === 'user' ? '' : '历史');
    if (h.r !== 'user') addCopyBtn(d, h.c);
  });
  box.scrollTop = box.scrollHeight;
  // 恢复历史时也把来源行填上当前模式，避免下面那行空着看不出在用什么
  setMeta(`已恢复 ${Math.ceil(chatHistory.length / 2)} 轮历史对话`,
          cloudMode ? cloudSrcName() : (storyAvailable ? '本地·故事模型可用' : '本地·规则'));
})();

buildDevicePage();
connect();
// 连上后加载云端 API 预设（WebSocket 未连时会自动重试一次）
setTimeout(() => { if (State.open) { loadProviders(); loadWifiList(); } }, 2500);

