# LX06 + Redmi AX5 通用插件化设备能力架构设计

> **定位**：面向 `gofreehj/lx06-xiaomi-doubao` 主力级联架构（`xiaoai_cascade_server` + `lx06_audio_bridge`）的下一代平台演进方案。将系统从“硬编码单点工具（天气/搜索）”升级为 **「LX06 硬件底座冻结 + AX5 通用能力插件平台」**：通过通用白名单 `ubus` RPC 底座一次性解放音箱全量原生硬件能力，在 AX5 端建立极简、零额外运行时开销的 `ICapabilityPlugin` 插件内核，并以 **音乐插件（`MusicPlugin`，直连 `lxserver` Subsonic + 局域网流式代理）** 作为一期标杆参考实现。

---

## 1. 架构目标与工程红线

### 1.1 平台演进目标

1. **端侧一次升级、终身冻结（Hardware Abstraction Freeze）**
   * 不在 LX06 音箱端硬编码音乐、红外、闹钟等任何业务逻辑，也不在端侧引入 JSON 解析器或外部网络栈。
   * 将 LX06 抽象为纯粹的 **“6 麦拾音前端 + 24 kHz 音频输出 + 受控白名单 `ubus` RPC 执行器”**；后续所有新能力迭代 100% 在 AX5 端完成，LX06 固件与二进制不再反复升级。
2. **AX5 通用能力插件化（Unified Capability Plugin Architecture）**
   * 抽离统一的 `ICapabilityPlugin` 契约与 `PluginHost` 宿主内核，收编既有 `weather`、`web_search` 工具，并统一承载一期 `music` 及后续 `ir_remote`、`alarm`、`mijia_bridge`、`home_assistant` 等能力。
   * 统一打通 **0 ms 本地快路径拦截（`LocalIntent`）**、**LLM Function Calling（含过渡音与短路收口策略）**、**FSM 单向生命周期通知**、**配置原子写回保活** 与 **Web 控制台状态/动作扩展** 五大横切面，彻底消除 `OpenAiSseLlm` / `CascadeApp` 中的业务 `if/else` 耦合。
   * 预留 **双模插件扩展**：核心低延迟/硬件强相关能力采用 **静态内建 C++ 插件（Builtin Plugin）**；远端生态（如 Home Assistant MCP、NAS 自动化服务）采用 **外部 HTTP / Streamable MCP 桥接插件（External Plugin）**，兼顾嵌入式极低资源占用与开放生态扩展性。
3. **一期标杆落地：零小米云端、原生级体验的 `MusicPlugin`**
   * 全程由“豆包豆包”接管点歌与播控，彻底根除小爱先抢话再截胡与小米云端延迟；
   * 通过标准 Subsonic / OpenSubsonic 协议直连云端 `lxserver`（复用本地+五平台在线搜索、读穿缓存、FFmpeg MP3 转码与 `timeOffset` 定位），由 AX5 局域网单流代理向 LX06 原厂 `mediaplayer` 供流，完整保留双唤醒共存与 `ch7` 硬件回采 AEC。

### 1.2 硬性资源与架构红线（继承现有基线）

* **LX06 音箱端（115 MB RAM，无 Swap）**：
  * 不新起常驻解码进程，直接复用原厂常驻 `mediaplayer`；
  * `lx06_audio_bridge` 静态二进制红线 **`<= 2.5 MB`**，运行期 **`VmRSS <= 6 MB`**，`/data` 剩余空间 **`>= 6.0 MB`**；
  * 零 Shell 拼接执行，严格 `ubus` 对象白名单 + 参数强校验。
* **Redmi AX5 路由器端（190 MB RAM，`/data` 与 `/etc` 共卷 `ubi1_0`）**：
  * **零新增第三方依赖**（不引入 Lua/QuickJS/dlopen `.so` 等重型插件运行时，完全复用既有 `OpenSSL`、`nlohmann_json`、`spdlog`、`HttpsStreamClient`）；
  * 所有插件默认遵循 **`enabled = false` 零侵入原则**（未启用时不启线程、不注册工具、不占内存、不发新帧）；
  * 音频代理严格**零落盘**（禁止向 `/data` 或 `/tmp` 写缓存文件）；AX5 净可用内存维持 **`>= 35 MB`**，`/data` 剩余 **`>= 10 MB`**。
* **并发与状态真源边界**：
  * `Ax5BridgeServer::ClientReadLoop` 与 `CascadeApp::FsmActorThread` **严禁**执行任何同步网络 I/O、同步 `ubus` 等待或持锁阻塞调用；
  * 插件内部同步调用 `CallUbusSync` 时**严禁持有会被 `FsmActorThread` 竞争的互斥锁**，确保语音唤醒与打断始终处于毫秒级响应；
  * 长连接流媒体代理独立于单线程阻塞式的 `AdminHttpServer`，避免长音频流卡死 Web 控制台。

---

## 2. 三层平台总体架构与线程模型

