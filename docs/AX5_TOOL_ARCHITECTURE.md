# LX06 + Redmi AX5 通用 Tool 平台与 Agent Tool Harness 架构设计

> **定位**：面向 `gofreehj/lx06-xiaomi-doubao` 主力级联架构（`xiaoai_cascade_server` + `lx06_audio_bridge`）的平台演进与重构方案。将系统从“硬编码单点工具（`weather` / `web_search`）”升级为 **「L1 LX06 冻结硬件底座 + L2 AX5 Tool 宿主与 Agent Tool Harness 治理内核 + L3 业务 Tool 生态」**：
> - 先以 **Phase 1A 零行为回归重构**将既有 `weather` 与 `web_search` 收编至统一的 `ToolRegistry` + `ToolHarness` 治理管道，彻底清除 `OpenAiSseLlm` 中的业务硬编码；
> - 再以 **Phase 1B** 落地通用白名单 `ubus` RPC 底座与标杆参考实现 **`MusicTool`**（直连云端 `lxserver` Subsonic + AX5 局域网单流代理）；
> - 后续红外、闹钟、静默米家及 Home Assistant MCP 等能力均按同一 Tool Harness 契约增量扩展，LX06 端终身零改动。

---

## 1. 架构目标与工程红线

### 1.1 平台演进目标

1. **端侧一次升级、终身冻结（Hardware Abstraction Freeze）**
   * 不在 LX06 音箱端硬编码音乐、红外、闹钟等任何业务逻辑，也不在端侧引入 JSON 解析器或外部网络栈。
   * 将 LX06 抽象为纯粹的 **“6 麦拾音前端 + 24 kHz 音频输出 + 受控白名单 `ubus` RPC 执行器”**；后续所有新能力迭代 100% 在 AX5 端完成。
2. **完整的嵌入式轻量 Agent Tool Harness 治理（Tool Registration & Execution Governance）**
   * 建立集中式 **`ToolRegistry`**（命名规范、全局唯一校验、启停隔离、Schema 标准化与 Prompt Token 预算约束），取代分散在 `OpenAiSseLlm`、`CascadeApp` 中的 `if/else` 工具硬编码。
   * 建立六段式 **`ToolHarness` 执行中间件管道**，统一强制执行 **调用预算准入 → Schema 前置强校验 → 副作用分级与状态守卫 → 过渡音/超时/故障隔离 → 输出截断与凭据脱敏 → 统一 `TurnTrace` 埋点**，确保未来接入任意有副作用硬件 Tool 或外部 MCP Tool 时系统可控、可观测、不崩溃。
   * 统一横切 **0 ms 本地快路径意图拦截（`LocalIntent`）**、**FSM 单向生命周期通知**、**配置原子写回保活** 与 **Web 控制台状态/动作扩展**。
   * 预留 **双模 Tool 扩展**：核心低延迟/硬件强相关能力采用 **静态内建 C++ Tool（Builtin Tool）**；远端生态（Home Assistant MCP、NAS 自动化服务）采用 **外部 HTTP / Streamable MCP 桥接 Tool（External Tool）**。
3. **存量 Tool 先行收编 + 标杆 `MusicTool` 落地**
   * **Phase 1A** 先拿现网已跑通的 `get_weather` 和 `web_search` 验证整套 Tool Harness 内核，保证既有配置与 E2E 基准测试 100% 零回归；
   * **Phase 1B** 落地一期标杆 `MusicTool`，绕过小米云端 MIoT 与小爱抢话，实现本地+五平台全网搜歌、歌单/相似歌自动连播与墙钟 `timeOffset` 原位续播。

### 1.2 硬性资源与架构红线（继承现有基线）

* **LX06 音箱端（115 MB RAM，无 Swap）**：
  * 不新起常驻解码进程，直接复用原厂常驻 `mediaplayer`；
  * `lx06_audio_bridge` 静态二进制红线 **`<= 2.5 MB`**，运行期 **`VmRSS <= 6 MB`**，`/data` 剩余空间 **`>= 6.0 MB`**；
  * 零 Shell 拼接执行，严格 `ubus` 对象白名单 + 参数强校验。
* **Redmi AX5 路由器端（190 MB RAM，`/data` 与 `/etc` 共卷 `ubi1_0`）**：
  * **零新增第三方依赖**（不引入 Lua/QuickJS/dlopen `.so` 等重型扩展运行时，完全复用既有 `OpenSSL`、`nlohmann_json`、`spdlog`、`HttpsStreamClient`）；
  * 所有扩展 Tool 默认遵循 **`enabled = false` 零侵入原则**（未启用时不启线程、不注册工具、不占内存、不发新帧）；
  * 音频代理严格**零落盘**（禁止向 `/data` 或 `/tmp` 写缓存文件）；AX5 净可用内存维持 **`>= 35 MB`**，`/data` 剩余 **`>= 10 MB`**。
* **并发与状态真源边界**：
  * `Ax5BridgeServer::ClientReadLoop` 与 `CascadeApp::FsmActorThread` **严禁**执行任何同步网络 I/O、同步 `ubus` 等待或持锁阻塞调用；
  * Tool 内部同步调用 `CallUbusSync` 时**严禁持有会被 `FsmActorThread` 竞争的互斥锁**，确保语音唤醒与打断始终处于毫秒级响应；
  * 长连接流媒体代理独立于单线程阻塞式的 `AdminHttpServer`，避免长音频流卡死 Web 控制台。

---

## 2. 三层平台总体架构与线程模型

