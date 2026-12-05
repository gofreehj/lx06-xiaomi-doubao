# LX06 + Redmi AX5 精简纯白盒音乐方案（稳定优先 + 独立集成测试）

> **定位**：面向 `gofreehj/lx06-xiaomi-doubao` 主力级联架构（`xiaoai_cascade_server` + `lx06_audio_bridge`）的**最终锁版**音乐附加能力设计。
> **三条铁律**：
> 1. **精简架构**：对话是主线，音乐是附加功能。彻底放弃原厂黑盒 `mediaplayer`、局域网 HTTP 代理和重型 Tool 框架；AX5 端用单头文件 `dr_mp3.h`（Pull 回调模式）直接解码 `lxserver` Subsonic MP3 流，复用现有 `0xA55A` 管道给 LX06 `aplay` 播放，**LX06 端 0 行改动**，AX5 业务增量约 **550 行 C++**。
> 2. **稳定优先**：把所有可能冲击主线对话的共享点（FSM 状态机、桥接 `Drain`、主线 HTTP 连接池、TTS 预连线程、`LocalIntent`、声学前端）全部做物理硬隔离，**音乐异常绝不允许连坐对话主线**。
> 3. **独立集成测试**：配套独立可执行测试靶标 `music_integration_tests`（内建本地环回 `MockSubsonicServer` + 真实 MP3 帧流 + `FakeBridge` + 真实 `CascadeApp` FSM），无需云端与真机即可一键全链路验证 9 大核心场景与异常注入，保证每次改动零回归。

---

## 1. 架构取舍与减法清单

相比此前演进过程中的过渡草案，本锁版主动做了 **4 刀彻底减法**：

| 砍掉的复杂度 | 替换为极简稳定实现 | 直接收益 |
| :--- | :--- | :--- |
| 原厂 `mediaplayer` + AX5 `8089` HTTP 代理 + `Range 416` + `ubus` 轮询 | AX5 `dr_mp3.h`（Pull 回调）直出 PCM 复用现有 `0xA55A` → `aplay` | 砍掉 ~1,000 行黑盒补偿代码；LX06 端 **0 行改动**、0 新增进程、进度精确到 0.5 s |
| 挂起时“保活上游 TCP 15 秒 + `poll` 探活 + 0 ms 残音续播” | **唤醒/暂停即刻断开上游 TCP 并记精确 `played_sec`**；恢复统一走 `stream.view?timeOffset=<played_sec>` | 彻底消灭“半秒残音 → 卡 2 秒”割裂感，绝不空占云端 `lxserver` 转码槽，播放/恢复/续播收敛为**唯一代码路径** |
| 用户态滑窗缓冲 + 改动主线 `HttpsStreamClient` 4 槽连接池 | 独立 Pull 式 `MusicHttpStream` + 内核 `SO_RCVBUF = 128 KB`（天然缓冲 5.3 s MP3） | 零用户态环形拷贝；主线 `HttpsStreamClient` 核心代码**零改动**，绝不驱逐火山方舟 LLM 热连接 |
| 重型 `ToolHost` / `ToolRegistry` / 6 段 `ToolHarness` / 自研 Schema 引擎 | 仅加 4 条内联轻护栏（~40 行）；先用 E2E `--diff` 测 TTFT 税再决定是否加按需门控 | 避免 3 个工具背上数百行样板代码 |

---

## 2. 总体数据流与隔离边界

