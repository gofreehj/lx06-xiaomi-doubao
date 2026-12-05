# LX06 + Redmi AX5 精简纯白盒音乐方案（稳定优先 + 独立集成测试）

> **定位**：面向 `gofreehj/lx06-xiaomi-doubao` 主力级联架构（`xiaoai_cascade_server` + `lx06_audio_bridge`）的**最终锁版**音乐附加能力设计。
> **三条铁律**：
> 1. **精简架构**：对话是主线，音乐是附加功能。彻底放弃原厂黑盒 `mediaplayer`、局域网 HTTP 代理和重型 Tool 框架；AX5 端用单头文件 `dr_mp3.h`（Pull 回调模式）直接解码 `lxserver` Subsonic MP3 流，复用现有 `0xA55A` 管道给 LX06 `aplay` 播放，**LX06 端 0 行改动**，AX5 业务增量约 **600 行 C++**。
> 2. **稳定优先**：把所有可能冲击主线对话的共享点（FSM 状态机、桥接 `Drain`、ALSA 管道启停、主线 HTTP 连接池、TTS 预连线程、`LocalIntent`、声学前端）全部做物理硬隔离，**音乐异常绝不允许连坐对话主线**。
> 3. **独立集成测试**：配套独立可执行测试靶标 `music_integration_tests`（内建本地环回 `MockSubsonicServer` + 真实 MP3 帧流 + `TimingFakeBridge` + 真实 `CascadeApp` FSM），无需云端与真机即可一键全链路验证 M1–M9 核心场景与异常注入，保证每次改动零回归。

---

## 1. 架构取舍与减法清单

相比此前演进过程中的过渡草案，本锁版主动做了 **4 刀彻底减法**：

| 砍掉的复杂度 | 替换为极简稳定实现 | 直接收益 |
| :--- | :--- | :--- |
| 原厂 `mediaplayer` + AX5 `8089` HTTP 代理 + `Range 416` + `ubus` 轮询 | AX5 `dr_mp3.h`（Pull 回调）直出 PCM 复用现有 `0xA55A` → `aplay` | 砍掉 ~1,000 行黑盒补偿代码；LX06 端 **0 行改动**、0 新增进程、进度精确到 1 s 内 |
| 挂起时“保活上游 TCP 15 秒 + `poll` 探活 + 0 ms 残音续播” | **唤醒/暂停即刻断开上游 TCP 并记精确 `played_sec`**；恢复统一走 `stream.view?timeOffset=<played_sec>`（失败自动降级 `offset=0` 重试一次） | 彻底消灭“半秒残音 → 卡 2 秒”割裂感，绝不空占云端 `lxserver` 转码槽，播放/恢复/续播收敛为**唯一代码路径** |
| 用户态滑窗缓冲 + 改动主线 `HttpsStreamClient` 4 槽连接池 | 独立 Pull 式 `MusicHttpStream` + 内核 `SO_RCVBUF = 128 KB` + 下行 `< 12` 块（`1.02 s`）背压 | 零用户态环形拷贝；主线 `HttpsStreamClient` 核心代码**零改动**，绝不驱逐火山方舟 LLM 热连接 |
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
                              │ DNS 10分钟缓存 + 内核 SO_RCVBUF=128KB + 302跟踪 + chunked解码
                              ▼
┌───────────────────────────────────────────────────────────┐
│         Redmi AX5 (xiaoai_cascade_server, 192.168.31.1)    │
├───────────────────────────────────────────────────────────┤
│ [主线对话域 — 零阻塞、零侵入]                               │
│ · CascadeApp FSM (唯一状态真源):                            │
│     EnterIdleLocked -> 唯一授权 MusicPlayer::OnIdleLease   │
│     kMusicTrackEnded -> Interrupt 干净关闭 LX06 aplay 换代 │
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
│   -> 首播攒满3块(12,288B/256ms) -> TotalBuffered<12 背压   │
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

每一条均直接对应现有 `cascade_app.cpp` / `ax5_bridge_server.cpp` / `https_stream_client.cpp` / `lx06_bridge_main.cpp` 的真实实现机制，编码与评审一票否决：

