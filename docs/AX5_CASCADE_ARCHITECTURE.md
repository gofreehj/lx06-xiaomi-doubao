# LX06 + Redmi AX5 全新精简级联语音架构设计（ASR + LLM + TTS）

> **定位**：面向高频日常使用且对成本敏感的家庭语音助手。100% 复用已在 LX06 真机验证通过的轻量音频代理 **`lx06_audio_bridge`**（`1.0 MB` / `VmRSS ~2.2 MB`），在 **Redmi AX5** 端全新设计一套**极简、零历史包袱、全流式、可插拔供应商**的级联主控服务 `xiaoai_cascade_server`。
> - **一等标杆主链路（Phase 2 优先落地）**：火山豆包流式 ASR 2.0（SAUC WS）+ 火山方舟流式 LLM（SSE）+ 火山双向流式 TTS 3.0（WS），以低延迟流式体验作为全链路标杆基准；
> - **可插拔通用兼容链路（Phase 3 扩展）**：标准 OpenAI `/v1/audio/*` 与 `/v1/chat/completions` 兼容接口（如硅基流动 SiliconFlow `SenseVoiceSmall` / `DeepSeek` / `Qwen` / `CosyVoice2`、蚂蚁百灵、自建网关等），纯改 `cascade.ini` 即可自由迁移与混搭。

---

## 1. 架构红线与精简原则

1. **LX06 音箱端零改动**：
   - 保持 `lx06_audio_bridge` 与现有 `0xA55A` TCP 协议（见 [AX5_SPLIT_ARCHITECTURE_PLAN.md](./AX5_SPLIT_ARCHITECTURE_PLAN.md)）完全不变；
   - 完整继承已真机跑通的 **48k→16k 31 阶 Kaiser FIR、6 麦物理坐标波束成形、自动抗电视心形零点、`ch7` 线性 `SubbandAec`、24kHz `aplay` 信用流控、原生“小爱同学”≤80ms 秒退与实体按键**；
   - 严禁将任何云端网络、LLM、TTS、Web 服务放回 LX06。
2. **AX5 端独立精简目标（零历史包袱、零新增依赖）**：
   - 作为独立 CMake 可执行目标 `xiaoai_cascade_server` 构建，**不耦合**原 `xiaoai_plus_speaker` 中的 `realtime/Client`、`fresh_transport`、`ordinary_barge_capture`、`shadow_webrtc`、`memory` 等复杂模块；
   - **零新增第三方库**：完全复用现有静态交叉编译链中的 `ixwebsocket`、`OpenSSL (libssl.a/libcrypto.a)`、`zlib`、`nlohmann_json`、`spdlog`、`sherpa-onnx`、`webrtc_audio_processing`；
   - **资源红线与 `/data` 互斥规则**：AX5 运行态净可用内存维持 **`>= 35 MB`**（预计进程 `VmRSS ~41–43 MB`），`/data` 剩余闪存维持 **`>= 10 MB`**；部署时必须用 `xiaoai_cascade_server` 替换 `xiaoai_plus_speaker` 压缩包（与原端到端包二选一存放，严禁双份大包并存 `/data`）；所有日志与用量统计仅写 `/tmp`。
3. **三段全流式 + 单轮连续播报（消灭级联卡顿）**：
   - 杜绝“录完一句等 800ms → 整包发 HTTP ASR → 等整句 HTTP TTS → 每句重启 `aplay`”的慢链路；
   - 一轮回复内所有分句的音频统一输出/重采样为 **24 kHz / 1 ch / S16_LE PCM**，连续喂入 `Ax5BridgeServer` 的**同一个 `generation`** 信用流控管道，绝不逐句重启 `aplay`。
4. **单 Owner 4 态机 + 双真源边界（防锁死、防串音）**：
   - **`turn_id` 唯一真源在 `FsmActorThread`**：绑定所有在飞 ASR/LLM/TTS 任务及延迟回调，任何打断立即 `turn_id++` 并触发 `TurnCancelToken::Cancel()`；
   - **`generation` 唯一真源在 `Ax5BridgeServer`**：严禁状态机自增伪造 `generation`，开播前读取 `bridge.PlayerGeneration()`，任何打断/退出直接调用 `bridge.Interrupt(cur_gen)`（同时立即唤醒在飞 `Drain`）。

---

## 2. 系统总体架构与真实线程模型

在完全复用 `Ax5BridgeServer` 与 `ixwebsocket` 的前提下，AX5 主控进程运行期共有 **4 个固定自研核心线程 + 外部通信库内部 I/O 线程（总计约 7–9 条轻量线程）**，职责严格单向解耦、绝不在网络回调内跑 DSP：

