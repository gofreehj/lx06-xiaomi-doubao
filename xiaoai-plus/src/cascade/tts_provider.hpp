#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "cascade/cancel_token.hpp"

namespace xiaoai_plus::cascade {

struct TtsResult {
  bool ok{false};
  bool cancelled{false};
  size_t total_chars{0};
  size_t total_pcm_bytes{0};
  std::string error;
};

// Unified streaming TTS provider interface supporting both bidirectional WebSocket
// (Volcengine TTS 3.0) and sentence-pipelined HTTP streaming (OpenAI / SiliconFlow).
// All implementations must emit 24 kHz mono S16_LE PCM bytes via on_pcm24k.
class TtsProvider {
 public:
  using Pcm24kCallback = std::function<bool(const uint8_t* pcm_bytes, size_t len)>;

  virtual ~TtsProvider() = default;

  virtual const char* Name() const = 0;

  virtual bool BeginTurn(uint64_t turn_id,
                         std::shared_ptr<TurnCancelToken> cancel,
                         Pcm24kCallback on_pcm24k) = 0;

  // Feeds one cleaned clause; must not block the LLM SSE reader indefinitely.
  virtual bool FeedText(const std::string& clause) = 0;

  // Signals end-of-text and waits until all audio has been emitted via on_pcm24k,
  // timeout_ms elapses, or cancel is triggered.
  virtual TtsResult Finish(int timeout_ms) = 0;

  virtual void Abort() = 0;
};

}  // namespace xiaoai_plus::cascade
