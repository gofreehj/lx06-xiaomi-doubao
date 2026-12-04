# `xiaoai_cascade_server` 端到端黑盒集成测试与性能埋点方案

> **定位**：面向 `ASR → LocalIntent → LLM (+Tools) → SentenceSplitter → TTS` 全链路的**零硬件依赖**黑盒集成测试与毫秒级性能剖析工具（`cascade_e2e_bench`），让鉴权/模型/协议崩溃和首音延迟瓶颈在**开发机 10 秒内暴露**，无需“交叉编译 → 传 AX5 → 解压 → 喊音箱 → 翻日志”的慢循环。

---

## 1. 设计原则与工程边界

1. **100% 复用生产全路径（含 `CascadeApp` FSM）**：通过注入轻量 `BenchBridge`（实现 `IBridgeAdapter`）直接驱动真实的 `CascadeApp` 与 `xiaoai_cascade_core`（`HttpsStreamClient`、`VolcSaucAsr`、`OpenAiHttpAsr`、`OpenAiSseLlm`、`VolcBidirectionTts`、`OpenAiStreamTts`、`WebSearchClient`、`WeatherClient`、`SentenceSplitter`、`LocalIntent`、`VadEndpoint`、`CostMeter`），连 `AudioFrontThread` 队列、并行 TTS/LLM 调度和锁竞争一并纳入实测，**不写第二套流水线逻辑**。
2. **零侵入 AX5 生产二进制**：测试工具作为 `CMakeLists.txt` 中独立的 `EXCLUDE_FROM_ALL` 目标（`cascade_e2e_bench`），**不增加 `xiaoai_cascade_server` 1 字节体积**。
3. **零重做 Docker 镜像（显式绑定带版本号动态库）**：现有 `xiaoai-plus-toolchain:dev` 容器内仅有 `/usr/lib/x86_64-linux-gnu/libssl.so.3`、`libcrypto.so.3`、`libz.so.1`（无 `.so` 开发软链）。CMake 的 `XIAOAI_CASCADE_HOST_E2E` 分支必须在 `FetchContent_MakeAvailable(ixwebsocket)` **之前**显式设置 `OPENSSL_SSL_LIBRARY`、`OPENSSL_CRYPTO_LIBRARY`、`ZLIB_LIBRARY` 及 `OPENSSL_INCLUDE_DIR=/usr/include`、`ZLIB_INCLUDE_DIR=/usr/include`，即可在容器内以 Linux x86_64 原生秒编秒跑。
4. **CA 证书自动回退**：仓库 `xiaoai-plus/assets/` 不含 `ca-certificates.crt`（仅存在于 AX5 资源包中）。`cascade_e2e_bench` 支持 `--ca-file` 覆盖；在 Host E2E 模式下若配置的 `ca_file` 不存在，自动回退容器系统证书 `/etc/ssl/certs/ca-certificates.crt`。
5. **埋点口径线上/线下统一**：抽象轻量结构体 `TurnTrace`（`src/cascade/turn_trace.hpp`，header-only），黑盒测试和 AX5 生产 `CascadeApp` 共用同一套时间戳定义，消除“本地测一套、真机看另一套”的口径偏差。

---

## 2. 统一性能埋点模型（`TurnTrace`）

### 2.1 关键时间轴与指标定义

```text
[唤醒/开麦]                                     [VAD判停 / 端点 t0]
     |                                                   |
     |-- ASR WS握手 (asr_open_ms)                        |-- ASR终稿收敛 (asr_final_ms)
     |-- 流式送麦 (audio_duration_ms)                    |     |
                                                         |     +---> 并行分支 A: TTS WS建连 (tts_ready_ms)
                                                         |     +---> 并行分支 B: LLM 请求
                                                         |              |-- R1首字 / Tool触发 (llm_r1_ttft_ms)
                                                         |              |-- 工具执行 (tool_exec_ms: weather/search)
                                                         |              |-- 最终首字 (llm_first_text_ms)
                                                         |              |-- 首句切出 >=6字 (first_clause_ms)
                                                         |                      |
                                                         |                      +--> TTS首句合成 --> 首包24k PCM (e2e_first_pcm_ms)
                                                         |                                             |
                                                         |                                             +--> 全量音频完成 (tts_done_ms)
```