```mermaid
flowchart TB
    subgraph LX06["LX06 音箱端: lx06_audio_bridge (100% 复用, 1.0MB / RSS 2.2MB)"]
        BRIDGE_C["arecord 48k/8ch -> Kaiser FIR -> 6麦波束+抗电视+SubbandAec\naplay 24kHz信用播音 + ubus灯环 + 小爱秒退"]
    end

    subgraph AX5["Redmi AX5 主控端: xiaoai_cascade_server"]
        subgraph BRIDGE_TH["Ax5BridgeServer 固有双线程 (0xA55A TCP)"]
            B_RX["BridgeReadLoop (AcceptLoop)\n仅做收包与快速投递, 严禁跑DSP或阻塞"]
            B_TX["BridgeWriteLoop\n512块信用队列下发 + 控制帧"]
        end

        T2["AudioFrontThread (独立线程, 从8帧有界队列消费)\nch0 -> KwsAgc -> Sherpa-ONNX KWS + ExitEchoGuard\nch1+ch2 -> 全时段持续喂 WebRTC APM -> 16k单声道\n+ 轻量能量 VAD (仅 LISTENING 态激活)"]
        T3["FsmActorThread (唯一状态真源, 永不阻塞)\n4态单循环: IDLE / LISTENING / RESPONDING / NATIVE_YIELD\n管理 turn_id、引用 bridge.PlayerGeneration()、会话历史、本地意图拦截"]
        T4["TurnPipelineThread (受 turn_id + TurnCancelToken 约束)\nStage1 流式ASR -> Stage2 SSE LLM+切句 -> Stage3 流式TTS\n末包后异步执行动态超时 Drain -> 发 PlaybackDrained 给 FSM"]
        WS_IO["ixwebsocket 内部读写线程 (ASR / TTS WS 按需创建)"]

        B_RX -->|"3ch 16k PCM 入有界队列(cap=8)"| T2
        B_RX -->|"NATIVE_WAKE / STOP_KEY / DISCONNECT"| T3
        T2 -->|"KwsWake / KwsExit / VadSpeechEnd"| T3
        T2 -.->|"LISTENING态 APM干净16k PCM队列"| T4
        T3 -->|"StartListen / StartRespond / Cancel(turn_id)"| T4
        T3 -->|"LED / VOLUME / Interrupt(gen) / 160ms叮"| B_TX
        T4 -->|"AsrFinal / TurnDone / PlaybackDrained / Error(turn_id)"| T3
        T4 -->|"24kHz PCM流 (tanh增益 + cur_gen) / SayRepeat"| B_TX
        T4 <-->|"WS 收发"| WS_IO
    end

    BRIDGE_C <-->|"LAN TCP 0xA55A (RTT ~4ms)"| B_RX
    B_TX -->|"AUDIO_DOWN (信用流控) + 控制指令"| BRIDGE_C
```

### 关键并发约束（审核强制落地）
1. **读回调零阻塞**：`Ax5BridgeServer::SetOnAudioUp` 运行在 `ClientReadLoop` 线程上，只允许把 90ms 3ch PCM 复制进一个上限 8 帧的有界队列（满队丢最旧帧），绝不可直接调用 `WebRTC APM` 或 `Sherpa-ONNX`（AX5 上单次 KWS 约 45ms，阻塞会卡死 `CHUNK_ACK` 与 `NATIVE_WAKE`）。
2. **`FsmActorThread` 绝不调用任何同步阻塞接口**：`Ax5BridgeServer::Drain()` 与 `SendSayRepeat()`（最长阻塞 9s）均会同步等待 LX06 ACK，严禁在 `FsmActorThread` 中调用，必须全部交由 `TurnPipelineThread` 执行（提示音 260ms 静音窗采用非阻塞定时或置于 `TurnPipelineThread` 的 `StartListen` 头部）。`Drain` 超时按本轮已推送字节动态计算：
   `drain_timeout_ms = (pushed_pcm_bytes * 1000 / 48000) + 3000`（防止长回复误命中默认 3000ms 超时导致提前开麦自收声）；若期间发生打断，`FsmActorThread` 调用 `bridge.Interrupt(cur_gen)` 会立刻唤醒并终止 `Drain`。
