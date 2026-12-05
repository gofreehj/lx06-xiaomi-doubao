# LX06 + Redmi AX5 纯白盒音乐能力设计方案（`dr_mp3` 解码复用 `0xA55A`）

> **定位**：面向 `gofreehj/lx06-xiaomi-doubao` 主力级联架构（`xiaoai_cascade_server` + `lx06_audio_bridge`）的极简音乐附加能力设计。坚持 **“对话是主线，音乐是附加功能”** 与 **“彻底消灭外部黑盒”** 原则：在 AX5 端用单头文件 `dr_mp3.h` 实时解码云端 `lxserver`（Subsonic API）MP3 流，直接复用已调稳的 `0xA55A` 信用流控管线送往 LX06 `aplay` 播放——**LX06 端零代码改动、零新增常驻进程、零局域网 HTTP 代理、零重型框架包装**，总代码增量控制在约 **600 行 C++**。

---

## 1. 第一性原理与设计边界

### 1.1 为什么选择纯白盒路线（彻底拿掉原厂 `mediaplayer`）

此前已在 LX06（`192.168.31.85`，固件 `1.94.13`）完成原厂 `ubus call mediaplayer player_play_url` 真机实测，暴露出 5 个黑盒顽疾：
1. `player_play_url` 模式下**不返回播放进度**（无 `play_song_detail`）；
2. `mphelper pause` 后直接变为 `status=0` 且**无法通过 `mphelper play` 恢复**，哪怕问一句“几点了”也必须重拉云端转码流；
3. 起播一次会连发 2～3 次 `GET + Range`（含尾部 `bytes=-128` 标签探测），迫使 AX5 自建 HTTP 代理与 `416` 拦截；
4. **无播完推送事件**，且 `status=3`（自然结束）与 `status=0`（停止）需靠后台线程持续轮询区分；
5. LX06 老内核 TLS/302 兼容性差，无法直连公网 HTTPS。

为了给这个黑盒擦屁股，AX5 会被迫长出约 **1,000 行**代理、轮询和墙钟猜测代码，明显违背“音乐只是附加功能”的定位。改由 **AX5 直接用 `dr_mp3` 解码走既有 `0xA55A` → `aplay`** 后，上述 5 个黑盒问题一次性全部归零：
* **进度精确**：AX5 累加送达的 PCM 样本数即可精确换算已播秒数（误差 `< 0.5 s`），彻底消除墙钟猜测。
* **0 ms 短停瞬时续播**：唤醒打断靠现有 `generation` 机制无锁挂起；15 秒内查天气/短闲聊结束后直接吐内存残余 PCM，0 ms 原位恢复。
* **零轮询自动切歌**：解码读到流 EOF 且末块 `Drain` 完毕自然切下一首，无需任何状态轮询线程。
* **唯一播放器与天然双唤醒**：全系统只剩 `aplay -D default` 一个输出端，天然经过 `ch7` 硬件回采 AEC，喊“小爱同学”时 `lx06_audio_bridge::OnLocalNativeWake()` 仍于 `<100 ms` 本地停播，零双播放器叠音。

### 1.2 工程红线与克制原则

* **LX06 音箱端（115 MB RAM，无 Swap）**：一期 **0 行代码改动**，不重新编译部署音箱二进制；运行期 `VmRSS` 增量 **`0 MB`**（维持 `~2.2 MB` 基线），`/data` 写入 **`0 B`**。
* **Redmi AX5 路由器端（190 MB RAM）**：
  * **零新增编译库依赖**：仅引入单头文件公有领域库 `dr_mp3.h`（编译增量约 `40–60 KB`），复用既有 `OpenSSL`、`nlohmann_json`、`spdlog`、`HttpsStreamClient` 与 `LinearResamplerTo24k`；
  * **零落盘、低内存**：边下边解、背压节流，运行期 `VmRSS` 增量 **`< 0.5 MB`**，播放时 CPU 占用约 **`3%–5%` 单核**（空闲 `0%`），净可用内存维持 `>= 35 MB`；
  * **默认零侵入**：`[music] enabled = false` 时不启线程、不注册音乐工具、零开销。
