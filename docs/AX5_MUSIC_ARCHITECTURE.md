# LX06 + Redmi AX5 音乐能力技术方案（直连 `lxserver` Subsonic + AX5 局域网流式代理）

本方案面向 `gofreehj/lx06-xiaomi-doubao` 的主力级联架构（`xiaoai_cascade_server` + `lx06_audio_bridge`），通过 **AX5 直连云端 `lxserver` Subsonic API + AX5 单连接局域网流式代理 + LX06 本机 `ubus` 复用原厂 `mediaplayer`** 实现全网搜歌、歌单/相似歌自动连播与原位续播，全程不经过小米云端 MIoT、不依赖第三方中转插件。

## 1. 设计目标与工程红线

### 1.1 核心目标

* **消除小爱抢话与云端延迟**：全程由“豆包豆包”接管点歌与播控，绕过小米云端 MIoT 与小爱云端轮询，起播控制面经局域网 `0xA55A` 下发（RTT 约 4 ms）。

* **复用 `lxserver` 现有搜歌与转码能力**：通过标准 Subsonic / OpenSubsonic 协议复用 `lxserver` 的本地曲库、五平台（`wy,tx,kw,kg,mg`）在线搜索、读穿缓存、FFmpeg `mp3` 转码与 `timeOffset` 定位能力。

* **零侵入兼容双唤醒**：不改动 LX06 只读系统分区与原厂服务，完整保留“小爱同学”双唤醒、`ch7` 硬件回采 AEC 与实体停播按键。

### 1.2 硬性资源与并发红线（继承现有基线）

* **LX06 音箱端**：不新起常驻解码进程（如独立 `miplayer`），直接复用已常驻的原厂 `mediaplayer`；维持 `lx06_audio_bridge` 静态二进制不超过 `2.5 MB`、运行 `VmRSS ≤ 6 MB`、`/data` 剩余空间至少 `6.0 MB`。

* **Redmi AX5 路由器端**：零新增第三方依赖（复用 `OpenSSL`、`nlohmann_json`、`spdlog`、`HttpsStreamClient`）；流式音频代理严格**零落盘**（禁止写 `/data` 或 `/tmp` 大文件），运行期净可用内存维持在 `35 MB` 以上，`/data` 安全余量保持至少 `10 MB`。

* **线程边界**：`Ax5BridgeServer::ClientReadLoop` 与 `CascadeApp::FsmActorThread` 严禁执行任何网络 I/O 或同步阻塞调用；音乐流代理独立于单线程阻塞式的 `AdminHttpServer`，避免长连接音频流卡死 Web 控制台。

## 2. 总体架构与线程模型

```
┌───────────────────────────────────────────────────┐        LAN 0xA55A (~4ms)        ┌────────────────────────────────────────────────────────────┐
│           LX06 音箱端 (192.168.31.85)              │ ◄──────────────────────────────► │            Redmi AX5 端 (192.168.31.1)                     │
├───────────────────────────────────────────────────┤                                  ├────────────────────────────────────────────────────────────┤
│ 1. lx06_audio_bridge (VmRSS ~2.2 MB, 一次升级终身冻结)│                                  │ 1. xiaoai_cascade_server (既有 4 核心线程 + 2 轻量线程)       │
│    - 既有: 6麦波束 + ch7 SubbandAec + aplay 24kHz  │                                  │    - LocalIntentRouter: 0ms 拦截 切歌/暂停/继续/停止/设音量   │
│    - 新增 UbusWorkerThread (通用白名单 RPC 底座):   │                                  │    - OpenAiSseLlm: 暴露 music_play / music_control 工具       │
│      · kUbusCallReq(0x26) -> /bin/ubus call ...    │                                  │    - SubsonicClient: MD5+Salt 鉴权调 lxserver /rest/*.view    │
│      · kUbusCallResp(0x27) <- stdout JSON (<=4KB)  │                                  │    - MusicManager + UbusRpc (驱动音乐, 预留红外/闹钟/米家)   │
│                                                   │                                  │ 2. MusicStreamProxy (独立监听 192.168.31.1:8089, 16KB缓冲)   │
│ 2. 原厂常驻 mediaplayer (零新增内存占用)            │ ─── HTTP GET /s/<token> ───────► │    - 仅放行 allowed_client_ip + 曲目期有效 token            │
│    - 走原厂功放声路，天然进入 ch7 硬件回采 AEC       │ ◄── 192kbps MP3 透传流 ───────── │    - 曲目级抢占 (新token踢旧流), 零落盘, 跟踪 302 重定向     │
│    - 与原厂“小爱同学”共享音频焦点，天然互斥          │                                  │    - 统一用全局 SSL_CTX 走 HTTPS 连云端，隔离 LX06 TLS 兼容坑 │
└───────────────────────────────────────────────────┘                                  └────────────────────────────┬───────────────────────────────┘
                                                                                                                    │ HTTPS (TLS 1.2+, Keep-Alive)
                                                                                                                    ▼
                                                                                       ┌────────────────────────────────────────────────────────────┐
                                                                                       │           云端 lxserver (Subsonic / OpenSubsonic)           │
                                                                                       │  - search3.view (SUBSONIC_ONLINE_SEARCH_MODE=fallback)     │
                                                                                       │  - getPlaylists / getPlaylist / getSimilarSongs2 / Random  │
                                                                                       │  - stream.view (format=mp3, maxBitRate=192, timeOffset=N)  │
                                                                                       └────────────────────────────────────────────────────────────┘

```