3. **全时段持续喂 `WebRTC APM`**：即使在 `IDLE` 或 `RESPONDING` 态，`AudioFrontThread` 仍持续把 `ch1`（主麦）与 `ch2`（`ch7` 回采参考）喂给 `WebRTC APM`（`AnalyzeReverseStream` + `ProcessStream`），确保噪声基线、AGC 与延迟模型始终收敛，避免每次唤醒冷启动抖动；仅在 `LISTENING` 态将处理后的 PCM 投递给 `VadEndpoint` / `AsrProvider`。

---

## 3. 核心交互状态机与时序契约

### 3.1 四态单 Owner 状态机与事件优先级

**严格事件优先级**（`FsmActorThread` 每次消费队列时优先处理高优先级事件）：
`ClientDisconnect` / `NativeWake` > `StopKey` > `KwsExit`（非 IDLE） > `KwsWake`（非 NATIVE_YIELD） > `AsrFinal` / `TurnError` > `PlaybackDrained` > `IdleTimeout`。
- **断链强复位**：收到 `Ax5BridgeServer::SetOnClientDisconnect` 时，任意状态立即 `turn_id++`、取消全部在飞云端连接并回到 `IDLE`，杜绝音箱断网/重启后 AX5 空跑烧费。

```mermaid
stateDiagram-v2
    [*] --> IDLE: 启动完成 (AX5 TCP 监听就绪)

    IDLE --> LISTENING: KwsWake\n(turn_id++, 暂停原厂音乐, 播160ms叮并并行预连ASR, 混响尾后开麦)
    LISTENING --> RESPONDING: AsrFinal 且非本地指令\n(关ASR流, 亮思考灯, 启动 LLM+TTS 并发流水线)
    LISTENING --> LISTENING: KwsWake / 本地音量指令\n(重置超时, 保持会话)
    LISTENING --> IDLE: KwsExit / StopKey / 空闲超时\n(turn_id++, 播退出音, 关灯)

    RESPONDING --> LISTENING: PlaybackDrained (TurnPipelineThread确认DRAIN_ACK)\n(进入追问窗, 默认 8s, 启动新一轮 ASR)
    RESPONDING --> LISTENING: KwsWake 播报打断\n(turn_id++, bridge.Interrupt(gen), 播160ms叮, 保留半截上下文)
    RESPONDING --> IDLE: KwsExit / StopKey / 告别词\n(turn_id++, bridge.Interrupt(gen), 关灯)

    IDLE --> NATIVE_YIELD: NativeWake
    LISTENING --> NATIVE_YIELD: NativeWake\n(turn_id++, bridge.Interrupt(gen), cancel在飞任务, 静默让位不碰灯环)
    RESPONDING --> NATIVE_YIELD: NativeWake\n(turn_id++, bridge.Interrupt(gen), cancel在飞任务, 静默让位不碰灯环)
    NATIVE_YIELD --> IDLE: 冷却保护期结束 (默认 2s 保持 + 3s 去重)
```

### 3.2 关键体验与稳健性保障

1. **确定性极速唤醒（前期明确不做“连说预缓冲”，优先稳健）**：
   - 收到 `KwsWake` 后不回放唤醒前缓冲、不做 250ms 续说猜测，彻底规避唤醒词尾巴漏入 ASR、电视底噪污染或首字被吞问题；
   - 固定确定性时序：清场止声 → 播放内存预载 **160ms “叮”提示音**（复用 `audio/session_cue.hpp`，零闪存占用；同时后台并行发起 `VolcSaucAsr` 连接，握手耗时与提示音重叠）→ 非阻塞定时等待 **~100ms 混响尾**（总静音隔离 ~260ms，或在 `TurnPipelineThread` 校验提示音 `Drain(600ms)`）→ 正式进入 `LISTENING` 推流收音。
   - *注：连说预缓冲作为非目标暂不纳入首版，待主链路长稳达标后再评估是否作为可选开关。*
2. **本地 0ms 零费用意图拦截 + 失败语音兜底**：
   - `AsrFinal` 返回后先过 `LocalIntentRouter`：
     - 音量调节（“大声一点 / 小声一点 / 音量调到 50”）→ 直接发 `VOLUME_CMD` 并保持 `LISTENING`；
     - 明确退出（“退下 / 再见 / 拜拜 / 闭嘴 / 没事了”）→ 播短退出音回 `IDLE`；
     - 误触发/单字语气词/“小爱同学”开头 → 丢弃或静默让位，**零 LLM/TTS 费用**；
   - 云端 ASR/LLM/TTS 超时或鉴权/限流错误时，由 `TurnPipelineThread` 调用 `bridge.SendSayRepeat(...)` 借用音箱本地免费 `tts_play.sh` 播报简短提示（如“网络开小差了，请稍后再试”），绝不静默卡死且不阻塞 FSM。
