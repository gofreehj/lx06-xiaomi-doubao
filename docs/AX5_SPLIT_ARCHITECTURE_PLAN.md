# LX06 + Redmi AX5 双端协同架构实施计划（交叉审核最终版）

## 1. 背景与真机实测基线

在不修改小米小爱音箱 Pro（`LX06`）任何原厂系统服务与配置的前提下，双端硬件与环境实测基线如下：

| 指标 | LX06 音箱（实测，固件 `1.94.13`） | Redmi AX5 路由器（实测） |
|---|---|---|
| **CPU / 内核** | 4 核 `aarch64` 内核 / ARMv7 用户态（`Linux 4.9.61`），空闲 CPU ~85% | 4 核 `armv7l`（`NEON / VFPv4`，`Linux 4.4.60`），`musl` C 库，无 `/etc/nsswitch.conf` |
| **物理内存 (`RAM`)** | `115 MB`（无 Swap） | `190 MB`（无 Swap） |
| **实测可用内存** | 原厂常驻占 `~67 MB`；`/tmp` 放 `18 MB` 二进制后仅余 `24 MB`，加载模型即触发 **OOM Killer (`RC=137`)** | **Phase 0 实测通过**：满载运行 KWS 时进程 `VmRSS = 39.6 MB`，AX5 真实净可用内存（扣除 `shared`）仍余 **`~39.9 MB`**（`>= 35 MB` 红线） |
| **`/data` 闪存** | 总计 `13.4 MB`，清理临时模型后可用 **`~8.9 MB`** | 总计 `28.3 MB`，可用 **`23.5 MB`**；⚠️ **`ubi1_0` 同时挂载 `/data`、`/userdisk`、`/etc`** |
| **`/tmp` (`tmpfs`)** | 总计 `58.0 MB`（受物理 RAM 制约） | 总计 `95.0 MB`，可用 **`93.0 MB`** |
| **局域网链路** | `192.168.31.85`（Wi-Fi `power_save: off`） | `br-lan`：`192.168.31.1/24`；实测 30 次 1200B ping **0% 丢包，RTT 均值 `3.75 ms` / 最大 `7.04 ms`** |
| **开机自启钩子** | `/etc/rc.local` 第 4 行已内置调用 `/data/init.sh` | `/etc/basic_settings/my_script.sh`（内含 SSH 守护逻辑，**只能追加标记块，严禁覆盖**） |

---

## 2. 技术边界与红线（Scope & Boundaries）

### 2.1 硬性约束
1. **零侵入音箱原厂系统**：不关闭 `mico_aivs_lab`、`mipns-xiaomi`、`idmruntime`、`mediaplayer`、`bluealsa` 等任何小米原厂服务，不修改 `/etc/asound.conf` 及只读根分区。
2. **零有损音频压缩**：局域网音频链路全程使用无损原始 `S16_LE PCM`，不使用 MP3/Opus/AAC，确保唤醒率、远场清晰度与抗电视效果零损失。
3. **保持单机模式与单测回归兼容**：通过 `[bridge]` 配置项切换，默认 `mode = local` 行为不变；`xiaoai-plus/tests/` 下现有全部单测保持编译与运行通过。
4. **网络最小暴露与鉴权**：AX5 服务端仅绑定 LAN `192.168.31.1`（禁止默认绑定 `0.0.0.0`），校验来源 IP 白名单 + `HELLO` 共享 Token（存于 `config.ini`，权限 `600`）；新连接接入时主动抢占并关闭旧连接。
5. **配置互斥校验**：桥接模式下若用户配置 `echo_canceller = subband`（全双工 `full_aec_` 需要原始单麦 `ch0`），在配置校验阶段直接拒绝并报错提示。

### 2.2 存储与内存红线
* **LX06 音箱端**：
  * 清理此前上传至 `/data/xiaoai-plus/assets/` 的 `5.4 MB` 模型与证书，将 `/data` 恢复至 `~8.9 MB` 可用；
  * 持久化存放 `lx06_audio_bridge`（静态二进制红线 **`<= 2.5 MB`**，Phase 1 先直接链接 `spdlog` 实测体积，超标再替换轻量日志）、`/data/init.sh` 与 `volume` 状态，`/data` 保留 **`>= 6.0 MB`** 余量；
  * 运行期内存红线：**`VmRSS <= 6 MB`**；**512 块长故事播放队列严禁放在音箱端**，音箱本地播放缓冲上限控制在 **~1.5 秒（~72 KB）**。
