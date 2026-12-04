# AX5 双端方案交叉审查报告

审查对象：[AX5_SPLIT_ARCHITECTURE_PLAN.md](AX5_SPLIT_ARCHITECTURE_PLAN.md)（审核定稿版）
审查方法：逐条对照 `xiaoai-plus/src` 源码，并在 LX06（`192.168.31.85`）和 AX5（`192.168.31.1`）上补测。
审查时间：2026-12-04

---

## 0. 本次补测得到的事实

| 项目 | 结果 | 对方案的影响 |
|---|---|---|
| LX06 采集分块 | `app.cpp:332-335`：48 kHz / 8ch，`buffer_size = 4320`，即 90 ms | 方案里 90 ms 节拍的说法**正确** |
| LX06 → AX5 Wi-Fi | 30 个 1200 B 的 ping：0% 丢包，RTT 平均 3.75 ms，最大 7.0 ms；`power_save off` | 延迟估算**成立** |
| LX06 开机钩子 | `/etc/rc.local` 第 4 行：`[ -f "/data/init.sh" ] && sh /data/init.sh &` | 钩子**存在**，`/data/init.sh` 目前不存在 |
| LX06 空闲 CPU | 3 秒采样约 15% 忙（原厂服务） | 本地 DSP 还有余量，但需要实测 |
| AX5 C 库 | `/lib/ld-musl-arm.so.1`，**没有** `/etc/nsswitch.conf` | 静态 glibc 二进制做 DNS 解析**未验证**（见 P0-3） |
| AX5 分区 | `ubi1_0` 同时挂在 `/data`、`/userdisk`、**`/etc`** | `/data` 写满会连带 `/etc` 写失败（见 P0-4） |
| AX5 CPU 历史 | `/proc/stat` 累计 user 约 296M jiffies，idle 约 63M；当前 3 秒窗口空闲 | 历史上有长期高负载，很可能是以前 sherpa 线程自旋，**需要实测**（见 P0-2） |
| AX5 自启脚本 | `my_script.sh` 里有 SSH 恢复和重置 root 密码的逻辑 | 只能**追加**，不能覆盖 |
| AX5 端口 | 5100、5005 都没被占用 | 可用 |

---

## 1. P0：开工前必须解决（不改会导致方案失败或数据不实）

### P0-1　播放队列放在 LX06 会直接违反内存红线
- **依据**：`OnAudio`（`app.cpp:1610-1634`）收到云端 TTS 就立刻 `Play()` 入队，队列长度是 `output_queue_frames = 512`，就是为了"3 分钟长故事不断尾"。TTS 比实时快，所以内容会在队列里堆积。
- **问题**：方案没写队列放在哪一端。如果 512 块全推到 LX06，3 分钟 24 kHz S16 音频大约 **8.6 MB**，远超 `VmRSS ≤ 6 MB`，在 LX06 上很可能再次 OOM。
- **修正**：512 块队列只放在 AX5 的 `RemotePlayer` 里；AX5 → LX06 改成**按信用（credit）流控**，LX06 本地最多缓存约 1.5 秒（约 72 KB）。`CHUNK_ACK` 同时充当信用回补。打断时两端一起清空。

### P0-2　AX5 运行内存的基线数据有误，CPU 未测
- **依据**：之前在 AX5 上跑 `--kws-only` 时，进程因为没有声卡（recorder EOF）**已经退出**，之后才执行 `free -m`。
- **问题**：方案第 1 节写的"加载 Zipformer 后仍余 44.7 MB free"，实际上是**进程退出后**的数字，只反映 `/tmp` 文件占用（shared 26 MB），不代表运行时 RSS。第 6 节"CPU < 35%"也从未测过。
- **修正**：新增 Phase 0。用录好的 PCM 文件喂给 AX5 上的 KWS，测实时率（RTF）、峰值 RSS 和每核 CPU，同时用 iperf/测速确认路由转发不受影响。基线表里的这条数据要改成"待测"。