```text
┌────────────────────────────────────────────────────────────────────────────┐
│                   L3 · 业务能力插件生态 (Capability Plugins)                │
├──────────────────────────────┬─────────────────────────────────────────────┤
│ 静态内建 C++ 插件 (零运行时开销) │ 外部桥接插件 (二期扩展, HTTP / MCP)         │
│ · [一期标杆] MusicPlugin      │ · ExternalMcpPlugin (Home Assistant 等)     │
│ · [收编重构] WeatherPlugin    │ · CustomWebhookPlugin (NAS / 自动化脚本)    │
│ · [收编重构] WebSearchPlugin  │                                             │
│ · [二期] IrRemotePlugin (红外) │                                             │
│ · [二期] AlarmPlugin (原厂闹钟)│                                             │
│ · [二期] MijiaSilentPlugin    │                                             │
└──────────────────────────────┴──────────────────────┬──────────────────────┘
                                                      │ 统一契约 ICapabilityPlugin
                                                      ▼
┌────────────────────────────────────────────────────────────────────────────┐
│                 L2 · Redmi AX5 插件宿主内核 (xiaoai_cascade_server)          │
├────────────────────────────────────────────────────────────────────────────┤
│ · PluginHost / PluginRegistry (生命周期管理、配置装载、状态聚合、事件广播)     │
│ · LocalIntentRouter  ──► 按优先级询问活跃插件 MatchLocalIntent (0ms 免 LLM)  │
│ · OpenAiSseLlm       ──► 动态聚合 GetToolSpecs / 路由 ExecuteTool + 策略收口 │
│ · CascadeApp (4态FSM)──► 保持纯净状态机, 仅单向发 OnVoiceStart/End/Yield 等  │
│ · AdminHttpServer    ──► 统一透传插件配置(脱敏原子写回) / 状态快照 / 控制动作 │
│ · 基础设施服务: HttpsStreamClient(全局SSL_CTX) / MusicStreamProxy(:8089)     │
└─────────────────────────────────────────────────────┬──────────────────────┘
                                                      │ LAN TCP 0xA55A (~4ms)
                                                      │ + LAN HTTP Proxy (:8089)
                                                      ▼
┌────────────────────────────────────────────────────────────────────────────┐
│            L1 · LX06 冻结硬件抽象底座 (lx06_audio_bridge, ~2.2MB RSS)       │
├────────────────────────────────────────────────────────────────────────────┤
│ · 既有音频管线: 6麦波束成形 + 抗电视 + ch7 SubbandAec + 24kHz aplay 信用流控 │
│ · 通用白名单 RPC 底座 (独立 UbusWorkerThread, 与 ControlLoop 长 Drain 解耦): │
│     kUbusCallReq(0x26) -> posix_spawn("/bin/ubus") -> kUbusCallResp(0x27)  │
│ · 原厂常驻服务复用: mediaplayer / ir_agent / alarm / mibrain / mibt / led   │
└────────────────────────────────────────────────────────────────────────────┘
```

### 线程模型与物理隔离约束

在 `xiaoai_cascade_server` 既有 4 条固定核心线程（`BridgeReadLoop`、`BridgeWriteLoop`、`AudioFrontThread`、`FsmActorThread` + `TurnPipelineThread`）之外，各插件仅在 `enabled == true` 时按需持有极简受控线程：

1. **LX06 `UbusWorkerThread`（1 条常驻轻量线程）**：专门消费 `kUbusCallReq(0x26)`，单次本地 `ubus` 仅 `5~15 ms`，与可能合法阻塞 8～30 秒的 `ControlLoop`（`kAudioDrain` / `kSayRepeat`）物理隔离，消除控制队列互相饥饿。
2. **AX5 `MusicStreamProxy`（仅 `MusicPlugin` 启用时：1 条监听 + 至多 1 条活跃透传线程）**：与单线程 `AdminHttpServer` 物理隔离，单曲目级抢占，固定 16 KB 缓冲零落盘。
3. **AX5 `MusicMonitorThread`（仅 `MusicPlugin` 启用时：1 条条件变量驱动线程）**：仅在 `kPlaying` 态工作（`IDLE` / 语音挂起态 0% CPU），无锁执行本地 `CallUbusSync` 巡检。

---

## 3. L1 冻结硬件底座：通用白名单 `ubus` RPC 协议

### 3.1 `0xA55A` 桥接协议扩展（`xiaoai-plus/src/bridge/protocol.hpp`）

严格兼容现有 20 字节 `FrameHeader`，仅追加 **2 个通用 RPC 控制帧**（走 `tx_ctrl_queue_` 优先队列，不占用 24 kHz TTS 音频信用窗口）：

| `type` | 帧名 | 方向 | Payload 格式与语义 |
| :--- | :--- | :--- | :--- |
| `0x26` | `kUbusCallReq` | AX5 → LX06 | `{ uint8_t flags; uint8_t timeout_sec; uint16_t obj_len; uint16_t method_len; uint16_t args_len; char data[]; }`（小端序；`flags & 0x01`: `want_resp`，`flags == 0` 为纯异步 `fire_and_forget`，AX5 零阻塞直发） |
| `0x27` | `kUbusCallResp` | LX06 → AX5 | `{ int16_t rc; uint16_t out_len; char stdout_json[]; }`（仅当 `want_resp=1` 时回传，复用 `hdr.seq` 匹配请求；`stdout_json` 上限截断 `4096 B`） |

### 3.2 LX06 端安全护栏与“零业务逻辑”约束

在 `device_control.{hpp,cpp}` 新增 `ExecuteUbusAllowedBounded(obj, method, args, timeout_sec, *out_json)`，强制执行 6 条安全边界：

1. **硬编码对象白名单**：仅放行 `mediaplayer`、`ir_agent`、`alarm`、`mibrain`、`mibt`、`linein`、`nightmode`、`sound_effect`、`qplayer`、`led`；**硬编码拒绝** `system`（防 `reboot`/`sysupgrade`）、`service`、`miio`（防改网/解绑）及其他未列对象。
2. **字符集与空字节防御**：校验 `obj`、`method` 仅包含 `[a-zA-Z0-9_]` 且非空；`args_len <= 2048` 且 **`args` 缓冲区内禁止包含 `\0` 字节**（防止传递 C 字符串时被静默截断）。
3. **超时硬钳位**：`timeout_sec` 在 LX06 端强制钳位到 **`[1, 5]` 秒**，避免异常请求包将 `UbusWorkerThread` 锁死。
4. **零 Shell 注入**：直接使用 `posix_spawn("/bin/ubus", {"ubus", "-t", timeout_str, "call", obj, method, args, nullptr})` + `pipe` 非阻塞截断读取（上限 `4096 B`）+ `waitpid(WNOHANG)` 超时 `SIGKILL`，**绝不经过 `/bin/sh -c`**。
5. **零 JSON 解析**：LX06 仅原样透传 `ubus` 的 `stdout` 字节流，所有 JSON 解码与固件兼容适配全部收拢至 AX5 端 `nlohmann::json`。
6. **断链保底清场**：`lx06_audio_bridge` 检测到 TCP 断链时主动执行一次本地 `PauseMphelperBounded()`，防止 AX5 异常重启后音频失控滞留。