```text
┌───────────────────────────────────────────────────────────┐
│                云端 lxserver (Subsonic API)                │
│  search3 / getPlaylists / getPlaylist / getSimilarSongs2  │
│  stream.view (format=mp3 & maxBitRate=192 & timeOffset=N) │
└─────────────────────────────┬─────────────────────────────┘
                              │ 独立 MusicHttpStream (仅共享只读 SSL_CTX*, 不碰主线4槽连接池)
                              │ 内核 SO_RCVBUF=128KB (~5.3s 抗公网抖动) + 302跟踪 + chunked解码
                              ▼
┌───────────────────────────────────────────────────────────┐
│         Redmi AX5 (xiaoai_cascade_server, 192.168.31.1)    │
├───────────────────────────────────────────────────────────┤
│ [主线对话域 — 零阻塞、零侵入]                               │
│ · CascadeApp FSM (唯一状态真源):                            │
│     EnterIdleLocked -> 唯一授权 MusicPlayer::OnIdleLease   │
│     LeaveIdle / kStopKey -> 立即 Interrupt() 吊销租赁权     │
│ · LocalIntent: 仅 kPlaying/kSuspendedByVoice 守卫拦截      │
│ · OpenAiSseLlm: 仅增 music_play / music_control + 4条轻护栏 │
│                                                           │
│ ─────────────── 严格隔离界线 (<0.1ms 命令邮箱) ─────────── │
│                                                           │
│ [音乐附加域 — 仅新增 1 条 MusicPlayerThread, 空闲 0% CPU]   │
│ · SubsonicClient (Connection: close, 不入主连接池)          │
│ · MusicHttpStream::Read() <--Pull-- drmp3_init(onRead)    │
│   -> O(1)跳ID3v2(2MB硬上限) -> 二阶Biquad低通(10.5kHz)     │
│   -> 既有 LinearResamplerTo24k -> 独立 music.playback_gain │
│   -> TotalBufferedPlayChunks() < 8 背压 -> Ax5BridgeServer │
└─────────────────────────────┬─────────────────────────────┘
                              │ 复用既有 LAN 0xA55A (24kHz S16_LE, 384 kbps)
                              │ 唤醒打断复用既有 Interrupt(generation)
                              ▼
┌───────────────────────────────────────────────────────────┐
│      LX06 音箱端 (lx06_audio_bridge, 本期 0 行代码改动)      │
│   既有 aplay -D default (24kHz) + ch7 SubbandAec + 双唤醒   │
└───────────────────────────────────────────────────────────┘
```

---

## 3. 主线稳定 6 条硬不变量（代码审查红线）

每一条均直接对应现有 `cascade_app.cpp` / `ax5_bridge_server.cpp` / `https_stream_client.cpp` 的真实实现机制，编码与评审一票否决：

| # | 保护域 | 强制不变量（Invariant） |
| :--- | :--- | :--- |
| **I1** | **单一租赁权与 `kStopKey`** | `MusicPlayerThread` **严禁**主动轮询 `CascadeApp::State()` 偷拿 `generation`。仅由 `FsmActorThread` 在 `EnterIdleLocked(reason)` 完成 `Interrupt()` 后下发 `OnIdleLease(new_gen, reason)`；`reason` 为 `native_unblocked` / `stop_key` / `client_disconnect` / `kws_exit` 时不触发自动续播。`FsmActorLoop` 的 **`EventType::kStopKey` 在 `cur == kIdle` 态也必须执行 `music_->RequestStop()` + `bridge_->Interrupt()`**，确保实体键随时停歌。 |
| **I2** | **主线线程零阻塞（命令邮箱）** | `MusicPlayer` 所有对外接口（`RequestPlay` / `RequestControl` / `OnIdleLease` / `OnVoiceStart` / `RequestStop`）仅做 `< 0.1 ms` 内存写入 + 调音乐专用 `CancelToken::Cancel()` + `cv_.notify_one()`，**严禁在 `FsmActorThread` 或 `TurnPipelineThread` 中关 socket、做重采样清理或 `join`**。多 Tool 混调（如“查天气顺便放稻香”）只需把曲目存入 `pending_play_`，主线 `SPEAKING -> LISTENING` 零特判，自然回到 `IDLE` 收到租赁权时自动起播。 |
| **I3** | **真实在途背压与禁碰 `Drain()`** | `Ax5BridgeServer` 新增 `size_t TotalBufferedPlayChunks() const` 返回 **`play_queue_.size() + inflight_chunks_.size()`**（覆盖 18 块信用在途窗口），音乐线程严格压在 **`< 8` 块（约 0.68 s）**。**`MusicPlayerThread` 严禁调用 `bridge_->Drain()`**（避免踩踏单槽 `waiting_drain_seq_` 导致主线 TTS / `tool_drain_thread` 假超时）；曲终切歌只需等待 `TotalBufferedPlayChunks() == 0` 再静默 100 ms 即可。 |
| **I4** | **主线 HTTP 连接池物理隔离** | `HttpsStreamClient` 主线请求逻辑与 4 槽连接池**零改动**，仅新增只读方法 `SSL_CTX* SharedSslCtx() const` 共享已加载的 CA 证书。音频流走独立 Pull 式 `MusicHttpStream`；`SubsonicClient` 元数据查询带 `Connection: close`（不归还主线 4 槽池），彻底杜绝音乐请求踢掉火山方舟 LLM 的 Keep-Alive 热连接。 |
| **I5** | **解码内存与崩溃隔离** | 强制采用 `drmp3_init(..., onRead, onSeek=NULL)` 流式 Pull 回调，以 O(1) 常数内存跳过任意尺寸 ID3v2 封面；在 `onRead` 中硬限制 **“找到首帧有效 MP3 前最多读 2 MB”**（防 HTML 报错页/脏流/OOM），外层全链路套 `try/catch (...)` 防止任何异常带崩语音主进程；音乐独立配置 `music.playback_gain`（默认 `0.85`）与 TTS `2.2` 彻底隔离。 |
| **I6** | **TTS 预连安全收口与 `LocalIntent` 防劫持** | 纯点歌短路时通过 `tts_->Abort()` + `ensure_tts_ready()` 安全 `join` 预连的 `tts_connect_thread`，**严禁调 `job.cancel->Cancel()`**（防污染 `turns_cancelled` 指标）；若播了 0 ms“稍等”音必先 `join_tool_drain()` 再投递 `kTurnToIdle`。`LocalIntent` 的 `music_active` **仅包含 `kPlaying` 与 `kSuspendedByVoice`（剔除 `kPaused`）**，宽泛播控词（“下一首/暂停/继续”）仅限唤醒首句 **`job.turn_in_wake == 1`** 生效，绝不劫持睡前故事与多轮闲聊。 |

