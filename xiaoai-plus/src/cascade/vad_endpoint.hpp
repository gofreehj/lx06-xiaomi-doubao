#pragma once

#include <cstddef>
#include <cstdint>

namespace xiaoai_plus::cascade {

enum class VadEvent {
  kNone,
  kSpeechStart,
  kEndpointSilence,
  kMaxDuration,
};

struct VadConfig {
  int sample_rate_hz{16000};
  int short_silence_ms{450};
  int long_silence_ms{650};
  int max_utterance_ms{15000};
  int min_speech_ms{200};
  float min_speech_rms{110.0f};
  float speech_multiplier{2.2f};
  float silence_multiplier{1.5f};
};

// Lightweight energy-adaptive VAD endpoint detector operating on 16 kHz mono S16_LE frames.
class VadEndpoint {
 public:
  explicit VadEndpoint(VadConfig cfg = {});

  void Reset();

  // Feeds a mono S16_LE PCM frame.
  // use_short_silence: when true (e.g. short utterance or ASR partial ends with punctuation),
  // uses short_silence_ms; otherwise uses long_silence_ms.
  VadEvent Feed(const int16_t* samples, size_t count, bool use_short_silence = true);

  bool SpeechDetected() const { return speech_started_; }
  int SpeechDurationMs() const { return speech_ms_; }
  int ElapsedMs() const { return elapsed_ms_; }
  float NoiseFloorRms() const { return noise_floor_rms_; }
  float MaxRms() const { return max_rms_; }

 private:
  VadConfig cfg_;
  bool speech_started_{false};
  bool in_speech_{false};
  int elapsed_ms_{0};
  int speech_ms_{0};
  int consec_speech_ms_{0};
  int silence_ms_{0};
  float noise_floor_rms_{80.0f};
  float max_rms_{0.0f};
  bool noise_initialized_{false};
};

}  // namespace xiaoai_plus::cascade