### 新增线程与并发控制

1. **`MusicStreamProxy` 线程（1 条监听 + 至多 1 条活跃透传工作线程）**：与单线程 `AdminHttpServer` 物理隔离。采用**曲目级（新 `stream_token`）抢占而非 TCP 连接级抢占**：仅当切换新曲目生成新 `token` 或主动调用 `AbortStream()` 时，才**同时对上游 `fd` 与下游 `lx06_fd` 调用 `::shutdown(fd, SHUT_RDWR)`** 毫秒级唤醒阻塞读写；对于同一 `token` 的尾部 `Range` 探测连接，读完请求头直接回 `416` 关闭探测连接，绝不误杀正在拉取的主上游流，保证同一时刻 AX5 最多只维护 1 条 16 KB 缓冲的音频转发流。

2. **`MusicMonitorThread`（1 条低频调度线程）**：**严格仅在 `MusicManager == kPlaying` 态等待与轮询**（在 `IDLE` 或语音挂起态立即停止发包，0% CPU）。临近当前曲目预计结束时间前 5 秒，通过 `Ax5BridgeServer::CallUbusSync("mediaplayer", "player_get_play_status", "{}")` 核验 LX06 本机 `mediaplayer` 实际状态，确认曲终后驱动自动切歌。

## 3. 核心模块与协议设计

### 3.1 `0xA55A` 桥接协议扩展：通用受控 `ubus` RPC 底座（`xiaoai-plus/src/bridge/protocol.hpp`）

基于第一性原理，**不在 LX06 端硬编码音乐业务帧或手写嵌套 JSON 解析器**，而是将 LX06 抽象为纯粹、一劳永逸的“硬件音频 + 白名单 `ubus` RPC 底座”。仅追加 **2 个通用控制帧**（走 `tx_ctrl_queue_`，不占用 24 kHz TTS 信用窗口）：

| `type` | 帧名 | 方向 | Payload 格式与语义 |
| ----- | ----- | ----- | ----- |
| `0x26` | `kUbusCallReq` | AX5 → LX06 | `{ uint8_t flags; uint8_t timeout_sec; uint16_t obj_len; uint16_t method_len; uint16_t args_len; char data[]; }`（`flags & 0x01`: `want_resp`；`flags == 0` 为纯异步 `fire_and_forget`，AX5 零阻塞直发） |
| `0x27` | `kUbusCallResp` | LX06 → AX5 | `{ int16_t rc; uint16_t out_len; char stdout_json[]; }`（仅当 `want_resp=1` 时回传，复用 `hdr.seq` 匹配请求，`stdout_json` 上限截断 `4096 B`） |

**LX06 端安全护栏与“一次升级、终身零改动”约束（`device_control.{hpp,cpp}` & `lx06_bridge_main.cpp`）**：

* **严格对象白名单**：LX06 本机仅放行 `mediaplayer`、`ir_agent`、`alarm`、`mibrain`、`mibt`、`linein`、`nightmode`、`sound_effect`、`qplayer`、`led`；**硬编码拦截** `system`（防误 `reboot`/`sysupgrade`）、`service`、`miio`（防改网/解绑）。
* **零 Shell 注入**：校验 `object`/`method` 仅含 `[a-zA-Z0-9_]` 且 `args_len <= 2048`，直接通过 `posix_spawn("/bin/ubus", {"ubus", "-t", timeout, "call", object, method, json_args})` + `pipe` 捕获输出 + `waitpid` 超时 `SIGKILL`，**绝不经过 `/bin/sh -c`**。
* **独立轻量 `UbusWorkerThread`**：在 LX06 单独由 1 条轻量工作线程消费 `kUbusCallReq`（单次 `ubus` 仅 `5~15 ms`），与可能合法阻塞 8～30 秒的 `ControlLoop`（`kAudioDrain` / `kSayRepeat`）物理隔离，彻底消除队列互相饥饿。
* **JSON 解析全收拢至 AX5**：LX06 零 JSON 解析逻辑；AX5 侧用 `nlohmann::json` 解析 `mediaplayer.player_get_play_status` 的嵌套 `info` 字符串（**实测 LX06 `1.94.13`：`status=1` 播放中、`status=3` 自然结束、`status=0` 停止、`status=2` 原厂暂停；`player_play_url` 模式下无 `play_song_detail`**）。
* **断链保底**：LX06 断链清理时仍主动调用一次本地 `PauseMphelperBounded()`，防止 AX5 异常掉线后音乐滞留。

**基于该通用底座直接解锁的 LX06 全量硬件能力矩阵（后续迭代 LX06 永远 0 改动）**：