### P0-3　AX5 上的 DNS 和 TLS 没验证过
- **依据**：链接时有 `getaddrinfo` / `gethostbyname` 的静态 glibc 警告；AX5 是 musl 系统，没有 `nsswitch.conf`。
- **问题**：之前只验证了模型能加载，**没验证**能不能解析 `openspeech.bytedance.com` 并完成 TLS 握手。如果解析失败，整个 AX5 方案都跑不通。
- **修正**：作为 Phase 0 的第一道门槛，在 AX5 上用 `--check-config` / `--trial-once` 实际连一次火山引擎。如果失败，备选方案有：改用 musl 工具链编译、内置 DNS 解析，或者在 AX5 上写 `/etc/hosts`（但这算改路由配置，要单独评估）。

### P0-4　AX5 的 `/data` 和 `/etc` 在同一个卷上
- **问题**：方案按"`/data` 留 ≥ 8.5 MB"计算，但没考虑 `/etc` 也在这个卷上。一旦写满，路由器网页改配置或 `uci commit` 会失败，可能弄坏路由器配置。
- **修正**：
  1. 安全余量提到 **≥ 10 MB**；
  2. 日志、用量统计、记忆缓存一律写 `/tmp`，禁止写 AX5 的 `/data`；
  3. 部署脚本写入前先检查剩余空间，先写临时文件再 rename；
  4. 用 `data.tar.gz` 还是解压后的 assets，取闪存占用更小的那个。

---

## 2. P1：设计不准确或有遗漏（会造成返工）

### P1-1　"SubbandAec 必须放在音箱上，否则时钟会漂移"这个理由不成立
- 麦克风信号和 `ch7` 回采是同一个 `arecord` 帧采下来的。只要它们**放在同一个上行帧里**一起发送，AEC 不管在哪一端运行，样本都是严格对齐的。跨设备的时钟差只影响播放节奏，不影响 AEC。
- **结论**：把 SubbandAec 放在 LX06 上是**符合你"核心能力尽量留在音箱"的偏好**的选择，不是技术上的硬性要求。方案里应该改成这样表述，并在 Phase 1 实测它在 LX06 上的 CPU 占用。
- **可选方案 B**（改代码最少）：LX06 只做降采样，发 16 kHz 7 声道 S16（约 1.8 Mbps，Wi-Fi 完全承受得了），AX5 上的 `App::OnInputAudio` 几乎不用改。代价是波束成形和 AEC 不在音箱上做了。需要你在两个方案之间拍板。

### P1-2　同步调用和状态镜像没写全
| 调用点 | 现有语义 | 方案缺口 | 修正 |
|---|---|---|---|
| `SayRepeatBounded`（`app.cpp:2210`） | 返回 false 会触发 `FailWorker` | 方案写的是"可选回复" | `SAY_REPEAT_ACK` 必须有，超时 8 秒 |
| `NativeWakeMonitor::Blocked()` | 在 KWS 门控、会话开始、提示音等 **5 处以上**被调用 | 方案只写了"退避 2 秒" | AX5 新增 `RemoteNativeWakeState`，按 AX5 本机时钟复刻"2 秒保持 + 3 秒去重" |
| `volume_.Adjust` | 返回值只用于打日志 | 无 | 可以异步，加个可选的 `VOLUME_ACK` 记录实际音量即可 |
| `VolumeControl::Initialize/Snapshot` | 启动和停止时调用 | 方案写成由 AX5 下发 | 改为 LX06 桥接程序启动或断线时**本地执行** |

### P1-3　代码改造清单漏了几项
- `ListeningLed`、`PauseMphelperBounded`、`SayRepeatBounded` 都在 `app.cpp` 的**匿名命名空间**里，必须先抽到 `device/device_control.{hpp,cpp}`，桥接程序才能复用。
- `App` 直接持有具体类型 `unique_ptr<ArecordRecorder>` / `unique_ptr<AplayPlayer>`，还用到了 `AplayPlayer::ChunkResult`；`tests/` 下有 **10 个文件**引用这些类。抽接口会影响测试。
- **新增回归门槛**：现有测试全部通过，`bridge.mode = local` 的行为保持不变。

