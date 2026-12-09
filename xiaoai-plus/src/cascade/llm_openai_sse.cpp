#include "cascade/llm_openai_sse.hpp"

#include <spdlog/spdlog.h>

#include <ctime>
#include <map>
#include <nlohmann/json.hpp>

namespace xiaoai_plus::cascade {
namespace {

std::string JoinUrl(const std::string& base, const std::string& suffix) {
  if (base.empty()) return suffix;
  if (base.back() == '/' && !suffix.empty() && suffix.front() == '/') {
    return base.substr(0, base.size() - 1) + suffix;
  }
  if (base.back() != '/' && !suffix.empty() && suffix.front() != '/') {
    return base + "/" + suffix;
  }
  return base + suffix;
}

size_t EstimateTokens(const std::string& text) {
  // Rough heuristic: ~2 bytes per token for Chinese/mixed text
  return std::max<size_t>(1, text.size() / 2);
}

}  // namespace

OpenAiSseLlm::OpenAiSseLlm(LlmConfig llm_cfg,
                           ConversationConfig conv_cfg,
                           std::shared_ptr<HttpsStreamClient> http_client,
                           std::shared_ptr<CostMeter> cost_meter,
                           std::shared_ptr<WebSearchClient> web_search,
                           std::shared_ptr<WeatherClient> weather,
                           LocalRpcCallback local_rpc,
                           std::function<bool()> local_rpc_available)
    : llm_cfg_(std::move(llm_cfg)),
      conv_cfg_(std::move(conv_cfg)),
      http_(std::move(http_client)),
      meter_(std::move(cost_meter)),
      web_search_(std::move(web_search)),
      weather_(std::move(weather)),
      local_rpc_(std::move(local_rpc)),
      local_rpc_available_(std::move(local_rpc_available)) {}

std::string OpenAiSseLlm::FormatLocalTimePrefix() {
  static const char* kWeekdays[7] = {
      "星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六"};
  std::time_t now = std::time(nullptr);
  struct tm local_tm {};
  localtime_r(&now, &local_tm);
  char buf[64] = {0};
  std::snprintf(buf, sizeof(buf), "【当前时间：%04d-%02d-%02d %s %02d:%02d】",
                local_tm.tm_year + 1900, local_tm.tm_mon + 1, local_tm.tm_mday,
                kWeekdays[local_tm.tm_wday % 7], local_tm.tm_hour, local_tm.tm_min);
  return std::string(buf);
}

void OpenAiSseLlm::ClearHistory() {
  std::lock_guard<std::mutex> lock(mu_);
  history_.clear();
}

void OpenAiSseLlm::UpdateSystemPrompt(const std::string& prompt) {
  std::lock_guard<std::mutex> lock(mu_);
  llm_cfg_.system_prompt = prompt;
}

void OpenAiSseLlm::PruneHistoryLocked() {
  const auto now = std::chrono::steady_clock::now();
  if (!history_.empty() && last_turn_at_.time_since_epoch().count() > 0) {
    const auto idle_s = std::chrono::duration_cast<std::chrono::seconds>(now - last_turn_at_).count();
    if (idle_s > conv_cfg_.history_ttl_seconds) {
      history_.clear();
      return;
    }
  }
  while (static_cast<int>(history_.size()) > conv_cfg_.max_history_turns) {
    history_.pop_front();
  }
  auto total_chars = [&]() {
    size_t n = 0;
    for (const auto& t : history_) n += t.user.size() + t.assistant.size();
    return n;
  };
  while (history_.size() > 1 && static_cast<int>(total_chars()) > conv_cfg_.max_history_chars) {
    history_.pop_front();
  }
}

nlohmann::json OpenAiSseLlm::BuildRequestBody(const std::string& user_text) const {
  nlohmann::json messages = nlohmann::json::array();
  const bool ws_on = (web_search_ && web_search_->Enabled());
  const bool wt_on = (weather_ && weather_->Enabled());
  const bool rpc_on = (local_rpc_ && (!local_rpc_available_ || local_rpc_available_()));
  std::string sys_prompt;
  {
    std::lock_guard<std::mutex> lock(mu_);
    sys_prompt = llm_cfg_.system_prompt;
  }
  if (!sys_prompt.empty()) {
    std::string sys = sys_prompt;
    if (wt_on) {
      sys += "仅当用户询问天气或气温预报时调用get_weather工具。";
    }
    if (ws_on) {
      sys += "仅当用户询问今天或近期新闻、交通限行、实时股价等必须联网才能知道的时效信息，或明确要求上网搜索时，才调用web_search工具；日常闲聊、笑话、常识、科普百科直接回答，不要调用任何工具。";
    }
    if (rpc_on) {
      sys += "当用户控制智能家居设备、调节灯光/空调/窗帘或查询设备状态时调用mijia_control工具；当用户要求播放音乐、点歌、切歌、暂停或停止播放音乐时调用music_control工具。";
    }
    messages.push_back({{"role", "system"}, {"content", sys}});
  }

  {
    std::lock_guard<std::mutex> lock(mu_);
    const auto now = std::chrono::steady_clock::now();
    bool expired = false;
    if (!history_.empty() && last_turn_at_.time_since_epoch().count() > 0) {
      const auto idle_s = std::chrono::duration_cast<std::chrono::seconds>(now - last_turn_at_).count();
      if (idle_s > conv_cfg_.history_ttl_seconds) expired = true;
    }
    if (!expired) {
      for (const auto& turn : history_) {
        messages.push_back({{"role", "user"}, {"content", turn.user}});
        messages.push_back({{"role", "assistant"}, {"content", turn.assistant}});
      }
    }
  }

  messages.push_back({{"role", "user"}, {"content", FormatLocalTimePrefix() + user_text}});

  nlohmann::json body = {
      {"model", llm_cfg_.model},
      {"messages", std::move(messages)},
      {"stream", true},
      {"max_tokens", llm_cfg_.max_tokens},
      {"temperature", llm_cfg_.temperature},
      {"stream_options", {{"include_usage", true}}},
  };

  if (ws_on || wt_on || rpc_on) {
    nlohmann::json tools = nlohmann::json::array();
    if (wt_on) {
      tools.push_back({
          {"type", "function"},
          {"function",
           {{"name", "get_weather"},
            {"description",
             "查询本地或指定经纬度的未来3天天气预报。location可留空使用默认本地位置，或传经纬度如117.199,39.0851。"},
            {"parameters",
             {{"type", "object"},
              {"properties",
               {{"location", {{"type", "string"}, {"description", "可选经纬度，默认留空查本地天气"}}}}},
              {"required", nlohmann::json::array()}}}}},
      });
    }
    if (ws_on) {
      tools.push_back({
          {"type", "function"},
          {"function",
           {{"name", "web_search"},
            {"description",
             "仅用于查询今天/近期新闻、交通限行、实时动态等时效性信息；常识、笑话、百科直接回答勿调用。topic可传general或news；time_range可传day、week、month。"},
            {"parameters",
             {{"type", "object"},
              {"properties",
               {{"query", {{"type", "string"}, {"description", "搜索关键词"}}},
                {"topic", {{"type", "string"}, {"enum", {"general", "news"}}}},
                {"time_range", {{"type", "string"}, {"enum", {"day", "week", "month", "year"}}}}}},
              {"required", nlohmann::json::array({"query"})}}}}},
      });
    }
    if (rpc_on) {
      tools.push_back({
          {"type", "function"},
          {"function",
           {{"name", "mijia_control"},
            {"description",
             "通过音箱本机米家服务控制智能家居设备或查询设备状态（如开关灯、调亮度、空调温度/模式、窗帘、查询室内温湿度）。"},
            {"parameters",
             {{"type", "object"},
              {"properties",
               {{"command",
                 {{"type", "string"},
                  {"description", "自然语言设备控制或状态查询指令，例如：打开客厅灯、把卧室空调调到26度、客厅灯开着吗"}}}}},
              {"required", nlohmann::json::array({"command"})}}}}},
      });
      tools.push_back({
          {"type", "function"},
          {"function",
           {{"name", "music_control"},
            {"description", "在音箱上点播在线音乐或执行切歌、上一首、重播、继续、停止、切换单曲循环等播控操作。"},
            {"parameters",
             {{"type", "object"},
              {"properties",
               {{"action",
                 {{"type", "string"},
                  {"enum", {"play", "next", "previous", "replay", "resume", "stop", "mode"}},
                  {"description", "播放操作类型"}}},
                {"query",
                 {{"type", "string"},
                  {"description", "当action为play时填歌名/歌手/歌单，为mode时填single或ordered，其余留空"}}}}},
              {"required", nlohmann::json::array({"action"})}}}}},
      });
    }
    body["tools"] = std::move(tools);
  }

  if (llm_cfg_.extra_body_json.is_object()) {
    for (auto it = llm_cfg_.extra_body_json.begin(); it != llm_cfg_.extra_body_json.end(); ++it) {
      body[it.key()] = it.value();
    }
  }
  return body;
}

LlmResult OpenAiSseLlm::StreamChat(uint64_t turn_id,
                                   const std::string& user_text,
                                   std::shared_ptr<TurnCancelToken> cancel,
                                   DeltaCallback on_delta,
                                   ToolStartCallback on_tool_start) {
  LlmResult res;
  if (!http_) {
    res.error = "missing HttpsStreamClient";
    return res;
  }

  {
    std::lock_guard<std::mutex> lock(mu_);
    PruneHistoryLocked();
  }

  const std::string url = JoinUrl(llm_cfg_.base_url, "/chat/completions");
  nlohmann::json req_json = BuildRequestBody(user_text);

  std::map<std::string, std::string> headers = {
      {"Authorization", "Bearer " + llm_cfg_.api_key},
      {"Accept", "text/event-stream"},
  };

  struct PendingToolCall {
    std::string id;
    std::string name;
    std::string arguments;
  };

  bool got_done = false;
  bool aborted_by_cb = false;
  int total_prompt_tokens = 0;
  int total_completion_tokens = 0;
  const auto t_chat_start = std::chrono::steady_clock::now();
  bool r0_first_recorded = false;

  // At most 2 rounds: round 0 (optional web_search tool_call), round 1 (final spoken answer).
  for (int round = 0; round < 2; ++round) {
    if (cancel && cancel->IsCancelled()) {
      res.cancelled = true;
      res.error = "cancelled";
      return res;
    }

    const std::string req_body = req_json.dump();
    std::map<int, PendingToolCall> tool_calls;
    std::string round_text;
    int prompt_tokens = 0;
    int completion_tokens = 0;
    got_done = false;

    HttpResponseMeta meta = http_->PostSseStream(
        url, headers, req_body, llm_cfg_.request_timeout_ms, cancel.get(),
        [&](const std::string& payload) -> bool {
          if (cancel && cancel->IsCancelled()) return false;
          if (payload.empty()) return true;
          if (payload == "[DONE]") {
            got_done = true;
            return false;
          }
          try {
            auto j = nlohmann::json::parse(payload);
            if (j.contains("usage") && j["usage"].is_object()) {
              const auto& u = j["usage"];
              if (u.contains("prompt_tokens") && u["prompt_tokens"].is_number_integer()) {
                prompt_tokens = u["prompt_tokens"].get<int>();
              }
              if (u.contains("completion_tokens") && u["completion_tokens"].is_number_integer()) {
                completion_tokens = u["completion_tokens"].get<int>();
              }
            }
            if (j.contains("choices") && j["choices"].is_array() && !j["choices"].empty()) {
              const auto& c0 = j["choices"][0];
              if (c0.contains("delta") && c0["delta"].is_object()) {
                const auto& delta = c0["delta"];
                if (delta.contains("tool_calls") && delta["tool_calls"].is_array()) {
                  if (round == 0 && !r0_first_recorded) {
                    r0_first_recorded = true;
                    res.r0_first_packet_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                                 std::chrono::steady_clock::now() - t_chat_start)
                                                 .count();
                  }
                  for (const auto& tc : delta["tool_calls"]) {
                    if (!tc.is_object()) continue;
                    const int idx = tc.value("index", 0);
                    auto& acc = tool_calls[idx];
                    if (tc.contains("id") && tc["id"].is_string()) {
                      acc.id = tc["id"].get<std::string>();
                    }
                    if (tc.contains("function") && tc["function"].is_object()) {
                      const auto& fn = tc["function"];
                      if (fn.contains("name") && fn["name"].is_string()) {
                        acc.name += fn["name"].get<std::string>();
                      }
                      if (fn.contains("arguments") && fn["arguments"].is_string()) {
                        acc.arguments += fn["arguments"].get<std::string>();
                      }
                    }
                  }
                }
                if (delta.contains("content") && delta["content"].is_string()) {
                  const std::string piece = delta["content"].get<std::string>();
                  if (!piece.empty()) {
                    if (round == 0 && !r0_first_recorded) {
                      r0_first_recorded = true;
                      res.r0_first_packet_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                                   std::chrono::steady_clock::now() - t_chat_start)
                                                   .count();
                    }
                    round_text += piece;
                    res.full_text += piece;
                    if (on_delta && !on_delta(piece)) {
                      aborted_by_cb = true;
                      return false;
                    }
                  }
                }
              }
            }
          } catch (const std::exception& e) {
            spdlog::warn("OpenAiSseLlm turn={} SSE JSON parse skipped: {}", turn_id, e.what());
          }
          return true;
        });