| 指标字段 | 计算方式 | 归因对象 | 目标基准（火山全流式热态） |
|---|---|---|---|
| `asr_connect_ms` | `t_asr_open - t_asr_begin` | 语音 WS 握手 / DNS / TLS | `<= 350 ms`（且被说话时长完全掩盖） |
| `asr_final_ms` | `t_asr_final - t_endpoint` | 端点判停到 ASR 终稿返回 | `<= 200 ms` |
| `tts_connect_ms` | `t_tts_ready - t_asr_final` | TTS WS 建连 + `StartSession` | `<= 600 ms`（应被 LLM 生成掩盖） |
| `tts_exposed_wait_ms` | `max(0, t_tts_ready - t_first_clause)` | **并行建连未能掩盖的净等待** | **`0 ms`（> 0 即告警）** |
| `llm_r0_ttft_ms` | `t_llm_r0_first_packet - t_asr_final` | LLM Round 0 首包网络 + Prefill（含 `tool_calls` 首包） | `<= 500 ms` |
| `tool_name` / `tool_ms` | `t_tool_end - t_tool_start` | `get_weather` / `web_search` 耗时 | 天气 `<= 250 ms`，Tavily `<= 1800 ms` |
| `llm_first_text_ms` | `t_llm_first_text - t_asr_final` | 最终口语回复首字到达时间（无工具时等于 `llm_r0_ttft_ms`） | 闲聊 `<= 500 ms` |
| `clause_wait_ms` | `t_first_clause - t_llm_first_text` | LLM 吐满首句（>=6字+标点）耗时 | `<= 350 ms` |
| `tts_synth_first_ms` | `t_tts_first_pcm - max(t_first_clause, t_tts_ready)` | TTS 首句首包合成延迟 | `<= 350 ms` |
| **`e2e_first_pcm_ms`** | **`t_tts_first_pcm - t_endpoint`** | **核心体感指标（判停→开口）** | **闲聊 `<= 1200 ms`（P50）** |
| `barge_cancel_ms` | `t_turn_joined - t_cancel_req` | `TurnCancelToken::Cancel()` 到后台 LLM/TTS 线程完全 join 退出 | **`<= 50 ms`** |

### 2.2 自动瓶颈诊断规则（内置于测试报告）
每次用例执行完，`cascade_e2e_bench` 自动按阈值标出 Top 瓶颈，无需人工算时间差：
- `tts_exposed_wait_ms > 50` → `[WARN] TTS 建连未完全并行掩盖，暴露等待 X ms（可考虑提前在 VAD speech_start 时预热 TTS 连接）`
- `asr_final_ms > 300` → `[WARN] ASR 收敛偏慢（检查流式帧间隔或 HTTP ASR 上传体积）`
- `clause_wait_ms > 450` → `[WARN] 首句切分偏晚（首句太长无逗号，检查 system_prompt 或调整 first_min_chars）`
- `llm_r0_ttft_ms(warm) > 800` → `[WARN] LLM 热态 Round 0 TTFT 偏高（检查是否 Keep-Alive 未复用或未关闭 thinking；工具轮次不误报）`
- `tts_synth_first_ms > 500` → `[WARN] TTS 首包合成慢（如 OpenAI HTTP TTS 检查是否整句生成后才返回）`

---

## 3. 黑盒集成测试用例矩阵（6 类标准场景）

单次完整运行约 **15–25 秒**，覆盖 95% 真实线上风险与性能关键路径：