---

## 4. 核心模块精简设计（纯 AX5 端，总业务增量 ~550 行）

### 4.1 `SubsonicClient`（`xiaoai-plus/src/cascade/subsonic_client.{hpp,cpp}`，~180 行）
* **鉴权**：静态链接 OpenSSL `EVP_Digest(EVP_md5())`，每次生成 8 字节随机十六进制 `salt`，拼标准参数 `u=<user>&t=<md5(pwd+salt)>&s=<salt>&v=1.16.1&c=xiaoai_cascade&f=json`。
* **网络**：复用 `HttpsStreamClient::SharedSslCtx()` 短连接查询（`Connection: close`），绑定 `TurnCancelToken`，打断 10 ms 内 `shutdown(fd)`，绝不占主线连接池。
* **端点与候选清洗**：
  * `search3.view?songCount=8&artistCount=3&albumCount=0`：剔除 `duration > 0 && duration < 45` 的 30 秒试听片段；除非 query 明确包含，降权 `伴奏 / DJ / 翻唱 / Live / Remix`。
  * `getPlaylists.view`：按需拉取 + 15 分钟内存缓存（仅保留 `{id, name, songCount}`，`< 4 KB`），**绝不常驻注入普通对话 System Prompt**。
  * `getPlaylist.view`：截断前 100 首。
  * `getSimilarSongs2.view`：单曲起播后异步拉 15 首填续播队列，为空回退 `getRandomSongs.view?size=15`。
  * `BuildStreamUrl(id, offset_sec)`：`stream.view?id=<id>&format=mp3&maxBitRate=<cfg.max_bitrate>`，当 `offset_sec > 0` 时附加 `&timeOffset=<offset_sec>`。

### 4.2 `MusicHttpStream`（`xiaoai-plus/src/cascade/music_http_stream.{hpp,cpp}`，~120 行）
* **极简 Pull 模型接口**：`bool Open(url, connect_timeout_ms, io_timeout_ms, cancel)`、`ssize_t Read(uint8_t* dst, size_t len)`、`void Close()`。
* **传输能力**：共享 `SSL_CTX*`，建连后立即 `setsockopt(fd, SOL_SOCKET, SO_RCVBUF, 131072)`（128 KB 内核缓冲兜住 5.3 s 192 kbps MP3 公网抖动）；最多自动跟踪 3 跳 `301/302/303/307/308`（跨源剥离鉴权头）；支持 `Transfer-Encoding: chunked` 边读边解；单次读超时 30 s（无整首总时长上限）；`CancelToken` 触发即刻 `::shutdown(fd, SHUT_RDWR)`。