### 3.3 基于通用 RPC 底座解锁的 LX06 全量硬件能力矩阵

后续全部能力均以 AX5 插件形态增量上线，**LX06 永远 0 改动**：

| 演进阶段 | `ubus` 对象 | 核心方法（LX06 `1.94.13` 已核验） | 对应 AX5 插件能力 |
| :--- | :--- | :--- | :--- |
| **一期（标杆）** | `mediaplayer` | `player_play_url` / `player_play_operation` / `player_get_play_status` / `player_set_volume` / `player_set_shutdown_timer` | `MusicPlugin`：全网点歌、歌单/相似歌连播、原位续播、精确百分比设音量（0~100）、睡前定时停播 |
| **二期扩展** | `ir_agent` | `learn` / `learn_stop` / `read` / `play` / `play_batch` | `IrRemotePlugin`：LX06 Pro 万能红外遥控（纯本地语音控传统空调/电视/风扇，断外网可用） |
| **二期扩展** | `alarm` | `alarm_create` / `alarm_query` / `alarm_delete` / `micmute` / `chime_hourly_set` | `AlarmPlugin`：原厂守护级持久化闹钟、倒计时提醒、定时闭麦、整点报时 |
| **二期扩展** | `mibrain` | `ai_service {"nlp_text":"...","nlp_execute":1,"tts_play":0}` | `MijiaSilentPlugin`：静默借道原厂小爱控全屋米家设备（小爱后台执行不插嘴，由豆包回复） |
| **三期扩展** | `mibt` / `linein` / `nightmode` / `sound_effect` / `qplayer` | 蓝牙连接与唤醒、AUX 切换、夜间勿扰、EQ 音效、不中断音乐的 `.opus` 提示音 | `DeviceHardwarePlugin`：完整音箱硬件管控 |

### 3.4 AX5 端 `Ax5BridgeServer` RPC 接口规范

* `void SendUbusCallAsync(const std::string& obj, const std::string& method, const std::string& args_json, uint8_t timeout_sec = 2)`：纯异步入队 `tx_ctrl_queue_`，永不阻塞调用线程（允许在 `FsmActorThread` 中调用）。
* `UbusCallResult CallUbusSync(const std::string& obj, const std::string& method, const std::string& args_json, uint8_t timeout_sec = 2)`：使用独立于 `Drain/SayRepeat` 的等待槽（按 `seq` 映射），支持超时与断链即刻唤醒。**硬约束：禁止在 `FsmActorThread` 或持有插件业务主锁时调用 `CallUbusSync`。**

---

## 4. L2 AX5 插件宿主内核设计（`xiaoai-plus/src/cascade/plugin_*.{hpp,cpp}`）

### 4.1 统一插件抽象契约 `ICapabilityPlugin`

所有能力模块（含收编的 `WeatherPlugin`、`WebSearchPlugin` 与新建的 `MusicPlugin`）统一实现极简接口，无虚继承、无动态反射：

```cpp
namespace xiaoai_plus::cascade {

// 工具执行后的语音流水线收口策略
enum class ToolReplyPolicy {
  kNormalTts,          // 正常进入 Round 1 LLM 生成并 TTS 播报（如天气、搜索、查歌失败）
  kShortCircuitToIdle, // 跳过 Round 1 LLM 与 TTS，记入精简历史后交由 FSM 原子提交并退回 IDLE
};

struct PluginToolSpec {
  std::string name;               // OpenAI function name（全局唯一）
  std::string description;        // 简洁中文描述，控制 Prompt Token
  nlohmann::json parameters;      // JSON Schema
  bool play_wait_cue{false};      // 触发时是否立即 0ms 播报内存预热“稍等”过渡音
};

struct PluginToolResult {
  bool ok{false};
  std::string tool_output_json;   // 喂回 Round 1 LLM 的工具结果 JSON
  ToolReplyPolicy reply_policy{ToolReplyPolicy::kNormalTts};
  std::string history_summary;    // ShortCircuit 模式下写入多轮上下文的精简摘要（如“已开始播放《稻香》”）
  bool has_deferred_commit{false};// 是否需要由 FsmActorThread 在校验状态后原子触发 CommitDeferredAction()
};

struct LocalIntentHit {
  bool handled{false};
  bool exit_to_idle{false};       // true -> PostEvent(kTurnToIdle); false -> 保持 LISTENING
  bool play_exit_cue{false};      // 是否播短退出音
  std::string intent_label;       // 写入 TurnTrace::local_intent 供观测
};

enum class VoiceLifecycleEvent {
  kVoiceStart,        // 唤醒进入 LISTENING
  kVoiceEnd,          // 对话结束退回 IDLE（携带 end_reason 与 turn_in_wake）
  kNativeYield,       // 喊“小爱同学”让位进入 YIELDED
  kStopKey,           // 音箱顶部实体停播键
  kClientDisconnect,  // LX06 桥接断链
};

struct VoiceEndMeta {
  std::string reason;      // 如 "idle_timeout" / "turn_to_idle" / "kws_exit" / "local_exit"
  uint32_t turn_in_wake{0};// 本次唤醒周期内已完成的真实问答轮数（复用 CascadeApp::turn_in_wake_）
};

struct PluginHostContext {
  std::shared_ptr<IBridgeAdapter> bridge;     // 提供 SendUbusCallAsync / CallUbusSync / SendMphelperPause
  std::shared_ptr<HttpsStreamClient> http;    // 全局唯一 SSL_CTX + Keep-Alive 客户端
  const CascadeConfig* config{nullptr};
};

class ICapabilityPlugin {
 public:
  virtual ~ICapabilityPlugin() = default;

  virtual const char* Name() const = 0;
  virtual bool Enabled() const = 0;

  virtual bool Init(const PluginHostContext& ctx, std::string* error) = 0;
  virtual bool Start() { return true; }
  virtual void Stop() {}

  // 1. 0ms 本地快路径拦截（由 TurnPipelineThread 在 ASR 终稿后按注册优先级顺序询问）
  virtual LocalIntentHit TryHandleLocalIntent(const std::string& normalized_text,
                                              const std::string& raw_text) {
    (void)normalized_text; (void)raw_text;
    return {};
  }

  // 2. LLM 工具声明与执行（仅 Enabled() == true 时注册）
  virtual std::vector<PluginToolSpec> ToolSpecs() const { return {}; }
  virtual std::string SystemPromptHint() const { return {}; } // 简短触发约束，严禁常驻塞入大列表
  virtual PluginToolResult ExecuteTool(const std::string& tool_name,
                                       const nlohmann::json& args,
                                       TurnCancelToken* cancel) {
    (void)tool_name; (void)args; (void)cancel;
    return {};
  }

  // 3. 延迟动作原子提交/放弃（由 FsmActorThread 在校验 turn_id 与 !NativeBlocked() 后调用，必须非阻塞）
  virtual void CommitDeferredAction(uint64_t turn_id) { (void)turn_id; }
  virtual void DiscardDeferredAction() {}

  // 4. 单向生命周期事件订阅（由 FsmActorThread 通知，必须极速非阻塞）
  virtual void OnVoiceEvent(VoiceLifecycleEvent ev, const VoiceEndMeta& meta = {}) {
    (void)ev; (void)meta;
  }

  // 5. Web 控制台扩展点（状态快照与手动动作）
  virtual nlohmann::json StatusSnapshot() const { return nullptr; }
  virtual std::optional<nlohmann::json> HandleAdminAction(const std::string& action,
                                                          const nlohmann::json& payload) {
    (void)action; (void)payload;
    return std::nullopt;
  }
};

}  // namespace xiaoai_plus::cascade
```

