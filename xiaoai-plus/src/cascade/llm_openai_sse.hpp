#pragma once

#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include "cascade/cascade_config.hpp"
#include "cascade/cost_meter.hpp"
#include "cascade/https_stream_client.hpp"
#include "cascade/llm_provider.hpp"
#include "cascade/weather_client.hpp"
#include "cascade/web_search.hpp"

namespace xiaoai_plus::cascade {

// Unified OpenAI-compatible SSE streaming LLM provider.
// Works with Volcano Ark, SiliconFlow, DashScope, DeepSeek, and OpenAI.
class OpenAiSseLlm final : public LlmProvider {
 public:
  using LocalRpcCallback = std::function<bool(const std::string& req_json,
                                              std::string* resp_json,
                                              std::chrono::milliseconds timeout,
                                              const std::function<bool()>& is_canceled)>;

  OpenAiSseLlm(LlmConfig llm_cfg,
               ConversationConfig conv_cfg,
               std::shared_ptr<HttpsStreamClient> http_client,
               std::shared_ptr<CostMeter> cost_meter = nullptr,
               std::shared_ptr<WebSearchClient> web_search = nullptr,
               std::shared_ptr<WeatherClient> weather = nullptr,
               LocalRpcCallback local_rpc = nullptr,
               std::function<bool()> local_rpc_available = nullptr);

  const char* Name() const override { return "openai_sse"; }

  LlmResult StreamChat(uint64_t turn_id,
                       const std::string& user_text,
                       std::shared_ptr<TurnCancelToken> cancel,
                       DeltaCallback on_delta,
                       ToolStartCallback on_tool_start = nullptr) override;

  void ClearHistory() override;
  void UpdateSystemPrompt(const std::string& prompt) override;

  // Exposed for unit tests: builds the chat/completions request JSON body.
  nlohmann::json BuildRequestBody(const std::string& user_text) const;

  // Formats local time prefix ("【当前时间：YYYY-MM-DD 星期X HH:MM】").
  static std::string FormatLocalTimePrefix();

 private:
  struct HistoryTurn {
    std::string user;
    std::string assistant;
  };

  void PruneHistoryLocked();

  LlmConfig llm_cfg_;
  ConversationConfig conv_cfg_;
  std::shared_ptr<HttpsStreamClient> http_;
  std::shared_ptr<CostMeter> meter_;
  std::shared_ptr<WebSearchClient> web_search_;
  std::shared_ptr<WeatherClient> weather_;
  LocalRpcCallback local_rpc_;
  std::function<bool()> local_rpc_available_;

  mutable std::mutex mu_;
  std::deque<HistoryTurn> history_;
  std::chrono::steady_clock::time_point last_turn_at_{};
};

}  // namespace xiaoai_plus::cascade