### 4.3 `MusicPlayer`（`xiaoai-plus/src/cascade/music_player.{hpp,cpp}`，~250 行）
* **唯一后台线程 `MusicPlayerThread`**：空闲与语音挂起时阻塞在 `cv_.wait()`（0% CPU）。
* **解码与音质管线**：
  1. `drmp3_init(&mp3, OnDrMp3Read, /*onSeek=*/nullptr, &ctx, nullptr)`：在 `OnDrMp3Read` 中统计找到首帧前的累计读字节，超 **2 MB** 或超时 10 s 直接返回 0 中断；
  2. 立体声平均混为单声道 → 当输入采样率 `> 24000 Hz` 时过 **10 行二阶 Butterworth Biquad 低通滤波器（截止 `10.5 kHz`）** 消除降采样混叠毛刺 → 喂入既有 `LinearResamplerTo24k` → 应用独立 `music.playback_gain`（默认 `0.85`）与软限幅；
  3. 攒够固定 `4096 B`（`85.3 ms`）后，若 `bridge_->TotalBufferedPlayChunks() >= 8` 则 `sleep_for(20ms)` 等待；调用 `bridge_->Play(chunk, lease_gen, /*notify=*/true)`，若返回 `false`（代次被主线吊销）立即关闭 `MusicHttpStream` 退出循环。
* **进度、自动连播与三连败熔断**：
  * 挂起时精确计算 `played_sec = base_offset_sec + max(0, pushed_ms - TotalBufferedPlayChunks() * 85) / 1000`；
  * 读到流正常 EOF 后等待 `TotalBufferedPlayChunks() == 0` 再静默 100 ms，自动推进队列下一首；
  * 单曲失败（非 200、2 MB 未见首帧、解码错误）自动跳过并 `consecutive_failures++`；任一曲目稳定播放满 `10 s` 清零；**连败 3 次清空队列并停播**。

### 4.4 对话主线协同与极简续播规则

| 触发事件 | 动作（严格单路径，零残音竞态） |
| :--- | :--- |
| **放歌中喊“豆包豆包”** | `EnterListeningLocked` 调 `Interrupt()` 吊销 `lease_gen`（`< 20 ms` 止声）+ 调 `music_->OnVoiceStart()`（立刻取消 `MusicHttpStream`、锁存 `played_sec`、切 `kSuspendedByVoice` 并置位 `resume_after_session = true`） |
| **本轮触发任意音乐操作** | 立即清零 `resume_after_session = false` |
| **正常对话结束回 `IDLE`** | `EnterIdleLocked(reason)` 下发 `OnIdleLease(new_gen, reason)`：<br>• 若存在 `pending_play_` → 直接以 `offset=0` 起播新歌；<br>• 否则若 `cfg.music.resume_after_chat && resume_after_session` 且 `reason` 为 `("idle_timeout" && turn_in_wake >= 1)` 或 `"local_exit"` → 统一调 `StartTrackAtOffset(cur_track, played_sec)` 经 `timeOffset` 干净续播 |
| **误唤醒 / 物理键 / 让位 / 断链** | `idle_timeout && turn_in_wake == 0`、`kStopKey`、`kNativeWake`（含后续 `native_unblocked`）、`kKwsExit`、`kClientDisconnect` → 立刻清零 `resume_after_session` 与 `pending_play_`，绝不幽灵复播 |

### 4.5 意图分层、4 条轻护栏与配置保活
* **0 ms 本地快捷意图（`local_intent.{hpp,cpp}`）**：仅在 `music_active == true`（`kPlaying` 或 `kSuspendedByVoice`，不含 `kPaused`）且短句（`<= 24 B`）时触发：
  * 首句（`job.turn_in_wake == 1`）支持宽泛短句：`下一首/切歌/换一首`、`上一首`、`暂停播放/暂停`、`继续播放/继续`、`停止播放/别放了`；
  * 非首句（`job.turn_in_wake >= 2`）仅允许带明确音乐实体词（`下一首歌 / 暂停音乐 / 继续放歌 / 停止播放音乐`）触发本地拦截。