* **Redmi AX5 路由器端**：
  * 因 `ubi1_0` 与 `/etc` 共卷，AX5 `/data` 安全余量红线提升至 **`>= 10 MB`**（防止写满导致路由器 `uci commit` 失败）；
  * `/data/xiaoai-plus/` 仅存压缩包（`bin.tar.gz` + `data.tar.gz` 共 `~13.9 MB`，以实际闪存占用更小为准）、`config.ini` 与启动脚本；写入前脚本自动校验剩余空间并采用临时文件原子 `rename`；
  * **AX5 运行日志、用量统计（`usage_dir`）、缓存一律写入 `/tmp`**，严禁持续写入 `/data`；
  * 运行期 AX5 系统可用内存维持 **`>= 35 MB`**。

### 2.3 核心能力分布：方案 A（主选）与方案 B（降级备选）
> **技术事实澄清**：麦克风（`ch0..5`）与功放回采（`ch7`）由同一 `arecord` 帧同步采样，只要打包在同一上行帧中，无论 `SubbandAec` 在 LX06 还是 AX5 运行，样本均严格对齐，不存在跨设备 AEC 时钟漂移。

* **方案 A（当前主选 — 满足“核心能力尽量留音箱”偏好）**：
  * **LX06 端**运行 `arecord` + `Lx06Decimator48To16` + `Lx06SpatialBeamformer` + `SubbandAec (kws_aec_)` + 本地播音/硬件控制，上行发送 **16 kHz / 3 ch / S16_LE**（`ch0=kws_mono_buf`, `ch1=capture_mono_buf`, `ch2=ch7_ref`，90 ms/帧 = `8640 B`，**`768 kbps`**）。
  * 优点：前端物理阵列与消回声留在音箱本地，Wi-Fi 带宽最低；需在 Phase 1 实测 LX06 CPU 占用。
* **方案 B（低风险降级备选）**：
  * 若 Phase 1 实测 LX06 跑波束成形 + `SubbandAec` 导致 CPU 偏高或 `arecord` overrun，可降级为 LX06 仅做 48k→16k 降采样并发送 **7 声道 16 kHz S16_LE（`~1.79 Mbps`）** 给 AX5，AX5 端 `App::OnInputAudio` 几乎零改动即可复用全部处理链路。

### 2.4 首版非目标（Non-Goals）
* 首版聚焦默认配置 **`duplex_mode = half` + `echo_canceller = apm` + `SubbandAec` 唤醒打断**，不将 `memory.enabled = on` 与 `ordinary_barge_in = true` 纳入首版阻塞验收项（代码层保留兼容）；
* 首版仅支持单 LX06 一对一连接。

---

## 3. 核心架构与数据流设计

```text
┌─────────────────────────────────────────────┐                                 ┌─────────────────────────────────────────────┐
│        LX06 音箱端: lx06_audio_bridge        │                                 │      Redmi AX5 端: xiaoai_plus_speaker      │
│         (体积<=2.5MB, VmRSS<=6MB)            │                                 │       (复用全套KWS/APM/O2/状态机核心)        │
├─────────────────────────────────────────────┤                                 ├─────────────────────────────────────────────┤
│ [1] arecord (48kHz / 8ch / S32_LE / 90ms)   │                                 │ [1] RemoteBridgeServer (绑定 192.168.31.1)  │
│ [2] Lx06Decimator48To16 -> 16kHz 8ch S16    │                                 │ [2] 拆解 3ch 16kHz 上行帧:                  │
│ [3] 并行双路前端 (复刻 app.cpp):             │   TCP (NODELAY + SNDBUF=32KB)   │     - ch0 -> KwsAgc -> Sherpa-ONNX KWS      │
│     · Lx06SpatialBeamformer -> ch1          │ ── AUDIO_UP (16kHz 3ch S16) ──► │     - ch1 + ch2 -> WebRTC APM -> 豆包 O2    │
│     · 播放态: SubbandAec(6麦均值, ch7)->ch0 │    90ms/帧, 768 kbps 无损       │ [3] 火山引擎 O2 WebSocket TLS + 会话状态机  │
│     · 静音态: ch0 = ch1 ; ch2 = ch7         │                                 │ [4] RemoteNativeWakeState (2s保持+3s去重)   │
│ [4] 信用受控播音 + 本地硬件执行:            │ ◄─ AUDIO_DOWN (24kHz 1ch S16) ─ │ [5] RemotePlayer (512块队列常驻AX5!)        │
│     · aplay -D default (24kHz, 缓<=1.5s)    │    信用窗口流控, 384 kbps       │     · 按LX06信用窗口下发, 收到CHUNK_ACK回补 │
│     · ubus call led (0..3态+NativeTakeover) │ ◄─ LED/MPHELPER/VOLUME/REPEAT ─ │     · 触发暂停音乐/调音量/三态灯环/复述指令 │
│     · amixer mysoftvol (启停本地初始化/快照)│ ── CHUNK_ACK / NATIVE_WAKE ───► │     · 同步等待 SAY_REPEAT_ACK (超时8s)      │
│     · /usr/bin/mphelper pause & tts_play.sh │    (本地先停播+交还灯环再上报)  │                                             │
│     · /tmp/log/messages 只读监听小爱唤醒    │                                 │                                             │
│     · /dev/input/event* 物理按键监听        │                                 │                                             │
└─────────────────────────────────────────────┘                                 └─────────────────────────────────────────────┘
```