* **不做过早平台化抽象**：当前全系统仅 3 个工具（`weather` / `web_search` / `music`），**不引入重型 `ToolHost` / `ToolRegistry` / 6 段 `ToolHarness` / 自研 JSON Schema 引擎**，仅落 4 条必要轻护栏，并以现有 E2E 基准数据决定是否启用 ~80 行的 0 ms 按需门控。

---

## 2. 总体数据流与线程模型

```text
┌───────────────────────────────────────────────────────────┐
│                云端 lxserver (Subsonic API)                │
│  search3.view / getPlaylists / getPlaylist /              │
│  getSimilarSongs2 / stream.view (format=mp3&maxBitRate)   │
└─────────────────────────────┬─────────────────────────────┘
                              │ HTTPS (TLS 1.2+, 302跟踪, chunked解码)
                              ▼
┌───────────────────────────────────────────────────────────┐
│         Redmi AX5 (xiaoai_cascade_server, 192.168.31.1)    │
├───────────────────────────────────────────────────────────┤
│ 1. LocalIntentRouter (0ms): 仅 music_active 时拦截         │
│    下一首 / 上一首 / 暂停播放 / 继续播放 / 停止播放          │
│ 2. OpenAiSseLlm: 仅增 music_play / music_control 工具      │
│    (0ms 预热“稍等”音 + 纯点歌短路跳过 Round 1 TTS)          │
│ 3. SubsonicClient: OpenSSL MD5+Salt 鉴权 + 候选过滤排序     │
│ 4. MusicPlayerThread (仅新增 1 条线程, 空闲 0% CPU):       │
│    HTTP 流 -> dr_mp3 实时解码 -> 二阶 Biquad 低通(10.5kHz) │
│    -> LinearResamplerTo24k -> 独立 music.playback_gain     │
│    -> 背压节流(QueuedPlayChunks < 8) -> Ax5BridgeServer    │
└─────────────────────────────┬─────────────────────────────┘
                              │ 复用既有 LAN 0xA55A (24kHz S16_LE, 384 kbps)
                              │ 唤醒打断复用既有 Interrupt(generation)
                              ▼
┌───────────────────────────────────────────────────────────┐
│     LX06 音箱端 (lx06_audio_bridge, 一期 0 行代码改动)      │
│  既有 aplay -D default (24kHz) + ch7 SubbandAec + 双唤醒   │
└───────────────────────────────────────────────────────────┘
```

### 并发边界约束
* 仅新增 **1 条 `MusicPlayerThread`**（在无音乐任务或语音挂起态阻塞于条件变量，0% CPU）。
* `CascadeApp::FsmActorThread` 永远不等待 `MusicPlayerThread` 的网络 I/O 或解码锁；唤醒与打断通过 `Ax5BridgeServer` 既有的原子 `generation` 递增完成无锁抢占。

---

## 3. 核心模块详细设计（纯 AX5 端，总增量 ~600 行）

### 3.1 `SubsonicClient`（`xiaoai-plus/src/cascade/subsonic_client.{hpp,cpp}`，~220 行）

* **鉴权**：复用静态链接的 OpenSSL（`EVP_Digest` / `MD5`），每次请求生成 8 字节随机十六进制 `salt`，计算 `t = md5(password + salt)`，携带标准参数 `u=<user>&t=<token>&s=<salt>&v=1.16.1&c=xiaoai_cascade&f=json`。
* **取消**：所有元数据请求复用 `HttpsStreamClient::Get(...)` 并绑定当前轮次 `TurnCancelToken`，打断时 10 ms 内关闭 socket。
* **接口与清洗策略**：

