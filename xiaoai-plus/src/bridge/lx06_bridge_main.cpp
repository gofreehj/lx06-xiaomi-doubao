#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "app/native_wake_monitor.hpp"
#include "audio/kws_preprocess.hpp"
#include "audio/player.hpp"
#include "audio/recorder.hpp"
#include "audio/subband_aec.hpp"
#include "audio/volume.hpp"
#include "bridge/protocol.hpp"
#include "common/log.hpp"
#include "config/config.hpp"
#include "device/device_control.hpp"
#include "input/stop_key.hpp"

namespace {

volatile std::sig_atomic_t g_stop = 0;

void SignalHandler(int) {
  g_stop = 1;
}

const auto kLog = xiaoai_plus::GetLogger("bridge");

struct BridgeOptions {
  std::string server_ip{"192.168.31.1"};
  int server_port{5100};
  std::string token;
  int s32_shift{13};
  int input_channel{-1};  // -1: beamformed, 0..5: single mic
  std::string volume_state{"/data/xiaoai-plus/volume"};
};

struct OutFrame {
  xiaoai_plus::bridge::FrameType type;
  uint8_t flags{0};
  uint32_t generation{0};
  uint32_t seq{0};
  uint32_t trigger_seq{0};
  std::vector<uint8_t> payload;
};

struct ControlTask {
  xiaoai_plus::bridge::FrameType type;
  uint32_t generation{0};
  uint32_t seq{0};
  std::vector<uint8_t> payload;
};

struct PendingChunk {
  uint64_t local_gen{0};
  uint32_t remote_gen{0};
  uint32_t seq{0};
  uint32_t bytes{0};
  bool notify{true};
};

int ConnectToServer(const std::string& ip, int port) {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;

  int one = 1;
  (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  (void)setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
  int sndbuf = 32768;
  (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
#ifdef TCP_USER_TIMEOUT
  unsigned int user_timeout_ms = 5000;
  (void)setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &user_timeout_ms, sizeof(user_timeout_ms));
#endif

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(port));
  if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1) {
    close(fd);
    return -1;
  }