---

## 4. 双端通信协议详细规范

传输层：TCP 长连接，双端设置 `TCP_NODELAY = 1`、`SO_KEEPALIVE = 1`、`TCP_USER_TIMEOUT = 5000 ms`；**LX06 端显式设置 `SO_SNDBUF = 32768` 并使用非阻塞写**，防止内核发送缓冲积压旧音频导致应用层丢旧策略失效。

### 4.1 统一帧头（20 字节，小端序）
```c
struct BridgeFrameHeader {
  uint8_t  magic[2];     // 固定 {0xA5, 0x5A}
  uint8_t  type;         // 帧类型
  uint8_t  flags;        // bit0=NOTIFY(需回报CHUNK_ACK), bit1=REF_PLAYING
  uint32_t generation;   // 播放/采集世代号 (无竞态打断与丢弃旧代帧)
  uint32_t seq;          // 单调递增序号 (音频块号或控制请求号)
  uint32_t trigger_seq;  // 触发该控制帧的上行 AUDIO_UP seq (用于单端时钟测量延迟)
  uint32_t payload_len;  // 负载字节数 (上限 256 KB，防异常包 OOM)
};
```

### 4.2 帧类型定义

| `type` | 名称 | 方向 | 负载与语义 |
|---|---|---|---|
| `0x01` | `HELLO` | LX06 → AX5 | 协议版本、共享认证 `token`、上行格式（`16000 Hz, 3ch, S16_LE`）、下行格式（`24000 Hz, 1ch, S16_LE`）、初始播放信用窗口 `init_credits_bytes`（默认 `73728` ≈ 1.5s） |
| `0x02` | `HELLO_ACK` | AX5 → LX06 | 鉴权结果与运行参数下发（`s32_shift`、`input_channel`、`stop_key` 配置） |
| `0x10` | `AUDIO_UP` | LX06 → AX5 | 负载前附 `CaptureStamp`（`capture_gen`, `first_sample`）+ `16 kHz / 3ch / S16_LE` 交错 PCM（90 ms = `8640 B`）；AX5 检测到 `seq` 跳号时记录丢帧计数 |
| `0x11` | `AUDIO_DOWN` | AX5 → LX06 | `24 kHz / 1ch / S16_LE` TTS 或提示音 PCM；AX5 仅在剩余信用 `>= payload_len` 时下发；若 `generation <= blocked_gen` 音箱静默丢弃 |
| `0x12` | `AUDIO_INTERRUPT` | AX5 → LX06 | 携带 `trigger_seq` 与新 `generation`；音箱立即 `aplay Interrupt()` 清空本地缓冲并**重置信用窗口** |
| `0x13` | `AUDIO_DRAIN` | AX5 → LX06 | 负载 `uint32_t timeout_ms`；音箱等待本地 `aplay` 队列与声卡尾音排空后回复 `DRAIN_ACK` |
| `0x14` | `CHUNK_ACK` | LX06 → AX5 | 负载 `{uint8_t result, uint32_t freed_bytes}`；驱动 AX5 `OnWriteProgress` 看门狗、`OnScopedChunkProcessed` 状态机，并**向 AX5 回补 `freed_bytes` 播放信用** |
| `0x15` | `DRAIN_ACK` | LX06 → AX5 | 负载 `uint8_t ok`（`1=排空成功, 0=超时或被打断`），对应 `AUDIO_DRAIN` 的 `seq` |
| `0x20` | `LED_CMD` | AX5 → LX06 | 携带 `trigger_seq` 与 `uint8_t op`（`0=kOff, 1=kListen, 2=kThink, 3=kSpeak, 4=kNativeTakeover`） |
| `0x21` | `MPHELPER_PAUSE` | AX5 → LX06 | 音箱端异步执行 `PauseMphelperBounded()`（`/usr/bin/mphelper pause`，上限 1s） |
| `0x22` | `VOLUME_CMD` / `0x24` `VOLUME_ACK` | 双向 | `int8_t direction`（`+1/-1`），音箱端异步调用 `VolumeControl::Adjust` 并可选回传当前音量值供 AX5 日志记录（启停 `Initialize`/`Snapshot` 由 LX06 本地自行执行） |
| `0x23` | `SAY_REPEAT` / `0x25` `SAY_REPEAT_ACK` | 双向 | 负载 UTF-8 文本；音箱端调用 `SayRepeatBounded()` 并在 8 秒上限内**必回** `SAY_REPEAT_ACK(ok)`，匹配 `app.cpp` 失败触发 `FailWorker` 语义 |
| `0x30` | `NATIVE_WAKE` | LX06 → AX5 | 音箱已本地停播 + `NativeTakeover` + 记录 `blocked_gen`，通知 AX5 `RemoteNativeWakeState` 触发 2 秒保持与 3 秒去重 |
| `0x31` | `KEY_EVENT` | LX06 → AX5 | 负载 `int32_t key_code` |
| `0x40` | `PING` / `0x41` `PONG` | 双向 | 每 3 秒心跳，10 秒无响应断链重连 |

