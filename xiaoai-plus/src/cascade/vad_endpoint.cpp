#include "cascade/vad_endpoint.hpp"

#include <algorithm>
#include <cmath>

namespace xiaoai_plus::cascade {

VadEndpoint::VadEndpoint(VadConfig cfg) : cfg_(cfg) {}

void VadEndpoint::Reset() {
  speech_started_ = false;
  in_speech_ = false;
  elapsed_ms_ = 0;
  speech_ms_ = 0;
  consec_speech_ms_ = 0;
  silence_ms_ = 0;
  noise_floor_rms_ = 80.0f;
  max_rms_ = 0.0f;
  noise_initialized_ = false;
}

VadEvent VadEndpoint::Feed(const int16_t* samples, size_t count, bool use_short_silence) {
  if (!samples || count == 0) return VadEvent::kNone;

  const int frame_ms = std::max(1, static_cast<int>((count * 1000) / static_cast<size_t>(cfg_.sample_rate_hz)));
  elapsed_ms_ += frame_ms;

  double sum_sq = 0.0;
  for (size_t i = 0; i < count; ++i) {
    const double s = static_cast<double>(samples[i]);
    sum_sq += s * s;
  }
  const float rms = static_cast<float>(std::sqrt(sum_sq / static_cast<double>(count)));
  if (rms > max_rms_) max_rms_ = rms;

  if (!noise_initialized_) {
    noise_floor_rms_ = std::clamp(rms, 20.0f, 300.0f);
    noise_initialized_ = true;
  }

  const float start_thresh = std::max(cfg_.min_speech_rms, noise_floor_rms_ * cfg_.speech_multiplier);
  const float keep_thresh = std::max(cfg_.min_speech_rms * 0.65f, noise_floor_rms_ * cfg_.silence_multiplier);

  const bool is_voice = in_speech_ ? (rms >= keep_thresh) : (rms >= start_thresh);

  VadEvent ev = VadEvent::kNone;
  if (is_voice) {
    in_speech_ = true;
    silence_ms_ = 0;
    consec_speech_ms_ += frame_ms;
    speech_ms_ += frame_ms;
    if (!speech_started_ && consec_speech_ms_ >= cfg_.min_speech_ms) {
      speech_started_ = true;
      ev = VadEvent::kSpeechStart;
    }
  } else {
    in_speech_ = false;
    consec_speech_ms_ = 0;
    // Update noise floor only during non-speech frames.
    const float alpha = speech_started_ ? 0.03f : 0.12f;
    noise_floor_rms_ = std::clamp(noise_floor_rms_ * (1.0f - alpha) + rms * alpha, 40.0f, 1200.0f);

    if (speech_started_) {
      silence_ms_ += frame_ms;
      const int target_silence = use_short_silence ? cfg_.short_silence_ms : cfg_.long_silence_ms;
      if (silence_ms_ >= target_silence) {
        return VadEvent::kEndpointSilence;
      }
    }
  }

  if (elapsed_ms_ >= cfg_.max_utterance_ms) {
    return VadEvent::kMaxDuration;
  }
  return ev;
}

}  // namespace xiaoai_plus::cascade