| 阶段 | `ubus` 对象 | 核心方法（真机 `1.94.13` 已核验） | 业务能力 |
| ----- | ----- | ----- | ----- |
| **一期（本文落地）** | `mediaplayer` | `player_play_url` / `player_play_operation` / `player_get_play_status` / `player_set_volume` / `player_set_shutdown_timer` | 局域网代理流点歌、暂停/停止、状态轮询、**精确百分比设音量（0~100）**、**睡前定时停播** |
| **二期扩展（纯改 AX5）** | `ir_agent` | `learn` / `learn_stop` / `read` / `play` / `play_batch` | **LX06 Pro 万能红外遥控**（纯本地语音控传统空调/电视/风扇，断外网可用） |
| **二期扩展（纯改 AX5）** | `alarm` | `alarm_create` / `alarm_query` / `alarm_delete` / `micmute` / `chime_hourly_set` | 原厂守护级持久化闹钟、倒计时提醒、定时闭麦、整点报时 |
| **二期扩展（纯改 AX5）** | `mibrain` | `ai_service {"nlp_text":"...","nlp_execute":1,"tts_play":0}` | **静默借道小爱控全屋米家设备**（小爱后台执行不插嘴，由豆包回复） |
| **三期扩展（纯改 AX5）** | `mibt` / `linein` / `nightmode` / `sound_effect` / `qplayer` | 蓝牙连接/唤醒电视、AUX 输入切换、夜间勿扰、EQ 音效、不中断音乐的 `.opus` 提示音 | 全完整音箱硬件管控 |

### 3.2 `SubsonicClient` 设计（`xiaoai-plus/src/cascade/subsonic_client.{hpp,cpp}`）

* **鉴权实现**：利用已静态链接的 `OpenSSL`（`openssl/md5.h` 或 `EVP_Digest`），每次请求生成 8 字节随机十六进制 `salt`，计算 `t = md5(password + salt)`；所有请求携带标准参数 `u=<user>&t=<token>&s=<salt>&v=1.16.1&c=xiaoai_cascade&f=json`。

* **网络复用**：全部元数据请求复用进程唯一 `HttpsStreamClient::Get(...)`，绑定当前轮次 `TurnCancelToken`，打断时 10 ms 内关闭 socket。

* **核心数据接口与清洗策略**：

| 方法 | Subsonic 端点 | 关键参数与策略 | 
| ----- | ----- | ----- | 
| `SearchSongs(query, limit)` | `/rest/search3.view` | `songCount=8&artistCount=3&albumCount=0`。候选打分过滤：剔除 `duration > 0 && duration < 45` 的 30 秒试听片段；除非 query 明确包含，降权标题含 `伴奏 / DJ / 翻唱 / Live / Remix` 的条目 | 
| `FetchPlaylists()` | `/rest/getPlaylists.view` | **按需拉取+15 分钟缓存**（仅保留 `{id, name, songCount}`，总占用小于 4 KB）；**不常驻注入普通闲聊 System Prompt**（避免每轮白烧 Token 与抬高 TTFT），仅在 `music_play(mode="playlist")` 内部模糊匹配歌单时按需读取 | 
| `GetPlaylistTracks(id)` | `/rest/getPlaylist.view` | 拉取目标歌单曲目列表，单次上限截断为前 100 首（控制 AX5 内存） | 
| `GetSimilarTracks(song_id)` | `/rest/getSimilarSongs2.view` | 单曲起播后**后台异步**拉取 15 首同歌手/相似歌填入续播队列；若返回空则自动回退 `getRandomSongs.view?size=15` | 
| `BuildUpstreamStreamUrl(id, offset_sec)` | `/rest/stream.view` | 临播前实时生成：`id=<id>&format=mp3&maxBitRate=<cfg.max_bitrate>`，当 `offset_sec > 0` 时附加 `&timeOffset=<offset_sec>` | 

### 3.3 `MusicStreamProxy` 设计（`xiaoai-plus/src/cascade/music_stream_proxy.{hpp,cpp}`）

独立轻量 HTTP/1.1 透传服务，专门解决 LX06 老内核 TLS/302 兼容性与凭据安全问题：

1. **网络与安全边界**：

   * 仅绑定配置项 `music.proxy_listen_addr`（默认 `192.168.31.1`，端口默认 `8089`）；

   * `accept()` 后校验对端 IP 必须等于 `bridge.allowed_client_ip`（LX06 IP）；

   * 仅响应 `GET /s/<stream_token>` 与 `HEAD /s/<stream_token>`，其中 `stream_token` 为 `MusicManager` 每次起播生成的 16 字节随机令牌，映射到 `{song_id, time_offset_sec}`，**LX06 永远接触不到 `lxserver` 账号密码或公网域名**。
   * **Token 生命周期（实测必改）**：LX06 原厂 `mediaplayer`（`UA=xiaoai`）每次起播同一 URL 会连续发起 2～3 次 `GET` 请求（含 `Range: bytes=0-` 与文件末尾 `Range` 标签探测）。因此 `stream_token` **不能设为一次消费即失效**，而应绑定当前活跃曲目生命周期，直到切歌生成新 `token` 或停止播放时才作废。