### 4.3 容错、流控与并发竞态防御
1. **下行信用流控（杜绝长故事撑爆 LX06 内存）**：
   * 512 块播放队列常驻 AX5 `RemotePlayer`；AX5 维护 `avail_credits`（初始 `72 KB`，约 1.5 秒 24kHz PCM）。
   * 每下发一块 `AUDIO_DOWN` 扣减对应字节数，收到 LX06 的 `CHUNK_ACK` 后回补信用；`AUDIO_INTERRUPT` 后双端同步重置信用。
2. **上行有界队列 + `SO_SNDBUF` 限制（防 `arecord` overrun 与旧音频堆积）**：
   * 采集+DSP 线程严禁阻塞在网络写；发送队列上限 3 帧（270 ms），满队丢弃最旧帧并计数，结合 `SO_SNDBUF = 32 KB` 确保送往 AX5 始终为最新语音。
3. **控制指令异步工作线程（防阻塞 TCP 读）**：
   * LX06 TCP 读线程仅做帧分发，严禁同步调用 `ubus`/`amixer`/`mphelper`/`tts_play.sh`，全部投递至独立控制工作线程执行。
4. **`NATIVE_WAKE` 本地优先抢占与防回流**：
   * 音箱检测到小爱唤醒立即本地停播、执行 `NativeTakeover()` 并设置 `blocked_gen = current_gen`，丢弃所有 `generation <= blocked_gen` 的在途旧音频，确保 `<= 100 ms` 秒退且无尾音复播。
5. **断线自清理**：
   * LX06 断连时立即停播、`ListeningLed::SetMode(kOff)`、`VolumeControl::Snapshot()` 并以 2 秒退避重连；AX5 断连时立即清空会话与播放队列并等待重连。

---

## 5. 核心代码改造清单

