#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "cascade/cancel_token.hpp"

namespace xiaoai_plus::cascade {

struct AsrResult {
  bool ok{false};
  bool cancelled{false};
  std::string text;
  int audio_ms{0};
  std::string error;
};

// Unified ASR provider interface supporting both streaming WebSocket (Volcengine SAUC 2.0)
// and non-streaming HTTP Multipart (OpenAI / SiliconFlow).
class AsrProvider {
 public:
  using PartialCallback = std::function<void(const std::string& partial_text, bool definite)>;

  virtual ~AsrProvider() = default;

  virtual const char* Name() const = 0;

  // Starts a new ASR recognition session for turn_id.
  // Must return quickly (non-blocking or bounded connect) and honor cancel.
  virtual bool BeginSession(uint64_t turn_id,
                            std::shared_ptr<TurnCancelToken> cancel,
                            PartialCallback on_partial) = 0;

  // Feeds 16 kHz mono S16_LE PCM samples belonging to the active session.
  virtual void FeedPcm16k(const int16_t* samples, size_t count) = 0;

  // Signals end-of-utterance and blocks until the final transcript is ready,
  // timeout_ms elapses, or cancel is triggered.
  virtual AsrResult FinishAndGetFinal(int timeout_ms) = 0;

  // Aborts any active session immediately.
  virtual void Abort() = 0;
};

}  // namespace xiaoai_plus::cascade
