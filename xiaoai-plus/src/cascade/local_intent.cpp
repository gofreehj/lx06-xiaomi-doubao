#include "cascade/local_intent.hpp"

#include <algorithm>
#include <cctype>
#include <string_view>
#include <vector>

namespace xiaoai_plus::cascade {
namespace {

std::string Normalize(const std::string& input) {
  std::string out;
  out.reserve(input.size());
  for (size_t i = 0; i < input.size();) {
    unsigned char c = static_cast<unsigned char>(input[i]);
    if (c < 0x80) {
      if (std::isalnum(c)) out.push_back(static_cast<char>(std::tolower(c)));
      ++i;
      continue;
    }
    // Strip common 3-byte UTF-8 Chinese punctuation (。，、！？；：“”（）)
    if (i + 2 < input.size()) {
      std::string_view sv(input.data() + i, 3);
      if (sv == "。" || sv == "，" || sv == "、" || sv == "！" || sv == "？" ||
          sv == "；" || sv == "：" || sv == "“" || sv == "”" || sv == "（" ||
          sv == "）" || sv == "　") {
        i += 3;
        continue;
      }
    }
    out.push_back(input[i]);
    ++i;
  }
  return out;
}

bool ContainsAny(const std::string& s, const std::vector<const char*>& patterns) {
  for (const char* p : patterns) {
    if (s.find(p) != std::string::npos) return true;
  }
  return false;
}

bool EqualsAny(const std::string& s, const std::vector<const char*>& patterns) {
  for (const char* p : patterns) {
    if (s == p) return true;
  }
  return false;
}

}  // namespace

LocalIntentResult ClassifyLocalIntent(const std::string& asr_text) {
  LocalIntentResult res;
  res.normalized_text = Normalize(asr_text);

  if (res.normalized_text.empty()) {
    res.kind = LocalIntentKind::kNoise;
    return res;
  }

  // Single-character filler / noise words
  if (EqualsAny(res.normalized_text,
                {"啊", "嗯", "哦", "呃", "哈", "喂", "欸", "哎", "呀", "噢", "唔", "哼", "a", "uh", "um"})) {
    res.kind = LocalIntentKind::kNoise;
    return res;
  }

  // Exact or short exit commands
  if (EqualsAny(res.normalized_text,
                {"退下", "退下吧", "再见", "拜拜", "闭嘴", "别说了", "停下", "停止",
                 "关闭", "关掉", "不用了", "没事了", "可以了", "好了谢谢", "退出", "退出吧"})) {
    res.kind = LocalIntentKind::kExit;
    return res;
  }

  // Volume adjustment commands (only match reasonably short utterances to avoid false triggers)
  if (res.normalized_text.size() <= 27) {
    if (ContainsAny(res.normalized_text,
                    {"声音大一点", "声音大点", "声音调大", "大声一点", "大声点",
                     "音量大一点", "音量调大", "音量加", "加大音量", "调大音量", "调高音量"})) {
      res.kind = LocalIntentKind::kVolumeUp;
      return res;
    }
    if (ContainsAny(res.normalized_text,
                    {"声音小一点", "声音小点", "声音调小", "小声一点", "小声点",
                     "音量小一点", "音量调小", "音量减", "减小音量", "调小音量", "调低音量"})) {
      res.kind = LocalIntentKind::kVolumeDown;
      return res;
    }
  }

  res.kind = LocalIntentKind::kPassThrough;
  return res;
}

}  // namespace xiaoai_plus::cascade
