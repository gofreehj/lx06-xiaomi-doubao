#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace xiaoai_plus::cascade {

// Streaming WAV header parser/stripper supporting both standard WAV and streaming WAV
// with unknown data chunk size (0x7FFFFFFF / 0xFFFFFFFF).
class WavStreamStripper {
 public:
  void Reset() {
    header_done_ = false;
    is_wav_ = false;
    sample_rate_ = 24000;
    channels_ = 1;
    bits_per_sample_ = 16;
    buf_.clear();
  }

  int SampleRate() const { return sample_rate_; }
  int Channels() const { return channels_; }
  int BitsPerSample() const { return bits_per_sample_; }
  bool HeaderParsed() const { return header_done_; }
  bool IsWav() const { return is_wav_; }

  // Feeds raw bytes from HTTP TTS stream and appends pure S16_LE PCM bytes to out_pcm.
  // Returns false only on unsupported WAV format (e.g. non-PCM or != 16-bit).
  bool Feed(const uint8_t* data, size_t len, std::vector<uint8_t>* out_pcm) {
    if (!data || len == 0 || !out_pcm) return true;
    if (header_done_) {
      out_pcm->insert(out_pcm->end(), data, data + len);
      return true;
    }

    buf_.insert(buf_.end(), data, data + len);
    if (buf_.size() < 12) return true;

    if (std::memcmp(buf_.data(), "RIFF", 4) != 0 || std::memcmp(buf_.data() + 8, "WAVE", 4) != 0) {
      // Not a WAV container: pass through as raw PCM.
      is_wav_ = false;
      header_done_ = true;
      out_pcm->insert(out_pcm->end(), buf_.begin(), buf_.end());
      buf_.clear();
      return true;
    }

    is_wav_ = true;
    size_t offset = 12;
    bool got_fmt = false;
    while (offset + 8 <= buf_.size()) {
      const char* id = reinterpret_cast<const char*>(buf_.data() + offset);
      const uint32_t chunk_size = ReadLe32(buf_.data() + offset + 4);
      if (std::memcmp(id, "fmt ", 4) == 0) {
        if (offset + 8 + chunk_size > buf_.size()) return true;  // wait for more bytes
        if (chunk_size < 16) return false;
        const uint16_t audio_fmt = ReadLe16(buf_.data() + offset + 8);
        const uint16_t ch = ReadLe16(buf_.data() + offset + 10);
        const uint32_t sr = ReadLe32(buf_.data() + offset + 12);
        const uint16_t bps = ReadLe16(buf_.data() + offset + 22);
        if (audio_fmt != 1 || bps != 16 || ch == 0 || sr == 0) return false;
        channels_ = static_cast<int>(ch);
        sample_rate_ = static_cast<int>(sr);
        bits_per_sample_ = static_cast<int>(bps);
        got_fmt = true;
        offset += 8 + chunk_size + (chunk_size & 1u);
      } else if (std::memcmp(id, "data", 4) == 0) {
        if (!got_fmt) return false;
        // Note: chunk_size may be 0x7FFFFFFF / 0xFFFFFFFF for streaming WAV; do not require full payload.
        header_done_ = true;
        const size_t data_start = offset + 8;
        if (data_start < buf_.size()) {
          out_pcm->insert(out_pcm->end(), buf_.begin() + static_cast<std::ptrdiff_t>(data_start), buf_.end());
        }
        buf_.clear();
        return true;
      } else {
        if (offset + 8 + chunk_size > buf_.size()) return true;  // wait for more bytes
        offset += 8 + chunk_size + (chunk_size & 1u);
      }
    }
    return true;
  }

 private:
  static uint16_t ReadLe16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
  }
  static uint32_t ReadLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
  }

  bool header_done_{false};
  bool is_wav_{false};
  int sample_rate_{24000};
  int channels_{1};
  int bits_per_sample_{16};
  std::vector<uint8_t> buf_;
};

// Lightweight stateful linear resampler from arbitrary sample_rate / channels S16_LE to 24 kHz mono S16_LE.
class LinearResamplerTo24k {
 public:
  static constexpr int kTargetRate = 24000;

  void Reset(int in_rate, int in_channels = 1) {
    in_rate_ = in_rate > 0 ? in_rate : kTargetRate;
    in_channels_ = in_channels > 0 ? in_channels : 1;
    pos_ = 0.0;
    has_prev_ = false;
    prev_sample_ = 0.0;
    leftover_.clear();
  }