### 4.2 `PluginHost` 宿主编排机制（彻底解耦 `CascadeApp` 与 `OpenAiSseLlm`）

1. **意图路由分层**：
   * `TurnPipelineThread` 收到 `AsrFinal` 后，先过系统级 `LocalIntent`（噪词过滤、基础音量增减、明确对话退出词），再按优先级轮询 `PluginHost::TryHandleLocalIntent(...)`。
   * 命中即 0 ms 执行并按 `LocalIntentHit` 决定回 `LISTENING` 或 `kTurnToIdle`，零 LLM/TTS 费用。
2. **动态 Tool 聚合与策略收口**：
   * `OpenAiSseLlm` 不再直接持有 `WeatherClient` / `WebSearchClient` / `MusicManager`，改为仅持有 `std::shared_ptr<PluginHost>`。
   * 构造请求体时遍历已启用插件的 `ToolSpecs()` 与 `SystemPromptHint()`；
   * 执行 `tool_calls` 时，自动根据 `PluginToolSpec::play_wait_cue` 触发 `on_tool_start`（0 ms 播报内存预热“稍等”音）；
   * 若工具返回 `ToolReplyPolicy::kShortCircuitToIdle`：立即跳过 Round 1 LLM 请求，将 `history_summary` 写入多轮上下文，并把 `LlmResult::{skip_tts=true, exit_to_idle=true, deferred_plugin_name=...}` 返回给 `ExecuteTurnJob`。
3. **防撞车原子收口（解决跨线程起播与 TTS/小爱让位竞态）**：
   * `ExecuteTurnJob` 收到 `llm_res.exit_to_idle == true` 时：
     1. 取消并安全 `join` 预连的 `tts_connect_thread`（防止悬空引用）；
     2. 若本轮触发过过渡音（检查 **`tool_cue_played.load()`**），先执行 **`join_tool_drain()`** 排空 0.5 秒提示音；
     3. 投递 `FsmEvent{EventType::kTurnToIdle, job.turn_id, deferred_plugin_name}` 给 **`FsmActorThread` 单一状态真源**；
   * `FsmActorThread` 消费该事件时，校验 `ev.turn_id == cur_turn && !bridge_->NativeBlocked()` 通过后，先熄灯切 `IDLE`，再调用 `PluginHost::CommitDeferredAction(ev.plugin_name, ev.turn_id)`；若期间触发了 `kNativeWake` / `kStopKey` / 新 `kKwsWake`，`FsmActorThread` 直接调用 `PluginHost::DiscardDeferredAction()`，彻底杜绝跨线程起播穿透“小爱同学”让位。
4. **双模扩展预留（External HTTP / Streamable MCP Bridge）**：
   * 后续只需新增一个通用 `ExternalMcpPlugin : public ICapabilityPlugin`（约 200 行 C++，复用 `HttpsStreamClient`），启动时向配置的外部 MCP/HTTP Server 拉取 `tools/list` 暴露为 `PluginToolSpec`，执行时转发 `tools/call`，即可在零修改核心代码的前提下接入 Home Assistant MCP 或任意云端/NAS 服务。

---

## 5. L3 一期标杆参考插件：`MusicPlugin` 详细设计

`MusicPlugin` 完整承载点歌、队列、代理推流与续播能力，内部由 3 个紧耦合子组件构成（外部仅通过 `ICapabilityPlugin` 与宿主交互）。

### 5.1 `SubsonicClient`（`xiaoai-plus/src/cascade/subsonic_client.{hpp,cpp}`）

* **鉴权实现**：利用静态链接的 OpenSSL（`EVP_Digest` / `MD5`），每次请求生成 8 字节随机十六进制 `salt`，计算 `t = md5(password + salt)`，附加 `u=<user>&t=<token>&s=<salt>&v=1.16.1&c=xiaoai_cascade&f=json`。
* **网络与取消**：元数据请求全部复用 `HttpsStreamClient::Get(...)` 并绑定 `TurnCancelToken`，打断时 10 ms 内 `shutdown(fd)`。
* **核心接口与候选清洗**：