| # | 保护域 | 强制不变量（Invariant） |
| :--- | :--- | :--- |
| **I1** | **单一租赁权、有效对话门禁与 `kStopKey`** | `MusicPlayerThread` **严禁**主动轮询 `CascadeApp::State()` 偷拿 `generation`。所有播放意图（`music_play`、本地 `next/prev/resume`、有效对话后续播、调音量后返回）统一只由 `FsmActorThread` 在 `EnterIdleLocked(reason)` 完成 `Interrupt()` 后通过 `OnIdleLease(new_gen, reason)` 授权启动。续播判定采用 **`had_valid_dialogue_in_wake_`**（仅当本轮完成至少 1 次有效 LLM 回答时置 `true`，`asr_empty` / `local_noise` 绝不置位），彻底堵死误唤醒噪词幽灵复播。`FsmActorLoop` 的 **`EventType::kStopKey` 在 `cur == kIdle` 态也必须执行 `music_->RequestStop()` + `bridge_->Interrupt()`**。 |
| **I2** | **主线线程零阻塞（命令邮箱）** | `MusicPlayer` 所有对外接口（`RequestPlay` / `RequestControl` / `OnIdleLease` / `OnVoiceStart` / `RequestStop`）仅做 `< 0.1 ms` 内存写入 + 调音乐专用 `CancelToken::Cancel()` + `cv_.notify_one()`，**严禁在 `FsmActorThread` 或 `TurnPipelineThread` 中关 socket、做重采样清理或 `join`**。多 Tool 混调（如“查天气顺便放稻香”）只需把曲目存入 `pending_play_`，主线 `SPEAKING -> LISTENING` 零特判，自然回到 `IDLE` 收到租赁权时自动起播。 |
| **I3** | **256 ms 预缓冲、真实背压、禁碰 `Drain()` 与曲终关管** | ① 每首歌（含 `timeOffset` 续播）起播前必须先解码攒满 **`12,288 B`（3 块 / 256 ms）** 再首推，对齐主线 `kPlayPrerollBytes` 零 underrun 基线；<br>② `Ax5BridgeServer` 新增 `size_t TotalBufferedPlayChunks() const` 返回 **`play_queue_.size() + inflight_chunks_.size()`**，音乐线程压在 **`< 12` 块（`1.02 s`，处于 18 块信用窗内）**；<br>③ **`MusicPlayerThread` 严禁调用 `bridge_->Drain()`**（避免踩踏单槽 `waiting_drain_seq_`）；<br>④ 单曲自然 EOF 且 `TotalBufferedPlayChunks() == 0` 时，向 `FsmActorThread` 投递轻量事件 **`kMusicTrackEnded(lease_gen)`**——FSM 校验仍在 `kIdle` 且代次匹配后调用 `bridge_->Interrupt(lease_gen)` **干净关闭 LX06 `aplay` 管道**（防曲间拉流或播完后 `aplay` 长期空转饥饿）；若队列仍有下一首，立即把递增后的新 `lease_gen` 授回 `MusicPlayer`。 |
| **I4** | **主线 HTTP 连接池与 DNS 隔离** | `HttpsStreamClient` 主线请求逻辑与 4 槽连接池**零改动**，仅新增只读方法 `SSL_CTX* SharedSslCtx() const` 共享已加载 CA 证书。音频流走独立 Pull 式 `MusicHttpStream`；`SubsonicClient` 元数据查询带 `Connection: close`（绝不驱逐火山方舟 LLM 热连接）。同时缓存 `lxserver` 主机名解析 IP（TTL 10 分钟，建连失败时刷新），失败重试退避一律用可中断 `cv_.wait_for`，防止不可取消的 `getaddrinfo()` 拖死 `CascadeApp::Stop()`。 |
| **I5** | **解码内存与崩溃隔离** | 强制采用 `drmp3_init(..., onRead, onSeek=NULL)` 流式 Pull 回调，以 O(1) 常数内存跳过任意尺寸 ID3v2 封面；在 `onRead` 中硬限制 **“找到首帧有效 MP3 前最多读 2 MB”**（防 HTML 报错页/脏流/OOM），外层全链路套 `try/catch (...)` 防止任何异常带崩语音主进程；音乐独立配置 `music.playback_gain`（默认 `0.85`）与 TTS `2.2` 彻底隔离。 |
| **I6** | **TTS 预连安全收口与 `LocalIntent` 防劫持** | 纯点歌短路时通过 `tts_->Abort()` + `ensure_tts_ready()` 安全 `join` 预连的 `tts_connect_thread`，**严禁调 `job.cancel->Cancel()`**（防污染 `turns_cancelled` 指标）；若播了 0 ms“稍等”音必先 `join_tool_drain()` 再投递 `kTurnToIdle`。`LocalIntent` 的 `music_active` **仅包含 `kPlaying` 与 `kSuspendedByVoice`（剔除 `kPaused`）**，宽泛播控词（“下一首/暂停/继续”）仅限唤醒首句 **`job.turn_in_wake == 1`** 生效；`kIdle` 放歌态有意保持关闭 KWS 退出词，防止歌词误触发关歌。 |

