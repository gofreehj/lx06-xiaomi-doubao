#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "audio/capture_stamp.hpp"
#include "audio/player.hpp"
#include "bridge/protocol.hpp"
#include "config/config.hpp"
#include "device/device_control.hpp"

namespace xiaoai_plus::bridge {

// AX5-side single-client TCP bridge server:
// - Binds LAN listen_addr:listen_port, enforces allowed_client_ip & shared token.
// - Delivers uplink 3-ch 16kHz S16_LE PCM frames (ch0=kws, ch1=capture, ch2=ch7_ref).
// - Hosts the 512-chunk playback queue on AX5 and streams 24kHz TTS PCM to LX06
//   under credit-based flow control (~1.5s window on LX06) replenished by CHUNK_ACK.
// - Mirrors RemoteNativeWakeState (2s hold + 3s dedup) and dispatches remote LED,
//   mphelper pause, volume adjust, and bounded repeat-speech commands.
class Ax5BridgeServer {
 public:
  using Clock = std::chrono::steady_clock;
  using ChunkResult = audio::AplayPlayer::ChunkResult;

  Ax5BridgeServer(config::Bridge bridge_cfg, config::Wakeup wakeup_cfg,
                  config::StopKey stop_key_cfg, int output_queue_frames);
  ~Ax5BridgeServer();

  bool Start();
  void Stop();

  // Audio uplink & device event callbacks
  void SetOnAudioUp(std::function<void(const std::vector<uint8_t>&, const audio::CaptureStamp&, bool)> cb);
  void SetOnNativeWake(std::function<void()> cb);
  void SetOnStopKey(std::function<void()> cb);
  void SetOnWakeBargeIn(std::function<void()> cb);
  void SetOnClientConnect(std::function<void(uint16_t up_channels, bool external_wake)> cb);
  void SetOnClientDisconnect(std::function<void()> cb);

  // RemoteNativeWakeState (matches NativeWakeMonitor::Blocked semantics)
  bool NativeBlocked() const;

  // Player interface (credit-controlled 512-chunk queue residing on AX5)
  uint64_t PlayerGeneration() const { return play_generation_.load(); }
  bool Play(const std::vector<uint8_t>& chunk, uint64_t generation, bool notify = true);
  bool Interrupt(uint64_t generation);
  void Interrupt() { (void)Interrupt(PlayerGeneration()); }
  bool Drain(uint64_t generation, std::chrono::milliseconds timeout = std::chrono::milliseconds(3000));
  void SetOnScopedChunkProcessed(std::function<void(uint64_t, ChunkResult)> cb);
  void SetOnChunkProcessed(std::function<void(bool)> cb);
  void SetOnWriteProgress(std::function<void()> cb);

  // Remote hardware controls
  void SendLedMode(device::LedMode mode);
  void SendLedNativeTakeover();
  void SendMphelperPause();
  void SendVolumeAdjust(int direction);
  bool SendSayRepeat(const std::string& message);
  void SendSessionEnd();
  bool CallLocalRpc(const std::string& req_json, std::string* resp_json,
                    std::chrono::milliseconds timeout = std::chrono::milliseconds(15000),
                    const std::function<bool()>& is_canceled = nullptr);

  uint64_t CaptureGeneration() const { return capture_generation_.load(); }
  bool ClientConnected() const { return client_alive_.load(); }
  uint16_t ClientUpChannels() const { return client_up_channels_.load(); }
  bool ClientExternalWake() const { return client_external_wake_.load(); }

 private:
  struct OutCtrl {
    FrameType type;
    uint32_t generation{0};
    uint32_t seq{0};
    uint32_t trigger_seq{0};
    uint8_t flags{0};
    std::vector<uint8_t> payload;
  };
  struct PlayItem {
    std::vector<uint8_t> bytes;
    uint64_t generation{0};
    uint32_t seq{0};
    bool notify{true};
  };
  struct InflightChunk {
    uint64_t generation{0};
    uint32_t seq{0};
    uint32_t bytes{0};
    bool notify{true};
  };

  void AcceptLoop();
  void RunClientSession(int client_fd, const std::string& peer_ip);
  void ClientWriteLoop(int client_fd);
  void ClientReadLoop(int client_fd);
  void EnqueueCtrl(OutCtrl frame);
  void NotifyChunkProcessed(uint64_t generation, ChunkResult res, bool notify);

  config::Bridge bridge_cfg_;
  config::Wakeup wakeup_cfg_;
  config::StopKey stop_key_cfg_;
  int output_queue_frames_{512};

  std::atomic<bool> running_{false};
  int listen_fd_{-1};
  std::thread accept_thread_;

  std::mutex client_mu_;
  int active_client_fd_{-1};
  std::atomic<bool> client_alive_{false};
  std::atomic<uint16_t> client_up_channels_{3};
  std::atomic<bool> client_external_wake_{false};
  std::atomic<uint64_t> capture_generation_{0};
  std::atomic<uint32_t> last_up_seq_{0};
  std::atomic<uint32_t> ctrl_seq_{0};
  std::atomic<int64_t> last_rx_ms_{0};
  uint64_t total_seq_gaps_{0};

  // Callbacks
  std::mutex cb_mu_;
  std::function<void(const std::vector<uint8_t>&, const audio::CaptureStamp&, bool)> on_audio_up_;
  std::function<void()> on_native_wake_;
  std::function<void()> on_stop_key_;
  std::function<void()> on_wake_barge_in_;
  std::function<void(uint16_t, bool)> on_client_connect_;
  std::function<void()> on_client_disconnect_;
  std::function<void(uint64_t, ChunkResult)> on_scoped_chunk_processed_;
  std::function<void(bool)> on_chunk_processed_;
  std::function<void()> on_write_progress_;

  // RemoteNativeWakeState
  mutable std::mutex native_mu_;
  Clock::time_point native_hold_until_{};
  Clock::time_point native_last_wake_at_{};

  // Playback queue & credit flow control
  std::mutex tx_mu_;
  std::condition_variable tx_cv_;
  std::deque<OutCtrl> tx_ctrl_queue_;
  std::deque<PlayItem> play_queue_;
  std::deque<InflightChunk> inflight_chunks_;
  std::atomic<uint64_t> play_generation_{1};
  uint32_t next_chunk_seq_{0};
  uint32_t init_credits_bytes_{kDefaultCreditBytes};
  int64_t avail_credits_bytes_{kDefaultCreditBytes};

  // Sync ACK waiters (Drain & SayRepeat)
  std::mutex ack_mu_;
  std::condition_variable ack_cv_;
  uint32_t waiting_drain_seq_{0};
  bool drain_done_{false};
  bool drain_ok_{false};
  uint32_t waiting_repeat_seq_{0};
  bool repeat_done_{false};
  bool repeat_ok_{false};
  std::mutex rpc_mu_;
  uint32_t waiting_rpc_seq_{0};
  bool rpc_done_{false};
  std::string rpc_resp_json_;
};

}  // namespace xiaoai_plus::bridge