```text
┌────────────────────────────────────────────────────────────────────────────┐
│                     L3 · 业务能力 Tool 生态 (Capability Tools)              │
├──────────────────────────────┬─────────────────────────────────────────────┤
│ 静态内建 C++ Tool (零额外开销) │ 外部桥接 Tool (三期扩展, HTTP / MCP)         │
│ · [Phase 1A收编] WeatherTool  │ · ExternalMcpTool (Home Assistant 等)       │
│ · [Phase 1A收编] WebSearchTool│ · CustomWebhookTool (NAS / 自动化脚本)      │
│ · [Phase 1B标杆] MusicTool    │                                             │
│ · [二期] IrRemoteTool (红外)   │                                             │
│ · [二期] AlarmTool (原厂闹钟)  │                                             │
│ · [二期] MijiaSilentTool      │                                             │
└──────────────────────────────┴──────────────────────┬──────────────────────┘
                                                      │ 统一契约 ITool
                                                      ▼
┌────────────────────────────────────────────────────────────────────────────┐
│        L2 · Redmi AX5 Tool 宿主与 Agent Tool Harness 内核 (xiaoai_cascade)  │
├────────────────────────────────────────────────────────────────────────────┤
│ · ToolHost + ToolRegistry                                                  │
│     统一注册/唯一性检查/启停隔离/Prompt预算约束/生命周期事件广播               │
│ · ToolHarness 六段式执行中间件管道:                                          │
│     [1]预算准入 -> [2]Schema强校验 -> [3]副作用守卫 ->                        │
│     [4]过渡音/超时/故障隔离 -> [5]4KB截断脱敏 -> [6]TurnTrace统一埋点         │
│ · LocalIntentRouter ──► 系统级快路径 + Tool TryHandleLocalIntent (0ms免LLM) │
│ · OpenAiSseLlm      ──► 零业务if/else, 纯驱动 ToolRegistry & ToolHarness    │
│ · CascadeApp(4态FSM)──► 唯一状态真源, 原子 CommitDeferredAction + 单向通知   │
│ · AdminHttpServer   ──► 统一透传Tool配置(脱敏原子写回) / 状态快照 / 控制动作  │
│ · 基础设施服务: HttpsStreamClient(全局SSL_CTX) / MusicStreamProxy(:8089)    │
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

在 `xiaoai_cascade_server` 既有固定核心线程（`BridgeReadLoop`、`BridgeWriteLoop`、`AudioFrontThread`、`FsmActorThread`、`TurnPipelineThread`）之外，各 Tool 仅在 `enabled == true` 时按需持有极简受控线程：

1. **LX06 `UbusWorkerThread`（1 条常驻轻量线程）**：专门消费 `kUbusCallReq(0x26)`，单次本地 `ubus` 仅 `5~15 ms`，与可能合法阻塞 8～30 秒的 `ControlLoop`（`kAudioDrain` / `kSayRepeat`）物理隔离，消除控制队列互相饥饿。
2. **AX5 `MusicStreamProxy`（仅 `MusicTool` 启用时：1 条监听 + 至多 1 条活跃透传线程）**：与单线程 `AdminHttpServer` 物理隔离，单曲目级抢占，固定 16 KB 缓冲零落盘。
3. **AX5 `MusicMonitorThread`（仅 `MusicTool` 启用时：1 条条件变量驱动线程）**：仅在 `kPlaying` 态工作（`IDLE` / 语音挂起态 0% CPU），无锁执行本地 `CallUbusSync` 巡检。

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

后续全部能力均以 AX5 Tool 形态增量上线，**LX06 永远 0 改动**：

| 演进阶段 | `ubus` 对象 | 核心方法（LX06 `1.94.13` 已核验） | 对应 AX5 Tool 能力 |
| :--- | :--- | :--- | :--- |
| **Phase 1B（标杆）** | `mediaplayer` | `player_play_url` / `player_play_operation` / `player_get_play_status` / `player_set_volume` / `player_set_shutdown_timer` | `MusicTool`：全网点歌、歌单/相似歌连播、原位续播、精确百分比设音量（0~100）、睡前定时停播 |
| **Phase 3 扩展** | `ir_agent` | `learn` / `learn_stop` / `read` / `play` / `play_batch` | `IrRemoteTool`：LX06 Pro 万能红外遥控（纯本地语音控传统空调/电视/风扇，断外网可用） |
| **Phase 3 扩展** | `alarm` | `alarm_create` / `alarm_query` / `alarm_delete` / `micmute` / `chime_hourly_set` | `AlarmTool`：原厂守护级持久化闹钟、倒计时提醒、定时闭麦、整点报时 |
| **Phase 3 扩展** | `mibrain` | `ai_service {"nlp_text":"...","nlp_execute":1,"tts_play":0}` | `MijiaSilentTool`：静默借道原厂小爱控全屋米家设备（小爱后台执行不插嘴，由豆包回复） |
| **Phase 3 扩展** | `mibt` / `linein` / `nightmode` / `sound_effect` / `qplayer` | 蓝牙连接与唤醒、AUX 切换、夜间勿扰、EQ 音效、不中断音乐的 `.opus` 提示音 | `DeviceHardwareTool`：完整音箱硬件管控 |

### 3.4 AX5 端 `Ax5BridgeServer` RPC 接口规范

* `void SendUbusCallAsync(const std::string& obj, const std::string& method, const std::string& args_json, uint8_t timeout_sec = 2)`：纯异步入队 `tx_ctrl_queue_`，永不阻塞调用线程（允许在 `FsmActorThread` 中调用）。
* `UbusCallResult CallUbusSync(const std::string& obj, const std::string& method, const std::string& args_json, uint8_t timeout_sec = 2)`：使用独立于 `Drain/SayRepeat` 的等待槽（按 `seq` 映射），支持超时与断链即刻唤醒。**硬约束：禁止在 `FsmActorThread` 或持有 Tool 业务主锁时调用 `CallUbusSync`。**

---

## 4. L2 AX5 Tool 宿主与 Agent Tool Harness 治理内核

本章将原本零散的“工具调用”升级为完整的嵌入式 **Agent Tool Harness**（`tool_iface.hpp`、`tool_harness.{hpp,cpp}`、`tool_host.{hpp,cpp}`），确保所有内建 Tool 与未来外部 MCP Tool 在**注册、校验、执行、收口、观测**五个环节受到同等硬约束。

### 4.1 统一 Tool 契约（`xiaoai-plus/src/cascade/tool_iface.hpp`）

```cpp
namespace xiaoai_plus::cascade {

// Tool 副作用等级（由 ToolHarness 执行不同的守卫与审计策略）
enum class ToolSideEffect {
  kReadOnly,          // 纯只读查询（天气、联网搜索、查播放状态）：无设备状态副作用
  kDeviceStateChange, // 变更音箱/外设状态（点歌、切歌、调音量、发红外、设闹钟）：须受取消与 NativeBlocked 守卫
  kPrivileged,        // 高敏/破坏性操作预留：默认拒绝，需显式配置放行
};

// Tool 执行后的语音流水线收口策略
enum class ToolReplyPolicy {
  kNormalTts,          // 正常进入 Round 1 LLM 生成并 TTS 播报
  kShortCircuitToIdle, // 跳过 Round 1 LLM 与 TTS，写入精简历史后由 FSM 原子提交并退回 IDLE
};

// 声明式 Tool 规格（Harness 校验、路由、预算与过渡音的唯一真源）
struct ToolSpec {
  std::string name;               // 强约束 ^[a-z][a-z0-9_]{1,47}$，全局唯一
  std::string description;        // 简洁中文描述（单 Tool 上限 240 字节，控 TTFT）
  nlohmann::json parameters;      // 标准 JSON Schema (type=object, properties, required, enum, minimum/maximum, maxLength)
  ToolSideEffect side_effect{ToolSideEffect::kReadOnly};
  bool play_wait_cue{false};      // 触发时是否立即 0ms 播报内存预热“稍等”过渡音
  bool requires_deferred_commit{false}; // true 时 Execute 仅做 Prepare，必须由 FsmActorThread 原子 Commit
  int timeout_ms{6000};           // 单次调用超时（Harness 钳位在 [500, 12000] ms）
  size_t max_output_bytes{4096};  // 返回值字节预算上限（Harness 强制截断）
};

struct ToolResult {
  bool ok{false};
  std::string error_code;         // 标准错误码："" / "invalid_args" / "timeout" / "cancelled" / "not_found" / "upstream_error" / "blocked"
  std::string tool_output_json;   // 喂回 Round 1 LLM 的结构化 JSON
  ToolReplyPolicy reply_policy{ToolReplyPolicy::kNormalTts};
  std::string history_summary;    // ShortCircuit 模式下写入多轮上下文的精简摘要
  bool has_deferred_commit{false};// 本次调用是否产生了待 FSM 原子提交的挂起动作
};

// Harness 自动产出的单次 Tool 执行观测记录（直接写入 TurnTrace）
struct ToolExecutionRecord {
  std::string tool_name;          // 具体函数名（如 "music_play" / "get_weather"）
  std::string owner_name;         // 归属 Tool 模块名（如 "music" / "weather"）
  ToolSideEffect side_effect{ToolSideEffect::kReadOnly};
  bool validation_ok{true};
  bool ok{false};
  bool truncated{false};
  int latency_ms{0};
  size_t output_bytes{0};
  std::string error_code;
};

struct LocalIntentHit {
  bool handled{false};
  bool exit_to_idle{false};
  bool play_exit_cue{false};
  std::string intent_label;
};

enum class VoiceLifecycleEvent {
  kVoiceStart,
  kVoiceEnd,
  kNativeYield,
  kStopKey,
  kClientDisconnect,
};

struct VoiceEndMeta {
  std::string reason;
  uint32_t turn_in_wake{0}; // 复用 CascadeApp::turn_in_wake_ 区分正常对话超时与误唤醒超时
};

struct ToolHostContext {
  std::shared_ptr<IBridgeAdapter> bridge;
  std::shared_ptr<HttpsStreamClient> http;
  const CascadeConfig* config{nullptr};
};

// 统一能力 Tool 接口（一个 ITool 单元可声明 1..N 个 LLM ToolSpec，并可挂载本地意图与生命周期）
class ITool {
 public:
  virtual ~ITool() = default;