2. **上游流拉取、302 跟踪与 `Range` 探测隔离**：

   * 在 `HttpsStreamClient` 中新增 `GetBinaryStreamFollowRedirect(url, headers, max_redirects=3, connect_timeout_ms=8000, io_timeout_ms=30000, cancel, on_headers, on_chunk)`：**拆分建连超时（8s）与单次流式读写空闲超时（30s，无整首总时长上限）**，适应 LX06 按 `192 kbps` 慢速消费导致的 TCP 背压停顿；流式收发期间**严禁持有连接池锁**，且长音频流结束后或被抢占 `shutdown` 时**不归还通用连接池**；

   * 自动处理 `lxserver` 返回的 `301/302/303/307/308` 重定向（例如直链降级到第三方音乐 CDN）；重定向至非同源 Host 时自动剥离原始鉴权头；若上游返回 `Transfer-Encoding: chunked`，由代理侧解码后向 LX06 输出连续原始 MP3 字节流；

   * **探测 `Range` 保护**：若 LX06 发出 `Range` 起始字节 `> 0` 的尾部探测请求，而上游为无 `Content-Length` 的实时转码流，**直接由代理返回 `416 Range Not Satisfiable`**，严禁为探测请求重复拉起 `lxserver` FFmpeg 转码槽；仅当上游明确支持分片且带 `Content-Length` 时才透传 `206 Partial Content`；

   * 采用固定 `16 KB` 栈/预分配缓冲区边收边发（`SO_NOSIGPIPE` / `MSG_NOSIGNAL`），严禁整首缓冲到内存或落盘。

3. **单流抢占与断流感知**：

   * 新曲目（新 `stream_token`）起播或停止时，先对旧流的 `TurnCancelToken` 调用 `Cancel()` **并同步 `shutdown` 下游 `lx06_fd`**（防止代理线程死卡在下游阻塞 `send()` 上，同时立刻释放 `lxserver` 的 `subsonic.transcode.maxConcurrent` 并发转码槽），再下发新的 `kUbusCallReq (player_play_url)`；同一 `token` 的后续 `Range: bytes=0-` 请求仅平滑替换同 `token` 旧连接，尾部 `Range` 探测直接 `416` 短路；

   * 透传线程记录已成功向 LX06 发送的字节数 `bytes_sent` 与上游 HTTP 状态码，供 `MusicManager` 识别“秒断/空流/404”故障。

## 4. 状态机协同与交互时序设计

### 4.1 意图分层：高频 0 ms 本地拦截 + 复杂点歌走 LLM

**1. `local_intent.{hpp,cpp}` 扩展（不烧 LLM Token，响应低于 10 ms）**
在 `ClassifyLocalIntent(asr_text, bool music_active)` 中传入音乐活跃标志，仅在 `music_active == true`（播放中或语音挂起态）且为短句（不超过 24 字节）时触发以下 5 类音乐快捷意图，避免普通闲聊误拦截：

| 意图枚举 | 触发词示例 | 执行动作 | 结束状态 | 
| ----- | ----- | ----- | ----- | 
| `kMusicNext` | 下一首、切歌、换一首、跳过这首 | `MusicManager::Next()` | `kTurnToIdle` | 
| `kMusicPrev` | 上一首、上一曲、回到上一首 | `MusicManager::Previous()` | `kTurnToIdle` | 
| `kMusicPause` | 暂停播放、暂停音乐、先暂停 | `MusicManager::Pause(/*user_explicit=*/true)` | `kTurnToIdle` | 
| `kMusicResume` | 继续播放、恢复播放、继续放歌、接着放 | `MusicManager::Resume()` | `kTurnToIdle` | 
| `kMusicStop` | 停止播放、别放了、关掉音乐、不听了 | `MusicManager::Stop()` + 播退出音 | `kTurnToIdle` | 

> 注：原有 `停止 / 关闭` 需调整判定顺序——若当前 `MusicManager::IsActive()` 为真，“停止播放/别放了/关掉音乐”走 `kMusicStop`；单独说“再见/拜拜/退下/没事了”仍走 `kExit`（只退对话不清空音乐队列）。

**2. `OpenAiSseLlm` Tool Schema（精简为 2 个工具，压低首字延迟）**

* `music_play`：

  * 参数：`mode`（`song` | `playlist` | `artist` | `random`）、`query`（归一化后的关键词，如 `"周杰伦 稻香"` 或本地歌单精确名）。

  * System Prompt 约束：仅当用户明确要求听歌、点歌、放音乐时调用；聊歌手/歌词背景知识时禁止调用；**不在每轮普通对话中常驻注入全量歌单**，由 `music_play(mode="playlist")` 在工具执行内部按需调 `FetchPlaylists()` 做模糊匹配。

  * 触发 `on_tool_start("music_play")` 时立即 0 ms 播放内存预热的“稍等”提示音（`tool_wait_pcm_`），遮盖在线搜源的 1.5～5 秒等待（需在 `OpenAiSseLlm` 中将 `music_play` 加入 `on_tool_start` 触发列表）。