* **LLM 工具（仅 2 个）**：`music_play(mode, query)`（触 0 ms “稍等”音，纯单调成功时短路回 `IDLE`）与 `music_control(action)`（`pause/resume/next/prev/stop/status`）。同步清理 `system_prompt` 中与工具 `description` 重复的提示语。
* **4 条内联轻护栏（~40 行）**：单轮工具上限 2 次、`args.is_object()` 硬校验、统一 `try/catch` 隔离异常、输出按 UTF-8 边界截断 `<= 4 KB` 并写 `TurnTrace`。
* **Prompt 税实测决策**：接线后用 `bash scripts/run_cascade_e2e.sh --diff` 对比纯闲聊 `llm_r0_ttft_ms`——差值 `< 40 ms` 不加门控；`>= 80 ms` 再补 ~80 行 0 ms 词表/状态按需门控。
* **`cascade.ini` 新增 `[music]`（默认 `enabled = false`，`0600` 权限）**：同步补齐 `SaveCascadeConfigAtomic` 与 `AdminHttpServer` 序列化和 `password` `MaskSecret` 脱敏保活，防止 Web 控制台改人设冲掉配置。

```ini
[music]
enabled = false
provider = subsonic
base_url = https://music.example.com
subsonic_path = /rest
username = your_user
password = your_password
stream_format = mp3
max_bitrate = 192
playback_gain = 0.85
resume_after_chat = true
request_timeout_ms = 8000
```

---

## 5. 独立集成测试架构设计（核心保障）

为确保音乐能力**可独立开发验证、不依赖云端 `lxserver`、不依赖真机 LX06、且每次提交都能证明主线零回归**，专门设立独立的集成测试靶标与一键脚本，与现有 `cascade_offline_tests` 物理分离、互补运行。

### 5.1 测试靶标与隔离分层

* **CMake 独立目标（`XIAOAI_CASCADE_HOST_TESTS=ON`）**：`music_integration_tests`（源码位于 `xiaoai-plus/tests/music_integration_tests.cpp`，可独立编译运行，支持开启 `-fsanitize=address,undefined` 或 TSan）。
* **一键执行脚本**：`scripts/run_music_integration.sh`（默认 10 秒内跑完离线全链路集成测试；附带 `--live-config <cascade.ini>` 可选参数执行云端 `lxserver` 真实只读冒烟）。
* **零外部依赖的进程内仿真双端**：
  1. **`MockSubsonicServer`（本地 `127.0.0.1:<随机端口>` 单线程 `poll()` HTTP 服务）**：
     * 完整校验 Subsonic `u` / `t = md5(password + salt)` / `s` / `v` / `f=json` 签名；
     * 返回可编程的 `search3`（内置 30 秒试听陷阱、DJ/伴奏干扰项与正版曲目）、`getPlaylists`、`getPlaylist`、`getSimilarSongs2`；
     * 提供真实合法的短 MP3 测试夹具（44.1 kHz 立体声正弦扫频 + 48 kHz 单声道，编译期数组嵌入，约 30 KB，无外部文件依赖），支持按用例注入：**2 跳 302 重定向**、**`Transfer-Encoding: chunked`**、**512 KB 合法 ID3v2 大封面**、**3 MB 垃圾字节流**、**HTTP 200 HTML 报错页**、**HTTP 500 故障**、以及**断言请求 URL 携带精确 `timeOffset=N`**。
  2. **`TimingFakeBridge` + 真实 `CascadeApp` 全栈装配**：
     * 真实装配 `CascadeApp` + `OpenAiSseLlm`（连本地 Mock LLM SSE 或 Mock `LlmProvider`）+ `SubsonicClient` + `MusicHttpStream` + `dr_mp3` + `MusicPlayer`；
     * `TimingFakeBridge` 精确模拟 `play_queue_ + inflight_chunks_` 的 24 kHz 消费速率、`generation` 递增吊销、以及对 **`Drain()` 调用来源的审计断言**（一旦音乐线程误调 `Drain()` 直接判测试失败）。

### 5.2 独立集成测试用例矩阵（M1–M9 全自动门禁）