  virtual const char* Name() const = 0;
  virtual bool Enabled() const = 0;

  virtual bool Init(const ToolHostContext& ctx, std::string* error) = 0;
  virtual bool Start() { return true; }
  virtual void Stop() {}

  // 1. 0ms 本地快路径拦截
  virtual LocalIntentHit TryHandleLocalIntent(const std::string& normalized_text,
                                              const std::string& raw_text) {
    (void)normalized_text; (void)raw_text;
    return {};
  }

  // 2. LLM Tool 声明与执行（入参 validated_args 已通过 ToolHarness Schema 强校验）
  virtual std::vector<ToolSpec> Specs() const { return {}; }
  virtual std::string SystemPromptHint() const { return {}; }
  virtual ToolResult Execute(const std::string& tool_name,
                             const nlohmann::json& validated_args,
                             int effective_timeout_ms,
                             TurnCancelToken* cancel) {
    (void)tool_name; (void)validated_args; (void)effective_timeout_ms; (void)cancel;
    return {};
  }

  // 3. 两阶段提交（仅由 FsmActorThread 在校验 turn_id 与 !NativeBlocked() 后调用，必须非阻塞）
  virtual void CommitDeferredAction(uint64_t turn_id) { (void)turn_id; }
  virtual void DiscardDeferredAction() {}

  // 4. 单向生命周期事件订阅（由 FsmActorThread 通知，必须极速非阻塞）
  virtual void OnVoiceEvent(VoiceLifecycleEvent ev, const VoiceEndMeta& meta = {}) {
    (void)ev; (void)meta;
  }

