#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "cascade/asr_provider.hpp"
#include "cascade/cascade_config.hpp"
#include "cascade/cost_meter.hpp"
#include "cascade/https_stream_client.hpp"

namespace xiaoai_plus::cascade {

// OpenAI-compatible HTTP Multipart ASR provider (SiliconFlow SenseVoiceSmall,
// TeleSpeechASR, Groq Whisper, OpenAI Whisper, etc.).
class OpenAiHttpAsr final : public AsrProvider {
 public:
  OpenAiHttpAsr(AsrConfig cfg,
                std::shared_ptr<HttpsStreamClient> http_client,
                std::shared_ptr<CostMeter> cost_meter = nullptr);

  const char* Name() const override { return "openai_http"; }

  bool BeginSession(uint64_t turn_id,
                    std::shared_ptr<TurnCancelToken> cancel,
                    PartialCallback on_partial) override;

  void FeedPcm16k(const int16_t* samples, size_t count) override;

  AsrResult FinishAndGetFinal(int timeout_ms) override;

  void Abort() override;

  // Strips SenseVoice <|...|> control tags and excess whitespace (exposed for tests).
  static std::string CleanTranscript(const std::string& raw);

  // Wraps raw 16kHz mono S16_LE PCM bytes into a standard 44-byte WAV container.
  static std::string BuildWav16kMono(const std::vector<uint8_t>& pcm_bytes);

 private:
  AsrConfig cfg_;
  std::shared_ptr<HttpsStreamClient> http_;
  std::shared_ptr<CostMeter> meter_;

  std::mutex mu_;
  uint64_t turn_id_{0};
  bool active_{false};
  std::shared_ptr<TurnCancelToken> cancel_;
  std::vector<uint8_t> pcm_buf_;
};

}  // namespace xiaoai_plus::cascade