| 编号 | 用例名 | 输入语料 / 动作 | 验证断言（Pass 条件） |
|---|---|---|---|
| **S0** | `ConfigAndAuthPreflight` | 加载目标 `cascade.ini` + 校验 `ca_file` | 配置解析合法、TLS `SSL_CTX` 初始化成功并打印初始化耗时 |
| **S1** | `ColdChat` | “用一句话介绍你自己” | 冷连走通全链路，`asr.ok && llm.ok && tts.ok && pcm_bytes > 4800`；记录冷连各段基准 |
| **S2** | `WarmChat` | “再给我讲一个十个字以内的冷笑话” | 复用 Keep-Alive 连接，`e2e_first_pcm_ms` 明显低于 S1；验证多轮上下文连续 |
| **S3** | `LocalIntentBypass` | “把声音调大一点”（> 200ms 语音，避开单字“嗯”被 VAD `min_speech_ms=200ms` 过滤） | 命中 `LocalIntentKind::kVolumeUp`，触发 `SendVolumeAdjust(+1)`，断言 **0 次 LLM/TTS 请求** |
| **S4** | `WeatherTool` | “今天天气怎么样” | 若 `[weather] enabled=true`，断言触发 `get_weather` 且返回非空预报、无 gzip 解压错、最终播报包含气温信息 |
| **S5** | `WebSearchTool` | “今天天津汽车限行尾号是多少” | 若 `[web_search] enabled=true`，断言触发 `web_search`（Tavily）、返回有效摘要并完成 2 轮流式生成 |
| **S6** | `MidStreamBargeIn` | “给我详细讲讲太阳系八大行星的特点” + 收到首包 PCM 后 `100ms` 触发 `Cancel()` | 断言 `barge_cancel_ms <= 50ms`（测至后台 LLM/TTS 线程完全 join 退出）、无异常/崩溃（重点覆盖 `ixwebsocket` 清理与 `ScopedFd` `shutdown`） |
| **S7** | `PostBargeRecovery` | S6 打断后立刻发起“你好，请说收到” | 验证打断后连接池、WS 句柄与 FSM 无残留坏状态，能正常完成新一轮全链路播报 |

> **灵活过滤**：支持 `--cases S1,S2,S4` 只跑指定用例，或 `--text "自定义问句"` 做单句定向排障；支持 `--skip-asr` 纯测 `LLM + Tools + TTS`（文本直入，1 秒定位 LLM/TTS 瓶颈）。
>
> **下行播放与流控回归硬断言（内置于 `BenchBridge`）**：
> 1. **零 `notify=false` 泄漏**：记录全轮所有 `Play(chunk, gen, notify)` 调用，断言 `non_notify_chunks == 0`，防止桥接 64 KB 流控 credit 泄漏回归；
> 2. **4096 B 固定攒包 / 无碎包直推**：按每次 `Drain()` 划分播放段，断言每段内除最后一个尾包外所有块均严格等于 `4096 B`（消除 940 B 碎包）；
> 3. **工具过渡语独立收口**：当工具轮次触发预热 `"稍等"` 提示音时，校验其与正文分属不同 `Drain()` 段（`drain_count >= 2`）。

---

## 4. 测试语音输入方案（零人工录麦 + 可复现）

为了既能全自动无人值守运行，又能复现真实音箱声学环境，提供两种输入模式：

1. **模式 A：自举合成音频缓存（默认，零人工录制）**
   - 首次运行时，若 `.local/e2e-audio-cache/<case_id>_16k.pcm` 不存在，工具自动调用当前配置的 `TtsProvider` 合成对应测试句子的 24kHz PCM，经简单 3:2 线性下采样转成 **16kHz mono S16_LE** 并追加 600ms 静音尾，缓存在 `.local/e2e-audio-cache/`（`.local/` 已在 `.gitignore`，不污染仓库）。
   - 后续压测直接读取本地缓存 PCM，**零重复合成费用、输入 100% 一致可横向对比**。
2. **模式 B：真机录音回放（`--audio-dir <dir>`）**
   - 支持直接喂入从 LX06 抓取的真实 16kHz PCM 文件，校验远场噪声下的 `VadEndpoint` + `AsrProvider` 实际识别准确率与判停延迟。
3. **推流节拍控制**：
   - `--pace=realtime`（默认）：每 40ms 喂 640 samples（1280B），完全模拟真机实时语音流，准确测出流式 `VolcSaucAsr` 的握手掩盖效果与终稿收敛耗时；
   - `--pace=fast`：每 10ms 喂 1 帧，适合快速回归验证协议/权限是否正常。

---

## 5. 输出报告与跨厂商横向对比

