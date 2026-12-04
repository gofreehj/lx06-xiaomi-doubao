#include "cascade/asr_openai_http.hpp"

#include <spdlog/spdlog.h>

#include <cctype>
#include <cstring>
#include <map>
#include <nlohmann/json.hpp>

#include "cascade/sentence_splitter.hpp"

namespace xiaoai_plus::cascade {
namespace {

constexpr size_t kMaxCaptureBytes = 16000 * 2 * 16;  // 16s cap (512 KB)

std::string JoinUrl(const std::string& base, const std::string& suffix) {
  if (base.empty()) return suffix;
  if (base.back() == '/' && !suffix.empty() && suffix.front() == '/') {
    return base.substr(0, base.size() - 1) + suffix;
  }
  if (base.back() != '/' && !suffix.empty() && suffix.front() != '/') {
    return base + "/" + suffix;
  }
  return base + suffix;
}

void WriteLe16(char* p, uint16_t v) {
  p[0] = static_cast<char>(v & 0xFFu);
  p[1] = static_cast<char>((v >> 8) & 0xFFu);
}

void WriteLe32(char* p, uint32_t v) {
  p[0] = static_cast<char>(v & 0xFFu);
  p[1] = static_cast<char>((v >> 8) & 0xFFu);
  p[2] = static_cast<char>((v >> 16) & 0xFFu);
  p[3] = static_cast<char>((v >> 24) & 0xFFu);
}

}  // namespace

OpenAiHttpAsr::OpenAiHttpAsr(AsrConfig cfg,
                             std::shared_ptr<HttpsStreamClient> http_client,
                             std::shared_ptr<CostMeter> cost_meter)
    : cfg_(std::move(cfg)), http_(std::move(http_client)), meter_(std::move(cost_meter)) {}

std::string OpenAiHttpAsr::CleanTranscript(const std::string& raw) {
  // Strip SenseVoiceSmall style tags like "<|zh|><|NEUTRAL|><|Speech|>"
  std::string stripped;
  stripped.reserve(raw.size());
  size_t i = 0;
  while (i < raw.size()) {
    if (i + 1 < raw.size() && raw[i] == '<' && raw[i + 1] == '|') {
      size_t end = raw.find("|>", i + 2);
      if (end != std::string::npos) {
        i = end + 2;
        continue;
      }
    }
    stripped.push_back(raw[i]);
    ++i;
  }
  return SentenceSplitter::CleanText(stripped);
}

std::string OpenAiHttpAsr::BuildWav16kMono(const std::vector<uint8_t>& pcm_bytes) {
  const uint32_t data_size = static_cast<uint32_t>(pcm_bytes.size());
  std::string wav;
  wav.resize(44 + pcm_bytes.size());
  char* h = wav.data();
  std::memcpy(h + 0, "RIFF", 4);
  WriteLe32(h + 4, 36u + data_size);
  std::memcpy(h + 8, "WAVE", 4);
  std::memcpy(h + 12, "fmt ", 4);
  WriteLe32(h + 16, 16u);
  WriteLe16(h + 20, 1u);      // PCM
  WriteLe16(h + 22, 1u);      // mono
  WriteLe32(h + 24, 16000u);  // 16 kHz
  WriteLe32(h + 28, 32000u);  // byte rate
  WriteLe16(h + 32, 2u);      // block align
  WriteLe16(h + 34, 16u);     // bits per sample
  std::memcpy(h + 36, "data", 4);
  WriteLe32(h + 40, data_size);
  if (!pcm_bytes.empty()) {
    std::memcpy(h + 44, pcm_bytes.data(), pcm_bytes.size());
  }
  return wav;
}

bool OpenAiHttpAsr::BeginSession(uint64_t turn_id,
                                 std::shared_ptr<TurnCancelToken> cancel,
                                 PartialCallback /*on_partial*/) {
  std::lock_guard<std::mutex> lock(mu_);
  turn_id_ = turn_id;
  cancel_ = std::move(cancel);
  active_ = true;
  pcm_buf_.clear();
  pcm_buf_.reserve(16000 * 2 * 4);
  return true;
}

void OpenAiHttpAsr::FeedPcm16k(const int16_t* samples, size_t count) {
  if (!samples || count == 0) return;
  std::lock_guard<std::mutex> lock(mu_);
  if (!active_) return;
  if (cancel_ && cancel_->IsCancelled()) return;

  const size_t nbytes = count * 2;
  if (pcm_buf_.size() >= kMaxCaptureBytes) return;
  const size_t take = std::min(nbytes, kMaxCaptureBytes - pcm_buf_.size());
  const auto* p = reinterpret_cast<const uint8_t*>(samples);
  pcm_buf_.insert(pcm_buf_.end(), p, p + take);
}

AsrResult OpenAiHttpAsr::FinishAndGetFinal(int timeout_ms) {
  AsrResult res;
  std::vector<uint8_t> pcm_copy;
  std::shared_ptr<TurnCancelToken> cancel_copy;
  uint64_t tid = 0;

  {
    std::lock_guard<std::mutex> lock(mu_);
    if (!active_) {
      res.error = "ASR session not active";
      return res;
    }
    active_ = false;
    tid = turn_id_;
    cancel_copy = cancel_;
    pcm_copy.swap(pcm_buf_);
  }

  if (cancel_copy && cancel_copy->IsCancelled()) {
    res.cancelled = true;
    res.error = "cancelled";
    return res;
  }
  if (!http_) {
    res.error = "missing HttpsStreamClient";
    return res;
  }
  if (pcm_copy.size() < 3200) {  // < 100ms
    res.ok = true;
    res.text.clear();
    return res;
  }

  res.audio_ms = static_cast<int>((static_cast<uint64_t>(pcm_copy.size()) * 1000ULL) / 32000ULL);
  const std::string wav = BuildWav16kMono(pcm_copy);
  const std::string url = JoinUrl(cfg_.base_url, "/audio/transcriptions");

  std::map<std::string, std::string> headers = {
      {"Authorization", "Bearer " + cfg_.api_key},
  };
  std::vector<MultipartPart> parts = {
      {"file", "audio.wav", "audio/wav", wav},
      {"model", "", "", cfg_.model},
      {"language", "", "", "zh"},
  };

  std::string body;
  HttpResponseMeta meta = http_->PostMultipart(
      url, headers, parts, timeout_ms, cancel_copy.get(), &body);

  if (meta.cancelled || (cancel_copy && cancel_copy->IsCancelled())) {
    res.cancelled = true;
    res.error = "cancelled";
    return res;
  }
  if (meta.status_code != 200) {
    res.error = "HTTP " + std::to_string(meta.status_code) +
                (meta.error.empty() ? "" : (": " + meta.error));
    spdlog::error("OpenAiHttpAsr turn={} failed: {}", tid, res.error);
    return res;
  }

  try {
    auto j = nlohmann::json::parse(body);
    if (j.contains("text") && j["text"].is_string()) {
      res.text = CleanTranscript(j["text"].get<std::string>());
      res.ok = true;
    } else {
      res.error = "ASR JSON missing 'text' field";
    }
  } catch (const std::exception& e) {
    res.error = std::string("ASR JSON parse error: ") + e.what();
  }

  if (meter_ && res.audio_ms > 0) {
    meter_->RecordAsr(static_cast<uint64_t>(res.audio_ms));
  }
  return res;
}

void OpenAiHttpAsr::Abort() {
  std::lock_guard<std::mutex> lock(mu_);
  active_ = false;
  pcm_buf_.clear();
}

}  // namespace xiaoai_plus::cascade