* `music_control`：

  * 参数：`action`（`pause` | `resume` | `next` | `prev` | `stop` | `status` | `set_volume` | `sleep_timer`）、可选整数 `value`（音量 `0~100` 或定时关播分钟数），利用通用 `kUbusCallReq` 一步打通自然语言播控、精确设音量与睡前定时停播。

### 4.2 点歌防撞车收口（Short-Circuit 机制）

在 `LlmResult` 新增字段：`bool skip_tts{false};` 与 `bool exit_to_idle{false};`。

* 当 `music_play` 成功锁定曲目：

  1. 先**不立即**推给 LX06，而是在 `OpenAiSseLlm` 返回前记下待执行动作并设 `skip_tts = true; exit_to_idle = true;`（跳过 Round 1 LLM 生成，直接把“已开始播放《歌名》- 歌手”写入 6 轮对话历史供追问）；

  2. 回到 `CascadeApp::ExecuteTurnJob` 后：先取消并 `ensure_tts_ready()` 安全 `join` 并发预连的 `tts_connect_thread`（防止局部变量悬空引用崩溃） → 若本轮播了“稍等”过渡音（检查 **`tool_cue_played.load()`**，而非仅统计 TTS 的 `pushed_pcm_bytes`），先执行 **`join_tool_drain()`** 排空这 0.5 秒提示音避免与音乐撞车 → 直接 `PostEvent(kTurnToIdle)` 交由 **`FsmActorThread` 单一状态真源**在校验 `ev.turn_id == cur_turn && !bridge_->NativeBlocked()` 后调用 `MusicManager::CommitPendingPlay()` 异步下发 `kUbusCallReq (player_play_url)` 并熄灯退回待机态（同时在 `EnterYieldedLocked` / `kStopKey` 中强制清除待播挂起项，彻底杜绝跨线程起播穿透“小爱同学”让位或停播键），**绝不进入 `EnterListeningLocked` 触发 `mphelper pause` 或开麦录进歌声**。

* 若 `music_play` 未找到歌曲或云端超时：不短路，正常进入 Round 1 LLM + TTS，由豆包口语告知原因并保留追问窗让用户换一首。

### 4.3 单向解耦的唤醒打断、墙钟 `timeOffset` 续播与保守恢复原则

为保证 `CascadeApp` 原有 4 态机（`IDLE` 保持无副作用终态）不被音乐逻辑污染，`CascadeApp` 仅向 `MusicManager` 发送 3 个单向事件通知，所有挂起与恢复决策完全内聚在 `MusicManager`：

| 阶段 | 状态与动作 | 
| ----- | ----- | 
| **1. `OnVoiceStart()`（放歌中喊“豆包豆包”）** | `EnterListeningLocked` 立即发 `SendMphelperPause()`（20 ms 级静音，不干扰提问收音）；`MusicManager` 若当前处于 `kPlaying`，将其切为 `kSuspendedByVoice`，**完全由 AX5 墙钟**计算累计已播秒数 `elapsed_sec = base_offset_sec + (now - started_at)`（实测 `player_play_url` 下 LX06 不返回 `position`），并置位 `resume_after_session = true` | 
| **2. `OnVoiceMusicTouched()`（本轮触发音乐操作）** | 若本轮触发了 `music_play`、`kMusicStop`、`kMusicPause`、`kMusicNext/Prev`，立刻清零 `resume_after_session = false` | 
| **3. `OnVoiceEnd(reason)`（对话结束退回 `IDLE`）** | **保守恢复原则（宁可少续播一次，绝不幽灵误播）**：仅当 `reason` 为正常对话收口（闲聊/查天气等完成且未触碰音乐）且 `resume_after_session == true` 时，才触发异步 `timeOffset` 重拉流续播；**凡 `idle_timeout`（误唤醒超时）、`kws_exit`、`kNativeWake`、`kStopKey`、`kClientDisconnect` 一律清零 `resume_after_session = false`** | 
| **4. 喊“小爱同学”让位** | `EnterYieldedLocked` 仅通知 `MusicManager` 置为 `kPaused` 并清零 `resume_after_session`，把控制权干净交给原厂小爱，不强行抢播 | 

### 4.4 自动续播与故障熔断（`MusicManager`）

1. **低频校验触发**：起播时记录 `track.duration_sec`（来自 Subsonic 元数据，若未知则兜底按 210 秒）与 `started_at`。`MusicMonitorThread` 在以下两个节点经 `0xA55A` 调 `CallUbusSync("mediaplayer", "player_get_play_status", "{}")`：

   * **起播确认点（起播后第 4 秒）**：检查代理是否已发出数据且 LX06 状态为 `playing` (`state == 1`)；若上游返回非 200/206 或 LX06 仍为非播放态，判定本首起播失败。

   * **曲终轮询窗（距预计结束前 5 秒起，每 2 秒查一次）**：收到 **`state == 0`（含原厂 `status=0` 停止与 `status=3` 自然结束）**，或代理侧已完整发完 `Content-Length` 且设备空闲，则判定自然播完，推进队列下一首。

