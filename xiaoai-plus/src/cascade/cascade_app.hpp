#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "cascade/asr_provider.hpp"
#include "cascade/cancel_token.hpp"
#include "cascade/cascade_config.hpp"
#include "cascade/cost_meter.hpp"
#include "cascade/llm_provider.hpp"
#include "cascade/tts_provider.hpp"
#include "cascade/turn_trace.hpp"
#include "cascade/vad_endpoint.hpp"
#include "device/device_control.hpp"
#include "wakeup/exit_echo_guard.hpp"
#include "wakeup/kws_engine.hpp"

namespace xiaoai_plus::cascade {

enum class CascadeState {
  kIdle,
  kListening,
  kResponding,
  kYielded,
};

inline const char* CascadeStateName(CascadeState s) {
  switch (s) {
    case CascadeState::kIdle: return "IDLE";
    case CascadeState::kListening: return "LISTENING";
    case CascadeState::kResponding: return "RESPONDING";
    case CascadeState::kYielded: return "YIELDED";
  }
  return "UNKNOWN";
}

// Thin bridge abstraction over Ax5BridgeServer (1:1 zero-overhead wrapper in production,
// injectable FakeBridge in host offline unit tests).
class IBridgeAdapter {
 public:
  virtual ~IBridgeAdapter() = default;

  virtual bool Start() = 0;
  virtual void Stop() = 0;

  virtual void SetOnAudioUp(std::function<void(const std::vector<uint8_t>&)> cb) = 0;
  virtual void SetOnNativeWake(std::function<void()> cb) = 0;
  virtual void SetOnStopKey(std::function<void()> cb) = 0;
  virtual void SetOnWakeBargeIn(std::function<void()>) {}
  virtual void SetOnClientConnect(std::function<void(uint16_t up_channels, bool external_wake)>) {}
  virtual void SetOnClientDisconnect(std::function<void()> cb) = 0;

  virtual bool NativeBlocked() const = 0;
  virtual bool ClientConnected() const { return true; }
  virtual bool SupportsLocalRpc() const { return false; }

  virtual uint64_t PlayerGeneration() const = 0;
  virtual bool Play(const std::vector<uint8_t>& chunk, uint64_t generation, bool notify = true) = 0;
  virtual bool Interrupt(uint64_t generation) = 0;
  virtual bool Drain(uint64_t generation, std::chrono::milliseconds timeout) = 0;

  virtual void SendLedMode(device::LedMode mode) = 0;
  virtual void SendLedNativeTakeover() = 0;
  virtual void SendMphelperPause() = 0;
  virtual void SendVolumeAdjust(int direction) = 0;
  virtual void SendSessionEnd() {}
  virtual bool CallLocalRpc(const std::string&, std::string*,
                            std::chrono::milliseconds = std::chrono::milliseconds(15000),
                            const std::function<bool()>& = nullptr) {
    return false;
  }
};

// Thin frontend DSP abstraction over dsp::AecWebrtc (continuously fed across all states).
class IAudioFrontend {
 public:
  virtual ~IAudioFrontend() = default;
  virtual void AnalyzeReverseStream(const uint8_t* pcm, size_t size_bytes) = 0;
  virtual std::vector<uint8_t> ProcessCaptureStream(const uint8_t* pcm, size_t size_bytes) = 0;
};

struct CascadeMetrics {
  std::atomic<uint64_t> audio_frames_in{0};
  std::atomic<uint64_t> audio_frames_dropped{0};
  std::atomic<uint64_t> turns_started{0};
  std::atomic<uint64_t> turns_completed{0};
  std::atomic<uint64_t> turns_cancelled{0};
  std::atomic<uint64_t> echo_exits_blocked{0};
  std::atomic<uint64_t> last_drain_timeout_ms{0};
};

// Single-owner 4-state FSM orchestrating:
// - Bounded 8-frame audio decoupling queue (ClientReadLoop -> AudioFrontThread)
// - Continuous WebRTC APM feeding + KWS + ExitEchoGuard + deterministic wake mute window
// - FsmActorThread (non-blocking sole owner of CascadeState & turn_id)
// - TurnPipelineThread (async ASR -> LocalIntent -> LLM -> SentenceSplitter -> TTS -> dynamic Drain)
class CascadeApp {
 public:
  static constexpr size_t kMaxAudioQueueFrames = 8;
  static constexpr size_t kPlayChunkBytes = 4096;

  CascadeApp(CascadeConfig cfg,
             std::shared_ptr<IBridgeAdapter> bridge,
             std::shared_ptr<IAudioFrontend> frontend,
             std::shared_ptr<wakeup::IKwsEngine> kws,
             std::shared_ptr<AsrProvider> asr,
             std::shared_ptr<LlmProvider> llm,
             std::shared_ptr<TtsProvider> tts,
             std::shared_ptr<CostMeter> cost_meter = nullptr);
  ~CascadeApp();

  CascadeApp(const CascadeApp&) = delete;
  CascadeApp& operator=(const CascadeApp&) = delete;

  bool Start();
  void Stop();