| 用例编号 | 覆盖场景 | 核心硬断言（自动校验） |
| :--- | :--- | :--- |
| **M1** | **端到端语音点歌 + 短路收口** | ASR“放周杰伦的稻香” → 0 ms 播“稍等”并完整 `Drain` → `tts_connect_thread` 安全退出且 **`turns_cancelled == 0`** → 过滤 30 s 试听与 DJ 选中正版 → 回 `IDLE` 获 `lease_gen` → 收到合法 24 kHz PCM（无削波溢出，峰值 `TotalBufferedPlayChunks <= 8`） |
| **M2** | **Pull 流抗脏数据与 O(1) ID3v2** | ① 2 跳 302 + `chunked` + 512 KB ID3v2 封面正常解出完整 PCM；② 3 MB 非 MP3 垃圾流在读满 `2 MB` 时触发首帧硬熔断；③ HTTP 200 HTML 报错页安全判失败，进程零崩溃、零内存飙升 |
| **M3** | **自动切歌 + 禁碰 `Drain()` + 三连败熔断** | ① 曲目 1 自然 EOF 后等待 `TotalBufferedPlayChunks == 0` 自动切入 `getSimilarSongs2` 曲目 2，全程 **`music_drain_calls == 0`**；② 注入连续 3 首 HTTP 500 后熔断清空队列，不再发出第 4 次请求 |
| **M4** | **唤醒打断 + 对话后 `timeOffset` 续播** | 播放至约 5 s 时注入 `kKwsWake` → `< 20 ms` 吊销 `generation` 并立即关闭上游 socket → 模拟查天气完成（`turn_in_wake == 1`）后 `idle_timeout` 回 `IDLE` → 断言 `MockSubsonicServer` 收到 `stream.view?...&timeOffset=4..6` 且稳定续播；同样验证 `local_exit`（“谢谢退下”）触发续播 |
| **M5** | **防幽灵复播与实体键矩阵** | ① 误唤醒超时（`idle_timeout` 且 `turn_in_wake == 0`）**不续播**；② `kIdle` 放歌中触发 `kStopKey` 立刻止声清队列；③ `kNativeWake` 2 秒后触发 `native_unblocked` **绝不幽灵复播**；④ `kClientDisconnect` 立刻关闭上游流 |
| **M6** | **多 Tool 混调保护** | 同轮 LLM 返回 `get_weather` + `music_play` → 断言 Round 1 正常完整播报天气 TTS（**不吞回答**），`SPEAKING -> LISTENING` 正常走完，最终回到 `IDLE` 时 `pending_play_` 自动起播 |
| **M7** | **`LocalIntent` 严格作用域防劫持** | ① `kPlaying` + `turn_in_wake == 1`：“下一首/暂停播放/停止播放”走 0 ms 本地拦截（LLM 调用次数 = 0）；② `kPaused` 下说“继续 / 换一个”穿透给 LLM，**不劫持主线**；③ `turn_in_wake == 2` 多轮对话中说“继续”穿透给 LLM |
| **M8** | **主线隔离、默认关闭与配置保活** | ① `HttpsStreamClient` 主线 4 槽连接池在音乐狂拉流前后零驱逐；② `[music] enabled = false` 零音乐线程、零音乐 Tool；③ `AdminHttpServer` POST 修改 `system_prompt` 后原子写盘，`[music]` 全部字段保留且 `password` 脱敏保活 |
| **M9** | **高频并发压测与安全退出（ASan）** | 2 秒内随机注入 50 次 `Play / Next / kKwsWake / kStopKey / kNativeWake` 并发冲击后立即 `CascadeApp::Stop()`：要求 **0 死锁、0 泄漏、0 UAF**，且每次 `FsmActorThread` 事件处理耗时 `< 1 ms` |
| **M10**（可选） | **云端只读冒烟（`--live-config`）** | 读取真实 `cascade.ini` 连云端 `lxserver` 跑一次 `search3` + 拉取首 5 秒 MP3 本地解码验证 `RMS > 0`，不触碰真实音箱 |

---

## 6. 精确代码改造清单与真机验收门禁

### 6.1 代码改造清单（LX06 端 0 改动）