| 方法 | Subsonic 端点 | 关键参数与清洗策略 |
| :--- | :--- | :--- |
| `SearchSongs(query, limit)` | `/rest/search3.view` | `songCount=8&artistCount=3&albumCount=0`。剔除 `duration > 0 && duration < 45` 的 30 秒 VIP 试听片段；除非 query 明确要求，降权标题含 `伴奏 / DJ / 翻唱 / Live / Remix` 的条目 |
| `FetchPlaylists()` | `/rest/getPlaylists.view` | **按需拉取 + 15 分钟缓存**（保留 `{id, name, songCount}`，占用小于 4 KB）；**不常驻注入普通对话 System Prompt**，仅在 `music_play(mode="playlist")` 内部按需读取做模糊匹配 |
| `GetPlaylistTracks(id)` | `/rest/getPlaylist.view` | 拉取目标歌单曲目，上限截断前 100 首以控内存 |
| `GetSimilarTracks(song_id)` | `/rest/getSimilarSongs2.view` | 单曲起播后**后台异步**拉取 15 首相似/同歌手歌曲填入续播队列；为空时回退 `getRandomSongs.view?size=15` |
| `BuildUpstreamStreamUrl(id, offset_sec)` | `/rest/stream.view` | 临播前实时生成：`id=<id>&format=<stream_format>&maxBitRate=<max_bitrate>`，当 `offset_sec > 0` 时附加 `&timeOffset=<offset_sec>` |

### 5.2 `MusicStreamProxy`（`xiaoai-plus/src/cascade/music_stream_proxy.{hpp,cpp}`）

独立轻量 HTTP/1.1 流式透传服务，隔离 LX06 老内核 TLS 兼容坑并隐藏云端凭据：

1. **网络与曲目级 Token 边界**：
   * 仅绑定 `music.proxy_listen_addr`（默认 `192.168.31.1:8089`），`accept()` 后校验对端 IP 必须等于 `bridge.allowed_client_ip`（LX06）；
   * 仅响应 `GET /s/<stream_token>` 与 `HEAD /s/<stream_token>`；`stream_token` 为 16 字节随机令牌，映射到 `{song_id, time_offset_sec}`；
   * **曲目期有效（基于 Phase 0 真机实测）**：LX06 `mediaplayer`（`UA=xiaoai`）起播同一 URL 会连发 2～3 次 `GET`（含 `Range` 探测），因此 `stream_token` 绑定当前活跃曲目生命周期，直到切歌生成新 `token` 或停播时才作废。
2. **上游流拉取、302 跟踪与 `Range` 白名单防护**：
   * 在 `HttpsStreamClient` 新增 `GetBinaryStreamFollowRedirect(url, headers, max_redirects=3, connect_timeout_ms=8000, io_timeout_ms=30000, cancel, on_headers, on_chunk)`：拆分建连超时（8 s）与单次读写空闲超时（30 s，无整首总时长上限）；流式传输期间不持连接池锁，结束后不归还通用连接池；
   * 自动跟踪最多 3 跳 `301/302/303/307/308` 重定向，跨源重定向自动剥离原始鉴权头；上游若返回 `Transfer-Encoding: chunked`，由代理侧解码后向 LX06 输出连续原始 MP3 字节流；
   * **`Range` 探测白名单防护（封堵 `bytes=-128` 尾部标签探测）**：对无 `Content-Length` 的实时转码流，**仅放行「无 `Range` 头」或「精确等于 `bytes=0-`」**，其余一切 `Range` 请求（包含后缀范围 `Range: bytes=-128`、偏移 `bytes=N-`、`bytes=N-M`）一律直接返回 `416 Range Not Satisfiable`，严禁为探测请求重复拉起 `lxserver` FFmpeg 转码槽；同时代理响应头主动输出 **`Accept-Ranges: none`**，尽量抑制 `mediaplayer` 后续尾部探测。
   * 采用固定 `16 KB` 缓冲边收边发（`MSG_NOSIGNAL`），零落盘。
3. **曲目级双向 `shutdown` 抢占与墙钟首字节回调**：
   * 切换新曲目（新 `stream_token`）或停播时，对旧流的 `TurnCancelToken` 调用 `Cancel()` **并同步 `::shutdown(lx06_fd, SHUT_RDWR)`**，毫秒级释放阻塞中的下游写与上游 `lxserver` 转码槽；
   * 当代理向 LX06 **成功写出首块有效 MP3 音频字节**时，触发 `on_first_audio_sent(token)` 回调，供 `MusicManager` 记录精确墙钟零点 `first_audio_sent_at`，彻底剔除云端搜源与转码冷启动延迟（2~4 s）导致的续播偏移。

### 5.3 `MusicManager` 状态机、本地意图与续播熔断

1. **本地 0 ms 快捷意图（`TryHandleLocalIntent`）**：
   * 仅在 `MusicManager::IsActive()`（`kPlaying` / `kSuspendedByVoice` / `kPaused`）且短句（`<= 24 B`）时触发：
     * `下一首 / 切歌 / 换一首 / 跳过这首` → `Next()` → `kTurnToIdle`
     * `上一首 / 上一曲 / 回到上一首` → `Previous()` → `kTurnToIdle`
     * `暂停播放 / 暂停音乐 / 先暂停` → `Pause()`（记墙钟 `elapsed_sec` + 异步 `mphelper pause`）→ `kTurnToIdle`
     * `继续播放 / 恢复播放 / 继续放歌 / 接着放` → `Resume()`（**统一走 `timeOffset` 重拉流**，不调用已证伪的 `mphelper play`）→ `kTurnToIdle`
     * `停止播放 / 别放了 / 关掉音乐 / 不听了` → `Stop()` + 短退出音 → `kTurnToIdle`
   * 单独说“再见 / 拜拜 / 退下 / 没事了”仍交由系统级 `kExit` 处理（只退对话不清空音乐队列）。
