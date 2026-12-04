#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

#include "cascade/cascade_config.hpp"
#include "cascade/cost_meter.hpp"
#include "cascade/tts_provider.hpp"

namespace ix {
class WebSocket;
}

namespace xiaoai_plus::cascade {

// Volcengine Bidirectional TTS 3.0 streaming provider (api/v3/tts/bidirection).
// Reuses realtime::protocol::frame_codec (StartConnection=1 -> StartSession=100 ->
// TaskRequest=200 -> FinishSession=102, receiving 352 raw 24kHz PCM).
class VolcBidirectionTts final : public TtsProvider {
 public:
  VolcBidirectionTts(TtsConfig cfg,
                     std::string ca_file,
                     std::shared_ptr<CostMeter> cost_meter = nullptr);
  ~VolcBidirectionTts() override;

  const char* Name() const override { return "volc_bidirection"; }

  bool BeginTurn(uint64_t turn_id,
                 std::shared_ptr<TurnCancelToken> cancel,
                 Pcm24kCallback on_pcm24k) override;

  bool FeedText(const std::string& clause) override;

  TtsResult Finish(int timeout_ms) override;

  void Abort() override;

 private:
  void CleanupSocket();
  static std::string GenerateUuid();
  static size_t CountUtf8Chars(const std::string& s);

  TtsConfig cfg_;
  std::string ca_file_;
  std::shared_ptr<CostMeter> meter_;

  std::mutex mu_;
  std::condition_variable cv_;
  std::unique_ptr<ix::WebSocket> ws_;
  std::shared_ptr<TurnCancelToken> cancel_;
  Pcm24kCallback on_pcm24k_;

  uint64_t turn_id_{0};
  std::string session_id_;
  bool active_{false};
  bool conn_started_{false};
  bool session_started_{false};
  bool session_finished_{false};
  bool failed_{false};
  std::string error_msg_;
  size_t total_chars_{0};
  size_t total_pcm_bytes_{0};
};

}  // namespace xiaoai_plus::cascade