---

## 4. 核心模块精简设计（纯 AX5 端，总业务增量 ~600 行）

### 4.1 `SubsonicClient`（`xiaoai-plus/src/cascade/subsonic_client.{hpp,cpp}`，~190 行）
* **鉴权**：静态链接 OpenSSL `EVP_Digest(EVP_md5())`，每次生成 8 字节随机十六进制 `salt`，拼标准参数 `u=<user>&t=<md5(pwd+salt)>&s=<salt>&v=1.16.1&c=xiaoai_cascade&f=json`。
* **网络与 DNS 缓存**：复用 `HttpsStreamClient::SharedSslCtx()` 短连接查询（`Connection: close`），绑定 `TurnCancelToken`，打断 10 ms 内 `shutdown(fd)`；与 `MusicHttpStream` 共享一个轻量的 `lxserver` 解析 IP 缓存（TTL 10 分钟，建连失败即刻失效重解），避免断网时 `getaddrinfo()` 长时间卡死关闭流程。
* **端点与候选清洗**：
  * `search3.view?songCount=8&artistCount=3&albumCount=0`：剔除 `duration > 0 && duration < 45` 的 30 秒试听片段；除非 query 明确包含，降权 `伴奏 / DJ / 翻唱 / Live / Remix`。
  * `getPlaylists.view`：按需拉取 + 15 分钟内存缓存（仅保留 `{id, name, songCount}`，`< 4 KB`），**绝不常驻注入普通对话 System Prompt**。
  * `getPlaylist.view`：截断前 100 首。
  * `getSimilarSongs2.view`：单曲起播后异步拉 15 首填续播队列，为空回退 `getRandomSongs.view?size=15`。
  * `BuildStreamUrl(id, offset_sec)`：`stream.view?id=<id>&format=mp3&maxBitRate=<cfg.max_bitrate>`，当 `offset_sec > 0` 时附加 `&timeOffset=<offset_sec>`。

### 4.2 `MusicHttpStream`（`xiaoai-plus/src/cascade/music_http_stream.{hpp,cpp}`，~130 行）
* **极简 Pull 模型接口**：`bool Open(url, connect_timeout_ms, io_timeout_ms, cancel)`、`ssize_t Read(uint8_t* dst, size_t len)`、`void Close()`。
* **传输能力**：共享只读 `SSL_CTX*` 与 DNS 缓存；建连后立即 `setsockopt(fd, SOL_SOCKET, SO_RCVBUF, 131072)`；最多自动跟踪 3 跳 `301/302/303/307/308`（跨源剥离鉴权头）；支持 `Transfer-Encoding: chunked` 边读边解；单次读超时 30 s（无整首总时长上限）；`CancelToken` 触发即刻 `::shutdown(fd, SHUT_RDWR)`。

### 4.3 `MusicPlayer`（`xiaoai-plus/src/cascade/music_player.{hpp,cpp}`，~280 行）
* **唯一后台线程 `MusicPlayerThread`**：空闲与语音挂起时阻塞在 `cv_.wait()`（0% CPU）。
* **解码、预缓冲与音质管线**：
  1. `drmp3_init(&mp3, OnDrMp3Read, /*onSeek=*/nullptr, &ctx, nullptr)`：在 `OnDrMp3Read` 中统计找到首帧前的累计读字节，超 **2 MB** 或首帧等待超 10 s 直接返回 0 中断；
  2. 立体声平均混为单声道 → 当输入采样率 `> 24000 Hz` 时过 **10 行二阶 Butterworth Biquad 低通滤波器（截止 `10.5 kHz`）** 消除降采样混叠毛刺 → 喂入既有 `LinearResamplerTo24k` → 应用独立 `music.playback_gain`（默认 `0.85`）与软限幅；
  3. **256 ms 首播预缓冲**：每首曲目（含续播）先攒够 **`12,288 B`（3 块 × `4096 B`）** 再连续首推，避免起播首包 underrun；进入稳态后按 `4096 B`（`85.3 ms`）推送，若 `bridge_->TotalBufferedPlayChunks() >= 12`（`1.02 s`）则以可中断条件变量等待 `20 ms`；调用 `bridge_->Play(chunk, lease_gen, /*notify=*/true)` 返回 `false`（代次被主线吊销）即刻关闭 `MusicHttpStream` 退出循环。