| 方法 | Subsonic 端点 | 参数与过滤策略 |
| :--- | :--- | :--- |
| `SearchSongs(query, limit)` | `/rest/search3.view` | `songCount=8&artistCount=3&albumCount=0`。剔除 `duration > 0 && duration < 45` 的 30 秒试听片段；除非 query 明确要求，降权标题含 `伴奏 / DJ / 翻唱 / Live / Remix` 的条目 |
| `FetchPlaylists()` | `/rest/getPlaylists.view` | **按需拉取 + 15 分钟内存缓存**（仅保留 `{id, name, songCount}`，占用 `< 4 KB`）；**绝不常驻注入普通对话 System Prompt**，仅在 `music_play(mode="playlist")` 内部模糊匹配歌单时按需读取 |
| `GetPlaylistTracks(id)` | `/rest/getPlaylist.view` | 拉取目标歌单曲目，截断前 100 首以控内存 |
| `GetSimilarTracks(song_id)` | `/rest/getSimilarSongs2.view` | 单曲起播后**后台异步**拉取 15 首相似/同歌手歌曲填入续播队列；为空时回退 `getRandomSongs.view?size=15` |
| `BuildStreamUrl(id, offset_sec)` | `/rest/stream.view` | `id=<id>&format=mp3&maxBitRate=<cfg.max_bitrate>`，仅当 `offset_sec > 0` 时附加 `&timeOffset=<offset_sec>` |

### 3.2 `HttpsStreamClient` 二进制流扩展（`xiaoai-plus/src/cascade/https_stream_client.{hpp,cpp}`，~90 行）

新增 `GetBinaryStreamFollowRedirect(url, max_redirects=3, connect_timeout_ms=8000, io_timeout_ms=30000, cancel, on_chunk)`：
* **拆分超时**：建连与响应头超时 `8 s`；流式正文读取仅设单次空闲超时 `30 s`（**不设整首总时长上限**），适应背压暂停与长曲目拉流；
* **302 自动跟踪**：跟踪最多 3 跳 `301/302/303/307/308`（覆盖 `lxserver` 在线歌直链降级到第三方音乐 CDN 场景），跨源重定向自动剥离原始鉴权头；
* **分块解码与池隔离**：若上游返回 `Transfer-Encoding: chunked`，边解码边吐原始 MP3 字节给 `on_chunk`；长音频流期间不持有连接池锁，结束或取消后直接关闭 socket、不归还通用连接池。

### 3.3 `MusicPlayer` 白盒解码与背压推流（`xiaoai-plus/src/cascade/music_player.{hpp,cpp}`，~260 行）

引入单头文件 `xiaoai-plus/third_party/dr_mp3.h`（公有领域），配合 4 项关键音频工程约束：

1. **增量解码 + 10 行抗混叠低通滤波**：
   * `on_chunk` 将收到的 MP3 字节追加进紧凑环形/滑窗缓冲区，循环调用 `drmp3_read_pcm_frames_s16`（或 `f32`）解出原始采样率 PCM（若为立体声则平均混成单声道）；
   * **消除 24 kHz 降采样混叠毛刺**：在喂入既有 `LinearResamplerTo24k` 前，对高于 24 kHz 的输入先过一个 **二阶 Biquad 低通滤波器（Butterworth，截止频率 `10.5 kHz`，约 10 行 C++）**，消除高频折叠到人声频段产生的镲片/齿音刺耳毛刺。
2. **独立音量增益（与 TTS 彻底隔离）**：
   * 既有 TTS 默认 `playback_gain = 2.2`（配合 `0.80` 软限幅）是针对偏轻的合成语音；商业母带 MP3 响度已接近满幅，直接乘 `2.2` 会严重削波失真。
   * 音乐管线使用独立配置项 `music.playback_gain`（默认 **`0.85`**），保留既有软限幅防溢出。