2. **三连败熔断**：维护 `consecutive_failures`。单曲失败自动跳过播下一首并自增计数；任一曲目稳定播放超过 10 秒即清零计数；**连续失败达到 3 次立刻清空队列、停止轮询并进入 `kStopped`**，防止云端故障或断网时产生切歌风暴。

## 5. 配置项与可观测性设计

### 5.1 `cascade.ini` 新增 `[music]` 配置节（`0600` 权限，密码纳入 `MaskSecret` 脱敏）

```
# --- 可选：音乐能力（直连 lxserver Subsonic + AX5 局域网流式代理） ---
[music]
enabled = false
provider = subsonic
base_url = https://music.example.com
subsonic_path = /rest
username = your_user
password = your_password
# 音频格式与码率限制（规避 LX06 不支持 FLAC 与小水管缓冲卡顿）
stream_format = mp3
max_bitrate = 192
# AX5 局域网流式代理配置（严禁绑定 0.0.0.0，仅放行 bridge.allowed_client_ip）
proxy_listen_addr = 192.168.31.1
proxy_listen_port = 8089
# 唤醒对话结束后是否自动通过 timeOffset 重拉流恢复之前被打断的音乐
resume_after_chat = true
# 元数据请求与建连超时（含在线多源搜索耗时；音频流单次读写空闲超时固定 30s）
request_timeout_ms = 8000

```

**`lxserver` 云端推荐配套环境变量**：

* `SUBSONIC_ONLINE_SEARCH=true`

* `SUBSONIC_ONLINE_SEARCH_MODE=fallback`（本地/缓存秒中，未命中再回退五平台在线搜源）

* `SUBSONIC_TRANSCODE_MAX_CONCURRENT=4`（避免快速切歌占满默认 2 个转码槽）

* `LX_READ_THROUGH_CACHE=true`（常听歌曲自动缓存，越听越快）

### 5.2 日志脱敏、配置写回保活与控制台集成

* **严禁明文打密**：`SubsonicClient` 与 `MusicStreamProxy` 日志中仅记录脱敏路径（隐藏 `t=`、`s=`、`p=` 参数）。

* **配置原子写回闭环（一期必做，防止破坏现有控制台）**：现有 `AdminHttpServer` 在保存任意配置（如切换人设 `system_prompt`）时会调用 `SaveCascadeConfigAtomic` 全量重写 `cascade.ini`。因此一期**必须同步在 `SaveCascadeConfigAtomic` 与 `AdminHttpServer`（`HandleGetConfig` / `HandlePostConfig`）中完整支持 `[music]` 序列化及 `password` 脱敏保活**，严防 Web 控制台保存时冲掉 `[music]` 配置。

* **`TurnTrace` 埋点**：复用 `trace.tool_name = "music_play"` 与 `trace.tool_ms`，方便在现有局域网 Web 管理台（`admin_http_server`）直接观测每次搜歌耗时。

* **管理台播控卡片（二期可选）**：在 `/api/status` 返回 `music: { state, title, artist, queue_len }`，在 `/api/action` 支持 `music_pause / music_resume / music_next / music_stop`，手机浏览器顺带获得极简播控卡片。

## 6. 精确代码改造清单

