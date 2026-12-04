#include "cascade/tts_openai_stream.hpp"

#include <spdlog/spdlog.h>

#include <map>
#include <nlohmann/json.hpp>

#include "cascade/pcm_resampler.hpp"

namespace xiaoai_plus::cascade {
namespace {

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

}  // namespace

OpenAiStreamTts::OpenAiStreamTts(TtsConfig cfg,
                                 std::shared_ptr<HttpsStreamClient> http_client,
                                 std::shared_ptr<CostMeter> cost_meter)
    : cfg_(std::move(cfg)), http_(std::move(http_client)), meter_(std::move(cost_meter)) {}

OpenAiStreamTts::~OpenAiStreamTts() {
  StopWorker();
}

size_t OpenAiStreamTts::CountUtf8Chars(const std::string& s) {
  size_t n = 0;
  for (unsigned char c : s) {
    if ((c & 0xC0u) != 0x80u) ++n;
  }
  return n;
}

void OpenAiStreamTts::StopWorker() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    aborted_ = true;
    input_closed_ = true;
    queue_.clear();
  }
  cv_.notify_all();
  if (worker_.joinable()) {
    worker_.join();
  }
  std::lock_guard<std::mutex> lock(mu_);
  active_ = false;
}

bool OpenAiStreamTts::BeginTurn(uint64_t turn_id,
                                std::shared_ptr<TurnCancelToken> cancel,
                                Pcm24kCallback on_pcm24k) {
  StopWorker();
  if (!http_) return false;

  {
    std::lock_guard<std::mutex> lock(mu_);
    turn_id_ = turn_id;
    cancel_ = cancel;
    on_pcm24k_ = std::move(on_pcm24k);
    queue_.clear();
    active_ = true;
    input_closed_ = false;
    aborted_ = false;
    failed_ = false;
    error_msg_.clear();
    total_chars_ = 0;
    total_pcm_bytes_ = 0;
  }

  if (cancel) {
    cancel->OnCancel([this]() {
      {
        std::lock_guard<std::mutex> lock(mu_);
        aborted_ = true;
        input_closed_ = true;
        queue_.clear();
      }
      cv_.notify_all();
    });
  }

  worker_ = std::thread(&OpenAiStreamTts::WorkerLoop, this);
  return true;
}

bool OpenAiStreamTts::FeedText(const std::string& clause) {
  if (clause.empty()) return true;
  std::unique_lock<std::mutex> lock(mu_);
  cv_.wait(lock, [this]() {
    return aborted_ || input_closed_ || failed_ ||
           (cancel_ && cancel_->IsCancelled()) ||
           queue_.size() < kMaxPrefetchClauses;
  });
  if (aborted_ || input_closed_ || failed_ || (cancel_ && cancel_->IsCancelled())) {
    return false;
  }
  queue_.push_back(clause);
  total_chars_ += CountUtf8Chars(clause);
  cv_.notify_all();
  return true;
}

void OpenAiStreamTts::WorkerLoop() {
  while (true) {
    std::string clause;
    {
      std::unique_lock<std::mutex> lock(mu_);
      cv_.wait(lock, [this]() {
        return aborted_ || failed_ || (cancel_ && cancel_->IsCancelled()) ||
               !queue_.empty() || input_closed_;
      });
      if (aborted_ || failed_ || (cancel_ && cancel_->IsCancelled())) break;
      if (queue_.empty()) {
        if (input_closed_) break;
        continue;
      }
      clause = std::move(queue_.front());
      queue_.pop_front();
      cv_.notify_all();  // Wake FeedText producer immediately
    }

    if (!SynthesizeClause(clause)) {
      break;
    }
  }
}

bool OpenAiStreamTts::SynthesizeClause(const std::string& clause) {
  const std::string url = JoinUrl(cfg_.base_url, "/audio/speech");
  const std::string fmt = cfg_.response_format.empty() ? "wav" : cfg_.response_format;

  nlohmann::json req = {
      {"model", cfg_.model},
      {"input", clause},
      {"voice", cfg_.voice},
      {"response_format", fmt},
  };
  if (fmt == "pcm") {
    req["sample_rate"] = cfg_.sample_rate;
  }

  std::map<std::string, std::string> headers = {
      {"Authorization", "Bearer " + cfg_.api_key},
  };

  WavStreamStripper stripper;
  LinearResamplerTo24k resampler;
  bool resampler_inited = false;
  if (fmt == "pcm") {
    resampler.Reset(cfg_.sample_rate, 1);
    resampler_inited = true;
  }

  std::vector<uint8_t> raw_pcm;
  std::vector<uint8_t> pcm_24k;

  HttpResponseMeta meta = http_->PostBinaryStream(
      url, headers, req.dump(), cfg_.request_timeout_ms, cancel_.get(),
      [&](const uint8_t* data, size_t len) -> bool {
        if (aborted_ || (cancel_ && cancel_->IsCancelled())) return false;
        raw_pcm.clear();
        pcm_24k.clear();

        if (fmt == "wav") {
          if (!stripper.Feed(data, len, &raw_pcm)) {
            std::lock_guard<std::mutex> lock(mu_);
            failed_ = true;
            error_msg_ = "unsupported WAV format from HTTP TTS";
            return false;
          }
          if (!stripper.HeaderParsed()) return true;
          if (!resampler_inited) {
            resampler.Reset(stripper.SampleRate(), stripper.Channels());
            resampler_inited = true;
          }
        } else {
          raw_pcm.assign(data, data + len);
        }

        if (raw_pcm.empty()) return true;
        resampler.Process(raw_pcm.data(), raw_pcm.size(), &pcm_24k);
        if (pcm_24k.empty()) return true;

        {
          std::lock_guard<std::mutex> lock(mu_);
          total_pcm_bytes_ += pcm_24k.size();
        }
        return on_pcm24k_ ? on_pcm24k_(pcm_24k.data(), pcm_24k.size()) : true;
      });

  if (meta.cancelled || aborted_ || (cancel_ && cancel_->IsCancelled())) {
    return false;
  }
  if (meta.status_code != 200) {
    std::lock_guard<std::mutex> lock(mu_);
    failed_ = true;
    error_msg_ = "HTTP " + std::to_string(meta.status_code) +
                 (meta.error.empty() ? "" : (": " + meta.error));
    spdlog::error("OpenAiStreamTts turn={} failed: {}", turn_id_, error_msg_);
    return false;
  }
  return !failed_;
}

TtsResult OpenAiStreamTts::Finish(int /*timeout_ms*/) {
  {
    std::lock_guard<std::mutex> lock(mu_);
    input_closed_ = true;
  }
  cv_.notify_all();

  if (worker_.joinable()) {
    worker_.join();
  }

  TtsResult res;
  {
    std::lock_guard<std::mutex> lock(mu_);
    active_ = false;
    res.total_chars = total_chars_;
    res.total_pcm_bytes = total_pcm_bytes_;
    if (aborted_ || (cancel_ && cancel_->IsCancelled())) {
      res.cancelled = true;
      res.error = "cancelled";
    } else if (failed_) {
      res.ok = false;
      res.error = error_msg_;
    } else {
      res.ok = true;
    }
  }

  if (meter_ && res.total_chars > 0) {
    meter_->RecordTts(res.total_chars);
  }
  return res;
}

void OpenAiStreamTts::Abort() {
  StopWorker();
}

}  // namespace xiaoai_plus::cascade