  // 5. Web 控制台扩展点
  virtual nlohmann::json StatusSnapshot() const { return nullptr; }
  virtual std::optional<nlohmann::json> HandleAdminAction(const std::string& action,
                                                          const nlohmann::json& payload) {
    (void)action; (void)payload;
    return std::nullopt;
  }
};

}  // namespace xiaoai_plus::cascade
```

### 4.2 `ToolRegistry` 注册表硬约束

在服务启动装配阶段，`ToolHost::RegisterTool(std::shared_ptr<ITool>)` 将所有已启用 Tool 的 `Specs()` 编译为只读的 `ToolRegistry` 索引表，并强制执行 5 条注册期不变式：

1. **命名规范校验**：函数名必须匹配 `^[a-z][a-z0-9_]{1,47}$`，不合规则启动校验直接拒绝（Fail-Fast），防止不同 LLM 服务商因非法 function name 报 HTTP 400。
2. **全局唯一防覆盖**：任意两个 `ITool` 注册同名函数立即报错拒绝启动，杜绝隐式覆盖导致工具劫持。
3. **Schema 合法性预检**：启动时校验 `parameters` 必为 `{"type":"object","properties":{...}}` 且所有 `required` 键均存在于 `properties` 中，并将 `timeout_ms` 钳位至 `[500, 12000]`、`max_output_bytes` 钳位至 `[256, 8192]`。
4. **Prompt Token 预算护栏**：单条 `SystemPromptHint()` 限制不超过 `180` 字节，所有活跃 Tool 拼接后的总提示词不超过 `800` 字节、总导出函数数上限 `12` 个（语音级联场景防止工具过多拖慢首字 TTFT 并引发模型选型错乱）。
5. **只读快照导出**：注册完成后 `ToolRegistry` 转为不可变快照，并发读取无需加锁；`OpenAiSseLlm::BuildRequestBody()` 直接调用 `tool_host_->BuildOpenAiToolsJson()` 与 `tool_host_->BuildSystemPromptHints()`，**彻底零业务分支**。

### 4.3 `ToolHarness` 六段式执行中间件管道

每一次 LLM 发起 `tool_calls` 都必须经过 `ToolHarness::InvokeTurnTools(...)`，按固定 6 段管道受控执行：

```text
LLM tool_calls[]
  │
  ▼ [Stage 1] Admission & Budget Gate (单轮上限 <= 2 次 / 去重 / 禁用拦截 / 权限检查)
  │
  ▼ [Stage 2] Pre-Execution Schema Validator (JSON解析 + required + 类型 + enum + 长度/范围硬校验)
  │           └─ 失败 -> 直接返回 {"ok":false,"error_code":"invalid_args",...} (不进入业务 Tool)
  ▼ [Stage 3] Side-Effect & State Guard (检查 TurnCancelToken / kDeviceStateChange 检查 !NativeBlocked)
  │           └─ kPrivileged 未授权或已被打断 -> 直接拦截返回 error_code="blocked"/"cancelled"
  ▼ [Stage 4] Wait-Cue, Timeout & Fault Isolation
  │           · spec.play_wait_cue == true -> 触发 on_tool_start 0ms 播“稍等”
  │           · try/catch 隔离 Tool 异常, 透传钳位后的 effective_timeout_ms 与 TurnCancelToken
  ▼ [Stage 5] Output Budget & Secret Redaction
  │           · 统一脱敏 (屏蔽 api_key / password / Bearer / Subsonic t=&s=)
  │           · 超过 spec.max_output_bytes (默认4KB) 按 UTF-8 安全截断并包装合法 JSON
  ▼ [Stage 6] Unified Telemetry & Reply Policy Resolution
              · 自动写入 ToolExecutionRecord 至 TurnTrace 与结构化日志
              · 聚合 ToolReplyPolicy (出现 kShortCircuitToIdle 则标记跳过 Round 1 LLM/TTS)
