#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "cascade/cascade_config.hpp"
#include "cascade/cost_meter.hpp"
#include "cascade/https_stream_client.hpp"
#include "cascade/tts_provider.hpp"

namespace xiaoai_plus::cascade {

// OpenAI-compatible streaming HTTP TTS provider (SiliconFlow CosyVoice2, OpenAI,
// Edge-TTS gateways, etc.).
// - Maintains a bounded 2-clause prefetch queue + 1 dedicated consumer thread so
//   FeedText() never blocks LLM SSE streaming.
// - Defaults to response_format=wav, auto-parses real sample_rate/channels (incl.
//   0x7FFFFFFF streaming WAV header), and resamples on-the-fly to 24kHz mono S16_LE.
class OpenAiStreamTts final : public TtsProvider {
 public:
  static constexpr size_t kMaxPrefetchClauses = 2;

  OpenAiStreamTts(TtsConfig cfg,
                  std::shared_ptr<HttpsStreamClient> http_client,
                  std::shared_ptr<CostMeter> cost_meter = nullptr);
  ~OpenAiStreamTts() override;

  const char* Name() const override { return "openai_stream"; }

  bool BeginTurn(uint64_t turn_id,
                 std::shared_ptr<TurnCancelToken> cancel,
                 Pcm24kCallback on_pcm24k) override;

  bool FeedText(const std::string& clause) override;

  TtsResult Finish(int timeout_ms) override;

  void Abort() override;

 private:
  void WorkerLoop();
  bool SynthesizeClause(const std::string& clause);
  void StopWorker();
  static size_t CountUtf8Chars(const std::string& s);

  TtsConfig cfg_;
  std::shared_ptr<HttpsStreamClient> http_;
  std::shared_ptr<CostMeter> meter_;

  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<std::string> queue_;
  std::thread worker_;

  uint64_t turn_id_{0};
  std::shared_ptr<TurnCancelToken> cancel_;
  Pcm24kCallback on_pcm24k_;
  bool active_{false};
  bool input_closed_{false};
  bool aborted_{false};
  bool failed_{false};
  std::string error_msg_;
  size_t total_chars_{0};
  size_t total_pcm_bytes_{0};
};

}  // namespace xiaoai_plus::cascade