* **进度、曲终关管、`timeOffset` 降级与三连败熔断**：
  * 挂起时精确计算 `played_sec = base_offset_sec + max(0, pushed_ms - TotalBufferedPlayChunks() * 85) / 1000`；
  * 读到流正常 EOF 后，以可中断等待直到 `TotalBufferedPlayChunks() == 0`，随后投递 **`kMusicTrackEnded(lease_gen)`** 给 `FsmActorThread` 调 `Interrupt` 干净关闭 LX06 `aplay`；若队列仍有下一首，凭 FSM 授回的新 `lease_gen` 启动下一首；
  * **`timeOffset` 云端降级兜底**：带 `offset_sec > 0` 请求失败（如在线 302 CDN 报错或转码槽忙）时，自动降级为 `offset_sec = 0` 重试一次，且**不计入 3 连败熔断**；
  * **三连败熔断**：`offset_sec == 0` 仍失败（非 200、2 MB 未见首帧、解码错误）自动跳过下一首并 `consecutive_failures++`；任一曲目稳定播放满 `10 s` 清零；**连败 3 次清空队列并停播**。

### 4.4 对话主线协同与统一起播收口

所有起播、切歌与续播均收敛到 **`OnIdleLease(new_gen, reason)` 唯一入口**：

| 触发事件 | 动作（单路径，零残音竞态） |
| :--- | :--- |
| **放歌中喊“豆包豆包”** | `EnterListeningLocked` 调 `Interrupt()` 吊销 `lease_gen`（`< 20 ms` 止声）+ 重置 `had_valid_dialogue_in_wake_ = false` + 调 `music_->OnVoiceStart()`（立刻取消 `MusicHttpStream`、锁存 `played_sec`、切 `kSuspendedByVoice` 并置位 `resume_after_session = true`） |
| **本轮完成有效 LLM 回答** | `ExecuteTurnJob` 置位 `had_valid_dialogue_in_wake_ = true`（`asr_empty` 与 `local_noise` 绝不置位） |
| **本轮触发音乐点播/播控** | 立即清零 `resume_after_session = false`；`music_play` / 本地 `next/prev/resume` 仅写入 `pending_play_`（纯音乐动作投递 `kTurnToIdle`，多 Tool 混调照常走完 TTS） |
| **放歌中喊“大声点 / 小声点”** | 当 `music_active == true` 且命中 `kVolumeUp / kVolumeDown` 时，调完音量直接投递 `kTurnToIdle("local_volume_music")`（保留 `resume_after_session = true`），免干等 8 秒蓝灯秒回音乐 |
| **退回 `IDLE` 授权 `OnIdleLease`** | `EnterIdleLocked(reason)` 调 `Interrupt()` 生成 `new_gen` 并通知 `music_->OnIdleLease(new_gen, reason)`：<br>• 若 `reason` 为 `stop_key` / `native_unblocked` / `client_disconnect` / `kws_exit` → 清零 `resume_after_session` 与 `pending_play_` 停播；<br>• 否则若存在 `pending_play_` → 按目标 `offset` 起播；<br>• 否则若 `cfg.music.resume_after_chat && resume_after_session` 且满足 `reason == "local_volume_music"` 或 `reason == "local_exit"` 或 `reason == "idle_timeout" && had_valid_dialogue_in_wake_` → 统一走 `StartTrackAtOffset(cur_track, played_sec)`（失败自动降级 `offset=0`） |
| **曲终回收 `kMusicTrackEnded`** | `FsmActorThread` 校验 `state == kIdle && bridge_->PlayerGeneration() == ev.gen` 后调 `bridge_->Interrupt(ev.gen)` 关闭 LX06 `aplay`；若 `music_->HasNextTrack()` 则将新 `gen` 通过 `OnIdleLease(new_gen, "music_next_track")` 授回 |