```

各阶段硬规则明细：

| 阶段 | 核心约束规则 | 解决的真实隐患 |
| :--- | :--- | :--- |
| **1. 预算准入** | 单轮 `max_tool_calls_per_turn = 2`（超额直接截断并返回 `budget_exceeded`）；最大工具轮次 `max_tool_rounds = 1`；同轮内 `(name, canonical_args)` 重复调用直接去重复用结果；未知/未启用 Tool 直接回 `unknown_tool` | 防止弱模型幻觉一次吐出十几个并发调用或死循环调用，拖死 AX5 路由器并狂烧 API 费用 |
| **2. Schema 强校验** | 统一解析 `arguments` 字符串为 JSON Object，逐项校验：① `required` 必传且非空；② 字段类型匹配 `string / integer / number / boolean`；③ 若声明 `enum` 则必须严格命中；④ 字符串默认上限 `256` 字节（或按 `maxLength`），整数遵循 `minimum / maximum` | 消除每个 Tool 重复写脆弱 `try/catch` 参数解析；非法参数绝不进入业务代码，直接反馈给模型自纠或口语兜底 |
| **3. 副作用守卫** | `kReadOnly` 仅检取消；`kDeviceStateChange` 额外检 `!bridge->NativeBlocked()`；若 `spec.requires_deferred_commit == true`，强制要求 Tool 仅在 `Execute` 完成资源准备（Prepare），不得直接修改硬件播放状态，统一交由 `FsmActorThread` 原子提交 | 彻底杜绝“后台搜歌期间用户喊了‘小爱同学’，2 秒后后台线程仍把歌强行推到音箱盖过小爱”的竞态 |
| **4. 过渡音与隔离** | `play_wait_cue` 由 `ToolSpec` 声明驱动，不再在 `llm_openai_sse.cpp` 里硬编码工具名白名单；Tool 抛出的任意 `std::exception` 全部在 Harness 层兜底转为 `{ok:false, error_code:"tool_exception"}` | 单个 Tool 或未来外部 MCP 异常绝不会导致 `xiaoai_cascade_server` 进程崩溃 |
| **5. 截断与脱敏** | 输出超过 `max_output_bytes` 时按 UTF-8 字符边界截断（不劈断中文多字节字符）并包装为合法 JSON `{"ok":true,"truncated":true,"content":"..."}`；同时对 `Bearer `、`api_key`、`password`、`t=`/`s=` 等敏感子串做脱敏 | 防止外部检索/MCP 返回几十 KB 脏数据撑爆 6 轮上下文与 AX5 RAM，并杜绝凭据泄露给云端 LLM |
| **6. 统一埋点** | `ToolHarness` 自动计时并填充 `std::vector<ToolExecutionRecord>` 汇入 `TurnTrace`，同时保持旧字段 `trace.tool_name` / `trace.tool_ms` 向后兼容现有 Admin UI 与 E2E Bench 断言 | 所有新增 Tool 天然获得管理台与 E2E 延迟观测能力，零重复埋点代码 |

### 4.4 防撞车原子收口与双模扩展预留

1. **原子收口流程（`ExecuteTurnJob` → `FsmActorThread`）**：
   * 当 `ToolHarness` 返回 `reply_policy == ToolReplyPolicy::kShortCircuitToIdle`：
     1. `OpenAiSseLlm` 跳过 Round 1 LLM 请求，将 `history_summary` 写入多轮对话历史，向 `ExecuteTurnJob` 返回 `LlmResult{skip_tts=true, exit_to_idle=true, deferred_tool_owner=...}`；
     2. `ExecuteTurnJob` 先取消并 `ensure_tts_ready()` 安全 `join` 预连的 `tts_connect_thread`（防止悬空引用）；若本轮播过“稍等”过渡音（检查 **`tool_cue_played.load()`**），先执行 **`join_tool_drain()`** 排空 0.5 秒提示音；
     3. 投递 `FsmEvent{EventType::kTurnToIdle, job.turn_id, deferred_tool_owner}` 给 **`FsmActorThread` 单一状态真源**；
     4. `FsmActorThread` 校验 `ev.turn_id == cur_turn && !bridge_->NativeBlocked()` 通过后，熄灯切 `IDLE` 并调用 `tool_host_->CommitDeferredAction(ev.owner_name, ev.turn_id)`；若期间触发 `kNativeWake` / `kStopKey` / 新 `kKwsWake`，直接调用 `tool_host_->DiscardDeferredAction()`。
2. **双模扩展预留（`ExternalMcpTool`）**：
   * 三期仅需新增一个通用 `ExternalMcpTool : public ITool`（约 200 行 C++，复用 `HttpsStreamClient`），启动时向配置的远端 Streamable HTTP MCP Server（如 Home Assistant MCP）拉取 `tools/list` 映射为 `ToolSpec`（强制受 `ToolRegistry` 名称校验、`max_output_bytes=4096` 截断、单轮预算与 `kDeviceStateChange` 守卫约束），执行时转发 `tools/call`，即可在零改动核心代码的前提下接入外部生态。

### 4.5 存量 Tool 重构方案：`weather` 与 `web_search` 收编迁移（Phase 1A）

当前代码库中，`get_weather` 与 `web_search` 直接硬编码在 `llm_openai_sse.{hpp,cpp}` 与 `cascade_main.cpp` 中，存在 5 处耦合点。**Phase 1A 必须在不引入任何音乐代码的前提下，先完成这两大存量 Tool 的 Harness 化重构并跑通全量零回归验证**：

| 耦合位置（重构前现状） | 重构后目标形态（Phase 1A） |
| :--- | :--- |
| `OpenAiSseLlm` 构造函数硬编码注入 `WebSearchClient` 与 `WeatherClient` | 改为仅注入单一 `std::shared_ptr<ToolHost>`；`OpenAiSseLlm` 不再 `#include` 任何具体业务 Tool 头文件 |
| `BuildRequestBody()` 内用 `if (wt_on)` / `if (ws_on)` 手写 System Prompt 与 JSON Schema | 统一替换为 `tool_host_->BuildSystemPromptHints()` 与 `tool_host_->BuildOpenAiToolsJson()` |
| `StreamChat()` 内 `if (tc.name == "get_weather") ... else if (tc.name == "web_search") ...` 手动 `try/catch` 解析参数与计时 | 统一替换为单行 `tool_host_->Harness().InvokeToolCall(tc, cancel, on_tool_start, &records)` |
| `on_tool_start` 白名单硬编码 `tc.name == "get_weather" \|\| tc.name == "web_search"` | 由 `WeatherTool` / `WebSearchTool` 在各自 `ToolSpec` 中声明 `play_wait_cue = true`，由 Harness 自动驱动 |
| `cascade_main.cpp` 分别构造并散落传递 `weather_client` / `web_search_client` | 统一实例化 `ToolHost`，按顺序注册 `WeatherTool`、`WebSearchTool`（及 Phase 1B 的 `MusicTool`），统一调用 `InitAll()` / `StartAll()` / `StopAll()` |

**重构后的存量 Tool 声明契约（保持外部行为 100% 等价）**：
* **`WeatherTool`**（薄包装既有 `WeatherClient`，底层和风天气 Gzip/HTTP 逻辑零改动）：
  * `name = "get_weather"`, `side_effect = kReadOnly`, `play_wait_cue = true`, `timeout_ms = cfg.weather.timeout_ms`, `max_output_bytes = 2048`；
  * `parameters`：`location`（`type: string`, `maxLength: 64`, 非必填）；
  * `SystemPromptHint`：`"当用户询问天气或气温预报时，必须优先调用get_weather工具查询后再简短口语回答。"`。
* **`WebSearchTool`**（薄包装既有 `WebSearchClient`，底层百度千帆/Tavily 逻辑零改动）：
  * `name = "web_search"`, `side_effect = kReadOnly`, `play_wait_cue = true`, `timeout_ms = cfg.web_search.timeout_ms`, `max_output_bytes = 4096`；
  * `parameters`：`query`（`type: string`, `required`, `maxLength: 128`）、`topic`（`enum: ["general","news"]`）、`time_range`（`enum: ["day","week","month","year"]`）；
  * `SystemPromptHint`：`"当用户询问实时限行、新闻或最新资料时，必须调用web_search工具查询后再简短口语回答。"`。
* **零破坏兼容承诺**：`cascade.ini` 中现有 `[weather]` 与 `[web_search]` 配置项名称、格式及 `AdminHttpServer` 读写接口 100% 保持原样；重构完成后执行 `cascade_offline_tests` 与 `bash scripts/run_cascade_e2e.sh`，验证天气、限行搜索、0 ms “稍等”音与分段耗时基线零退化。

---

## 5. L3 一期标杆参考实现：`MusicTool` 详细设计（Phase 1B）

`MusicTool` 作为首个接入 `ToolHarness` 的有副作用硬件能力 Tool，内部由 3 个紧耦合子组件构成，对外严格通过 `ITool` 与 `ToolHost` 交互。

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
   * 当代理向 LX06 **成功写出首块有效 MP3 音频字节**时，触发 `on_first_audio_sent(token)` 回调，供 `MusicTool` 记录精确墙钟零点 `first_audio_sent_at`，彻底剔除云端搜源与转码冷启动延迟（2~4 s）导致的续播偏移。

### 5.3 `MusicTool` 规格声明、本地意图与续播熔断

1. **在 `ToolRegistry` 注册的 2 个受约束函数**：