| 路径 | 动作 | 具体改造内容 |
|---|---|---|
| `xiaoai-plus/src/device/device_control.{hpp,cpp}` | 新增 | 从 `app.cpp` 匿名命名空间抽取 `ListeningLed`、`PauseMphelperBounded`、`SayRepeatBounded`，供单机版与 `lx06_audio_bridge` 共同复用 |
| `xiaoai-plus/src/bridge/protocol.hpp` | 新增 | 定义 20 字节帧头、`FrameType` 及安全读写函数（校验 `payload_len <= 256KB`） |
| `xiaoai-plus/src/bridge/lx06_bridge_main.cpp` | 新增 | LX06 音箱端轻量代理：集成 `ArecordRecorder`、`Lx06Decimator48To16`、`Lx06SpatialBeamformer`、`SubbandAec`、`AplayPlayer`、`NativeWakeMonitor`、`VolumeControl`、`StopKey`、`device_control` 与 TCP 客户端 |
| `xiaoai-plus/src/audio/recorder_iface.hpp`<br>`xiaoai-plus/src/audio/player_iface.hpp` | 新增 | 抽取最小接口，确保 `tests/` 下现有 10 个引用 `ArecordRecorder`/`AplayPlayer`/`NativeWakeMonitor` 的测试文件零破坏或平滑适配 |
| `xiaoai-plus/src/bridge/ax5_bridge_server.{hpp,cpp}` | 新增 | AX5 端 TCP 服务端（LAN 绑定 + Token 鉴权 + 抢占重连）、信用流控 `RemotePlayer`、`RemoteRecorder`、`RemoteNativeWakeState`（2s 保持 + 3s 去重）与远程控制下发 |
| `xiaoai-plus/src/config/config.*` | 修改 | 新增 `[bridge]` 配置节（`mode`、`listen_addr`、`listen_port`、`allowed_client_ip`、`token`），校验拒绝 `bridge.mode == server && echo_canceller == subband` |
| `xiaoai-plus/src/app/app.*` | 修改 | `bridge.mode == server` 时跳过本地前端 DSP 直接拆分 3ch 上行流，并将硬件控制路由至 `Ax5BridgeServer` |
| `xiaoai-plus/CMakeLists.txt` & `scripts/build_lx06.sh` | 修改 | 新增 `lx06_audio_bridge` 静态目标（Phase 1 先直连 `spdlog` 实测体积，若超 `2.5 MB` 再加轻量日志桩） |
| `scripts/init_lx06_bridge.sh` & `scripts/init_ax5.sh` | 新增 | 双端开机守护脚本（AX5 挂接 `/etc/basic_settings/my_script.sh` 须使用 `# BEGIN xiaoai-plus` / `# END xiaoai-plus` 幂等标记块） |

---

## 6. 分阶段实施计划、验收标准与回滚方案

### Phase 0：核心风险实机验证（✅ 已完成并全部通过）
* **实测结果**：
  1. **AX5 DNS + TLS 实测（✅ 通过）**：在 AX5（`musl`，无 `nsswitch.conf`）上使用现有静态 `glibc` 二进制实测连接 `https://openspeech.bytedance.com`：`ca_loaded 307 ms`、`dns 7 ms (ok)`、`tcp 3 ms (ok)`、`tls 20 ms (verified)`、`receive 26 ms (HTTP 404)`。无需更换 `musl` 工具链或修改 `/etc/hosts`。
  2. **AX5 运行态 KWS 基准压测（✅ 通过）**：以虚拟 `arecord` 持续喂入 `48 kHz / 8ch / S32_LE` 满幅随机噪声（同时触发 `SubbandAec` 与 `Zipformer chunk-16` 2 线程推理）：
     * 进程 `VmRSS = 38.2 ~ 39.6 MB`（`VmHWM = 39.7 MB`，`Threads = 9`）；
     * AX5 真实净可用内存（`MemFree 18.7 MB + Buffers 3.1 MB + 可回收 Cached 18.1 MB`）= **`~39.9 MB`**（满足 `>= 35 MB` 红线）；
     * 10 秒窗口 4 核整机 CPU 占用 **`32.5%`**（且含前端降采样+波束+AEC；迁移至方案 A 后 AX5 仅跑 KWS，预计降至 `~20%`），无线程自旋；
     * 各阶段均值耗时（每 90 ms 帧）：`s32_to_s16 = 2.8 ms`、`downmix (波束+SubbandAec) = 35.0 ms`、`kws = 44.9 ms`（**`KWS RTF ≈ 0.50`**）。
  3. **方案决策锁定（✅ 锁定方案 A）**：实测表明若采用方案 B 将 `downmix (35 ms) + kws (45 ms)` 全压在 AX5 单线程上，总耗时高达 `80 ms / 90 ms`（RTF ≈ 0.89），极易掉帧；采用**方案 A** 让 LX06 与 AX5 形成双机并行流水线是最优解（Phase 2 可进一步评估 AX5 上 `kws_num_threads = 3` 压低 KWS RTF）。

