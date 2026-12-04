#pragma once

#include <mutex>
#include <string>

namespace xiaoai_plus::device {

enum class LedMode { kOff = 0, kListen = 1, kThink = 2, kSpeak = 3 };

class ListeningLed {
 public:
  static void SetMode(LedMode mode, bool send_command = true);
  static void NativeTakeover();

 private:
  static inline std::mutex mu_;
  static inline LedMode desired_{LedMode::kOff};
  static inline LedMode applied_{LedMode::kOff};
  static inline bool worker_running_{false};
};

void PauseMphelperBounded();
bool SayRepeatBounded(const std::string& message);

}  // namespace xiaoai_plus::device