| 文件路径 | 动作 | 核心改造内容 | 预估增量 |
| :--- | :--- | :--- | :--- |
| `xiaoai-plus/third_party/dr_mp3.h` | 新增 | 引入公有领域单头文件 MP3 解码器 | 第三方单头文件 |
| `xiaoai-plus/src/bridge/ax5_bridge_server.{hpp,cpp}` | 修改 | 新增只读 `TotalBufferedPlayChunks()`（`play_queue_ + inflight_chunks_`） | ~10 行 |
| `xiaoai-plus/src/cascade/https_stream_client.{hpp,cpp}` | 修改 | 主线代码零改动，仅暴露只读 `SSL_CTX* SharedSslCtx() const` | ~10 行 |
| `xiaoai-plus/src/cascade/music_http_stream.{hpp,cpp}` | 新增 | 独立 Pull 式 HTTP/HTTPS 流（共享 `SSL_CTX*`、`SO_RCVBUF=128KB`、3 跳 302、chunked 解码、`CancelToken` 即刻关闭） | ~120 行 |
| `xiaoai-plus/src/cascade/subsonic_client.{hpp,cpp}` | 新增 | OpenSSL MD5+Salt 鉴权、短连接 `search3`/`getPlaylists`/`getPlaylist`/`getSimilarSongs2` 与候选过滤 | ~180 行 |
| `xiaoai-plus/src/cascade/music_player.{hpp,cpp}` | 新增 | `MusicPlayerThread`、命令邮箱、`drmp3_init` Pull 回调 + 2 MB 熔断 + 10 行 Biquad 低通 + `LinearResamplerTo24k` + 独立增益、`< 8` 块背压、队列与 `timeOffset` 续播、3 连败熔断 | ~250 行 |
| `xiaoai-plus/src/cascade/local_intent.{hpp,cpp}` | 修改 | `music_active`（不含 `kPaused`）+ `turn_in_wake == 1` 守卫下的 5 个 0 ms 播控意图 | ~45 行 |
| `xiaoai-plus/src/cascade/llm_provider.hpp`<br>`xiaoai-plus/src/cascade/llm_openai_sse.{hpp,cpp}` | 修改 | 注册 `music_play` / `music_control`、删冗余 `system_prompt`、4 条内联轻护栏、纯点歌短路与混调保护 | ~100 行 |
| `xiaoai-plus/src/cascade/cascade_app.{hpp,cpp}`<br>`xiaoai-plus/src/cascade/cascade_config.{hpp,cpp}`<br>`xiaoai-plus/src/cascade/admin_http_server.{hpp,cpp}`<br>`xiaoai-plus/src/cascade_main.cpp` | 修改 | `kStopKey` 在 `kIdle` 停歌、`EnterIdleLocked` 下发 `OnIdleLease`、`tts_->Abort()` 安全收口、`[music]` 配置与原子写回保活 | ~110 行 |
| `xiaoai-plus/tests/music_integration_tests.cpp`<br>`scripts/run_music_integration.sh`<br>`xiaoai-plus/CMakeLists.txt` | 新增/修改 | 独立集成测试靶标（内建 `MockSubsonicServer` + MP3 夹具 + `TimingFakeBridge` + M1–M10 全场景自动化门禁） | ~450 行 |

### 6.2 三阶段上线门禁

1. **Phase 0（30 秒真机音质确认）**：通过 SSH 管道向 LX06 `aplay` 试听同一首歌的 24 kHz 与 44.1 kHz 15 秒片段（确认背景音乐预期；若后续需要 48 kHz 高频空气感，仅需给 `0xA55A` 加约 30 行采样率切换，上层业务零改动）。
2. **Phase 1（独立集成测试 + 既有零回归门禁）**：
   * `bash scripts/run_music_integration.sh` 全量通过 **M1–M9**（含 ASan 无泄漏无竞态）；
   * `xiaoai-plus/toolchain/offline-tests.sh` 与 `bash scripts/run_cascade_e2e.sh --diff` 验证既有对话/天气/搜索零退化，并实测确定是否增加 0 ms 按需门控。
3. **Phase 2（AX5 单端部署与 30 分钟声学稳态验收）**：
   * 仅交叉编译部署 AX5（LX06 不动）；
   * **30 分钟连续播歌压测**：确认 LX06 `dropped_up_frames == 0`、`VmRSS <= 4 MB`、播歌期 0 误唤醒、停歌后首轮纯对话远场唤醒率与识别率零退化；AX5 净可用内存 `>= 35 MB`、`/data >= 10 MB` 且零写入；Web 控制台保存人设不丢失 `[music]` 配置。