3. **复用 `ExitEchoGuard` 与分级退出词防误触**：
   - 复用 `wakeup/kws_zipformer.*` 与 `wakeup/exit_echo_guard.hpp`：
     - `IDLE` 态关闭全部退出词，仅在活跃会话中开启；
     - 区分强退出词（`闭嘴/别说了/停下/关闭/退下`，播报期需过 `exit_playback_threshold = 0.45`）与温和告别词（`再见`，播报期与刚说完 500ms 内禁用）；
     - 将 LLM 流式文本实时喂入 `ExitEchoGuard`，若 AI 自己说出“关闭/停下/退下”等字眼，播报期自动屏蔽对应回声触发，防止自掐断。
4. **端点检测双保险（压低尾静音等待）**：
   - 默认短句静音尾 **450ms**、长句 **650ms**（相比固定 800–1200ms 立省 ~350–500ms）；
   - 使用火山流式 ASR 2.0 时，若服务端提前返回 `definite=true` 判停标志，同样立即截断进入 LLM，实现“先到先触发”。
5. **毫秒级硬打断（Cancel Token + Socket Shutdown）**：
   - `TurnCancelToken` 持有 `std::atomic<bool> cancelled` 与当前活跃网络 `int active_fd`。
   - 一旦打断，`Cancel()` 置位标志并立即对 `active_fd` 调用 `::shutdown(fd, SHUT_RDWR)`，阻塞在 `poll()`/`SSL_read()` 的 HTTPS/SSE 请求在 **< 10ms** 内立刻返回退出，彻底告别线程挂死与尾音残留。

---

## 4. 三大可插拔 Provider 抽象与协议规范