2. **LLM 工具定义（仅注册 2 个精简 Tool）**：
   * `music_play`（`play_wait_cue = true`）：参数 `{ mode: "song|playlist|artist|random", query: string }`；成功命中后将待播曲目存入 `pending_play_` 并返回 `ToolReplyPolicy::kShortCircuitToIdle` + `has_deferred_commit = true`，交由 `FsmActorThread` 原子触发 `CommitDeferredAction`。
   * `music_control`（`play_wait_cue = false`）：参数 `{ action: "pause|resume|next|prev|stop|status|set_volume|sleep_timer", value?: int }`；其中 `status` 走 `kNormalTts` 由豆包口语回答当前歌名，其余播控/精确音量/睡前定时关播通过 `SendUbusCallAsync("mediaplayer", ...)` 执行。
3. **单向语音事件与保守续播原则（修复 `idle_timeout` 闭环）**：

| 宿主事件 | `MusicManager` 内部动作 |
| :--- | :--- |
| `OnVoiceStart` | `CascadeApp` 唤醒瞬间已发 `SendMphelperPause()`；若当前处于 `kPlaying`，切至 `kSuspendedByVoice`，按 `elapsed_sec = base_offset_sec + (now - first_audio_sent_at)` 锁存进度，并置位 `resume_after_session = true` |
| 本轮触发任意音乐本地意图或工具 | 立即置位 `resume_after_session = false` |
| `OnVoiceEnd(reason, turn_in_wake)` | **精确保守恢复**：<br>• 若 `reason == "idle_timeout" && turn_in_wake >= 1`（正常查天气/闲聊后追问窗自然超时）且 `resume_after_session == true` → 触发异步 `timeOffset` 重拉流原位续播；<br>• 若 `reason == "idle_timeout" && turn_in_wake == 0`（误唤醒或喊完未说话）→ 保守清零不续播；<br>• 若 `reason` 为 `kws_exit` / `local_exit` → 清零不续播 |
| `OnNativeYield` / `OnStopKey` / `OnClientDisconnect` | 立即 `DiscardDeferredAction()`，清零 `resume_after_session = false`，将状态切为 `kPaused`（`StopKey` 切 `kStopped` 并停止代理流） |

4. **自动续播与故障熔断（`status=3` 与 `status=0` 严格分离 + 无锁轮询）**：
   * **无锁约束**：`MusicMonitorThread` 在发起 `CallUbusSync("mediaplayer", "player_get_play_status", "{}")` 前必须先释放 `mu_`，拿到结果后再加锁核对 `play_gen` 与状态，严禁阻塞 `FsmActorThread` 的 `OnVoiceStart()`。
   * **三节点低频探测**：
     1. **起播确认点（起播后第 4 秒）**：校验代理 `bytes_sent > 0` 且 LX06 `status == 1`；否则计入单曲起播失败。
     2. **播放期低频巡检（每 15 秒一次）**：及时感知用户在米家 App/物理键的外部停播（`status == 0`），并兜底在线音源元数据时长虚高导致的提前曲终（`status == 3`）。
     3. **曲终高频窗口（距剩余时长 `remaining_sec = max(10, track.duration_sec - base_offset_sec)` 结束前 5 秒起，每 2 秒一次）**。
   * **严格状态分流**：
     * **`status == 3`（自然播完）** → 自动推进队列下一首；
     * **`status == 0`（停止/外部暂停）** → 视为外部主动停止，同步将 `MusicManager` 置为 `kStopped` 并停轮询，**严禁幽灵切歌**；
     * **`status == 1`** → 持续播放，稳定播放超过 10 秒自动清零 `consecutive_failures`。
   * **三连败熔断**：单曲失败自动跳过下一首并 `consecutive_failures++`；**连续失败达 3 次立刻清空队列、切 `kStopped` 并终止自动连播**。

---

## 6. 配置规范与可观测性设计

### 6.1 `cascade.ini` 插件配置段（`0600` 权限，密钥统一纳入 `MaskSecret`）

现有 `[weather]`、`[web_search]` 保持向后兼容，新增 `[music]` 配置段（后续二期插件按 `[ir_remote]`、`[alarm]`、`[mijia]`、`[mcp.<name>]` 同模式扩展）：

```ini
# --- 插件：音乐能力（直连 lxserver Subsonic + AX5 局域网流式代理，默认关闭） ---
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
# 唤醒完成正常对话退回 IDLE 后，是否通过 timeOffset 原位恢复之前被打断的音乐
resume_after_chat = true
# 元数据请求与建连超时（音频流单次读写空闲超时固定 30s）
request_timeout_ms = 8000
```

**云端 `lxserver` 推荐环境变量**：
* `SUBSONIC_ONLINE_SEARCH=true`
* `SUBSONIC_ONLINE_SEARCH_MODE=fallback`（本地/缓存秒中，未命中再回退五平台在线搜源）
* `SUBSONIC_TRANSCODE_MAX_CONCURRENT=4`（防止快速切歌占满默认 2 个转码槽）
* `LX_READ_THROUGH_CACHE=true`（常听曲目自动缓存，越听越快）

### 6.2 日志脱敏、配置写回保活与控制台集成

* **全链路日志脱敏**：`SubsonicClient` 与 `MusicStreamProxy` 严禁打印 `t=`、`s=`、`p=`、`password` 明文。
* **配置原子写回闭环（一期必做）**：同步扩展 `SaveCascadeConfigAtomic` 与 `AdminHttpServer`（`HandleGetConfig` / `HandlePostConfig`），完整序列化 `[music]` 并对 `password` 实行 `MaskSecret` 脱敏保活，确保手机端保存人设或灵敏度时绝不冲掉 `[music]` 配置。
* **控制台插件化扩展**：`AdminHttpServer::HandleStatus()` 聚合 `PluginHost::CollectStatusSnapshots()` 挂载在 `plugins` 字段下；`HandleAction()` 优先透传 `PluginHost::DispatchAdminAction(action, req)`，二期只需极少量前端卡片即可展示播放状态、红外遥控按钮或闹钟列表。
* **`TurnTrace` 埋点**：自动记录插件触发的 `tool_name`、`tool_ms` 与 `local_intent` 标签。