    if (meta.cancelled || (cancel && cancel->IsCancelled())) {
      res.cancelled = true;
      res.error = "cancelled";
      return res;
    }

    if (meta.status_code != 200) {
      res.error = "HTTP " + std::to_string(meta.status_code) +
                  (meta.error.empty() ? "" : (": " + meta.error));
      spdlog::error("OpenAiSseLlm turn={} round={} failed: {}", turn_id, round, res.error);
      return res;
    }

    total_prompt_tokens += prompt_tokens > 0 ? prompt_tokens : static_cast<int>(EstimateTokens(req_body));
    total_completion_tokens +=
        completion_tokens > 0 ? completion_tokens : static_cast<int>(EstimateTokens(round_text));

    if (aborted_by_cb) {
      res.cancelled = true;
      return res;
    }

    // If the model requested tool_calls on round 0 and any tool is enabled, execute and run round 1.
    const bool rpc_on = (local_rpc_ && (!local_rpc_available_ || local_rpc_available_()));
    const bool any_tool_enabled =
        (web_search_ && web_search_->Enabled()) || (weather_ && weather_->Enabled()) || rpc_on;
    if (round == 0 && !tool_calls.empty() && any_tool_enabled) {
      nlohmann::json assistant_tcs = nlohmann::json::array();
      for (const auto& [idx, tc] : tool_calls) {
        const std::string call_id = tc.id.empty() ? ("call_" + std::to_string(idx)) : tc.id;
        assistant_tcs.push_back({
            {"id", call_id},
            {"type", "function"},
            {"function", {{"name", tc.name}, {"arguments", tc.arguments}}},
        });
      }
      nlohmann::json assistant_msg = {{"role", "assistant"}, {"tool_calls", assistant_tcs}};
      if (!round_text.empty()) assistant_msg["content"] = round_text;
      req_json["messages"].push_back(std::move(assistant_msg));

      for (const auto& [idx, tc] : tool_calls) {
        const std::string call_id = tc.id.empty() ? ("call_" + std::to_string(idx)) : tc.id;
        std::string tool_output;
        if (on_tool_start &&
            (tc.name == "get_weather" || tc.name == "web_search" || tc.name == "music_control")) {
          on_tool_start(tc.name);
        }
        if (tc.name == "get_weather" && weather_ && weather_->Enabled()) {
          std::string location;
          try {
            auto args = nlohmann::json::parse(tc.arguments);
            if (args.is_object() && args.contains("location") && args["location"].is_string()) {
              location = args["location"].get<std::string>();
            }
          } catch (...) {
          }
          const auto t0 = std::chrono::steady_clock::now();
          tool_output = weather_->GetForecast(location, cancel.get());
          const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
          res.tool_name = "get_weather";
          res.tool_ms += ms;
          spdlog::info("OpenAiSseLlm: turn={} get_weather('{}') took {}ms (out={}B)",
                       turn_id, location, ms, tool_output.size());
        } else if (tc.name == "web_search" && web_search_ && web_search_->Enabled()) {
          std::string query, topic, time_range;
          try {
            auto args = nlohmann::json::parse(tc.arguments);
            if (args.is_object()) {
              query = args.value("query", "");
              topic = args.value("topic", "general");
              time_range = args.value("time_range", "");
            }
          } catch (...) {
          }
          const auto t0 = std::chrono::steady_clock::now();
          tool_output = web_search_->Search(query, topic, time_range, cancel.get());
          const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
          res.tool_name = "web_search";
          res.tool_ms += ms;
          spdlog::info("OpenAiSseLlm: turn={} web_search('{}') took {}ms (out={}B)",
                       turn_id, query, ms, tool_output.size());
        } else if (tc.name == "mijia_control" && rpc_on) {
          std::string command;
          try {
            auto args = nlohmann::json::parse(tc.arguments);
            if (args.is_object() && args.contains("command") && args["command"].is_string()) {
              command = args["command"].get<std::string>();
            }
          } catch (...) {
          }
          const auto t0 = std::chrono::steady_clock::now();
          std::string resp;
          const std::string req =
              nlohmann::json({{"target", "mijia"}, {"command", command}}).dump();
          auto is_canceled = [&]() -> bool { return cancel && cancel->IsCancelled(); };
          if (local_rpc_(req, &resp, std::chrono::milliseconds(16000), is_canceled) &&
              !resp.empty()) {
            tool_output = resp;
          } else {
            tool_output = nlohmann::json({{"code", 1}, {"message", "音箱米家控制未响应"}}).dump();
          }
          const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
          res.tool_name = "mijia_control";
          res.tool_ms += ms;
          spdlog::info("OpenAiSseLlm: turn={} mijia_control('{}') took {}ms (out={}B)",
                       turn_id, command, ms, tool_output.size());
        } else if (tc.name == "music_control" && rpc_on) {
          std::string action, query;
          try {
            auto args = nlohmann::json::parse(tc.arguments);
            if (args.is_object()) {
              action = args.value("action", "");
              query = args.value("query", "");
            }
          } catch (...) {
          }
          const auto t0 = std::chrono::steady_clock::now();
          std::string resp;
          const std::string req =
              nlohmann::json({{"target", "music"}, {"action", action}, {"query", query}}).dump();
          auto rpc_timeout = std::chrono::milliseconds(14000);
          if (action == "play") {
            rpc_timeout = std::chrono::milliseconds(38000);
          } else if (action == "next" || action == "previous" || action == "replay") {
            rpc_timeout = std::chrono::milliseconds(24000);
          }
          auto is_canceled = [&]() -> bool { return cancel && cancel->IsCancelled(); };
          if (local_rpc_(req, &resp, rpc_timeout, is_canceled) && !resp.empty()) {
            tool_output = resp;
          } else {
            tool_output = nlohmann::json({{"code", 1}, {"message", "音箱音乐服务未响应"}}).dump();
          }
          const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
          res.tool_name = "music_control";
          res.tool_ms += ms;
          spdlog::info("OpenAiSseLlm: turn={} music_control('{}','{}') took {}ms (out={}B)",
                       turn_id, action, query, ms, tool_output.size());
        } else {
          tool_output = nlohmann::json({{"error", "unsupported tool: " + tc.name}}).dump();
        }
        req_json["messages"].push_back({
            {"role", "tool"},
            {"tool_call_id", call_id},
            {"content", tool_output},
        });
      }
      // Disable further tool calls in round 1 so the model produces the final spoken reply.
      req_json.erase("tools");
      continue;
    }

    break;
  }

  if (!res.full_text.empty() || got_done) {
    res.ok = true;
    res.prompt_tokens = total_prompt_tokens;
    res.completion_tokens = total_completion_tokens;

    if (meter_) {
      meter_->RecordLlm(static_cast<uint64_t>(res.prompt_tokens),
                        static_cast<uint64_t>(res.completion_tokens));
    }

    if (!res.full_text.empty()) {
      std::lock_guard<std::mutex> lock(mu_);
      history_.push_back(HistoryTurn{user_text, res.full_text});
      last_turn_at_ = std::chrono::steady_clock::now();
      PruneHistoryLocked();
    }
  } else {
    res.error = "empty LLM response";
  }

  return res;
}

}  // namespace xiaoai_plus::cascade