| 模块 / 文件路径 | 动作 | 核心改造内容 | 预估增量 | 
| ----- | ----- | ----- | ----- | 
| `xiaoai-plus/src/bridge/protocol.hpp` | 修改 | 新增通用 `kUbusCallReq(0x26)`、`kUbusCallResp(0x27)` 帧编码辅助结构 | \~35 行 | 
| `xiaoai-plus/src/device/device_control.{hpp,cpp}` | 修改 | 新增 `ExecuteUbusAllowedBounded(obj, method, args, timeout, *out)`（对象白名单 + `posix_spawn("/bin/ubus")` + `pipe` 截断读，零 JSON 解析） | \~90 行 | 
| `xiaoai-plus/src/bridge/lx06_bridge_main.cpp` | 修改 | 新增独立轻量 `UbusWorkerThread` 处理 `kUbusCallReq`（与 `ControlLoop` 的 `Drain` 解耦）及断链 `mphelper pause` 保底 | \~55 行 | 
| `xiaoai-plus/src/bridge/ax5_bridge_server.{hpp,cpp}` | 修改 | 新增纯异步无阻塞 `SendUbusCallAsync(...)` 与独立等待槽 `CallUbusSync(...)`（支持音乐及未来红外/闹钟/米家统一调用） | \~85 行 | 
| `xiaoai-plus/src/cascade/https_stream_client.{hpp,cpp}` | 修改 | 新增 `GetBinaryStreamFollowRedirect(...)`（拆分建连 8s 与读写空闲 30s 超时、3 跳重定向、chunked 解码、不归还连接池） | \~120 行 | 
| `xiaoai-plus/src/cascade/subsonic_client.{hpp,cpp}` | 新增 | OpenSSL MD5 鉴权、`search3` 过滤排序、`getPlaylists` 按需 15 分钟缓存、`getSimilarSongs2`、`stream.view` 构造 | \~280 行 | 
| `xiaoai-plus/src/cascade/music_stream_proxy.{hpp,cpp}` | 新增 | 独立 LAN Socket、LX06 IP + 曲目期 Token 校验、16 KB 固定缓冲透传、尾部 `Range` `416` 隔离、上下游双向 `shutdown` 抢占 | \~270 行 | 
| `xiaoai-plus/src/cascade/music_manager.{hpp,cpp}` | 新增 | 内存队列/历史、`MusicMonitorThread`（仅 `kPlaying` 轮询）、墙钟 `timeOffset` 保守续播、3 连败熔断 | \~320 行 | 
| `xiaoai-plus/src/cascade/local_intent.{hpp,cpp}` | 修改 | 扩展 `music_active` 守卫下的 5 个音乐快捷播控本地意图，区分“停止播放”与“退出对话” | \~50 行 | 
| `xiaoai-plus/src/cascade/llm_provider.hpp`  `xiaoai-plus/src/cascade/llm_openai_sse.{hpp,cpp}` | 修改 | 注入 `MusicManager`、注册 `music_play`/`music_control`（不常驻注入歌单）、`on_tool_start` 加入 `music_play` 播“稍等”音、成功短路 `skip_tts/exit_to_idle` | \~140 行 | 
| `xiaoai-plus/src/cascade/cascade_app.{hpp,cpp}`  `xiaoai-plus/src/cascade/cascade_config.{hpp,cpp}`  `xiaoai-plus/src/cascade/admin_http_server.{hpp,cpp}`  `xiaoai-plus/src/cascade_main.cpp` | 修改 | 装配 `[music]` 配置解析与 `SaveCascadeConfigAtomic` / `AdminHttpServer` 脱敏保活、单向事件通知 `MusicManager`、`FsmActorThread` 原子收口 `CommitPendingPlay` | \~190 行 | 
| `xiaoai-plus/tests/cascade_offline_tests.cpp` | 修改 | 补充 `[music]` 配置写回不丢项、Subsonic 鉴权/过滤、代理 302/多次 GET/抢占、队列切歌、3 连败熔断、`FsmActorThread` 原子起播离线单测 | \~230 行 | 

> 总体体积与资源预估：AX5 端静态二进制增量约 `150–250 KB`，运行期 `VmRSS` 增量小于 `2 MB`；LX06 端二进制增量小于 `20 KB`，运行期 `VmRSS` 增量 `0 MB`。

## 7. 实施路线与门禁验收标准

### Phase 0：LX06 真机前置探针（已完成真机实测 ✅）

已在 **LX06（`192.168.31.85`，固件 `1.94.13`）** 通过局域网 HTTP 真实 192 kbps MP3（含带 `Content-Length`+`Range` 与无 `Content-Length` 流式透传两种模式）完成验证，实测结果如下：

1. **`ubus player_play_url` 播放真实 MP3 通过**：两种 HTTP 模式下均返回 `{"code": 0}` 且音箱正常清晰出声；与 `aplay -D default -f S16_LE -r 24000 -c 1` 交替/后置播放返回 `aplay_rc=0`，无 ALSA 设备冲突，现有 `lx06_audio_bridge` 稳定运行。
2. **锁定 `player_get_play_status` 真实返回**：播放中 `status=1`、自然播完 `status=3`、`mphelper pause` / `stop` 后 `status=0`、原厂曲库暂停 `status=2`；`player_play_url` 模式下不返回 `play_song_detail`。
3. **锁定客户端行为与暂停语义**：`mediaplayer`（`UA=xiaoai`）起播一次会发 `2~3` 次 `GET`（含尾部 `Range` 探测）；`mphelper pause` 后无法通过 `mphelper play` 恢复，因此对话后恢复统一走 `timeOffset` 重拉流（已同步修正第 3.1 / 3.3 / 4.3 / 4.4 节）。

### Phase 1：AX5 离线核心与单测 + 零回归门禁

* 严守 `[music] enabled = false` 默认零侵入策略（关闭时不启动代理/监控线程、不注册音乐工具、不发新帧）。

* 完成 `SubsonicClient`、`MusicStreamProxy`、`MusicManager` 与 `LocalIntent` / `LLM` / `FSM` 接线。

* 在开发机使用 `XIAOAI_CASCADE_HOST_TESTS=ON` 跑通全量 `cascade_offline_tests` 与 `xiaoai-plus/toolchain/offline-tests.sh`（确保既有对话、打断、管理台功能零回归），并覆盖新增单测：Subsonic MD5 签名、30 秒试听过滤、同 `token` 多次 `GET` 与 `Range` 探测隔离、新 `token` 单流抢占、302 跳转透传、点歌成功不进 `LISTENING`、3 连败熔断、墙钟 `timeOffset` 续播。

### Phase 2：交叉编译与 LX06 + AX5 真机联合验收