---

## 7. 代码改造清单与分阶段实施路线

### 7.1 模块改造清单（一期：通用 RPC 底座 + 插件内核 + `MusicPlugin`）

| 层次 | 文件路径 | 动作 | 核心改造内容 | 预估增量 |
| :--- | :--- | :--- | :--- | :--- |
| **L1 底座** | `xiaoai-plus/src/bridge/protocol.hpp` | 修改 | 新增通用 `kUbusCallReq(0x26)`、`kUbusCallResp(0x27)` 帧编码结构 | ~35 行 |
| **L1 底座** | `xiaoai-plus/src/device/device_control.{hpp,cpp}` | 修改 | 新增 `ExecuteUbusAllowedBounded`（对象白名单 + `1..5s` 钳位 + `\0` 检查 + `posix_spawn("/bin/ubus")`） | ~95 行 |
| **L1 底座** | `xiaoai-plus/src/bridge/lx06_bridge_main.cpp` | 修改 | 新增独立 `UbusWorkerThread` 消费 `kUbusCallReq` + 断链 `PauseMphelperBounded()` 保底 | ~55 行 |
| **L1 底座** | `xiaoai-plus/src/bridge/ax5_bridge_server.{hpp,cpp}` | 修改 | 新增 `SendUbusCallAsync` 与独立等待槽 `CallUbusSync` | ~85 行 |
| **L2 内核** | `xiaoai-plus/src/cascade/plugin_iface.hpp`<br>`xiaoai-plus/src/cascade/plugin_host.{hpp,cpp}` | 新增 | 定义 `ICapabilityPlugin`、`PluginHostContext`、`PluginHost`（注册、本地意图分发、工具聚合、事件广播、控制台扩展） | ~240 行 |
| **L2 内核** | `xiaoai-plus/src/cascade/weather_plugin.{hpp,cpp}`<br>`xiaoai-plus/src/cascade/web_search_plugin.{hpp,cpp}` | 新增/重构 | 将既有 `WeatherClient` 与 `WebSearchClient` 薄包装收编进 `ICapabilityPlugin`，清除 `OpenAiSseLlm` 硬编码分支 | ~100 行 |
| **L2 内核** | `xiaoai-plus/src/cascade/https_stream_client.{hpp,cpp}` | 修改 | 新增 `GetBinaryStreamFollowRedirect`（拆分建连 8s / 读写空闲 30s 超时、3 跳 302、chunked 解码、不回池） | ~120 行 |
| **L2 内核** | `xiaoai-plus/src/cascade/llm_provider.hpp`<br>`xiaoai-plus/src/cascade/llm_openai_sse.{hpp,cpp}`<br>`xiaoai-plus/src/cascade/cascade_app.{hpp,cpp}` | 修改 | 接入 `PluginHost`：动态 Tool 装配、`play_wait_cue`、`ShortCircuitToIdle`、`FsmActorThread` 原子 `CommitDeferredAction` 与单向事件通知 | ~190 行 |
| **L2 内核** | `xiaoai-plus/src/cascade/cascade_config.{hpp,cpp}`<br>`xiaoai-plus/src/cascade/admin_http_server.{hpp,cpp}`<br>`xiaoai-plus/src/cascade_main.cpp` | 修改 | `[music]` 配置解析 + `SaveCascadeConfigAtomic` 脱敏写回保活 + `PluginHost` 装配与控制台状态透传 | ~160 行 |
| **L3 音乐** | `xiaoai-plus/src/cascade/subsonic_client.{hpp,cpp}` | 新增 | OpenSSL MD5 鉴权、`search3` 过滤排序、`getPlaylists` 按需缓存、`getSimilarSongs2`、`stream.view` 构造 | ~280 行 |
| **L3 音乐** | `xiaoai-plus/src/cascade/music_stream_proxy.{hpp,cpp}` | 新增 | 独立 LAN Socket、IP+曲目期 Token 校验、16 KB 缓冲、`Range` 白名单（拦截 `bytes=-128`）+ `Accept-Ranges: none`、双向 `shutdown` 抢占、`on_first_audio_sent` 回调 | ~280 行 |
| **L3 音乐** | `xiaoai-plus/src/cascade/music_plugin.{hpp,cpp}` | 新增 | 实现 `ICapabilityPlugin`：队列/历史、`MusicMonitorThread`（无锁 `CallUbusSync`、`status=3` vs `0` 严格分流、`remaining_sec` + 15s 巡检）、墙钟 `timeOffset` 续播、3 连败熔断 | ~350 行 |
| **测试** | `xiaoai-plus/tests/cascade_offline_tests.cpp` | 修改 | 覆盖插件宿主调度、配置写回保活、Subsonic 过滤、代理 302/`bytes=-128` 416/抢占、`idle_timeout` + `turn_in_wake_` 恢复矩阵、`status=3` vs `0` 分流、3 连败熔断 | ~280 行 |

> **总体增量预估**：AX5 静态二进制增量约 `180–280 KB`，运行期 `VmRSS` 增量 `< 2 MB`；LX06 二进制增量 `< 20 KB`，运行期 `VmRSS` 增量 `0 MB`。

### 7.2 分阶段实施与门禁验收