3. **背压节流（严禁塞满 512 块 TTS 队列）**：
   * 在 `Ax5BridgeServer` 新增 3 行只读接口 `size_t QueuedPlayChunks() const`；
   * 音乐线程按 `4096 B`（24 kHz S16_LE 约 `85.3 ms`）打包推入 `Ax5BridgeServer::EnqueuePlayChunk(chunk, music_gen)`；当 `QueuedPlayChunks() >= 8`（约 `0.68 s` 在途缓冲）时短休眠 `20 ms` 等待消费，既把额外内存锁死在 `< 64 KB`，又保证唤醒打断几乎零浪费。
4. **精确进度、自然切歌与三连败熔断**：
   * 每成功推送一块 4096 B 音频即累加 `pushed_ms += 85`；挂起时扣除当前残留在途估算（约 `min(pushed_ms, QueuedPlayChunks * 85)`）得到精确已播秒数 `played_sec`；
   * 上游流读到正常 EOF 且 `dr_mp3` 吐完最后一帧后，等待最后几块播完即自动推进队列下一首；
   * **三连败熔断**：上游 HTTP 非 200、10 秒未收到首块有效 MP3 帧、或连续解码失败时自动跳过下一首并 `consecutive_failures++`；任一曲目稳定播放超过 `10 s` 清零计数；**连败 3 次立刻清空队列停止播放**。

---

## 4. 对话主线协同与唤醒续播状态机

### 4.1 唤醒打断与“短停 0 ms / 长停 `timeOffset`”无缝续播

音乐线程仅在 `CascadeApp::State() == kIdle` 且队列活跃时持有 `music_gen = bridge_->PlayerGeneration()` 推流：

| 场景 | 状态与动作 |
| :--- | :--- |
| **1. 放歌中喊“豆包豆包”** | `FsmActorThread` 照常调用 `bridge_->Interrupt()` 递增 `generation`（`<20 ms` 止声，走原有通路零新增延迟）；音乐线程下一次推送检测到 `generation` 失效即自动切至 `kSuspendedByVoice` 并暂停从上游读取（暂保 TCP 连接与内存未推完的 PCM 块），置位 `resume_after_session = true` |
| **2. 本轮触发音乐操作** | 若本轮触发了 `music_play` 或任意本地/LLM 音乐播控，立即清零 `resume_after_session = false` |
| **3. 正常对话结束退回 `IDLE`** | 触发条件：`resume_after_session == true` 且结束原因为 **`idle_timeout && turn_in_wake >= 1`**（问天气/闲聊后追问窗超时）或 **`local_exit`**（用户说“好了谢谢/退下”结束对话回归音乐）：<br>• **短对话（约 15 秒内，内存残留 PCM 与上游连接仍存活）**：获取新 `generation` 立刻接着推残余 PCM，**0 ms 瞬时原位续播**；<br>• **长对话（上游已断流或超时）**：自动用精确 `played_sec` 拼 `stream.view?timeOffset=<played_sec>` 重新拉流原位续播 |
| **4. 误唤醒 / 让位 / 显式停播** | `idle_timeout && turn_in_wake == 0`（误唤醒未说话）、`kNativeWake`（喊“小爱同学”让位）、`kStopKey`（物理停播键）、`kClientDisconnect`（断链）或用户说“停止播放/别放了” → **立即清零 `resume_after_session = false` 并关闭上游连接**，绝不幽灵复播 |

### 4.2 点歌防撞车收口与多 Tool 混调保护

* **纯点歌/播控短路收口**：当本轮 LLM **全部**已执行工具均为音乐短路操作（如单独调用 `music_play` 且成功命中曲目）：
  1. 跳过 Round 1 LLM 生成与 TTS 播报，将精简摘要（如“已开始播放《稻香》- 周杰伦”）写入 6 轮对话历史供后续追问；
  2. `ExecuteTurnJob` 取消并安全 `join` 预连的 `tts_connect_thread` → 若本轮播过 0 ms“稍等”过渡音（检查 `tool_cue_played.load()`），先执行 `join_tool_drain()` 排空提示音 → 投递 `kTurnToIdle` 给 `FsmActorThread` 在校验 `turn_id` 与 `!NativeBlocked()` 后切回 `IDLE` 并唤醒 `MusicPlayerThread` 起播，**绝不进入 `LISTENING` 录进歌声**。