  // Non-blocking connect with 3s timeout.
  timeval tv{};
  tv.tv_sec = 3;
  tv.tv_usec = 0;
  (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

class Lx06BridgeClient {
 public:
  explicit Lx06BridgeClient(BridgeOptions opts)
      : opts_(std::move(opts)),
        volume_(opts_.volume_state) {}

  int Run() {
    if (!volume_.Initialize()) {
      kLog->warn("shared volume initialization failed (will continue)");
    }

    auto player_cfg = xiaoai_plus::config::MakeTtsPlaybackAudio(xiaoai_plus::config::Audio{});
    player_ = std::make_unique<xiaoai_plus::audio::AplayPlayer>(player_cfg, 64);
    player_->SetOnScopedChunkProcessed(
        [this](uint64_t local_gen, xiaoai_plus::audio::AplayPlayer::ChunkResult res) {
          OnLocalChunkProcessed(local_gen, res);
        });
    player_->SetOnFatal([this]() {
      kLog->error("local player fatal error");
      session_alive_.store(false);
    });
    if (!player_->Start()) {
      kLog->error("failed to start local AplayPlayer");
      return 1;
    }

    native_wake_ = std::make_unique<xiaoai_plus::app::NativeWakeMonitor>([this]() {
      OnLocalNativeWake();
    });
    native_wake_->Start();

    while (!g_stop) {
      RunOneConnection();
      if (!g_stop) {
        std::this_thread::sleep_for(std::chrono::seconds(2));
      }
    }

    xiaoai_plus::device::ListeningLed::SetMode(xiaoai_plus::device::LedMode::kOff);
    (void)volume_.Snapshot();
    if (native_wake_) native_wake_->Stop();
    if (player_) player_->Close();
    return 0;
  }

 private:
  void RunOneConnection() {
    const int fd = ConnectToServer(opts_.server_ip, opts_.server_port);
    if (fd < 0) {
      kLog->warn("connect {}:{} failed: {}", opts_.server_ip, opts_.server_port,
                 std::strerror(errno));
      return;
    }
    kLog->info("connected to AX5 bridge {}:{}", opts_.server_ip, opts_.server_port);

    // 1. Handshake: send HELLO, wait HELLO_ACK.
    xiaoai_plus::bridge::HelloPayload hello{};
    hello.s32_shift = opts_.s32_shift;
    hello.input_channel = opts_.input_channel;
    std::strncpy(hello.token, opts_.token.c_str(), sizeof(hello.token) - 1);
    if (!xiaoai_plus::bridge::WriteFrame(fd, xiaoai_plus::bridge::FrameType::kHello, &hello,
                                         sizeof(hello), 0, 0, 0, 0, 3000)) {
      kLog->warn("failed to send HELLO");
      close(fd);
      return;
    }

    xiaoai_plus::bridge::FrameHeader ack_hdr{};
    std::vector<uint8_t> ack_payload;
    if (!xiaoai_plus::bridge::ReadFrame(fd, &ack_hdr, &ack_payload, 5000) ||
        ack_hdr.type != static_cast<uint8_t>(xiaoai_plus::bridge::FrameType::kHelloAck) ||
        ack_payload.size() < sizeof(xiaoai_plus::bridge::HelloAckPayload)) {
      kLog->warn("invalid or missing HELLO_ACK");
      close(fd);
      return;
    }
    xiaoai_plus::bridge::HelloAckPayload ack{};
    std::memcpy(&ack, ack_payload.data(), sizeof(ack));
    if (!ack.accepted) {
      kLog->error("server rejected HELLO (check token or allowed_client_ip)");
      close(fd);
      return;
    }
    if (ack.s32_shift >= 8 && ack.s32_shift <= 16) s32_shift_.store(ack.s32_shift);
    if (ack.input_channel >= -1 && ack.input_channel <= 5) input_channel_.store(ack.input_channel);
    kLog->info("handshake ok s32_shift={} input_channel={} stop_key_code={}",
               s32_shift_.load(), input_channel_.load(), ack.stop_key_code);

    // Reset per-connection state.
    {
      std::lock_guard<std::mutex> lk(tx_mu_);
      tx_ctrl_queue_.clear();
      tx_audio_queue_.clear();
    }
    {
      std::lock_guard<std::mutex> lk(ctrl_mu_);
      ctrl_queue_.clear();
    }
    {
      std::lock_guard<std::mutex> lk(play_mu_);
      pending_chunks_.clear();
      current_remote_gen_ = 0;
      blocked_gen_ = 0;
    }
    decimator_.Reset();
    beamformer_.Reset();
    kws_aec_ = std::make_unique<xiaoai_plus::audio::SubbandAec>();
    kws_aec_cooldown_ = 0;
    up_seq_.store(0);
    dropped_up_frames_.store(0);
    last_rx_ms_.store(NowMs());
    session_alive_.store(true);

    // Optional stop key subscriber.
    std::unique_ptr<xiaoai_plus::input::StopKey> stop_key;
    if (ack.stop_key_code >= 0 && ack.stop_key_device[0] != '\0') {
      const int code = ack.stop_key_code;
      stop_key = std::make_unique<xiaoai_plus::input::StopKey>(
          std::string(ack.stop_key_device), code, [this, code]() {
            std::vector<uint8_t> pl(sizeof(int32_t));
            const int32_t v = code;
            std::memcpy(pl.data(), &v, sizeof(v));
            EnqueueCtrlTx(OutFrame{xiaoai_plus::bridge::FrameType::kKeyEvent, 0, 0, 0, 0,
                                   std::move(pl)});
          });
      (void)stop_key->Start();
    }

    // Start local 48kHz 8ch S32_LE capture (exact LX06 config from app.cpp).
    xiaoai_plus::config::Audio rec_cfg{};
    rec_cfg.input_device = "noop";
    rec_cfg.sample_rate = 48000;
    rec_cfg.channels = 8;
    rec_cfg.bits_per_sample = 32;
    rec_cfg.buffer_size = 4320;  // 90 ms @ 48 kHz -> 1440 frames @ 16 kHz
    rec_cfg.period_size = 768;
    auto recorder = std::make_unique<xiaoai_plus::audio::ArecordRecorder>(rec_cfg);

    std::thread write_thread([this, fd]() { WriteLoop(fd); });
    std::thread ctrl_thread([this]() { ControlLoop(); });
    std::thread read_thread([this, fd]() { ReadLoop(fd); });

    const bool rec_ok = recorder->StartStamped(
        [this](const std::vector<uint8_t>& chunk, const xiaoai_plus::audio::CaptureStamp& stamp) {
          OnCaptureChunk(chunk, stamp);
        },
        [this]() {
          kLog->error("arecord failed; restarting connection");
          session_alive_.store(false);
        });
    if (!rec_ok) {
      kLog->error("failed to start local arecord");
      session_alive_.store(false);
    }

    // Monitor heartbeat / stop signal.
    auto last_ping = std::chrono::steady_clock::now();
    while (!g_stop && session_alive_.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      const auto now = std::chrono::steady_clock::now();
      if (now - last_ping >= std::chrono::seconds(3)) {
        EnqueueCtrlTx(OutFrame{xiaoai_plus::bridge::FrameType::kPing});
        last_ping = now;
      }
      if (NowMs() - last_rx_ms_.load() > 10000) {
        kLog->warn("bridge heartbeat timeout (>10s); disconnecting");
        session_alive_.store(false);
        break;
      }
    }

    // Teardown & cleanup.
    session_alive_.store(false);
    (void)shutdown(fd, SHUT_RDWR);
    tx_cv_.notify_all();
    ctrl_cv_.notify_all();

    recorder->Stop();
    if (stop_key) stop_key->Stop();
    if (read_thread.joinable()) read_thread.join();
    if (write_thread.joinable()) write_thread.join();
    if (ctrl_thread.joinable()) ctrl_thread.join();
    close(fd);

    // Defensive cleanup so speaker never hangs in blue LED or audio playback.
    if (player_) player_->Interrupt();
    xiaoai_plus::device::ListeningLed::SetMode(xiaoai_plus::device::LedMode::kOff);
    (void)volume_.Snapshot();
    kLog->info("disconnected from AX5 bridge (dropped_up_frames={})", dropped_up_frames_.load());
  }

  void OnCaptureChunk(const std::vector<uint8_t>& chunk,
                      const xiaoai_plus::audio::CaptureStamp& stamp) {
    if (!session_alive_.load()) return;
    constexpr size_t kFrameBytes = sizeof(int32_t) * 8;
    if (chunk.size() < kFrameBytes * 3 || chunk.size() % (kFrameBytes * 3) != 0) return;

    const size_t in_frames = chunk.size() / kFrameBytes;
    decimator_.Process(reinterpret_cast<const int32_t*>(chunk.data()), in_frames,
                       s32_shift_.load(), &s16_buf_);
    const size_t n_frames = s16_buf_.size() / (sizeof(int16_t) * 8);
    if (n_frames == 0) return;

    const auto* in_s16 = reinterpret_cast<const int16_t*>(s16_buf_.data());

    // Extract ch7 loopback reference and detect active playback.
    ref_buf_.resize(n_frames);
    bool ref_playing = false;
    for (size_t i = 0; i < n_frames; ++i) {
      const int16_t r = in_s16[i * 8 + 7];
      ref_buf_[i] = r;
      if (r > 4 || r < -4) ref_playing = true;
    }

    // Cloud uplink path: 6-mic spatial beamformer (or single mic debug channel).
    const int ch_sel = input_channel_.load();
    if (ch_sel >= 0 && ch_sel <= 5) {
      capture_mono_buf_.resize(n_frames * sizeof(int16_t));
      auto* dst = reinterpret_cast<int16_t*>(capture_mono_buf_.data());
      for (size_t i = 0; i < n_frames; ++i) dst[i] = in_s16[i * 8 + static_cast<size_t>(ch_sel)];
    } else {
      beamformer_.Process(in_s16, n_frames, 8, ref_playing, &capture_mono_buf_);
    }

    // KWS path: quiet -> same as beamformer; playing -> fixed 6-mic average + SubbandAec.
    if (ref_playing) {
      kws_aec_cooldown_ = 8;  // ~720 ms flush tail @ 90 ms chunks
    } else if (kws_aec_cooldown_ > 0) {
      --kws_aec_cooldown_;
    }

    const int16_t* kws_src = reinterpret_cast<const int16_t*>(capture_mono_buf_.data());
    if (kws_aec_ && (ref_playing || kws_aec_cooldown_ > 0)) {
      fixed_mic_buf_.resize(n_frames);
      for (size_t i = 0; i < n_frames; ++i) {
        int32_t sum = 0;
        for (int m = 0; m < 6; ++m) sum += static_cast<int32_t>(in_s16[i * 8 + m]);
        fixed_mic_buf_[i] = static_cast<int16_t>(sum / 6);
      }
      aec_cleaned_ = kws_aec_->Process(fixed_mic_buf_.data(), ref_buf_.data(), n_frames);
      if (aec_cleaned_.size() == n_frames) {
        kws_src = aec_cleaned_.data();
      }
    }

    // Pack AudioUpMeta (16 B) + interleaved 3ch S16_LE (ch0=kws, ch1=capture, ch2=ch7_ref).
    const auto* cap_src = reinterpret_cast<const int16_t*>(capture_mono_buf_.data());
    std::vector<uint8_t> payload(sizeof(xiaoai_plus::bridge::AudioUpMeta) +
                                 n_frames * 3 * sizeof(int16_t));
    xiaoai_plus::bridge::AudioUpMeta meta{};
    meta.capture_generation = stamp.generation;
    meta.first_sample = stamp.first_sample;
    std::memcpy(payload.data(), &meta, sizeof(meta));
    auto* out = reinterpret_cast<int16_t*>(payload.data() + sizeof(meta));
    for (size_t i = 0; i < n_frames; ++i) {
      out[i * 3 + 0] = kws_src[i];
      out[i * 3 + 1] = cap_src[i];
      out[i * 3 + 2] = ref_buf_[i];
    }

    const uint32_t seq = ++up_seq_;
    {
      std::lock_guard<std::mutex> lk(ts_mu_);
      seq_ts_[seq & 63] = {seq, NowMs()};
    }

    OutFrame frame{};
    frame.type = xiaoai_plus::bridge::FrameType::kAudioUp;
    frame.flags = ref_playing ? xiaoai_plus::bridge::kFlagRefPlaying : 0;
    frame.generation = static_cast<uint32_t>(stamp.generation);
    frame.seq = seq;
    frame.payload = std::move(payload);

    {
      std::lock_guard<std::mutex> lk(tx_mu_);
      constexpr size_t kMaxAudioQueue = 3;  // 270 ms cap
      if (tx_audio_queue_.size() >= kMaxAudioQueue) {
        tx_audio_queue_.pop_front();
        const uint64_t dropped = ++dropped_up_frames_;
        if (dropped == 1 || dropped % 50 == 0) {
          kLog->warn("uplink queue full; dropped oldest frame (total_dropped={})", dropped);
        }
      }
      tx_audio_queue_.push_back(std::move(frame));
    }
    tx_cv_.notify_one();
  }

  void WriteLoop(int fd) {
    while (session_alive_.load() && !g_stop) {
      OutFrame frame;
      {
        std::unique_lock<std::mutex> lk(tx_mu_);
        tx_cv_.wait(lk, [this]() {
          return !session_alive_.load() || g_stop || !tx_ctrl_queue_.empty() ||
                 !tx_audio_queue_.empty();
        });
        if (!session_alive_.load() || g_stop) break;
        if (!tx_ctrl_queue_.empty()) {
          frame = std::move(tx_ctrl_queue_.front());
          tx_ctrl_queue_.pop_front();
        } else {
          frame = std::move(tx_audio_queue_.front());
          tx_audio_queue_.pop_front();
        }
      }
      if (!xiaoai_plus::bridge::WriteFrame(
              fd, frame.type, frame.payload.empty() ? nullptr : frame.payload.data(),
              static_cast<uint32_t>(frame.payload.size()), frame.generation, frame.seq,
              frame.trigger_seq, frame.flags, 4000)) {
        kLog->warn("bridge write failed; closing session");
        session_alive_.store(false);
        break;
      }
    }
  }

  void ReadLoop(int fd) {
    xiaoai_plus::bridge::FrameHeader hdr{};
    std::vector<uint8_t> payload;
    while (session_alive_.load() && !g_stop) {
      if (!xiaoai_plus::bridge::ReadFrame(fd, &hdr, &payload, 3000)) {
        if (!session_alive_.load() || g_stop) break;
        // Timeout is fine if heartbeat hasn't expired yet.
        if (NowMs() - last_rx_ms_.load() <= 10000) continue;
        session_alive_.store(false);
        break;
      }
      last_rx_ms_.store(NowMs());
      const auto type = static_cast<xiaoai_plus::bridge::FrameType>(hdr.type);
      switch (type) {
        case xiaoai_plus::bridge::FrameType::kPing:
          EnqueueCtrlTx(OutFrame{xiaoai_plus::bridge::FrameType::kPong, 0, 0, hdr.seq});
          break;
        case xiaoai_plus::bridge::FrameType::kPong:
          break;
        case xiaoai_plus::bridge::FrameType::kAudioDown:
          HandleAudioDown(hdr, payload);
          break;
        case xiaoai_plus::bridge::FrameType::kAudioInterrupt:
          HandleAudioInterrupt(hdr);
          break;
        case xiaoai_plus::bridge::FrameType::kAudioDrain:
        case xiaoai_plus::bridge::FrameType::kLedCmd:
        case xiaoai_plus::bridge::FrameType::kMphelperPause:
        case xiaoai_plus::bridge::FrameType::kVolumeCmd:
        case xiaoai_plus::bridge::FrameType::kSayRepeat: {
          if (hdr.trigger_seq != 0) LogTriggerLatency("ctrl", hdr.trigger_seq);
          std::lock_guard<std::mutex> lk(ctrl_mu_);
          ctrl_queue_.push_back(ControlTask{type, hdr.generation, hdr.seq, payload});
          ctrl_cv_.notify_one();
          break;
        }
        default:
          break;
      }
    }
  }

  void HandleAudioDown(const xiaoai_plus::bridge::FrameHeader& hdr,
                       const std::vector<uint8_t>& payload) {
    const bool notify = (hdr.flags & xiaoai_plus::bridge::kFlagNotify) != 0;
    const uint32_t bytes = static_cast<uint32_t>(payload.size());
    uint64_t local_gen = 0;
    bool rejected = false;
    {
      std::lock_guard<std::mutex> lk(play_mu_);
      if (hdr.generation <= blocked_gen_ || hdr.generation < current_remote_gen_) {
        rejected = true;
      } else {
        if (hdr.generation > current_remote_gen_) current_remote_gen_ = hdr.generation;
        local_gen = player_->Generation();
        pending_chunks_.push_back(PendingChunk{local_gen, hdr.generation, hdr.seq, bytes, notify});
      }
    }
    if (rejected) {
      SendChunkAck(hdr.generation, hdr.seq, 1 /*kCanceled*/, bytes);
      return;
    }
    if (!player_->Play(payload, local_gen, notify)) {
      {
        std::lock_guard<std::mutex> lk(play_mu_);
        if (!pending_chunks_.empty() && pending_chunks_.back().seq == hdr.seq) {
          pending_chunks_.pop_back();
        }
      }
      SendChunkAck(hdr.generation, hdr.seq, 2 /*kFailed*/, bytes);
    }
  }

  void HandleAudioInterrupt(const xiaoai_plus::bridge::FrameHeader& hdr) {
    if (hdr.trigger_seq != 0) LogTriggerLatency("interrupt", hdr.trigger_seq);
    std::deque<PendingChunk> dropped;
    {
      std::lock_guard<std::mutex> lk(play_mu_);
      if (hdr.generation > current_remote_gen_) current_remote_gen_ = hdr.generation;
      dropped.swap(pending_chunks_);
    }
    player_->Interrupt();
    for (const auto& item : dropped) {
      SendChunkAck(item.remote_gen, item.seq, 1 /*kCanceled*/, item.bytes);
    }
  }

  void OnLocalChunkProcessed(uint64_t local_gen,
                             xiaoai_plus::audio::AplayPlayer::ChunkResult res) {
    PendingChunk matched{};
    bool found = false;
    {
      std::lock_guard<std::mutex> lk(play_mu_);
      for (auto it = pending_chunks_.begin(); it != pending_chunks_.end(); ++it) {
        if (it->local_gen == local_gen) {
          matched = *it;
          pending_chunks_.erase(it);
          found = true;
          break;
        }
      }
    }
    if (!found) return;
    uint8_t code = 0;
    if (res == xiaoai_plus::audio::AplayPlayer::ChunkResult::kCanceled) code = 1;
    else if (res == xiaoai_plus::audio::AplayPlayer::ChunkResult::kFailed) code = 2;
    SendChunkAck(matched.remote_gen, matched.seq, code, matched.bytes);
  }

  void SendChunkAck(uint32_t remote_gen, uint32_t seq, uint8_t result, uint32_t freed_bytes) {
    xiaoai_plus::bridge::ChunkAckPayload ack{};
    ack.result = result;
    ack.freed_bytes = freed_bytes;
    std::vector<uint8_t> pl(sizeof(ack));
    std::memcpy(pl.data(), &ack, sizeof(ack));
    EnqueueCtrlTx(OutFrame{xiaoai_plus::bridge::FrameType::kChunkAck, 0, remote_gen, seq, 0,
                           std::move(pl)});
  }

  void ControlLoop() {
    while (session_alive_.load() && !g_stop) {
      ControlTask task;
      {
        std::unique_lock<std::mutex> lk(ctrl_mu_);
        ctrl_cv_.wait(lk, [this]() {
          return !session_alive_.load() || g_stop || !ctrl_queue_.empty();
        });
        if (!session_alive_.load() || g_stop) break;
        task = std::move(ctrl_queue_.front());
        ctrl_queue_.pop_front();
      }
      switch (task.type) {
        case xiaoai_plus::bridge::FrameType::kLedCmd: {
          if (task.payload.size() >= 1) {
            const auto op = static_cast<xiaoai_plus::bridge::LedOp>(task.payload[0]);
            if (op == xiaoai_plus::bridge::LedOp::kNativeTakeover) {
              xiaoai_plus::device::ListeningLed::NativeTakeover();
            } else {
              xiaoai_plus::device::ListeningLed::SetMode(
                  static_cast<xiaoai_plus::device::LedMode>(op));
            }
          }
          break;
        }
        case xiaoai_plus::bridge::FrameType::kMphelperPause:
          xiaoai_plus::device::PauseMphelperBounded();
          break;
        case xiaoai_plus::bridge::FrameType::kVolumeCmd: {
          if (task.payload.size() >= 1) {
            const int dir = static_cast<int8_t>(task.payload[0]);
            const bool applied = volume_.Adjust(dir);
            const int cur = xiaoai_plus::audio::VolumeControl::Read();
            std::vector<uint8_t> pl(5);
            pl[0] = applied ? 1 : 0;
            const int32_t v = cur;
            std::memcpy(pl.data() + 1, &v, sizeof(v));
            EnqueueCtrlTx(OutFrame{xiaoai_plus::bridge::FrameType::kVolumeAck, 0, 0, task.seq, 0,
                                   std::move(pl)});
          }
          break;
        }
        case xiaoai_plus::bridge::FrameType::kSayRepeat: {
          const std::string msg(task.payload.begin(), task.payload.end());
          const bool ok = xiaoai_plus::device::SayRepeatBounded(msg);
          std::vector<uint8_t> pl{static_cast<uint8_t>(ok ? 1 : 0)};
          EnqueueCtrlTx(OutFrame{xiaoai_plus::bridge::FrameType::kSayRepeatAck, 0, 0, task.seq, 0,
                                 std::move(pl)});
          break;
        }
        case xiaoai_plus::bridge::FrameType::kAudioDrain: {
          uint32_t timeout_ms = 3000;
          if (task.payload.size() >= sizeof(uint32_t)) {
            std::memcpy(&timeout_ms, task.payload.data(), sizeof(uint32_t));
          }
          const bool ok = player_->Drain(player_->Generation(),
                                         std::chrono::milliseconds(timeout_ms));
          std::vector<uint8_t> pl{static_cast<uint8_t>(ok ? 1 : 0)};
          EnqueueCtrlTx(OutFrame{xiaoai_plus::bridge::FrameType::kDrainAck, 0, task.generation,
                                 task.seq, 0, std::move(pl)});
          break;
        }
        default:
          break;
      }
    }
  }

  void OnLocalNativeWake() {
    kLog->info("native XiaoAI wake detected: preempting playback & LED locally");
    uint32_t gen = 0;
    {
      std::lock_guard<std::mutex> lk(play_mu_);
      blocked_gen_ = current_remote_gen_;
      gen = current_remote_gen_;
    }
    if (player_) player_->Interrupt();
    xiaoai_plus::device::ListeningLed::NativeTakeover();
    if (session_alive_.load()) {
      EnqueueCtrlTx(OutFrame{xiaoai_plus::bridge::FrameType::kNativeWake, 0, gen, 0});
    }
  }

  void EnqueueCtrlTx(OutFrame frame) {
    {
      std::lock_guard<std::mutex> lk(tx_mu_);
      tx_ctrl_queue_.push_back(std::move(frame));
    }
    tx_cv_.notify_one();
  }

  void LogTriggerLatency(const char* label, uint32_t trigger_seq) {
    int64_t sent_ms = 0;
    {
      std::lock_guard<std::mutex> lk(ts_mu_);
      const auto& entry = seq_ts_[trigger_seq & 63];
      if (entry.first == trigger_seq) sent_ms = entry.second;
    }
    if (sent_ms > 0) {
      kLog->info("bridge {} trigger_seq={} rtt_ms={}", label, trigger_seq, NowMs() - sent_ms);
    }
  }

  static int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  }

  BridgeOptions opts_;
  xiaoai_plus::audio::VolumeControl volume_;
  std::unique_ptr<xiaoai_plus::audio::AplayPlayer> player_;
  std::unique_ptr<xiaoai_plus::app::NativeWakeMonitor> native_wake_;

  std::atomic<bool> session_alive_{false};
  std::atomic<int> s32_shift_{13};
  std::atomic<int> input_channel_{-1};
  std::atomic<uint32_t> up_seq_{0};
  std::atomic<uint64_t> dropped_up_frames_{0};
  std::atomic<int64_t> last_rx_ms_{0};

  // DSP buffers (recorder callback thread owned)
  xiaoai_plus::audio::Lx06Decimator48To16 decimator_;
  xiaoai_plus::audio::Lx06SpatialBeamformer beamformer_;
  std::unique_ptr<xiaoai_plus::audio::SubbandAec> kws_aec_;
  int kws_aec_cooldown_{0};
  std::vector<uint8_t> s16_buf_;
  std::vector<uint8_t> capture_mono_buf_;
  std::vector<int16_t> ref_buf_;
  std::vector<int16_t> fixed_mic_buf_;
  std::vector<int16_t> aec_cleaned_;

  // TX queues
  std::mutex tx_mu_;
  std::condition_variable tx_cv_;
  std::deque<OutFrame> tx_ctrl_queue_;
  std::deque<OutFrame> tx_audio_queue_;

  // Control worker queue
  std::mutex ctrl_mu_;
  std::condition_variable ctrl_cv_;
  std::deque<ControlTask> ctrl_queue_;

  // Playback state
  std::mutex play_mu_;
  std::deque<PendingChunk> pending_chunks_;
  uint32_t current_remote_gen_{0};
  uint32_t blocked_gen_{0};

  // Trigger latency ring
  std::mutex ts_mu_;
  std::pair<uint32_t, int64_t> seq_ts_[64]{};
};

}  // namespace

int main(int argc, char** argv) {
  std::signal(SIGPIPE, SIG_IGN);
  std::signal(SIGINT, SignalHandler);
  std::signal(SIGTERM, SignalHandler);

  BridgeOptions opts;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--server" && i + 1 < argc) {
      opts.server_ip = argv[++i];
    } else if (arg == "--port" && i + 1 < argc) {
      opts.server_port = std::atoi(argv[++i]);
    } else if (arg == "--token" && i + 1 < argc) {
      opts.token = argv[++i];
    } else if (arg == "--s32-shift" && i + 1 < argc) {
      opts.s32_shift = std::atoi(argv[++i]);
    } else if (arg == "--input-channel" && i + 1 < argc) {
      const std::string v = argv[++i];
      opts.input_channel = (v == "beamformed") ? -1 : std::atoi(v.c_str());
    } else if (arg == "--volume-state" && i + 1 < argc) {
      opts.volume_state = argv[++i];
    } else {
      std::cerr << "Usage: lx06_audio_bridge [--server IP] [--port PORT] [--token TOK] "
                   "[--s32-shift 8..16] [--input-channel beamformed|0..5]\n";
      return 2;
    }
  }

  Lx06BridgeClient client(std::move(opts));
  return client.Run();
}
