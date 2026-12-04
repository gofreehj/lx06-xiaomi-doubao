#include "cascade/web_search.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <map>
#include <nlohmann/json.hpp>

namespace xiaoai_plus::cascade {
namespace {

// Truncates UTF-8 string cleanly at codepoint boundary to at most max_bytes bytes.
std::string TruncateUtf8(const std::string& s, size_t max_bytes) {
  if (s.size() <= max_bytes) return s;
  size_t cut = max_bytes;
  while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0u) == 0x80u) {
    --cut;
  }
  return s.substr(0, cut);
}

}  // namespace

WebSearchClient::WebSearchClient(WebSearchConfig cfg, std::shared_ptr<HttpsStreamClient> http_client)
    : cfg_(std::move(cfg)), http_(std::move(http_client)) {}

std::string WebSearchClient::SummarizeTavilyResponse(const std::string& query,
                                                     const std::string& raw_body,
                                                     int max_results) {
  nlohmann::json out = {{"query", query}, {"results", nlohmann::json::array()}};
  try {
    auto j = nlohmann::json::parse(raw_body);
    if (j.contains("answer") && j["answer"].is_string()) {
      const std::string ans = j["answer"].get<std::string>();
      if (!ans.empty()) out["answer"] = TruncateUtf8(ans, 600);
    }
    if (j.contains("results") && j["results"].is_array()) {
      int count = 0;
      for (const auto& item : j["results"]) {
        if (count >= std::clamp(max_results, 1, 5)) break;
        if (!item.is_object()) continue;
        nlohmann::json entry = nlohmann::json::object();
        if (item.contains("title") && item["title"].is_string()) {
          entry["title"] = TruncateUtf8(item["title"].get<std::string>(), 120);
        }
        if (item.contains("content") && item["content"].is_string()) {
          entry["content"] = TruncateUtf8(item["content"].get<std::string>(), 320);
        }
        if (item.contains("published_date") && item["published_date"].is_string()) {
          entry["date"] = item["published_date"].get<std::string>();
        }
        out["results"].push_back(std::move(entry));
        ++count;
      }
    }
  } catch (const std::exception& e) {
    out["error"] = std::string("parse error: ") + e.what();
  }
  return out.dump();
}

std::string WebSearchClient::SummarizeBaiduResponse(const std::string& query,
                                                    const std::string& raw_body,
                                                    int max_results) {
  nlohmann::json out = {{"query", query}, {"results", nlohmann::json::array()}};
  try {
    auto j = nlohmann::json::parse(raw_body);
    if (j.contains("references") && j["references"].is_array()) {
      int count = 0;
      for (const auto& item : j["references"]) {
        if (count >= std::clamp(max_results, 1, 5)) break;
        if (!item.is_object()) continue;
        nlohmann::json entry = nlohmann::json::object();
        if (item.contains("title") && item["title"].is_string()) {
          entry["title"] = TruncateUtf8(item["title"].get<std::string>(), 120);
        }
        std::string text;
        if (item.contains("content") && item["content"].is_string()) {
          text = item["content"].get<std::string>();
        }
        if (text.empty() && item.contains("snippet") && item["snippet"].is_string()) {
          text = item["snippet"].get<std::string>();
        }
        if (!text.empty()) {
          entry["content"] = TruncateUtf8(text, 320);
        }
        if (item.contains("date") && item["date"].is_string() && !item["date"].get<std::string>().empty()) {
          entry["date"] = item["date"].get<std::string>();
        }
        if (item.contains("website") && item["website"].is_string() && !item["website"].get<std::string>().empty()) {
          entry["source"] = item["website"].get<std::string>();
        }
        out["results"].push_back(std::move(entry));
        ++count;
      }
    } else if (j.contains("message") && j["message"].is_string()) {
      out["error"] = j["message"].get<std::string>();
    }
  } catch (const std::exception& e) {
    out["error"] = std::string("parse error: ") + e.what();
  }
  return out.dump();
}

std::string WebSearchClient::Search(const std::string& query,
                                    const std::string& topic,
                                    const std::string& time_range,
                                    TurnCancelToken* cancel) const {
  if (!Enabled() || !http_) {
    return nlohmann::json({{"error", "web_search not enabled"}}).dump();
  }
  if (query.empty()) {
    return nlohmann::json({{"error", "empty query"}}).dump();
  }

  const bool is_baidu = (cfg_.provider == "baidu");
  const int top_k = std::clamp(cfg_.max_results, 1, 5);
  std::string url = cfg_.url;
  nlohmann::json req;

  if (is_baidu) {
    if (url.empty() || url.find("tavily.com") != std::string::npos) {
      url = "https://qianfan.baidubce.com/v2/ai_search/web_search";
    }
    req = {
        {"messages", nlohmann::json::array({{{"role", "user"}, {"content", query}}})},
        {"search_source", "baidu_search_v2"},
        {"edition", "lite"},
        {"resource_type_filter", nlohmann::json::array({{{"type", "web"}, {"top_k", top_k}}})},
    };
    if (time_range == "day" || time_range == "week") {
      req["search_recency_filter"] = "week";
    } else if (time_range == "month") {
      req["search_recency_filter"] = "month";
    } else if (time_range == "year") {
      req["search_recency_filter"] = "year";
    }
  } else {
    req = {
        {"query", query},
        {"topic", (topic == "news") ? "news" : "general"},
        {"search_depth", cfg_.search_depth.empty() ? "basic" : cfg_.search_depth},
        {"max_results", top_k},
        {"include_answer", true},
        {"include_raw_content", false},
        {"include_images", false},
    };
    if (time_range == "day" || time_range == "week" || time_range == "month" || time_range == "year") {
      req["time_range"] = time_range;
    }
  }

  std::map<std::string, std::string> headers = {
      {"Authorization", "Bearer " + cfg_.api_key},
  };

  std::string body;
  HttpResponseMeta meta = http_->PostBinaryStream(
      url, headers, req.dump(), cfg_.timeout_ms, cancel,
      [&](const uint8_t* data, size_t len) -> bool {
        if (body.size() < 65536) {
          body.append(reinterpret_cast<const char*>(data), len);
        }
        return true;
      });

  if (meta.cancelled || (cancel && cancel->IsCancelled())) {
    return nlohmann::json({{"error", "cancelled"}}).dump();
  }
  if (meta.status_code != 200) {
    spdlog::warn("WebSearchClient({}): HTTP {} err='{}'", cfg_.provider, meta.status_code, meta.error);
    return nlohmann::json({{"error", "search failed HTTP " + std::to_string(meta.status_code)}}).dump();
  }

  return is_baidu ? SummarizeBaiduResponse(query, body, cfg_.max_results)
                  : SummarizeTavilyResponse(query, body, cfg_.max_results);
}

}  // namespace xiaoai_plus::cascade