| 函数名 | `side_effect` | `play_wait_cue` | `requires_deferred_commit` | `timeout_ms` | Schema 强校验规则 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `music_play` | `kDeviceStateChange` | `true` | `true`（Prepare 锁曲目，FSM 原子起播） | `8000` | `mode`: `enum["song","playlist","artist","random"]`（必填）；`query`: `string, maxLength=80`（`mode!="random"` 时必填） |
| `music_control` | `kDeviceStateChange`（`status` 为只读查询） | `false` | `false`（`next/prev/resume` 走 `kShortCircuitToIdle`） | `3000` | `action`: `enum["pause","resume","next","prev","stop","status","set_volume","sleep_timer"]`（必填）；`value`: `integer, minimum=0, maximum=180`（可选） |

2. **本地 0 ms 快捷意图（`TryHandleLocalIntent`）**：
   * 仅在 `MusicTool::IsActive()`（`kPlaying` / `kSuspendedByVoice` / `kPaused`）且短句（`<= 24 B`）时触发：
     * `下一首 / 切歌 / 换一首 / 跳过这首` → `Next()` → `kTurnToIdle`
     * `上一首 / 上一曲 / 回到上一首` → `Previous()` → `kTurnToIdle`
     * `暂停播放 / 暂停音乐 / 先暂停` → `Pause()`（记墙钟 `elapsed_sec` + 异步 `mphelper pause`）→ `kTurnToIdle`
     * `继续播放 / 恢复播放 / 继续放歌 / 接着放` → `Resume()`（**统一走 `timeOffset` 重拉流**，不调用已证伪的 `mphelper play`）→ `kTurnToIdle`
     * `停止播放 / 别放了 / 关掉音乐 / 不听了` → `Stop()` + 短退出音 → `kTurnToIdle`
   * 单独说“再见 / 拜拜 / 退下 / 没事了”仍交由系统级 `kExit` 处理（只退对话不清空音乐队列）。
3. **单向语音事件与保守续播原则（修复 `idle_timeout` 闭环）**：

| 宿主事件 | `MusicTool` 内部动作 |
| :--- | :--- |
| `kVoiceStart` | `CascadeApp` 唤醒瞬间已发 `SendMphelperPause()`；若当前处于 `kPlaying`，切至 `kSuspendedByVoice`，按 `elapsed_sec = base_offset_sec + (now - first_audio_sent_at)` 锁存进度，并置位 `resume_after_session = true` |
| 本轮触发任意音乐本地意图或工具 | 立即置位 `resume_after_session = false` |
| `kVoiceEnd(reason, turn_in_wake)` | **精确保守恢复**：<br>• 若 `reason == "idle_timeout" && turn_in_wake >= 1`（正常查天气/闲聊后追问窗自然超时）且 `resume_after_session == true` → 触发异步 `timeOffset` 重拉流原位续播；<br>• 若 `reason == "idle_timeout" && turn_in_wake == 0`（误唤醒或喊完未说话）→ 保守清零不续播；<br>• 若 `reason` 为 `kws_exit` / `local_exit` → 清零不续播 |
| `kNativeYield` / `kStopKey` / `kClientDisconnect` | 立即 `DiscardDeferredAction()`，清零 `resume_after_session = false`，将状态切为 `kPaused`（`StopKey` 切 `kStopped` 并停止代理流） |

4. **自动续播与故障熔断（`status=3` 与 `status=0` 严格分离 + 无锁轮询）**：
   * **无锁约束**：`MusicMonitorThread` 在发起 `CallUbusSync("mediaplayer", "player_get_play_status", "{}")` 前必须先释放 `mu_`，拿到结果后再加锁核对 `play_gen` 与状态，严禁阻塞 `FsmActorThread` 的 `OnVoiceEvent()`。
   * **三节点低频探测**：
     1. **起播确认点（起播后第 4 秒）**：校验代理 `bytes_sent > 0` 且 LX06 `status == 1`；否则计入单曲起播失败。
     2. **播放期低频巡检（每 15 秒一次）**：及时感知用户在米家 App/物理键的外部停播（`status == 0`），并兜底在线音源元数据时长虚高导致的提前曲终（`status == 3`）。
     3. **曲终高频窗口（距剩余时长 `remaining_sec = max(10, track.duration_sec - base_offset_sec)` 结束前 5 秒起，每 2 秒一次）**。
   * **严格状态分流**：
     * **`status == 3`（自然播完）** → 自动推进队列下一首；
     * **`status == 0`（停止/外部暂停）** → 视为外部主动停止，同步将 `MusicTool` 置为 `kStopped` 并停轮询，**严禁幽灵切歌**；
     * **`status == 1`** → 持续播放，稳定播放超过 10 秒自动清零 `consecutive_failures`。
   * **三连败熔断**：单曲失败自动跳过下一首并 `consecutive_failures++`；**连续失败达 3 次立刻清空队列、切 `kStopped` 并终止自动连播**。

---

## 6. 配置规范与可观测性设计

### 6.1 `cascade.ini` Tool 配置段（`0600` 权限，密钥统一纳入 `MaskSecret`）

现有 `[weather]`、`[web_search]` 保持 100% 向后兼容，新增 `[music]` 配置段（后续二期/三期 Tool 按 `[ir_remote]`、`[alarm]`、`[mijia]`、`[mcp.<name>]` 同模式扩展）：