### 4.5 意图分层、4 条轻护栏与配置保活
* **0 ms 本地快捷意图（`local_intent.{hpp,cpp}`）**：仅在 `music_active == true`（`kPlaying` 或 `kSuspendedByVoice`，不含 `kPaused`）且短句（`<= 24 B`）时触发：
  * 首句（`job.turn_in_wake == 1`）支持宽泛短句：`下一首/切歌/换一首`、`上一首`、`暂停播放/暂停`、`继续播放/继续`、`停止播放/别放了`；
  * 非首句（`job.turn_in_wake >= 2`）仅允许带明确音乐实体词（`下一首歌 / 暂停音乐 / 继续放歌 / 停止播放音乐`）触发本地拦截；
  * `kIdle` 放歌期间保持关闭 KWS 退出词，避免歌词触发误停。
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

* **CMake 独立目标（`XIAOAI_CASCADE_HOST_TESTS=ON`）**：`music_integration_tests`（源码位于 `xiaoai-plus/tests/music_integration_tests.cpp`，可独立编译运行，默认支持 `-fsanitize=address,undefined`）。
* **一键执行脚本**：`scripts/run_music_integration.sh`（10 秒内跑完离线全链路集成测试；附带 `--live-config <cascade.ini>` 可选参数执行云端 `lxserver` 真实只读冒烟）。
* **零外部依赖的进程内仿真双端**：
  1. **`MockSubsonicServer`（本地 `127.0.0.1:<随机端口>` 单线程 `poll()` HTTP 服务）**：
     * 完整校验 Subsonic `u` / `t = md5(password + salt)` / `s` / `v` / `f=json` 签名；
     * 返回可编程的 `search3`（内置 30 秒试听陷阱、DJ/伴奏干扰项与正版曲目）、`getPlaylists`、`getPlaylist`、`getSimilarSongs2`；
     * 提供真实合法的短 MP3 测试夹具（44.1 kHz 立体声正弦扫频 + 48 kHz 单声道，编译期数组嵌入，约 30 KB），支持按用例注入：**2 跳 302 重定向**、**`Transfer-Encoding: chunked`**、**512 KB 合法 ID3v2 大封面**、**3 MB 垃圾字节流**、**HTTP 200 HTML 报错页**、**HTTP 500 故障**、**`timeOffset>0` 返 500 而 `offset=0` 返 200**，以及**断言请求 URL 携带精确 `timeOffset=N`**。
  2. **`TimingFakeBridge` + 真实 `CascadeApp` 全栈装配**：
     * 真实装配 `CascadeApp` + `OpenAiSseLlm`（连本地 Mock LLM SSE 或 Mock `LlmProvider`）+ `SubsonicClient` + `MusicHttpStream` + `dr_mp3` + `MusicPlayer`；
     * `TimingFakeBridge` 按 24 kHz 模拟 `play_queue_ + inflight_chunks_` 消费速率与 `generation` 递增吊销，并内置两项确定性审计断言：
       * **`Drain()` 来源审计**：音乐线程误调 `Drain()` 立即判失败；
       * **同代次源标签审计**：记录每个 `generation` 收到的音频块归属（`kMainTts` vs `kMusic`），**同一 `generation` 内出现混音/跨源块直接判失败**。

### 5.2 独立集成测试用例矩阵（M1–M10 全自动门禁）

