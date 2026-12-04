#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace xiaoai_plus::cascade {

struct DailyUsageSnapshot {
  std::string date;
  uint64_t turns{0};
  uint64_t asr_audio_ms{0};
  uint64_t llm_prompt_tokens{0};
  uint64_t llm_completion_tokens{0};
  uint64_t tts_chars{0};
};

// Lightweight thread-safe daily usage meter persisted as JSON under /tmp (never /data flash).
class CostMeter {
 public:
  explicit CostMeter(std::string usage_dir);

  void RecordAsr(uint64_t audio_ms);
  void RecordLlm(uint64_t prompt_tokens, uint64_t completion_tokens);
  void RecordTts(uint64_t chars);
  void RecordTurn();

  DailyUsageSnapshot Snapshot() const;
  std::vector<DailyUsageSnapshot> RecentDays(size_t max_days = 7) const;

 private:
  void RotateIfNeededLocked(const std::string& today);
  void PersistLocked() const;
  static std::string TodayDateString();

  std::string usage_dir_;
  mutable std::mutex mu_;
  DailyUsageSnapshot current_;
};

}  // namespace xiaoai_plus::cascade