```ini
# --- Tool：音乐能力（直连 lxserver Subsonic + AX5 局域网流式代理，默认关闭） ---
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

* **全链路日志脱敏**：`ToolHarness` 输出清洗层、`SubsonicClient` 与 `MusicStreamProxy` 严禁打印 `t=`、`s=`、`p=`、`password`、`api_key`、`Bearer` 明文。
* **配置原子写回闭环（Phase 1B 必做）**：同步扩展 `SaveCascadeConfigAtomic` 与 `AdminHttpServer`（`HandleGetConfig` / `HandlePostConfig`），完整序列化 `[music]` 并对 `password` 实行 `MaskSecret` 脱敏保活，确保手机端保存人设或灵敏度时绝不冲掉 `[music]` 配置。
* **`TurnTrace` Harness 埋点**：在 `TurnTrace` 新增 `std::vector<ToolExecutionRecord> tool_executions` 完整记录每次调用的校验状态、副作用等级、耗时、截断标记与错误码，同时保留既有顶层 `tool_name` / `tool_ms` 字段兼容现有 Web 管理台与 E2E Bench 对比脚本。
* **控制台 Tool 化扩展**：`AdminHttpServer::HandleStatus()` 聚合 `ToolHost::CollectStatusSnapshots()` 挂载在 `tools` 字段下；`HandleAction()` 优先透传 `ToolHost::DispatchAdminAction(action, req)`，二期只需极少量前端卡片即可展示播放状态、红外遥控按钮或闹钟列表。

---

## 7. 代码改造清单与分阶段实施路线

### 7.1 模块改造清单（严格按 Phase 1A → Phase 1B 渐进演进）

| 阶段 | 文件路径 | 动作 | 核心改造内容 | 预估增量 |
| :--- | :--- | :--- | :--- | :--- |
| **Phase 1A**<br>Harness 内核<br>+ 存量重构 | `xiaoai-plus/src/cascade/tool_iface.hpp`<br>`xiaoai-plus/src/cascade/tool_harness.{hpp,cpp}`<br>`xiaoai-plus/src/cascade/tool_host.{hpp,cpp}` | 新增 | `ITool`、`ToolRegistry`（命名/唯一性/Schema/Prompt 预算校验）、`ToolHarness`（6 段中间件：准入预算、Schema 强校验、副作用守卫、过渡音与异常隔离、4 KB UTF-8 截断脱敏、统一埋点）与 `ToolHost` | ~380 行 |
| **Phase 1A** | `xiaoai-plus/src/cascade/weather_tool.{hpp,cpp}`<br>`xiaoai-plus/src/cascade/web_search_tool.{hpp,cpp}` | 新增 | 将既有 `WeatherClient` / `WebSearchClient` 收编为标准 `ITool`，声明 `kReadOnly`、`play_wait_cue=true` 与严格 Schema | ~110 行 |
| **Phase 1A** | `xiaoai-plus/src/cascade/llm_provider.hpp`<br>`xiaoai-plus/src/cascade/llm_openai_sse.{hpp,cpp}`<br>`xiaoai-plus/src/cascade/turn_trace.hpp`<br>`xiaoai-plus/src/cascade/cascade_app.{hpp,cpp}`<br>`xiaoai-plus/src/cascade_main.cpp` | 重构 | 移除 `OpenAiSseLlm` 中的 `weather_`/`web_search_` 成员与全部硬编码 `if/else`；改为统一由 `ToolHost` & `ToolHarness` 驱动；支持 `ShortCircuitToIdle`、`FsmActorThread` 原子 `CommitDeferredAction`、`OnVoiceEvent` 广播与 `TurnTrace::tool_executions` | ~180 行 |
| **Phase 1A** | `xiaoai-plus/tests/cascade_offline_tests.cpp` | 修改 | 新增 Harness 专项单测（重复注册拒启、非法参数/枚举/越界拦截、单轮超 2 次调用预算拦截、4 KB UTF-8 截断与脱敏、Tool 异常隔离、`WeatherTool`/`WebSearchTool` 端到端回归） | ~180 行 |
| **Phase 1B**<br>L1 RPC 底座 | `xiaoai-plus/src/bridge/protocol.hpp`<br>`xiaoai-plus/src/device/device_control.{hpp,cpp}`<br>`xiaoai-plus/src/bridge/lx06_bridge_main.cpp`<br>`xiaoai-plus/src/bridge/ax5_bridge_server.{hpp,cpp}` | 修改 | 新增通用 `kUbusCallReq(0x26)` / `kUbusCallResp(0x27)`；LX06 端白名单 + `1..5s` 钳位 + `\0` 检查 + `posix_spawn` + 独立 `UbusWorkerThread` + 断链保底；AX5 端 `SendUbusCallAsync` / `CallUbusSync` | ~270 行 |
| **Phase 1B**<br>L3 音乐标杆 | `xiaoai-plus/src/cascade/https_stream_client.{hpp,cpp}`<br>`xiaoai-plus/src/cascade/subsonic_client.{hpp,cpp}`<br>`xiaoai-plus/src/cascade/music_stream_proxy.{hpp,cpp}`<br>`xiaoai-plus/src/cascade/music_tool.{hpp,cpp}` | 新增/修改 | `GetBinaryStreamFollowRedirect`（8s 建连 / 30s 读写空闲、3 跳 302、chunked 解码）；`SubsonicClient`；`MusicStreamProxy`（16 KB 零落盘、`Range` 白名单防 `bytes=-128`、双向 `shutdown`、`on_first_audio_sent`）；`MusicTool`（队列、无锁巡检、`status=3` vs `0` 分流、墙钟 `timeOffset` 续播、3 连败熔断） | ~1,030 行 |
| **Phase 1B** | `xiaoai-plus/src/cascade/cascade_config.{hpp,cpp}`<br>`xiaoai-plus/src/cascade/admin_http_server.{hpp,cpp}`<br>`xiaoai-plus/tests/cascade_offline_tests.cpp` | 修改 | `[music]` 配置解析与 `SaveCascadeConfigAtomic` / `AdminHttpServer` 脱敏保活 + `MusicTool` 离线全场景单测 | ~320 行 |

> **总体增量预估**：AX5 静态二进制增量约 `220–320 KB`，运行期 `VmRSS` 增量 `< 2 MB`；LX06 二进制增量 `< 20 KB`，运行期 `VmRSS` 增量 `0 MB`。

### 7.2 分阶段门禁验收

* **Phase 0：LX06 真机前置探针（已完成 ✅）**
  * 已在 LX06（`192.168.31.85`，固件 `1.94.13`）实测确认：`ubus player_play_url` 播放带/不带 `Content-Length` 的 192 kbps MP3 均正常清晰出声；与 `aplay 24kHz` 交替共存 `rc=0` 无 ALSA 冲突；锁定 `status=1`（播放中）/ `status=3`（自然播完）/ `status=0`（停止或 `mphelper pause`）/ `status=2`（原厂暂停）；确认 `mediaplayer`（`UA=xiaoai`）起播会发 2~3 次 `GET + Range` 且 `mphelper pause` 后不可通过 `mphelper play` 恢复。
* **Phase 1A：Tool Harness 内核 + 存量 Tool 零回归门禁（先合并、先验证）**
  * `XIAOAI_CASCADE_HOST_TESTS=ON` 全量通过既有与新增 Harness 离线单测；
  * `bash scripts/run_cascade_e2e.sh` 跑通 S0–S7 全链路（含查天气、百度千帆联网搜索、0 ms “稍等”过渡音与打断恢复），延迟与行为零退化；
  * 确认 `OpenAiSseLlm` 源码中零 `get_weather` / `web_search` 业务字面量残留。
* **Phase 1B：L1 RPC 底座 + `MusicTool` 离线闭环**
  * 严守 `[music] enabled = false` 默认零侵入；
  * 离线单测覆盖：配置写回保活、Subsonic 过滤、代理 302/`bytes=-128` 回 416/双向 `shutdown` 抢占、`idle_timeout` + `turn_in_wake_` 恢复矩阵、`status=3` vs `0` 分流、3 连败熔断与 `FsmActorThread` 原子提交。
* **Phase 2：交叉编译与 LX06 + AX5 真机联合验收**

| 验收场景 | 硬性通过标准 |
| :--- | :--- |
| **冷/热态语音点歌** | 喊“豆包豆包，放周杰伦的稻香”→ 0 ms 播“稍等”→ `join_tool_drain()` 播完“稍等”后无缝起播，**无小爱抢话、无尾音叠播**，熄灯回 `IDLE` 不误收歌词 |
| **自动续播与外部停播分流** | 自然播完（`status=3`）后 3 秒内自动切相似歌；手动停播/外部停止（`status=0`）立刻切 `kStopped` **绝不幽灵切歌**；`下一首/停止播放/暂停/继续` 走本地 0 ms 拦截 |
| **短/长对话恢复与误唤醒防抖** | 放歌第 40 秒唤醒查天气，答完 8 秒追问窗 `idle_timeout`（`turn_in_wake=1`）自动通过 `timeOffset` 从 40 秒附近续播；误唤醒未说话 `idle_timeout`（`turn_in_wake=0`）不触发误播；喊“小爱同学”立即让位不抢播 |
| **异常与断链对抗** | 断外网或云端 500：连败 3 首熔断停播；直接 `kill` AX5：LX06 音乐 3 秒内自动暂停，重连无僵尸态 |
| **双端资源红线** | 连续播歌 2 小时（`ch7` 持续触发 `SubbandAec`）：LX06 `VmRSS <= 4 MB`、`/data >= 6 MB`、`dropped_up_frames == 0`；AX5 净可用内存 `>= 35 MB`、`/data >= 10 MB` 且零写入；Web 控制台保存人设不丢失 `[music]` 配置 |

* **Phase 3：Tool 生态扩展（LX06 零改动，纯改 AX5）**
  * 按同一 `ITool` + `ToolHarness` 契约依次上线 `IrRemoteTool`（红外学习与发射）、`AlarmTool`（原厂守护闹钟）、`MijiaSilentTool`（静默米家控设备）与 `ExternalMcpTool`（Home Assistant 等外部 MCP 桥接）。

---

## 8. 架构权衡与替代路线对比

### 8.1 为什么选择“静态内建 Tool + 外部 HTTP/MCP Tool”而非脚本引擎或 `.so` 动态加载？

| 扩展形态 | 优点 | 在 Redmi AX5 上的本质代价 | 结论 |
| :--- | :--- | :--- | :--- |
| **静态内建 C++ Tool + 外部 HTTP/MCP Tool（本文方案）** | 零新运行时依赖；核心 Tool 0 进程通信开销；二进制增量仅百 KB；静态链接兼容 AX5 `musl` 系统；外部生态通过标准 HTTP/MCP 无上限扩展 | 新增内建 Tool 需重新交叉编译 AX5 单一二进制 | **最契合 AX5 190 MB RAM / 10 MB 闪存红线** |
| **内嵌 QuickJS / Lua 脚本引擎** | 可热更新脚本 | 需引入解释器与 C++ 绑定层、处理异步 I/O 沙盒与内存泄漏，对 AX5 过于沉重 | 不选 |
| **`dlopen` 动态 `.so` 扩展** | 可单独分发 `.so` | 与当前 `-static` 全静态 ARMv7 交叉编译链冲突（AX5 为 `musl` 而工具链为 `glibc`），ABI 维护成本高 | 不选 |

### 8.2 音乐播放链路替代路线备选

| 路线 | 核心原理 | 优点 | 代价 / 备选定位 |
| :--- | :--- | :--- | :--- |
| **路线 A（一期主方案）**<br>AX5 HTTP 代理 + LX06 `ubus mediaplayer` | AX5 承接 HTTPS/302/鉴权并代理局域网 HTTP MP3，LX06 通过通用 `ubus` RPC 复用原厂播放器 | LX06 **0 新增解码内存**；Wi-Fi 下行仅 `192 kbps`；天然与小爱共享音频焦点 | 依赖原厂 `mediaplayer` 状态机（已通过 Phase 0 实测摸清全部行为特征） |
| **路线 B（终极纯 PCM 备选）**<br>AX5 端解码（`dr_mp3`）→ 复用 `0xA55A` 给 `aplay` | AX5 单头文件 `dr_mp3` 实时解码并重采样至 24 kHz PCM 走现有 `0xA55A` 信用流控 | 全系统唯一播放器（`aplay`），毫秒级掌握进度与打断 | AX5 增加解码 CPU，Wi-Fi 下行升至 `384 kbps`；**若长期压测发现原厂 `mediaplayer` 偶发卡死，只需替换 `MusicTool` 内部播放后端，上层 Tool 契约与 Harness 代码 100% 复用** |
| **路线 C（`XiaoMusic` 云端模式）** | 走小米云 `MiNA /remote/ubus` + 轮询对话记录 | 免 Root | 高延迟、强依赖小米账号 Cookie、易与小爱抢话；对已 Root 的 LX06 属于舍近求远 |
| **路线 D（DLNA 投屏）** | 利用 `mediaplayer` 内置 DLNA Renderer | 局域网标准协议 | 哑终端被动投屏，难与豆包本地唤醒/打断/上下文深度联动 |