### P1-4　轻量日志的工作量和体积目标都低估了
- 现有代码用的是 fmt 风格的占位符（`{}`、`{:.1f}`），用 `fprintf` 写的替代实现必须支持这些占位符。
- 静态 libstdc++ 本身就有约 0.6–1 MB，"< 1.5 MB" 没有实测依据。
- **修正**：先直接链接 spdlog 测一下实际体积，再决定要不要写替代实现。红线放宽到 **≤ 2.5 MB**（LX06 清理后 `/data` 有约 8.9 MB）。

### P1-5　上行"丢最旧帧"如果不限制内核缓冲区就不起作用
- 内核 TCP 发送缓冲默认有几十 KB（约 2–10 帧），应用层队列根本感知不到网络卡顿。
- **修正**：把 `SO_SNDBUF` 设到约 32 KB，并用非阻塞发送；`AUDIO_UP` 帧带上 `CaptureStamp` 需要的字段（`capture_generation`、`first_sample`）；AX5 检测到 `seq` 跳号时记录并计数。

### P1-6　延迟验收指标跨设备没法测
- 两台设备没有共同的时钟，"打断 ≤ 250 ms"无法直接测量。
- **修正**：在 `AUDIO_INTERRUPT` / `LED_CMD` 里带上触发它的上行帧号 `trigger_seq`。LX06 用自己的时钟算"发出第 N 帧 → 收到对应指令"的时间差。另外，阈值里要先扣掉 SubbandAec 固有的 64 ms 延迟和 KWS 的解码延迟，按实测基线来定，不要拍脑袋定。

---

## 3. P2：工程完善项

1. **全双工模式不兼容**：`echo_canceller = subband`（`full_aec_`）需要原始的 ch0 单麦信号，3 声道上行里没有。桥接模式下应该在配置校验阶段直接拒绝这个组合。
2. **鉴权**：只靠 IP 白名单可以被伪造。在 `HELLO` 里加一个共享 token（存在 `config.ini`，权限 600）。
3. **自启脚本要可重复执行**：AX5 的 `my_script.sh` 用标记块（`# BEGIN xiaoai-plus` / `# END xiaoai-plus`）追加，部署和卸载都可以重复跑。
4. **缺回滚方案**：要写清楚怎么一键恢复原状（删 `/data/init.sh`、删 `my_script.sh` 里的标记块、删 `/data/xiaoai-plus`）。
5. **Wi-Fi 长时抖动**：Phase 0 加一项 30 分钟的延迟和丢包观测，覆盖电视、微波炉等干扰时段。

---

## 4. 建议调整后的阶段划分

| 阶段 | 内容 | 准出条件 |
|---|---|---|
| **Phase 0（新增，验证风险）** | AX5 上 DNS + TLS 实连火山引擎；用 PCM 文件测 AX5 上 KWS 的 RTF / RSS / CPU；30 分钟 Wi-Fi 抖动测试；确定 SubbandAec 放哪（方案 A 或 B） | DNS 和 TLS 通过；KWS 的 RTF < 0.5；AX5 运行时可用内存 ≥ 35 MB；方案 A/B 已定 |
| Phase 1 | 抽出 `device_control`、定义接口、写协议和 LX06 桥接程序 | 现有测试全部通过；LX06 RSS ≤ 6 MB；二进制 ≤ 2.5 MB；本地模式回归通过 |
| Phase 2 | AX5 后端（信用流控、`RemoteNativeWakeState`、ACK） | 播完 3 分钟长故事时 LX06 RSS 仍 ≤ 6 MB；AX5 `/data` 余量 ≥ 10 MB |
| Phase 3 / 4 | 不变；延迟指标改用 `trigger_seq` 测量 | 同原方案 |