* **多 Tool 混调不吞回答**：若用户说“今天天气怎么样，顺便放首稻香”，LLM 同轮调用 `get_weather` + `music_play`，系统**不短路**，先正常完成 Round 1 TTS 播报天气，待 `PlaybackDrained` 排空后再切 `IDLE` 起播音乐。
* **搜歌失败降级**：未命中曲目或云端超时时不短路，正常走 Round 1 TTS 由豆包口语告知并保留追问窗。

---

## 5. 意图分层、轻护栏与 Prompt 税实测评估

### 5.1 高频 0 ms 本地快路径（`local_intent.{hpp,cpp}`）

在 `ClassifyLocalIntent(asr_text, bool music_active)` 中，仅当 **`music_active == true`** 且为短句（`<= 24 B`）时触发以下 5 类拦截（0 ms，零 LLM Token）：

| 意图枚举 | 触发词示例 | 执行动作 | 结束状态 |
| :--- | :--- | :--- | :--- |
| `kMusicNext` | 下一首、切歌、换一首、跳过这首 | `MusicPlayer::Next()` | `kTurnToIdle` |
| `kMusicPrev` | 上一首、上一曲、回到上一首 | `MusicPlayer::Previous()` | `kTurnToIdle` |
| `kMusicPause` | 暂停播放、暂停音乐、先暂停 | `MusicPlayer::Pause()`（记 `played_sec`） | `kTurnToIdle` |
| `kMusicResume` | 继续播放、恢复播放、继续放歌、接着放 | `MusicPlayer::Resume()`（短停内存续播 / 长停 `timeOffset`） | `kTurnToIdle` |
| `kMusicStop` | 停止播放、别放了、关掉音乐、不听了 | `MusicPlayer::Stop()` + 短退出音 | `kTurnToIdle` |

> 说明：说“再见 / 拜拜 / 退下 / 好了谢谢”仍走系统级 `kExit`，仅结束对话并按第 4.1 节规则恢复之前被挂起的音乐；明确说“停止播放 / 别放了”才彻底停歌。

### 5.2 LLM 工具声明与 4 条轻护栏（不建重型 Harness）

* **精简 2 个工具**（仅在 `[music] enabled = true` 时注入）：
  * `music_play`：`mode`（`song | playlist | artist | random`）、`query`（关键词或歌单名），触发时立即 0 ms 播报内存预热“稍等”音；
  * `music_control`：`action`（`pause | resume | next | prev | stop | status`），兜底自然语言播控及“这首歌叫什么”查询。
* **清理冗余 Prompt**：同步删掉 `llm_openai_sse.cpp` 中 `system_prompt` 里与 `tools[].function.description` 重复的触发规则句，避免双重占 Token。
* **4 条必选轻护栏（约 40 行，直接内联在工具分发处）**：
  1. 单轮工具调用上限 **2 次**（防模型幻觉并发风暴）；
  2. 参数入参强制校验 `args.is_object()`，各工具自带 5 行强类型校验，错则回 `{"ok":false,"error":"invalid_args"}`；
  3. 统一 `try/catch` 隔离工具异常，绝不导致 `xiaoai_cascade_server` 崩溃；
  4. 工具返回 JSON 统一按 UTF-8 字符边界截断在 **`<= 4 KB`**，并写入 `TurnTrace`（`tool_name` / `tool_ms`）。

### 5.3 Prompt 税与按需门控 A/B 评估标准（上线前用 `run_cascade_e2e.sh` 实测拍板）

不凭猜测决定是否做工具动态门控，编码接线后直接用现有 `bash scripts/run_cascade_e2e.sh --diff` 跑一组 A/B 对比（对照组：纯闲聊不传 `tools`；实验组：挂 3 个精简工具含音乐）：