### 5.1 终端瀑布表（人类可读）
```text
=== Cascade E2E Benchmark Report ===
Config: .local/bench-volc.ini  (asr=volc_sauc, llm=openai_sse[doubao-seed-2-1-lite-260915], tts=volc_bidirection)
Tools : weather=ON (qweather), web_search=ON (tavily)

Case             Status  ASR_End  LLM_TTFT  Tool_ms  Clause  TTS_Wait  TTS_1st  E2E_1stPCM  PCM_ms  Note
-----------------------------------------------------------------------------------------------------------
S1_ColdChat      PASS      112ms     780ms      0ms   320ms       0ms    310ms      1522ms  4120ms  cold TLS
S2_WarmChat      PASS       78ms     410ms      0ms   260ms       0ms    295ms      1043ms  2850ms  keep-alive
S3_LocalIntent   PASS       85ms       0ms      0ms     0ms       0ms      0ms         0ms     0ms  bypassed(VolumeUp)
S4_WeatherTool   PASS       92ms     430ms    165ms   240ms       0ms    305ms      1680ms  5200ms  get_weather
S5_WebSearchTool PASS      105ms     450ms   1120ms   280ms       0ms    315ms      2740ms  6100ms  web_search(tavily)
S6_BargeInCancel PASS       88ms     420ms      0ms   250ms       0ms    290ms      1048ms   120ms  cancel=12ms

Summary: 6/6 PASSED | Warm Chat E2E_1stPCM=1043ms | Est. Cost=0.0082 CNY
Diagnostics:
  [OK] Parallel TTS handshake fully hidden behind LLM generation (TTS_Wait=0ms)
  [OK] Barge-in cancellation latency 12ms (<= 50ms target)
```

### 5.2 JSON 归档与厂商对比脚本
- 每次运行自动写出 `.local/bench-reports/<timestamp>_<tag>.json`，包含所有原始时间戳、识别文本、回复文本、Token/字符用量和估算费用。
- 提供轻量脚本 `scripts/run_cascade_e2e.sh`：
  - `bash scripts/run_cascade_e2e.sh -c .local/volc.ini --tag volc`
  - `bash scripts/run_cascade_e2e.sh -c .local/sf.ini --tag siliconflow`
  - `bash scripts/run_cascade_e2e.sh --diff .local/bench-reports/*volc.json .local/bench-reports/*siliconflow.json` → 自动输出 **火山全流式 vs 硅基流动（或任意混搭）** 的延迟与成本并排对比表。

---

## 6. 最小改动清单与实施计划

| 步骤 | 改动文件 | 内容说明 |
|---|---|---|
| **Step 1：埋点结构** | 新增 `xiaoai-plus/src/cascade/turn_trace.hpp`<br>微调 `llm_openai_sse.cpp` / `asr_volc_sauc.cpp` / `tts_volc_bidi.cpp` / `cascade_app.cpp` | 增加轻量可选 `TurnTrace*` 回调/指针，精准记录 `t_asr_open`、`t_llm_first_delta`、`t_tool_start/end`、`t_tts_ready`、`t_tts_first_pcm`；同时让 AX5 生产日志也复用该单行汇总输出 |
| **Step 2：黑盒压测器** | 新增 `xiaoai-plus/tests/cascade_e2e_bench.cpp` | 实现 S0–S6 场景编排、自举 24k→16k PCM 音频缓存、40ms 实时推流、并行 LLM+TTS 管道（与 `CascadeApp::ExecuteTurnJob` 完全一致）、中途打断验证、瀑布表与 JSON 报告输出、自动瓶颈诊断 |
| **Step 3：构建与脚本** | 修改 `xiaoai-plus/CMakeLists.txt`<br>新增 `scripts/run_cascade_e2e.sh` | 在 `CMakeLists.txt` 增加 `XIAOAI_CASCADE_HOST_E2E` 模式（使用容器内 x86_64 `libssl.so.3`/`libcrypto.so.3`/`libz.so.1` 编译 `cascade_e2e_bench`）；脚本支持 Docker 一键编译、执行（自动透传系统代理如需要）及 `--diff` 跨配置对比 |
| **Step 4：实跑基准** | 运行 `cascade_e2e_bench` 对接当前火山全流式配置 | 生成首份真实黑盒埋点基线报告，定位并验证当前所有延迟瓶颈 |

---

## 7. 安全与运维约束

- **绝不提交真密钥**：压测用 `.ini` 配置文件与 `.pcm` 缓存、`.json` 报告统一放在 `.local/` 下（已被 `.gitignore` 忽略）。
- **控制压测成本**：单次全套 S0–S6 仅消耗约 ~0.01 元，且默认对 S6 中途打断做 100ms 截断，不会产生长语音费用。
- **不污染生产目标**：`cascade_e2e_bench` 仅在 `XIAOAI_CASCADE_HOST_E2E=ON` 构建，不影响 `build-armv7` 下的 `xiaoai_cascade_server` 和 `lx06_audio_bridge`。