  CascadeState State() const { return state_.load(std::memory_order_acquire); }
  uint64_t CurrentTurnId() const { return turn_id_.load(std::memory_order_acquire); }
  const CascadeMetrics& Metrics() const { return metrics_; }

  // Optional per-turn trace observer (used by cascade_e2e_bench for structured reporting).
  void SetOnTurnTrace(std::function<void(const TurnTrace&)> cb) {
    std::lock_guard<std::mutex> lock(trace_cb_mu_);
    on_turn_trace_ = std::move(cb);
  }

  // Returns recent completed/cancelled turns (up to 20, newest last) for admin console.
  std::vector<TurnTrace> RecentTraces() const;

  // Clears multi-turn LLM conversation history.
  void ClearHistory();

  // Hot-updates safe runtime parameters without restarting the process.
  void ApplyHotConfig(float playback_gain, int idle_seconds, const std::string& system_prompt);

  bool ClientConnected() const { return bridge_ && bridge_->ClientConnected(); }

  // Helper exposed for testing dynamic Drain timeout calculation.
  static std::chrono::milliseconds ComputeDrainTimeout(size_t pushed_pcm_bytes);

 private:
  enum class EventType {
    kKwsWake,
    kKwsExit,
    kNativeWake,
    kNativeUnblocked,
    kStopKey,
    kClientDisconnect,
    kVadEndpoint,
    kIdleTimeout,
    kTurnFinished,
    kTurnResumeListening,
    kTurnToIdle,
  };

  struct FsmEvent {
    EventType type;
    uint64_t turn_id{0};
    std::string detail;
  };

  struct PipelineJob {
    uint64_t turn_id{0};
    uint64_t wake_id{0};
    uint32_t turn_in_wake{0};
    std::shared_ptr<TurnCancelToken> cancel;
    bool asr_session_started{false};
  };

  void PostEvent(FsmEvent ev);
  void OnAudioUpFromBridge(const std::vector<uint8_t>& frame3ch);

  void AudioFrontLoop();
  void FsmActorLoop();
  void TurnPipelineLoop();

  void EnterIdleLocked(const char* reason);
  void EnterListeningLocked(bool play_wake_cue, const char* reason);
  void EnterRespondingLocked(const char* reason);
  void EnterYieldedLocked();
  void CancelActiveTurnLocked();

  void ExecuteTurnJob(const PipelineJob& job);
  void PrewarmWakeReply();

  CascadeConfig cfg_;
  std::shared_ptr<IBridgeAdapter> bridge_;
  std::shared_ptr<IAudioFrontend> frontend_;
  std::shared_ptr<wakeup::IKwsEngine> kws_;
  std::shared_ptr<AsrProvider> asr_;
  std::shared_ptr<LlmProvider> llm_;
  std::shared_ptr<TtsProvider> tts_;
  std::shared_ptr<CostMeter> meter_;

  std::atomic<bool> running_{false};
  std::atomic<uint16_t> client_up_channels_{3};
  std::atomic<bool> client_external_wake_{false};
  std::atomic<CascadeState> state_{CascadeState::kIdle};
  std::atomic<uint64_t> turn_id_{0};
  std::atomic<uint64_t> wake_id_{0};
  std::atomic<uint32_t> turn_in_wake_{0};
  std::atomic<int64_t> listen_mute_until_ms_{0};
  std::atomic<bool> asr_session_ready_{false};
  std::atomic<uint64_t> active_asr_turn_id_{0};

  // Bounded 8-frame audio decoupling queue
  std::mutex audio_mu_;
  std::condition_variable audio_cv_;
  std::deque<std::vector<uint8_t>> audio_queue_;

  // FSM event queue (sole state owner: FsmActorThread)
  std::mutex fsm_mu_;
  std::condition_variable fsm_cv_;
  std::deque<FsmEvent> fsm_events_;
  std::shared_ptr<TurnCancelToken> active_cancel_;
  std::chrono::steady_clock::time_point state_entered_at_{};

  // Pipeline job queue (sole worker: TurnPipelineThread)
  std::mutex pipe_mu_;
  std::condition_variable pipe_cv_;
  std::deque<PipelineJob> pipe_jobs_;

  // VAD & ASR feed synchronization
  std::mutex asr_feed_mu_;
  VadEndpoint vad_;
  wakeup::ExitEchoGuard echo_guard_;

  // Pre-synthesized spoken cues ("在呢" / "稍等") cached in RAM (0ms playback, zero flash I/O)
  std::mutex wake_reply_mu_;
  std::vector<uint8_t> wake_reply_pcm_;
  int wake_reply_duration_ms_{0};
  std::vector<uint8_t> tool_wait_pcm_;

  CascadeMetrics metrics_;

  mutable std::mutex trace_cb_mu_;
  std::function<void(const TurnTrace&)> on_turn_trace_;
  std::deque<TurnTrace> recent_traces_;
  std::atomic<float> hot_playback_gain_{2.2f};
  std::atomic<int> hot_idle_seconds_{8};

  std::thread audio_thread_;
  std::thread fsm_thread_;
  std::thread pipeline_thread_;
};

}  // namespace xiaoai_plus::cascade
