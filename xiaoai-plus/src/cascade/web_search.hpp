#pragma once

#include <memory>
#include <string>

#include "cascade/cancel_token.hpp"
#include "cascade/cascade_config.hpp"
#include "cascade/https_stream_client.hpp"

namespace xiaoai_plus::cascade {

// Vendor-neutral web search tool backend (currently Tavily Search API).
// Reuses the shared HttpsStreamClient (global SSL_CTX + Keep-Alive + TurnCancelToken).
class WebSearchClient {
 public:
  WebSearchClient(WebSearchConfig cfg, std::shared_ptr<HttpsStreamClient> http_client);

  bool Enabled() const { return cfg_.enabled && !cfg_.api_key.empty(); }

  // Executes a search query and returns a compact JSON string suitable for LLM tool response.
  std::string Search(const std::string& query,
                     const std::string& topic,
                     const std::string& time_range,
                     TurnCancelToken* cancel) const;

  // Summarizes raw Tavily JSON response into a compact payload (exposed for unit tests).
  static std::string SummarizeTavilyResponse(const std::string& query,
                                             const std::string& raw_body,
                                             int max_results);

  // Summarizes raw Baidu Qianfan v2/ai_search/web_search JSON response (exposed for unit tests).
  static std::string SummarizeBaiduResponse(const std::string& query,
                                            const std::string& raw_body,
                                            int max_results);

 private:
  WebSearchConfig cfg_;
  std::shared_ptr<HttpsStreamClient> http_;
};

}  // namespace xiaoai_plus::cascade