| 指标 | 实测阈值与决策 |
| :--- | :--- |
| **闲聊轮 `llm_r0_ttft_ms` P50 差值** | `< 40 ms` → 全量常驻挂载无痛，**不加门控代码**；`>= 80 ms` → 增加 ~80 行 0 ms 词表/状态门控（纯闲聊轮不传 `tools` 字段） |
| **Prompt Token 占比** | 工具 Schema 占首轮输入 Token `> 40%` 时，优先压缩描述并启用按需门控 |
| **召回与误触发** | 20 条点歌/查天气/搜索语料显式召回 `100%`、隐式召回 `>= 90%`；15 条边界闲聊（如“周杰伦是谁”“天气为什么变冷”）误触发 `<= 2%` |

---

## 6. 配置项与 Web 管理台保活

### 6.1 `cascade.ini` 新增 `[music]` 配置段（`0600` 权限，`password` 纳入 `MaskSecret` 脱敏）

```ini
# --- 可选：纯白盒音乐能力（AX5 dr_mp3 解码直连 lxserver Subsonic，默认关闭） ---
[music]
enabled = false
provider = subsonic
base_url = https://music.example.com
subsonic_path = /rest
username = your_user
password = your_password
# 建议 mp3 + 192 kbps，兼顾云端转码速度与 LX06 播放流畅度
stream_format = mp3
max_bitrate = 192
# 音乐独立增益（必须与 TTS 的 2.2 隔离，避免商业母带 MP3 削波破音）
playback_gain = 0.85
# 唤醒完成正常对话退回 IDLE 后是否自动续播（短停 0ms / 长停 timeOffset）
resume_after_chat = true
# 元数据查询与音频流建连超时（音频正文读取空闲超时固定 30s）
request_timeout_ms = 8000
```

**云端 `lxserver` 推荐环境变量**：
* `SUBSONIC_ONLINE_SEARCH=true`
* `SUBSONIC_ONLINE_SEARCH_MODE=fallback`
* `SUBSONIC_TRANSCODE_MAX_CONCURRENT=4`
* `LX_READ_THROUGH_CACHE=true`

### 6.2 现有 Web 管理台配置保活（一期必做）
* 同步在 `SaveCascadeConfigAtomic` 与 `AdminHttpServer`（`HandleGetConfig` / `HandlePostConfig`）中补齐 `[music]` 字段的序列化与 `password` 脱敏保活，确保通过手机浏览器切换人设或微调 `s32_shift` 时**绝不冲掉 `[music]` 配置**；
* 日志中严禁打印 `t=`、`s=`、`p=`、`password` 明文。

---

## 7. 精确代码改造清单与分阶段验收

### 7.1 代码改造清单（全部位于 AX5 端，LX06 零改动）