| 用例编号 | 覆盖场景 | 核心硬断言（自动校验） |
| :--- | :--- | :--- |
| **M1** | **端到端语音点歌 + 256 ms 预缓冲 + 短路收口** | ASR“放周杰伦的稻香” → 0 ms 播“稍等”并完整 `Drain` → `tts_connect_thread` 安全退出且 **`turns_cancelled == 0`** → 过滤 30 s 试听与 DJ 选中正版 → 回 `IDLE` 获 `lease_gen` → 首批连续推满 `12,288 B`（3 块预缓冲），稳态峰值 `TotalBufferedPlayChunks <= 12`，无削波溢出 |
| **M2** | **Pull 流抗脏数据与 O(1) ID3v2** | ① 2 跳 302 + `chunked` + 512 KB ID3v2 封面正常解出完整 PCM；② 3 MB 非 MP3 垃圾流在读满 `2 MB` 时触发首帧硬熔断；③ HTTP 200 HTML 报错页安全判失败，进程零崩溃、零内存飙升 |
| **M3** | **自动切歌 + 曲终关管 + 三连败熔断** | ① 曲目 1 自然 EOF 且缓冲归零后触发 `kMusicTrackEnded`，FSM 调 `Interrupt` 干净关闭 `aplay` 并授新 `lease_gen` 切入 `getSimilarSongs2` 曲目 2，全程 **`music_drain_calls == 0`**；② 队列全部播完后 `aplay` 被干净关闭；③ 注入连续 3 首 HTTP 500 后熔断清空队列 |
| **M4** | **唤醒打断 + `timeOffset` 续播与降级兜底** | ① 播放至约 5 s 注入 `kKwsWake` → `< 20 ms` 吊销 `generation` 并关闭上游 socket → 完成有效查天气对话（`had_valid_dialogue_in_wake_ == true`）后 `idle_timeout` 或 `local_exit` 回 `IDLE` → 断言收到 `timeOffset=4..6` 稳定续播；② 注入 `timeOffset>0` 返回 500 时，验证自动降级为 `offset=0` 重试成功且不计入 3 连败 |
| **M5** | **防幽灵复播与实体键矩阵** | ① 误唤醒未说话（`idle_timeout`）及 **误唤醒后 `asr_empty` / `local_noise` 再超时**（`had_valid_dialogue_in_wake_ == false`）均**不续播**；② `kIdle` 放歌中触发 `kStopKey` 立刻止声清队列；③ `kNativeWake` 2 秒后触发 `native_unblocked` **绝不幽灵复播**；④ `kClientDisconnect` 立刻关闭上游流 |
| **M6** | **多 Tool 混调保护** | 同轮 LLM 返回 `get_weather` + `music_play` → 断言 Round 1 正常完整播报天气 TTS（**不吞回答**），`SPEAKING -> LISTENING` 零特判走完，最终回 `IDLE` 时 `pending_play_` 自动起播，同代次零混音 |
| **M7** | **`LocalIntent` 防劫持与调音量秒回** | ① `kPlaying` + `turn_in_wake == 1`：“下一首/暂停播放/停止播放”走 0 ms 本地拦截（LLM 调用 = 0）；② `music_active` 时喊“大声点/小声点”调完音量直接回 `IDLE` 续播（不干等 8 秒）；③ `kPaused` 下说“继续 / 换一个”及 `turn_in_wake == 2` 说“继续”穿透给 LLM，**不劫持主线** |
| **M8** | **主线隔离、默认关闭与配置保活** | ① `HttpsStreamClient` 主线 4 槽连接池在音乐狂拉流前后零驱逐；② `[music] enabled = false` 零音乐线程、零音乐 Tool；③ `AdminHttpServer` POST 修改 `system_prompt` 后原子写盘，`[music]` 全部字段保留且 `password` 脱敏保活 |
| **M9** | **高频并发冲击 + 混音审计 + 快速退出（ASan）** | 2 秒内随机注入 50 次 `Play / Next / kKwsWake / kStopKey / kNativeWake` 并发冲击后立即 `CascadeApp::Stop()`：要求 **0 死锁、0 泄漏、0 UAF、0 同代次跨源混音**，`FsmActorThread` 单事件 `< 1 ms`，且 **`Stop()` 耗时 `< 500 ms`** |
| **M10**（可选） | **云端只读冒烟（`--live-config`）** | 读取真实 `cascade.ini` 连云端 `lxserver` 跑 `search3`，并对命中在线歌分别实测 **`offset=0` 与 `offset=30`** 拉取前 5 秒本地解码验证 `RMS > 0`，提前摸清真实 `timeOffset` 语义 |

---

## 6. 精确代码改造清单与真机验收门禁

### 6.1 代码改造清单（LX06 端 0 改动）