### Phase 1：协议、基础抽取与 LX06 轻量代理 (`lx06_audio_bridge`)
* **实施内容**：抽取 `device_control` 与接口、实现 `protocol.hpp` 与 `lx06_audio_bridge`，清理 LX06 `/data/xiaoai-plus/assets/` 旧模型并部署至 LX06 `/data/xiaoai-plus/`，使用 Mock Server 联调。
* **准出标准**：
  * [ ] 现有 `tests/` 单元测试全部通过，`bridge.mode = local` 编译与行为无回归；
  * [ ] `lx06_audio_bridge` 静态二进制体积 **`<= 2.5 MB`**，LX06 `/data` 剩余空间 **`>= 6.0 MB`**；
  * [ ] LX06 持续运行 10 分钟采麦+DSP 推流+播音，**`VmRSS <= 6 MB`**、零 OOM、`arecord overrun = 0`、LX06 CPU 负载健康（若 CPU 过高则切换方案 B）；
  * [ ] Mock Server 导出 `ch0/ch1/ch2` WAV 清晰无杂音，下发 24kHz WAV 音调正常，喊“小爱同学”本地 **`<= 100 ms`** 停播且不灭小爱蓝灯。

### Phase 2：AX5 远程后端与全链路联调
* **实施内容**：实现 `ax5_bridge_server.*`（含信用流控、`RemoteNativeWakeState`、`SAY_REPEAT_ACK`）、编译并部署压缩包至 AX5 `/data/xiaoai-plus/`，填入 `api_key` 启动双端联调。
* **准出标准**：
  * [ ] AX5 `/data` 剩余可用空间 **`>= 10 MB`**，运行日志与用量全部落盘 `/tmp`；
  * [ ] 连续播放 3 分钟长故事不断尾，播放期间 LX06 **`VmRSS <= 6 MB`**，AX5 可用内存 **`>= 35 MB`**；
  * [ ] “豆包豆包”唤醒、三态灯环、语音调音量（`mysoftvol`）、暂停原厂音乐（`mphelper pause`）全部正常。

### Phase 3：核心场景与对抗验证
* **实施内容**：真实家居环境实测打断、小爱共存、电视干扰与断网重连；利用 `trigger_seq` 在 LX06 单端时钟精确测量打断端到端耗时。
* **准出标准**：
  * [ ] **播报中打断**：豆包播报时喊“豆包豆包”停播并亮蓝灯稳定可靠（基于 Phase 0 实测 KWS 解码与 64ms AEC 固有延迟设定验收基线），无残余旧音频串播；
  * [ ] **原生小爱共存**：待命/播报中喊“小爱同学” **`<= 100 ms`** 停播交还灯环，2 秒后可再次唤醒豆包；
  * [ ] **抗电视与远场**：电视背景下 3 米内稳定唤醒，连续播放 30 分钟误唤醒 `<= 1` 次；
  * [ ] **网络异常恢复**：重启 AX5 或断网，LX06 立即灭灯停播，恢复后 `<= 10 秒` 自动重连可用。

### Phase 4：开机自启、24 小时压测与一键回滚
* **实施内容**：部署 `init_lx06_bridge.sh`（LX06 `/data/init.sh`）与 `init_ax5.sh`（通过 `# BEGIN xiaoai-plus` / `# END xiaoai-plus` 标记块幂等追加至 AX5 `/etc/basic_settings/my_script.sh`）。
* **准出标准**：
  * [ ] 音箱单重启、路由器单重启、双端同时上电三种场景均在 60 秒内自动恢复；
  * [ ] 连续运行 **24 小时**：双端进程 RSS 无持续上涨（波动 `< 10%`）、零 OOM、家庭 Wi-Fi 测速与延迟无感知下降。
* **一键回滚方案**：
  * LX06 端：`rm -f /data/init.sh && rm -rf /data/xiaoai-plus /tmp/xiaoai-plus` 并重启，100% 恢复原厂状态；
  * AX5 端：删除 `/etc/basic_settings/my_script.sh` 中 `# BEGIN xiaoai-plus` 至 `# END xiaoai-plus` 标记块、`rm -rf /data/xiaoai-plus /tmp/xiaoai-plus`，100% 恢复路由器原状。
