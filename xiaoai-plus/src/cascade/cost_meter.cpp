#include "cascade/cost_meter.hpp"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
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

std::vector<DailyUsageSnapshot> CostMeter::RecentDays(size_t max_days) const {
  std::vector<DailyUsageSnapshot> list;
  DailyUsageSnapshot today_snap;
  {
    std::lock_guard<std::mutex> lock(mu_);
    today_snap = current_;
  }
  if (usage_dir_.empty()) {
    list.push_back(today_snap);
    return list;
  }

  DIR* dir = ::opendir(usage_dir_.c_str());
  if (!dir) {
    list.push_back(today_snap);
    return list;
  }

  std::vector<std::string> dates;
  struct dirent* ent = nullptr;
  while ((ent = ::readdir(dir)) != nullptr) {
    std::string name(ent->d_name);
    // Match YYYY-MM-DD.json (15 chars)
    if (name.size() == 15 && name[4] == '-' && name[7] == '-' &&
        name.compare(10, 5, ".json") == 0) {
      dates.push_back(name.substr(0, 10));
    }
  }
  ::closedir(dir);

  std::sort(dates.rbegin(), dates.rend());  // newest first
  // Prune files older than 14 days to keep /tmp bounded.
  for (size_t i = 14; i < dates.size(); ++i) {
    const std::string old_path = usage_dir_ + "/" + dates[i] + ".json";
    ::unlink(old_path.c_str());
  }

  bool has_today = false;
  for (size_t i = 0; i < dates.size() && list.size() < max_days; ++i) {
    if (dates[i] == today_snap.date) {
      list.push_back(today_snap);
      has_today = true;
      continue;
    }
    const std::string path = usage_dir_ + "/" + dates[i] + ".json";
    std::ifstream ifs(path);
    if (!ifs.is_open()) continue;
    try {
      nlohmann::json j = nlohmann::json::parse(ifs);
      DailyUsageSnapshot s;
      s.date = dates[i];
      s.turns = j.value("turns", 0ULL);
      s.asr_audio_ms = j.value("asr_audio_ms", 0ULL);
      s.llm_prompt_tokens = j.value("llm_prompt_tokens", 0ULL);
      s.llm_completion_tokens = j.value("llm_completion_tokens", 0ULL);
      s.tts_chars = j.value("tts_chars", 0ULL);
      list.push_back(std::move(s));
    } catch (...) {
    }
  }
  if (!has_today) {
    list.insert(list.begin(), today_snap);
    if (list.size() > max_days) list.resize(max_days);
  }
  return list;
}

}  // namespace xiaoai_plus::cascade