| 文件路径 | 动作 | 核心改造内容 | 预估增量 |
| :--- | :--- | :--- | :--- |
| `xiaoai-plus/third_party/dr_mp3.h` | 新增 | 引入公有领域单头文件 MP3 解码器（零第三方构建依赖） | 第三方单头文件 |
| `xiaoai-plus/src/bridge/ax5_bridge_server.{hpp,cpp}` | 修改 | 新增只读 `QueuedPlayChunks()` 供音乐背压节流 | ~10 行 |
| `xiaoai-plus/src/cascade/https_stream_client.{hpp,cpp}` | 修改 | 新增 `GetBinaryStreamFollowRedirect`（8s 建连 / 30s 空闲、3 跳 302、chunked 解码、不归还连接池） | ~90 行 |
| `xiaoai-plus/src/cascade/subsonic_client.{hpp,cpp}` | 新增 | OpenSSL MD5+Salt 鉴权、`search3` 过滤排序、`getPlaylists` 按需 15 分钟缓存、`getSimilarSongs2`、`stream.view` 构造 | ~220 行 |
| `xiaoai-plus/src/cascade/music_player.{hpp,cpp}` | 新增 | `MusicPlayerThread`、`dr_mp3` 增量解码、10 行二阶 Biquad 低通 + `LinearResamplerTo24k` + 独立 `playback_gain`、`<8` 块背压、队列/历史、短停 0 ms / 长停 `timeOffset` 续播、3 连败熔断 | ~260 行 |
| `xiaoai-plus/src/cascade/local_intent.{hpp,cpp}` | 修改 | 在 `music_active` 守卫下增加 5 个 0 ms 快捷播控意图 | ~45 行 |
| `xiaoai-plus/src/cascade/llm_provider.hpp`<br>`xiaoai-plus/src/cascade/llm_openai_sse.{hpp,cpp}` | 修改 | 注册 `music_play` / `music_control`、删冗余 `system_prompt` 规则、加 4 条轻护栏、纯点歌短路 `skip_tts / exit_to_idle` 与多 Tool 混调保护 | ~110 行 |
| `xiaoai-plus/src/cascade/cascade_app.{hpp,cpp}`<br>`xiaoai-plus/src/cascade/cascade_config.{hpp,cpp}`<br>`xiaoai-plus/src/cascade/admin_http_server.{hpp,cpp}`<br>`xiaoai-plus/src/cascade_main.cpp` | 修改 | 装配 `[music]` 配置与原子写回保活、`FsmActorThread` 原子收口起播与 `OnVoiceEnd` 续播联动 | ~110 行 |
| `xiaoai-plus/tests/cascade_offline_tests.cpp` | 修改 | 离线单测覆盖：Subsonic 签名与过滤、`dr_mp3` + Biquad 解码重采样、背压节流、唤醒 `generation` 抢占、0 ms 短停与 `timeOffset` 长停续播、多 Tool 混调不吞 TTS、3 连败熔断与 `[music]` 写回保活 | ~180 行 |

> **总体增量预估**：AX5 业务增量约 **~600–800 行 C++**（含单测），静态二进制增量约 `100–150 KB`，运行期 `VmRSS` 增量 `< 0.5 MB`；LX06 端 **0 行改动**。

### 7.2 分阶段实施与验收门禁

* **Phase 0：30 秒 24 kHz vs 44.1 kHz 真机双盲试听（编码前确认音质预期）**
  在开发机挑一首高频丰富的 MP3，通过 SSH 管道直推 LX06 `aplay` 对比（零落盘）：
  ```bash
  # 试听 24 kHz（纯白盒零改 LX06 的实际天花板）
  ffmpeg -v quiet -i test.mp3 -ss 30 -t 15 -ar 24000 -ac 1 -f s16le - \
    | ssh root@192.168.31.85 "aplay -D default -f S16_LE -r 24000 -c 1"

  # 试听 44.1 kHz（原生采样率参照）
  ffmpeg -v quiet -i test.mp3 -ss 30 -t 15 -ar 44100 -ac 1 -f s16le - \
    | ssh root@192.168.31.85 "aplay -D default -f S16_LE -r 44100 -c 1"
  ```
  24 kHz 满足背景音乐预期即直接零改 LX06 落地；若明确偏爱 44.1/48 kHz 高频清脆感，按附录 A 顺手给 `0xA55A` 加 30 行采样率切换。
* **Phase 1：AX5 离线闭环 + E2E 零回归与 Prompt 税实测**
  * `XIAOAI_CASCADE_HOST_TESTS=ON` 全量通过既有与新增音乐单测；
  * `bash scripts/run_cascade_e2e.sh --diff` 验证既有对话/天气/搜索零退化，并按第 5.3 节阈值决定是否启用 ~80 行 0 ms 按需门控。
* **Phase 2：交叉编译 AX5 单端部署与真机验收**

