#pragma once

#include <string>

namespace xiaoai_plus::cascade {

enum class LocalIntentKind {
  kPassThrough,
  kVolumeUp,
  kVolumeDown,
  kExit,
  kNoise,
};

struct LocalIntentResult {
  LocalIntentKind kind{LocalIntentKind::kPassThrough};
  std::string normalized_text;
};

// 0ms local intent classifier for volume control, session exit, and noise filtering.
LocalIntentResult ClassifyLocalIntent(const std::string& asr_text);

}  // namespace xiaoai_plus::cascade