* **Phase 0：LX06 真机前置探针（已完成 ✅）**
  * 已在 LX06（`192.168.31.85`，固件 `1.94.13`）实测确认：`ubus player_play_url` 播放带/不带 `Content-Length` 的 192 kbps MP3 均正常清晰出声；与 `aplay 24kHz` 交替共存 `rc=0` 无 ALSA 冲突；锁定 `status=1`（播放中）/ `status=3`（自然播完）/ `status=0`（停止或 `mphelper pause`）/ `status=2`（原厂暂停）；确认 `mediaplayer`（`UA=xiaoai`）起播会发 2~3 次 `GET + Range` 且 `mphelper pause` 后不可通过 `mphelper play` 恢复。
* **Phase 1：插件宿主内核 + `MusicPlugin` 离线闭环**
  * 严守 `[music] enabled = false` 默认零侵入；
  * `XIAOAI_CASCADE_HOST_TESTS=ON` 全量通过 `cascade_offline_tests` 与既有 `offline-tests.sh`（既有对话、天气、联网搜索、打断、管理台零回归）。
* **Phase 2：交叉编译与 LX06 + AX5 真机联合验收**

| 验收场景 | 硬性通过标准 |
| :--- | :--- |
| **冷/热态语音点歌** | 喊“豆包豆包，放周杰伦的稻香”→ 0 ms 播“稍等”→ `join_tool_drain()` 播完“稍等”后无缝起播，**无小爱抢话、无尾音叠播**，熄灯回 `IDLE` 不误收歌词 |
| **自动续播与外部停播分流** | 自然播完（`status=3`）后 3 秒内自动切相似歌；手动停播/外部停止（`status=0`）立刻切 `kStopped` **绝不幽灵切歌**；`下一首/停止播放/暂停/继续` 走本地 0 ms 拦截 |
| **短/长对话恢复与误唤醒防抖** | 放歌第 40 秒唤醒查天气，答完 8 秒追问窗 `idle_timeout`（`turn_in_wake=1`）自动通过 `timeOffset` 从 40 秒附近续播；误唤醒未说话 `idle_timeout`（`turn_in_wake=0`）不触发误播；喊“小爱同学”立即让位不抢播 |
| **异常与断链对抗** | 断外网或云端 500：连败 3 首熔断停播；直接 `kill` AX5：LX06 音乐 3 秒内自动暂停，重连无僵尸态 |
| **双端资源红线** | 连续播歌 2 小时（`ch7` 持续触发 `SubbandAec`）：LX06 `VmRSS <= 4 MB`、`/data >= 6 MB`、`dropped_up_frames == 0`；AX5 净可用内存 `>= 35 MB`、`/data >= 10 MB` 且零写入；Web 控制台保存人设不丢失 `[music]` 配置 |

* **Phase 3：插件生态扩展（LX06 零改动，纯改 AX5）**
  * 按需依次上线 `IrRemotePlugin`（红外学习与发射）、`AlarmPlugin`（原厂守护闹钟）、`MijiaSilentPlugin`（静默米家控设备）与 `ExternalMcpPlugin`（Home Assistant 等外部 MCP 桥接）。

---

## 8. 架构权衡与替代路线对比

### 8.1 为什么选择“静态内建 + 外部 HTTP/MCP”而非脚本引擎或 `.so` 动态插件？

| 插件形态 | 优点 | 在 Redmi AX5 上的本质代价 | 结论 |
| :--- | :--- | :--- | :--- |
| **静态内建 C++ + 外部 HTTP/MCP（本文方案）** | 零新运行时依赖；核心插件 0 进程通信开销；二进制增量仅百 KB；静态链接兼容 AX5 `musl` 系统；外部生态通过标准 HTTP/MCP 无上限扩展 | 新增内建插件需重新交叉编译 AX5 单一二进制 | **最契合 AX5 190 MB RAM / 10 MB 闪存红线** |
| **内嵌 QuickJS / Lua 脚本引擎** | 可热更新脚本 | 需引入解释器与 C++ 绑定层、处理异步 I/O 沙盒与内存泄漏，对 AX5 过于沉重 | 不选 |
| **`dlopen` 动态 `.so` 插件** | 可单独分发 `.so` | 与当前 `-static` 全静态 ARMv7 交叉编译链冲突（AX5 为 `musl` 而工具链为 `glibc`），ABI 维护成本高 | 不选 |

### 8.2 音乐播放链路替代路线备选

| 路线 | 核心原理 | 优点 | 代价 / 备选定位 |
| :--- | :--- | :--- | :--- |
| **路线 A（一期主方案）**<br>AX5 HTTP 代理 + LX06 `ubus mediaplayer` | AX5 承接 HTTPS/302/鉴权并代理局域网 HTTP MP3，LX06 通过通用 `ubus` RPC 复用原厂播放器 | LX06 **0 新增解码内存**；Wi-Fi 下行仅 `192 kbps`；天然与小爱共享音频焦点 | 依赖原厂 `mediaplayer` 状态机（已通过 Phase 0 实测摸清全部行为特征） |
| **路线 B（终极纯 PCM 备选）**<br>AX5 端解码（`dr_mp3`）→ 复用 `0xA55A` 给 `aplay` | AX5 单头文件 `dr_mp3` 实时解码并重采样至 24 kHz PCM 走现有 `0xA55A` 信用流控 | 全系统唯一播放器（`aplay`），毫秒级掌握进度与打断 | AX5 增加解码 CPU，Wi-Fi 下行升至 `384 kbps`；**若长期压测发现原厂 `mediaplayer` 偶发卡死，只需替换 `MusicPlugin` 内部播放后端，上层插件契约与业务代码 100% 复用** |
| **路线 C（`XiaoMusic` 云端模式）** | 走小米云 `MiNA /remote/ubus` + 轮询对话记录 | 免 Root | 高延迟、强依赖小米账号 Cookie、易与小爱抢话；对已 Root 的 LX06 属于舍近求远 |
| **路线 D（DLNA 投屏）** | 利用 `mediaplayer` 内置 DLNA Renderer | 局域网标准协议 | 哑终端被动投屏，难与豆包本地唤醒/打断/上下文深度联动 |