| 验收场景 | 硬性通过标准 | 
| ----- | ----- | 
| **冷/热态语音点歌** | 喊“豆包豆包，放周杰伦的稻香”→ 0 ms 播“稍等”→ 播完“稍等”后无缝起播，**无小爱抢话、无豆包尾音叠播**，播歌后熄灯回 `IDLE` 不误收歌词 | 
| **自动续播与本地切歌** | 单曲自然播完后 3 秒内自动切入相似歌曲；喊“豆包豆包，下一首 / 停止播放”走 `LocalIntent` 0 ms 拦截，不消耗 LLM Token | 
| **短/长对话打断恢复** | 放歌第 40 秒唤醒查天气（耗时约 8 秒），聊完退回 `IDLE` 自动恢复；再唤醒连续闲聊 30 秒，结束时触发 `timeOffset` 从第 40 秒附近原位续播 | 
| **故障与断链对抗** | 故意断开外网或令 `lxserver` 返回 500：连败 3 首即熔断停止；直接 `kill` AX5 进程：LX06 音乐 3 秒内自动暂停，重连后无僵尸状态 | 
| **双端资源红线与上行零丢帧** | 连续播放 2 小时（期间 `ch7` 持续触发 `SubbandAec` 常驻运行）：LX06 `VmRSS ≤ 4 MB`、`/data` 余量 `≥ 6 MB`、**桥接日志 `dropped_up_frames == 0`**；AX5 净可用内存 `≥ 35 MB`、`/data` 余量 `≥ 10 MB` 且零写入，Web 控制台保存人设不丢失 `[music]` 配置 | 

---

## 8. 跳出当前方案的替代路线横向调研（第一性原理对比）

除本文主推的 **“AX5 HTTP 代理 + LX06 `ubus mediaplayer`”** 外，调研业内与嵌入式音频体系的其余 3 条常见路线如下：

| 路线 | 核心原理 | 优点 | 本质代价 / 不选或作退路的原因 |
|---|---|---|---|
| **路线 A（本文主方案）**<br>AX5 HTTP 代理 + LX06 `mediaplayer` | AX5 承接 HTTPS/302/鉴权并代理局域网 HTTP MP3，LX06 `ubus player_play_url` 复用原厂播放器 | LX06 **0 新增解码内存**；Wi-Fi 下行仅 `192 kbps`；天然与原厂小爱共享焦点 | 引入了第二套播放器与 `8089` 端口；`mediaplayer` 属黑盒（无 `position`、自然结束为 `status=3`、`mphelper pause` 不可恢复、起播会发 3 次 `GET+Range`） |
| **路线 B（终极纯 PCM 备选）**<br>AX5 端解码（`dr_mp3`）→ 复用 `0xA55A` 给 `aplay` | AX5 用单头文件 `dr_mp3`（基于 `minimp3`，零第三方构建依赖）实时解码 MP3，经已有 `pcm_resampler.hpp` 转为 `24 kHz S16_LE PCM` 喂入现有 `0xA55A` 信用流控管道 | **LX06 零代码改动**；全系统只剩唯一通道与唯一播放器（`aplay`）；AX5 毫秒级掌握精确播放进度与断点，打断直接走 `Interrupt(gen)` | AX5 增加少量单核解码 CPU；Wi-Fi 下行升至 `384 kbps`（`48 KB/s`），且需自行处理歌曲与 TTS 共享 `aplay` 队列时的队列排空与切换；**若长期使用发现原厂 `mediaplayer` 偶发卡死，可直接切换为此路线** |
| **路线 C（`XiaoMusic` 云端模式）**<br>小米云 `MiNA /remote/ubus` + 轮询对话记录 | 模仿手机 App 走 `api2.mina.mi.com` 远程调用音箱 `player_play_url`，通过轮询小米云对话历史触发点歌 | 免刷机/免 Root | 高延迟、强依赖小米账号 Cookie 与云端轮询，容易和小爱原生回复抢话；对于已 Root 且已打通 `~4 ms` 本地 `0xA55A` 的 LX06 属于舍近求远 |
| **路线 D（DLNA / UPnP 渲染器）**<br>AX5 作为控制器向 LX06 推送 DLNA 媒体 | 利用 `mediaplayer` 内置 DLNA Renderer 能力在局域网投屏播放 | 局域网标准协议，无需 `ubus` 私有方法 | 本质是“哑终端被动投屏”，缺少与“豆包豆包”本地唤醒/打断/上下文的深度状态联动，且小米不同固件对 DLNA 状态维持与关闭开关差异较大 |

> **工程决策总结**：Phase 1~2 优先按 **路线 A** 落地（已在 LX06 `1.94.13` 完成真机播放与共存验证，且以 `[music] enabled = false` 默认零侵入隔离）；若后续长期压测中遇到原厂 `mediaplayer` 黑盒状态不可控问题，可直接切换到 **路线 B（AX5 `dr_mp3` 解码复用 `0xA55A`）**，上层 `SubsonicClient`、`LocalIntent`、`OpenAiSseLlm` 与 `MusicManager` 队列逻辑 100% 复用。 