  void Process(const uint8_t* pcm_bytes, size_t len, std::vector<uint8_t>* out_24k_mono) {
    if (!pcm_bytes || len == 0 || !out_24k_mono) return;

    const size_t frame_bytes = static_cast<size_t>(in_channels_) * 2;
    std::vector<uint8_t> combined;
    const uint8_t* ptr = pcm_bytes;
    size_t total = len;
    if (!leftover_.empty()) {
      combined = leftover_;
      combined.insert(combined.end(), pcm_bytes, pcm_bytes + len);
      leftover_.clear();
      ptr = combined.data();
      total = combined.size();
    }

    const size_t usable = (total / frame_bytes) * frame_bytes;
    if (usable < total) {
      leftover_.assign(ptr + usable, ptr + total);
    }
    if (usable == 0) return;

    if (in_rate_ == kTargetRate && in_channels_ == 1) {
      out_24k_mono->insert(out_24k_mono->end(), ptr, ptr + usable);
      return;
    }

    const size_t in_frames = usable / frame_bytes;
    std::vector<double> mono(in_frames);
    for (size_t i = 0; i < in_frames; ++i) {
      double acc = 0.0;
      for (int c = 0; c < in_channels_; ++c) {
        const size_t off = i * frame_bytes + static_cast<size_t>(c) * 2;
        const int16_t s = static_cast<int16_t>(static_cast<uint16_t>(ptr[off]) |
                                               (static_cast<uint16_t>(ptr[off + 1]) << 8));
        acc += static_cast<double>(s);
      }
      mono[i] = acc / static_cast<double>(in_channels_);
    }

    if (in_rate_ == kTargetRate) {
      AppendSamples(mono, out_24k_mono);
      return;
    }

    const double step = static_cast<double>(in_rate_) / static_cast<double>(kTargetRate);
    std::vector<double> resampled;
    resampled.reserve(static_cast<size_t>(static_cast<double>(in_frames) / step) + 4);

    if (!has_prev_) {
      prev_sample_ = mono[0];
      has_prev_ = true;
    }

    // Virtual stream index: -1 maps to prev_sample_, 0..in_frames-1 maps to mono[i].
    while (pos_ < static_cast<double>(in_frames) - 1.0) {
      const int idx0 = static_cast<int>(std::floor(pos_));
      const double frac = pos_ - static_cast<double>(idx0);
      const double s0 = (idx0 < 0) ? prev_sample_ : mono[static_cast<size_t>(idx0)];
      const double s1 = mono[static_cast<size_t>(idx0 + 1)];
      resampled.push_back(s0 + (s1 - s0) * frac);
      pos_ += step;
    }

    prev_sample_ = mono.back();
    pos_ -= static_cast<double>(in_frames);
    AppendSamples(resampled, out_24k_mono);
  }

 private:
  static void AppendSamples(const std::vector<double>& samples, std::vector<uint8_t>* out) {
    const size_t base = out->size();
    out->resize(base + samples.size() * 2);
    for (size_t i = 0; i < samples.size(); ++i) {
      const double clamped = std::clamp(samples[i], -32768.0, 32767.0);
      const int16_t v = static_cast<int16_t>(std::lround(clamped));
      (*out)[base + 2 * i] = static_cast<uint8_t>(static_cast<uint16_t>(v) & 0xFFu);
      (*out)[base + 2 * i + 1] = static_cast<uint8_t>((static_cast<uint16_t>(v) >> 8) & 0xFFu);
    }
  }

  int in_rate_{kTargetRate};
  int in_channels_{1};
  double pos_{0.0};
  bool has_prev_{false};
  double prev_sample_{0.0};
  std::vector<uint8_t> leftover_;
};

// Applies playback gain with a smooth 0.80-knee tanh soft limiter to prevent S16 clipping.
inline void ApplyPlaybackGainAndSoftLimit(std::vector<uint8_t>* pcm_s16le, float gain) {
  if (!pcm_s16le || pcm_s16le->size() < 2) return;
  if (std::fabs(gain - 1.0f) < 1e-4f) return;

  constexpr double kKnee = 0.80;
  constexpr double kHeadroom = 1.0 - kKnee;  // 0.20
  const size_t samples = pcm_s16le->size() / 2;
  uint8_t* p = pcm_s16le->data();

  for (size_t i = 0; i < samples; ++i) {
    const int16_t raw = static_cast<int16_t>(static_cast<uint16_t>(p[2 * i]) |
                                             (static_cast<uint16_t>(p[2 * i + 1]) << 8));
    double x = (static_cast<double>(raw) / 32768.0) * static_cast<double>(gain);
    const double ax = std::fabs(x);
    if (ax > kKnee) {
      const double limited = kKnee + kHeadroom * std::tanh((ax - kKnee) / kHeadroom);
      x = (x >= 0.0) ? limited : -limited;
    }
    const int16_t out = static_cast<int16_t>(std::lround(std::clamp(x * 32767.0, -32768.0, 32767.0)));
    p[2 * i] = static_cast<uint8_t>(static_cast<uint16_t>(out) & 0xFFu);
    p[2 * i + 1] = static_cast<uint8_t>((static_cast<uint16_t>(out) >> 8) & 0xFFu);
  }
}

}  // namespace xiaoai_plus::cascade