| 文件路径 | 动作 | 核心改造内容 | 预估增量 |
| :--- | :--- | :--- | :--- |
| `xiaoai-plus/third_party/dr_mp3.h` | 新增 | 引入公有领域单头文件 MP3 解码器 | 第三方单头文件 |
| `xiaoai-plus/src/bridge/ax5_bridge_server.{hpp,cpp}` | 修改 | 新增只读 `TotalBufferedPlayChunks()`（`play_queue_ + inflight_chunks_`） | ~10 行 |
| `xiaoai-plus/src/cascade/https_stream_client.{hpp,cpp}` | 修改 | 主线代码零改动，仅暴露只读 `SSL_CTX* SharedSslCtx() const` | ~10 行 |
| `xiaoai-plus/src/cascade/music_http_stream.{hpp,cpp}` | 新增 | 独立 Pull 式 HTTP/HTTPS 流（共享 `SSL_CTX*` + DNS 10 min 缓存、`SO_RCVBUF=128KB`、3 跳 302、chunked 解码、`CancelToken` 即刻关闭） | ~130 行 |
| `xiaoai-plus/src/cascade/subsonic_client.{hpp,cpp}` | 新增 | OpenSSL MD5+Salt 鉴权、短连接 `search3`/`getPlaylists`/`getPlaylist`/`getSimilarSongs2` 与候选过滤 | ~190 行 |
| `xiaoai-plus/src/cascade/music_player.{hpp,cpp}` | 新增 | `MusicPlayerThread`、命令邮箱、`drmp3_init` Pull 回调 + 2 MB 熔断 + 10 行 Biquad 低通 + `LinearResamplerTo24k` + 独立增益、3 块（256 ms）首播预缓冲、`< 12` 块背压、曲终投递 `kMusicTrackEnded`、`timeOffset` 降级重试与 3 连败熔断 | ~280 行 |
| `xiaoai-plus/src/cascade/local_intent.{hpp,cpp}` | 修改 | `music_active`（不含 `kPaused`）+ `turn_in_wake == 1` 守卫下的 5 个 0 ms 播控意图 | ~45 行 |
| `xiaoai-plus/src/cascade/llm_provider.hpp`<br>`xiaoai-plus/src/cascade/llm_openai_sse.{hpp,cpp}` | 修改 | 注册 `music_play` / `music_control`、删冗余 `system_prompt`、4 条内联轻护栏、纯点歌短路与混调保护 | ~100 行 |
| `xiaoai-plus/src/cascade/cascade_app.{hpp,cpp}`<br>`xiaoai-plus/src/cascade/cascade_config.{hpp,cpp}`<br>`xiaoai-plus/src/cascade/admin_http_server.{hpp,cpp}`<br>`xiaoai-plus/src/cascade_main.cpp` | 修改 | `kStopKey` 在 `kIdle` 停歌、`kMusicTrackEnded` 关管换代、`had_valid_dialogue_in_wake_`、`EnterIdleLocked` 唯一 `OnIdleLease`、`music_active` 调音量秒回 `IDLE`、`tts_->Abort()` 安全收口、`[music]` 配置与原子写回保活 | ~130 行 |
| `xiaoai-plus/tests/music_integration_tests.cpp`<br>`scripts/run_music_integration.sh`<br>`xiaoai-plus/CMakeLists.txt` | 新增/修改 | 独立集成测试靶标（内建 `MockSubsonicServer` + MP3 夹具 + `TimingFakeBridge` 含同代次混音与 `Drain` 审计 + M1–M10 全场景门禁） | ~480 行 |

### 6.2 三阶段上线门禁

1. **Phase 0（30 秒真机音质确认）**：通过 SSH 管道向 LX06 `aplay` 试听同一首歌的 24 kHz 与 44.1 kHz 15 秒片段（确认背景音乐预期；若后续需要 48 kHz 高频空气感，仅需给 `0xA55A` 加约 30 行采样率切换，上层业务零改动）。
2. **Phase 1（独立集成测试 + 既有零回归门禁）**：
   * `bash scripts/run_music_integration.sh` 全量通过 **M1–M9**（含 ASan 无泄漏、0 同代次混音、`Stop() < 500 ms`），可选 `--live-config` 跑通 **M10**（含 `offset=0` 与 `offset=30` 实测）；
   * `xiaoai-plus/toolchain/offline-tests.sh` 与 `bash scripts/run_cascade_e2e.sh --diff` 验证既有对话/天气/搜索零退化，并实测确定是否增加 0 ms 按需门控。
3. **Phase 2（AX5 单端部署与 30 分钟声学稳态验收）**：
   * 仅交叉编译部署 AX5（LX06 不动）；
   * **30 分钟连续播歌压测**：确认 LX06 `dropped_up_frames == 0`、`VmRSS <= 4 MB`、播歌期 0 误唤醒、曲间与停歌后 `aplay` 干净关闭无 underrun、停歌后首轮纯对话远场唤醒率与识别率零退化；AX5 净可用内存 `>= 35 MB`、`/data >= 10 MB` 且零写入；Web 控制台保存人设不丢失 `[music]` 配置。