### 4.1 统一网络底座：`net/https_stream_client.{hpp,cpp}`
吸取 [memory/http.cpp](file:///Users/Snow/Works/lx06-xiaomi-doubao/xiaoai-plus/src/memory/http.cpp) 的教训（AX5 实测单次加载 `ca-certificates.crt` 耗时高达 **307 ms**），新底座必须满足以下硬约束：
- **进程级全局唯一 `SSL_CTX`**：启动时加载一次 `ca_file`（如 `assets/ca-certificates.crt`，AX5 `musl` 无系统 CA 目录，必须在 `cascade.ini` 显式配置），开启 OpenSSL Session Cache；
- **同 Host Keep-Alive 连接池**（空闲 TTL 30s，断链自动重连一次）：使 LLM 与第三方 HTTP TTS 消除重复 330ms TLS 握手；
- **三大流式原语**（全部绑定 `TurnCancelToken`）：
  - `PostSseStream(...)`：支持 `Transfer-Encoding: chunked` 增量解包，按行实时回调 `data: {...}`；
  - `PostMultipart(...)`：组装 `multipart/form-data`（WAV 音频 + `model` + `language`），供 OpenAI 兼容 HTTP ASR 使用；
  - `PostBinaryStream(...)`：流式读取 HTTP 响应体并按 4 KB 块实时回调，供 OpenAI 兼容 `/v1/audio/speech` 边下边播。

### 4.2 Stage 1：`AsrProvider`（Phase 2 火山流式优先，Phase 3 HTTP 插件扩展）

```cpp
struct AsrCallbacks {
  std::function<void(const std::string& partial)> on_partial;
  std::function<void(const std::string& final_text, uint32_t audio_ms)> on_final;
  std::function<void(const std::string& error)> on_error;
};

class AsrProvider {
 public:
  virtual ~AsrProvider() = default;
  virtual bool Start(uint64_t turn_id, AsrCallbacks cb, TurnCancelToken* cancel) = 0;
  virtual void PushPcm16k(const int16_t* samples, size_t count) = 0;
  virtual void FinishAudio() = 0;  // VAD 静音判停后调用，触发终稿收敛
  virtual void Abort() = 0;
};
```

| 实现类 | 适用服务商 | 传输协议与审核修正要点 |
|---|---|---|
| **`VolcSaucAsr`**（Phase 2 主链路） | 火山豆包流式 ASR 2.0 | `wss://openspeech.bytedance.com/api/v3/sauc/bigmodel_async`，支持火山双鉴权（优先 `X-Api-Key`；留空回退 `X-Api-App-Key` + `X-Api-Access-Key`）+ `X-Api-Resource-Id: volc.seedasr.sauc.duration` + `X-Api-Request-Id`。**不可复用 `realtime/frame_codec`（后者强制 HasEvent=0x4 且含 session_id）**：需在 `asr_volc_sauc` 内置约 60 行独立 SAUC 帧编解码（4B Header + 可选 `sequence` + `payload_size` + payload；支持 `flags=0x0/0x1` 推流与 `flags=0x2` 或负序号末包判停）。上行音频直接发 `Compression::kNone` 原始 16kHz PCM（每 100ms 仅 3200 B）以省 AX5 CPU，下行兼容 Gzip `Gunzip` 解压。 |
| **`OpenAiHttpAsr`**（Phase 3 插件） | 硅基流动（`FunAudioLLM/SenseVoiceSmall`、`TeleAI/TeleSpeechASR`）、Groq、蚂蚁百灵、OpenAI | 采集期缓存 16kHz PCM，VAD 判停后封装 44 字节 WAV 头通过 Keep-Alive `PostMultipart` 发往 `{base_url}/audio/transcriptions`；内置 `<\|...\|>` 情绪控制标签与 Emoji 清洗。 |

### 4.3 Stage 2：`LlmProvider`（统一 OpenAI SSE + 极速切句）

一套 **`OpenAiSseLlm`** 实现直接通吃所有主流大厂与第三方平台（火山方舟、硅基流动、阿里百炼、DeepSeek、OpenAI）：
- 通过长连接池请求 `{base_url}/chat/completions`（`stream: true`），通过 `extra_body_json` 透传厂商特性：
  - 关闭思考模式（如火山方舟 `"thinking":{"type":"disabled"}`，硅基流动/Qwen `"enable_thinking":false`）；
  - 可选开启模型原厂联网搜索（如方舟联网插件 / 千问 `"enable_search":true`），**无需 Function Calling 二次往返**。
- **上下文成本硬护栏与时间注入**：历史最多保留 **6 轮 / 2000 字符 / 5 分钟 TTL**，系统提示词控制在 150 字以内，约束“口语化、1–3 句简洁回复、禁 Markdown/列表”。由于精简掉了 Function Calling 工具链，每轮构造用户消息时自动前置注入本地系统时间（如 `【当前时间：2026-12-04 星期五 14:00】`，AX5 启动脚本确保 `TZ=CST-8`），零成本解决日期/星期/时间问答。
- **增量流式切句器 `SentenceSplitter`**：
  - 首句：**`first_min_chars = 6`**，遇到 `，、。！？；:,!?;` 立即发射，压低首音延迟；
  - 后续句：**`next_min_chars = 12`** 遇到硬标点 `。！？\n` 或达到 **`max_clause_chars = 36`** 软标点上限断句，避免 2–5 字短语频繁切分触发 TTS 句间停顿抖动；
  - 自动剥离 Markdown 符号（`*#`）、URL（跳过 `https://` 与 `12:30` 中的 `:`）与 Emoji，且同步将输出文本送入 `ExitEchoGuard`。

### 4.4 Stage 3：`TtsProvider`（单轮连续 24kHz PCM 流直推）

```cpp
struct TtsCallbacks {
  // 统一输出 24kHz mono S16_LE PCM，直接送入 Ax5BridgeServer 同一 generation
  std::function<void(std::vector<uint8_t>&& pcm_24k)> on_pcm_24k;
  std::function<void(uint32_t billed_chars)> on_finished;
  std::function<void(const std::string& error)> on_error;
};

class TtsProvider {
 public:
  virtual ~TtsProvider() = default;
  virtual bool Start(uint64_t turn_id, TtsCallbacks cb, TurnCancelToken* cancel) = 0;
  virtual void FeedText(const std::string& sentence) = 0;  // 接收 LLM 切分句
  virtual void FinishText() = 0;                           // LLM 输出完毕
  virtual void Abort() = 0;
};
```

| 实现类 | 适用服务商 | 传输协议与审核修正要点 |
|---|---|---|
| **`VolcBidirectionTts`**（Phase 2 主链路） | 火山豆包语音合成 3.0 双向流式 | `wss://openspeech.bytedance.com/api/v3/tts/bidirection`，支持火山双鉴权（优先 `X-Api-Key`；留空回退 `X-Api-App-Key` + `X-Api-Access-Key`）+ `X-Api-Resource-Id: seed-tts-2.0` + `X-Api-Connect-Id`。复用并扩展 `frame_codec`（补齐 `350 TTSSentenceStart`、`351 TTSSentenceEnd`、`352 TTSResponse`、`152 SessionFinished`）：发送 `StartConnection(1)` → `StartSession(100)`（按 TTS 3.0 规范传 `req_params.audio_params: {"format":"pcm","sample_rate":24000}` 与 `speaker`）→ 每句发 `TaskRequest(200)` → `FinishSession(102)`；收到 `352` 原始 24kHz PCM 经 AX5 端统一 `playback_gain`（`0.80` 拐点 `tanh` 软限幅）后直接推入同一 `generation`。 |
| **`OpenAiStreamTts`**（Phase 3 插件） | 硅基流动（`FunAudioLLM/CosyVoice2-0.5B` 等）、蚂蚁百灵、OpenAI、自建 Edge-TTS 网关 | 内部维护 2 句有界预取队列 + **1 条独立消费线程**（`FeedText` 仅入队，绝不阻塞 `TurnPipelineThread` 读取 LLM SSE），顺序通过 Keep-Alive `PostBinaryStream("{base_url}/audio/speech")` 请求合成。**默认优先请求 `response_format = wav`**（自动解析前 44B WAV 头中的真实 `sample_rate` 与 `channels` 并兼容 `0x7FFFFFFF` 流式长度，再经 `pcm_resampler` 实时转 24kHz mono 并统一施加 `playback_gain` + `tanh` 软限幅后连续推送至同一 `generation`）；仅在服务端明确不支持 `wav` 时切为显式 `pcm` + `sample_rate`。 |

### 4.5 AX5 下行播放抗抖动与桥接流控闭环（零改 LX06，防 `aplay` underrun）

针对 LX06 `AplayPlayer` 在空队列时进入 `WaitAudible()`（约 280–350 ms 管道排空等待）及 `!item.notify` 跳过 `OnLocalChunkProcessed` 的既有行为，AX5 端通过 4 项闭环约束实现零 `underrun` 播放（零改动 LX06）：

1. **桥接协议层强制回 ACK（永绝 Credit 泄漏）**：
   - AX5 `Ax5BridgeServer::ClientWriteLoop` 下发每一帧 `kAudioDown` 时**始终置位 `kFlagNotify`**，确保 LX06 对包括唤醒 `"在呢"`、工具 `"稍等"` 在内的所有音频块都必定回传 `kChunkAck` 归还 64 KB 流控窗口（`avail_credits_bytes_`）并弹出 `inflight_chunks_`；AX5 上层回调仍按 `matched.notify` 决定是否触发，向后兼容旧版逻辑。
2. **256 ms 启动预缓冲（Pre-roll）+ 固定 4096 B 攒包**：
   - `CascadeApp::ExecuteTurnJob` 在正文首播前先于内存缓冲攒满 **`12,288 B`（256 ms @ 24kHz mono S16_LE）** 再以固定 **`4096 B`（85 ms）** 整块连续推给 LX06，保证 LX06 `AplayPlayer` 队列非空、`WaitAudible()` 0 ms 穿透并为 ALSA 建立抗网络抖动水库；短于 256 ms 的短句与末段尾包在 `tts_->Finish()` 返回后统一冲刷。
3. **工具过渡语 `"稍等"` 异步 `Drain` 独立收口**：
   - `on_tool_start` 推完 RAM 预热的 `"稍等"` PCM 后，立即在后台异步发起 `bridge_->Drain(play_gen, cue_timeout)`（不阻塞并发执行的 `get_weather` / `web_search` 与 LLM Round 1），让 LX06 自然播完 `"稍等"` 并优雅关闭 `aplay` 管道；正文攒满 256 ms Pre-roll 准备写入首块前自动 `join()` 该异步 Drain，彻底消除工具等待期 1–2 s 空洞引发的 `aplay underrun`，且被打断时由 `Interrupt()` 毫秒级唤醒退出。
4. **平滑后续切句**：
   - 配合 4.3 节 `SentenceSplitter`（`first_min_chars = 6`、`next_min_chars = 12`、`max_clause_chars = 36`），兼顾首音速度与后续长句合成连续性。

---

## 5. 全新精简配置示例（`cascade.ini`）

配置解析复用权限校验规范（文件权限 `0600`、属主校验、支持行尾/整行 `#` 注释但禁止误截断 `extra_body_json` 内的 JSON 值）：

```ini
[bridge]
mode = server
listen_addr = 192.168.31.1
listen_port = 5100
allowed_client_ip = 192.168.31.85
token = your_shared_bridge_token
ca_file = assets/ca-certificates.crt

[wakeup]
keywords_file = assets/keywords.txt
tokens_path = assets/tokens.txt
encoder_path = assets/encoder.onnx
decoder_path = assets/decoder.onnx
joiner_path = assets/joiner.onnx
kws_threshold = 0.12
exit_playback_threshold = 0.45
kws_num_threads = 2

[conversation]
idle_seconds = 8
short_silence_ms = 450
long_silence_ms = 650
max_utterance_seconds = 15
max_history_turns = 6
max_history_chars = 2000
history_ttl_seconds = 300
usage_dir = /tmp/xiaoai-cascade/usage

# --- 标杆主链路：火山引擎全流式（Phase 2 优先落地，首音 1.0~1.5s） ---
[asr]
provider = volc_sauc
ws_url = wss://openspeech.bytedance.com/api/v3/sauc/bigmodel_async
resource_id = volc.seedasr.sauc.duration
# 火山双鉴权二选一：api_key 优先；留空时使用 app_id + access_key
api_key = YOUR_VOLC_SPEECH_KEY
# app_id =
# access_key =
# Phase 3 兼容插件（如硅基流动 HTTP ASR）：
# provider = openai_http
# base_url = https://api.siliconflow.cn/v1
# api_key = YOUR_SF_KEY
# model = FunAudioLLM/SenseVoiceSmall

[llm]
provider = openai_sse
base_url = https://ark.cn-beijing.volces.com/api/v3
api_key = YOUR_ARK_KEY
model = doubao-seed-2.0-lite
# 关闭思考模式（降低延迟与 Token 消耗）
extra_body_json = {"thinking":{"type":"disabled"}}
system_prompt = 你是小爱音箱上的语音助手，请用自然、简洁、口语化的中文回答，通常1到3句话，不要使用Markdown或列表。
max_tokens = 300
temperature = 0.5
# 切硅基流动 LLM 示例：
# base_url = https://api.siliconflow.cn/v1
# api_key = YOUR_SF_KEY
# model = Qwen/Qwen2.5-7B-Instruct
# extra_body_json = {"enable_thinking":false}

[tts]
provider = volc_bidirection
ws_url = wss://openspeech.bytedance.com/api/v3/tts/bidirection
resource_id = seed-tts-2.0
# 火山双鉴权二选一：api_key 优先；留空时使用 app_id + access_key
api_key = YOUR_VOLC_SPEECH_KEY
# app_id =
# access_key =
voice = zh_female_vv_uranus_bigtts
sample_rate = 24000
# 在 AX5 端推流前统一施加（含 0.80 拐点 tanh 软限幅）
playback_gain = 2.2
# Phase 3 兼容插件（如硅基流动 TTS，推荐默认 wav 防采样率盲猜）：
# provider = openai_stream
# base_url = https://api.siliconflow.cn/v1
# api_key = YOUR_SF_KEY
# model = FunAudioLLM/CosyVoice2-0.5B
# voice = FunAudioLLM/CosyVoice2-0.5B:anna
# response_format = wav
```

---

## 6. 全新模块目录结构（隔离在 `src/cascade/`，不污染旧代码）

```text
xiaoai-plus/src/
├── cascade_main.cpp                   # 新独立入口：xiaoai_cascade_server
├── cascade/
│   ├── cascade_config.{hpp,cpp}       # 极简 INI 解析与强校验（支持任意混搭）
│   ├── cancel_token.hpp               # TurnCancelToken (atomic + shutdown(fd))
│   ├── https_stream_client.{hpp,cpp}  # 全局单 SSL_CTX + Keep-Alive + SSE/Multipart/Stream
│   ├── sentence_splitter.{hpp,cpp}    # 增量流式切句器（首句6字起发 + 清洗 Markdown/Emoji）
│   ├── local_intent.{hpp,cpp}         # 本地 0ms 意图路由（音量 / 退出 / 噪词过滤）
│   ├── vad_endpoint.{hpp,cpp}         # 40ms 能量自适应 VAD（450ms/650ms 动态尾静音）
│   ├── pcm_resampler.hpp              # 轻量 WAV 剥头 + 任意采样率 -> 24kHz 线性重采样
│   ├── asr_provider.hpp               # AsrProvider 抽象接口
│   ├── asr_volc_sauc.{hpp,cpp}        # [Phase 2] 火山流式 ASR 2.0 (独立 SAUC 帧编解码)
│   ├── asr_openai_http.{hpp,cpp}      # [Phase 3] OpenAI / 硅基流动 HTTP ASR
│   ├── llm_openai_sse.{hpp,cpp}       # [Phase 2] 统一 OpenAI SSE 流式 LLM + 6轮上下文管理
│   ├── tts_provider.hpp               # TtsProvider 抽象接口
│   ├── tts_volc_bidi.{hpp,cpp}        # [Phase 2] 火山双向流式 TTS 3.0 (24k PCM 直推)
│   ├── tts_openai_stream.{hpp,cpp}    # [Phase 3] OpenAI / 硅基流动流式 TTS (2句预取 -> 24k PCM)
│   ├── cost_meter.{hpp,cpp}           # 本地按日用量计量（ASR秒 / LLM Token / TTS字符 -> /tmp，支持近7天汇总）
│   ├── admin_http_server.{hpp,cpp}    # 内嵌单线程 LAN Web 控制台（Group KV 配置 / 热更新 / 近7天用量 / 日志）
│   ├── admin_ui_html.hpp              # 手机端 3-Tab 单页控制台 UI（内嵌零外部资源）
│   └── cascade_app.{hpp,cpp}          # 单 Owner 4 态 FSM + 音频解耦队列 + 动态 Drain 调度
└── [100% 复用已有已验证组件]
    ├── bridge/lx06_bridge_main.cpp    # LX06 音箱端（零改动）
    ├── bridge/ax5_bridge_server.*     # AX5 TCP 桥接与 512 块信用播放队列（generation 真源）
    ├── audio/aec_webrtc.*             # WebRTC APM 语音增强（全时段持续喂流）
    ├── audio/kws_preprocess.*         # KwsAgc 防首字削波
    ├── audio/session_cue.hpp          # 160ms 内存正弦波提示音（零闪存占用）
    ├── wakeup/kws_zipformer.*         # Sherpa-ONNX chunk-16 KWS
    ├── wakeup/exit_echo_guard.hpp     # 播报期退出词防回声自触发守卫
    └── realtime/frame_codec.*         # 仅用于火山 V3 Event 协议（VolcBidirectionTts 复用，补 351 事件）
```

---

## 7. 四阶段实施与真机验收路线（先火山标杆，再通用插件）

| 阶段 | 交付内容 | 验收标准（DoD） |
|---|---|---|
| **Phase 1：骨架与离线核心** | `cascade_config`、`cancel_token`、`https_stream_client`（全局 `SSL_CTX` + Keep-Alive）、`sentence_splitter`、`local_intent`、`vad_endpoint`、`pcm_resampler`、`cascade_app`（4 态 FSM + 音频解耦队列 + 动态 `Drain` + Mock Provider） | 离线单测覆盖：4 态流转、`on_audio_up_` 非阻塞解耦、Listening/Responding 任意阶段打断 < 20ms、原生小爱让位零双播、首句 6 字切分、确定性唤醒静音窗隔离、`ExitEchoGuard` 回声屏蔽 |
| **Phase 2：火山全流式标杆主链路** | `asr_volc_sauc`（独立 SAUC 帧编解码）+ `llm_openai_sse` + `tts_volc_bidi` + `cost_meter` | 本机/AX5 端到端压测：流式 ASR 终稿 ≤ 250ms、LLM 首句 ≤ 450ms、TTS 首包 PCM ≤ 300ms、单轮同一 `generation` 连续推流不重启 `aplay`、长回复动态 `Drain` 不提前超时 |
| **Phase 3：第三方兼容插件** | `asr_openai_http` + `tts_openai_stream`（默认 `wav` 自动识别采样率，验证硅基流动 `SenseVoiceSmall` + `Qwen/DeepSeek` + `CosyVoice2` 及跨厂混搭） | 纯改 `cascade.ini` 热切服务商零改码通过；对比测试相对于火山标杆链路的延迟与音质差距；`cost_meter` 准确记录三段用量 |
| **Phase 4：AX5 静态构建与 LX06 真机验收** | `scripts/build_ax5_cascade.sh` + `scripts/init_ax5_cascade.sh`（替换 AX5 `/data` 运行包）；复用现有 LX06 `lx06_audio_bridge` 真机连测 | 1. 火山全流式首音体感延迟 P50 **≤ 1.6s**（标杆基准）；<br>2. 播报期“豆包豆包/闭嘴”打断止声 **≤ 250ms**；<br>3. 喊“小爱同学”零双播秒退；<br>4. LX06 `VmRSS ≤ 3 MB`、AX5 净可用内存 **`>= 35 MB`**、`/data` 剩余 **`>= 10 MB`**、24h 零 OOM |
