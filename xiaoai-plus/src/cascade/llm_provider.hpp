#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "cascade/cancel_token.hpp"

namespace xiaoai_plus::cascade {

struct LlmResult {
  bool ok{false};
  bool cancelled{false};
  std::string full_text;
  int prompt_tokens{0};
  int completion_tokens{0};
  int64_t r0_first_packet_ms{0};
  std::string tool_name;
  int64_t tool_ms{0};
  std::string error;
};

// Unified streaming LLM provider interface (OpenAI-compatible SSE).
class LlmProvider {
 public:
  // Called incrementally with UTF-8 content deltas; return false to abort early.
  using DeltaCallback = std::function<bool(const std::string& delta)>;
  // Optional callback fired immediately when a tool call (e.g. web_search/get_weather) starts.
  using ToolStartCallback = std::function<void(const std::string& tool_name)>;

  virtual ~LlmProvider() = default;

  virtual const char* Name() const = 0;

  virtual LlmResult StreamChat(uint64_t turn_id,
                               const std::string& user_text,
                               std::shared_ptr<TurnCancelToken> cancel,
                               DeltaCallback on_delta,
                               ToolStartCallback on_tool_start = nullptr) = 0;

  virtual void ClearHistory() = 0;

  virtual void UpdateSystemPrompt(const std::string&) {}
};

}  // namespace xiaoai_plus::cascade