| 验收场景 | 硬性通过标准 |
| :--- | :--- |
| **冷/热态语音点歌** | 喊“豆包豆包，放周杰伦的稻香”→ 0 ms 播“稍等”→ 排空提示音后无缝起播，**无小爱抢话、无尾音叠播、无削波破音**，熄灯回 `IDLE` 不误收歌词 |
| **多 Tool 混调** | 喊“今天天气怎么样，顺便放首稻香”→ 先完整播报天气，排空后自动起播《稻香》并退回 `IDLE` |
| **自动切歌与 0 ms 播控** | 单曲自然播完 1 秒内自动切相似歌；`下一首 / 暂停播放 / 继续播放 / 停止播放` 走本地 0 ms 拦截，零 LLM Token |
| **短/长对话恢复与防抖** | 放歌第 40 秒唤醒查天气（8 秒内），追问窗超时或说“谢谢退下”后 **0 ms 瞬时原位续播**；长聊 40 秒后触发 `timeOffset` 原位续播；误唤醒未说话或喊“小爱同学”不误复播 |
| **异常熔断与双端红线** | 断外网或云端 500：连败 3 首熔断停止；连续播放 2 小时：LX06 `VmRSS <= 4 MB`、`dropped_up_frames == 0`；AX5 净可用内存 `>= 35 MB`、`/data >= 10 MB` 且零写入；Web 控制台保存人设不丢 `[music]` 配置 |

---

## 附录：演进预留与路线对比备忘

### 附录 A：48 kHz 高音质可选升级路径（仅需改 LX06 ~30 行）
若 Phase 0 试听或长期使用后希望补齐 12–20 kHz 高频空气感，**无需退回原厂黑盒 `mediaplayer`**，只需对 `0xA55A` 做一处极小扩展：
* 在下行音频起播控制帧中携带目标采样率（`24000` 或 `48000`）；
* LX06 端 `lx06_audio_bridge` 收到采样率变化时以对应 `-r` 重拉 `aplay -D default -f S16_LE -r <rate> -c 1`（切换耗时 `< 30 ms`，仅在 TTS ↔ 音乐边界触发一次）；
* 48 kHz 单声道下行带宽为 `768 kbps`（`96 KB/s`，与现网 0% 丢包的 6 麦上行带宽完全一致），兼得完整高频音质与 100% 白盒掌控。

### 附录 B：替代路线横向对比留档（防后续重复踩坑）

| 路线 | 定位 | 相比纯白盒方案的本质取舍 |
| :--- | :--- | :--- |
| **原厂 `ubus mediaplayer` + AX5 HTTP 代理** | 曾作主候选（已完成 LX06 `1.94.13` 探针） | 依赖闭源黑盒，为填平无进度、`pause` 不可恢复、3 次 `GET+Range` 和轮询 `status=3/0` 需额外编写 ~1,000 行代理与补偿逻辑，维护成本高 |
| **`stevenjoezhang/xiaoai-agent` 模式** | 单机 Rust + `sh` 拉起 `miplayer &` + `kill -STOP/CONT` | 在 115 MB 无 Swap 的 LX06 上额外拉起 `miplayer` 有 OOM 与抢声卡风险；无自动连播、长停断流无法恢复、挂 13 个音乐 Tool 拖慢闲聊 |
| **云端 Songloft `miot` 插件** | 手机 App 生态遥控 | 依赖小米云端与账号 Cookie、起播延迟 1.5–3 秒；仅在强依赖手机 App 实时进度条或多房间同步时考虑回退 |

### 附录 C：远期通用 `ubus` 硬件能力扩展（与本期音乐完全解耦）
Phase 0 实测确认 LX06（`1.94.13`）本机 `ubus` 可直接驱动红外遥控（`ir_agent`）、原厂持久化闹钟（`alarm`）、精确百分比音量（`mediaplayer.player_set_volume`）及静默控米家（`mibrain.ai_service` 且 `tts_play=0`）。后续若需接入上述硬件能力，可单独立项在 `0xA55A` 追加 2 个通用白名单 RPC 帧（`kUbusCallReq` / `kUbusCallResp` + LX06 白名单 `posix_spawn("/bin/ubus")`），且当总工具数超过 5 个时再顺势引入轻量统一注册表，避免本期提前背负平台复杂度。
