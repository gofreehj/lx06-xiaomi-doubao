#include "cascade/cost_meter.hpp"

#include <sys/stat.h>

#include <ctime>
#include <fstream>
#include <nlohmann/json.hpp>

namespace xiaoai_plus::cascade {
namespace {

void EnsureDirRecursive(const std::string& path) {
  if (path.empty()) return;
  std::string cur;
  size_t pos = 0;
  if (path[0] == '/') {
    cur = "/";
    pos = 1;
  }
  while (pos < path.size()) {
    size_t slash = path.find('/', pos);
    if (slash == std::string::npos) {
      cur += path.substr(pos);
      ::mkdir(cur.c_str(), 0700);
      break;
    }
    cur += path.substr(pos, slash - pos);
    ::mkdir(cur.c_str(), 0700);
    cur += "/";
    pos = slash + 1;
  }
}

}  // namespace

CostMeter::CostMeter(std::string usage_dir) : usage_dir_(std::move(usage_dir)) {
  std::lock_guard<std::mutex> lock(mu_);
  current_.date = TodayDateString();
  if (!usage_dir_.empty()) {
    EnsureDirRecursive(usage_dir_);
    const std::string file = usage_dir_ + "/" + current_.date + ".json";
    std::ifstream ifs(file);
    if (ifs.is_open()) {
      try {
        nlohmann::json j = nlohmann::json::parse(ifs);
        current_.turns = j.value("turns", 0ULL);
        current_.asr_audio_ms = j.value("asr_audio_ms", 0ULL);
        current_.llm_prompt_tokens = j.value("llm_prompt_tokens", 0ULL);
        current_.llm_completion_tokens = j.value("llm_completion_tokens", 0ULL);
        current_.tts_chars = j.value("tts_chars", 0ULL);
      } catch (...) {
      }
    }
  }
}

std::string CostMeter::TodayDateString() {
  std::time_t now = std::time(nullptr);
  struct tm local_tm {};
  localtime_r(&now, &local_tm);
  char buf[16] = {0};
  std::strftime(buf, sizeof(buf), "%Y-%m-%d", &local_tm);
  return std::string(buf);
}

void CostMeter::RotateIfNeededLocked(const std::string& today) {
  if (current_.date != today) {
    current_ = DailyUsageSnapshot{};
    current_.date = today;
  }
}

void CostMeter::PersistLocked() const {
  if (usage_dir_.empty()) return;
  EnsureDirRecursive(usage_dir_);
  const std::string tmp_file = usage_dir_ + "/" + current_.date + ".json.tmp";
  const std::string final_file = usage_dir_ + "/" + current_.date + ".json";
  nlohmann::json j = {
      {"date", current_.date},
      {"turns", current_.turns},
      {"asr_audio_ms", current_.asr_audio_ms},
      {"llm_prompt_tokens", current_.llm_prompt_tokens},
      {"llm_completion_tokens", current_.llm_completion_tokens},
      {"tts_chars", current_.tts_chars},
  };
  std::ofstream ofs(tmp_file, std::ios::trunc);
  if (!ofs.is_open()) return;
  ofs << j.dump(2) << "\n";
  ofs.close();
  ::rename(tmp_file.c_str(), final_file.c_str());
}

void CostMeter::RecordAsr(uint64_t audio_ms) {
  std::lock_guard<std::mutex> lock(mu_);
  RotateIfNeededLocked(TodayDateString());
  current_.asr_audio_ms += audio_ms;
  PersistLocked();
}

void CostMeter::RecordLlm(uint64_t prompt_tokens, uint64_t completion_tokens) {
  std::lock_guard<std::mutex> lock(mu_);
  RotateIfNeededLocked(TodayDateString());
  current_.llm_prompt_tokens += prompt_tokens;
  current_.llm_completion_tokens += completion_tokens;
  PersistLocked();
}

void CostMeter::RecordTts(uint64_t chars) {
  std::lock_guard<std::mutex> lock(mu_);
  RotateIfNeededLocked(TodayDateString());
  current_.tts_chars += chars;
  PersistLocked();
}

void CostMeter::RecordTurn() {
  std::lock_guard<std::mutex> lock(mu_);
  RotateIfNeededLocked(TodayDateString());
  current_.turns += 1;
  PersistLocked();
}

DailyUsageSnapshot CostMeter::Snapshot() const {
  std::lock_guard<std::mutex> lock(mu_);
  return current_;
}

}  // namespace xiaoai_plus::cascade
