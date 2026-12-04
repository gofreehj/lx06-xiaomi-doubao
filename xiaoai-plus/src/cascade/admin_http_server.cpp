#include "cascade/admin_http_server.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <spdlog/spdlog.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>

#include "cascade/admin_ui_html.hpp"

namespace xiaoai_plus::cascade {
namespace {

constexpr size_t kMaxHttpRequestBytes = 32768;

std::string ToLower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string TrimStr(std::string s) {
  size_t b = 0;
  while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return s.substr(b, e - b);
}

bool IsMaskedOrEmpty(const std::string& s) {
  return s.empty() || s.rfind("****", 0) == 0;
}

const char* StatusText(int code) {
  switch (code) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 413: return "Payload Too Large";
    default: return "Internal Server Error";
  }
}

std::string FormatHttpResponse(int status, const std::string& content_type, const std::string& body) {
  std::ostringstream os;
  os << "HTTP/1.1 " << status << " " << StatusText(status) << "\r\n"
     << "Content-Type: " << content_type << "\r\n"
     << "Content-Length: " << body.size() << "\r\n"
     << "Cache-Control: no-store\r\n"
     << "Connection: close\r\n\r\n"
     << body;
  return os.str();
}

nlohmann::json MakeField(const char* key, const char* label, const char* type,
                         nlohmann::json value, bool hot = false,
                         nlohmann::json options = nullptr) {
  nlohmann::json f = {
      {"key", key},
      {"label", label},
      {"type", type},
      {"value", std::move(value)},
      {"hot", hot},
  };
  if (!options.is_null()) f["options"] = std::move(options);
  return f;
}

}  // namespace

AdminHttpServer::AdminHttpServer(std::string config_path,
                                 CascadeConfig initial_cfg,
                                 CascadeApp* app,
                                 std::shared_ptr<CostMeter> meter,
                                 std::function<void()> on_restart_request,
                                 std::string log_path)
    : config_path_(std::move(config_path)),
      log_path_(std::move(log_path)),
      app_(app),
      meter_(std::move(meter)),
      on_restart_request_(std::move(on_restart_request)),
      cfg_(std::move(initial_cfg)) {}

AdminHttpServer::~AdminHttpServer() {
  Stop();
}

bool AdminHttpServer::Start() {
  if (!cfg_.admin.enabled) return true;
  if (running_.exchange(true)) return true;

  listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
  if (listen_fd_ < 0) {
    spdlog::error("AdminHttpServer: socket failed: {}", std::strerror(errno));
    running_.store(false);
    return false;
  }

  int one = 1;
  (void)::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(cfg_.admin.listen_port));
  if (::inet_pton(AF_INET, cfg_.admin.listen_addr.c_str(), &addr.sin_addr) != 1) {
    spdlog::error("AdminHttpServer: invalid listen_addr '{}'", cfg_.admin.listen_addr);
    ::close(listen_fd_);
    listen_fd_ = -1;
    running_.store(false);
    return false;
  }

  if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    spdlog::error("AdminHttpServer: bind {}:{} failed: {}",
                  cfg_.admin.listen_addr, cfg_.admin.listen_port, std::strerror(errno));
    ::close(listen_fd_);
    listen_fd_ = -1;
    running_.store(false);
    return false;
  }

  if (::listen(listen_fd_, 8) != 0) {
    spdlog::error("AdminHttpServer: listen failed: {}", std::strerror(errno));
    ::close(listen_fd_);
    listen_fd_ = -1;
    running_.store(false);
    return false;
  }

  spdlog::info("AdminHttpServer listening on http://{}:{}",
               cfg_.admin.listen_addr, cfg_.admin.listen_port);
  thread_ = std::thread(&AdminHttpServer::ServeLoop, this);
  return true;
}

void AdminHttpServer::Stop() {
  if (!running_.exchange(false)) return;
  if (listen_fd_ >= 0) {
    (void)::shutdown(listen_fd_, SHUT_RDWR);
    ::close(listen_fd_);
    listen_fd_ = -1;
  }
  if (thread_.joinable()) thread_.join();
}

void AdminHttpServer::ServeLoop() {
  while (running_.load(std::memory_order_acquire)) {
    pollfd pfd{};
    pfd.fd = listen_fd_;
    pfd.events = POLLIN;
    const int pr = ::poll(&pfd, 1, 500);
    if (pr <= 0) continue;

    sockaddr_in peer{};
    socklen_t len = sizeof(peer);
    const int cfd = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&peer), &len);
    if (cfd < 0) continue;

    HandleClient(cfd);
    ::close(cfd);
  }
}

void AdminHttpServer::HandleClient(int cfd) {
  std::string raw;
  raw.reserve(2048);
  size_t header_end = std::string::npos;
  size_t content_length = 0;

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
  while (raw.size() < kMaxHttpRequestBytes) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) break;
    const int rem_ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
    pollfd pfd{cfd, POLLIN, 0};
    if (::poll(&pfd, 1, std::max(1, rem_ms)) <= 0) break;

    char buf[1024];
    const ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
    if (n <= 0) break;
    raw.append(buf, static_cast<size_t>(n));

    if (header_end == std::string::npos) {
      header_end = raw.find("\r\n\r\n");
      if (header_end != std::string::npos) {
        std::istringstream hs(raw.substr(0, header_end));
        std::string line;
        std::getline(hs, line);
        while (std::getline(hs, line)) {
          size_t colon = line.find(':');
          if (colon != std::string::npos) {
            if (ToLower(TrimStr(line.substr(0, colon))) == "content-length") {
              content_length =
                  static_cast<size_t>(std::strtoul(line.substr(colon + 1).c_str(), nullptr, 10));
            }
          }
        }
      }
    }
    if (header_end != std::string::npos && raw.size() >= header_end + 4 + content_length) {
      break;
    }
  }

  const std::string resp = HandleRawHttpForTest(raw);
  size_t sent = 0;
  while (sent < resp.size()) {
    const ssize_t n = ::send(cfd, resp.data() + sent, resp.size() - sent, MSG_NOSIGNAL);
    if (n <= 0) break;
    sent += static_cast<size_t>(n);
  }
}

std::string AdminHttpServer::HandleRawHttpForTest(const std::string& raw) {
  const size_t hdr_end = raw.find("\r\n\r\n");
  if (hdr_end == std::string::npos) {
    return FormatHttpResponse(400, "application/json", R"({"ok":false,"error":"bad request"})");
  }
  std::istringstream hs(raw.substr(0, hdr_end));
  std::string req_line;
  if (!std::getline(hs, req_line)) {
    return FormatHttpResponse(400, "application/json", R"({"ok":false,"error":"empty request"})");
  }
  std::istringstream rl(req_line);
  std::string method, path;
  rl >> method >> path;
  const size_t qpos = path.find('?');
  if (qpos != std::string::npos) path = path.substr(0, qpos);

  std::string token;
  std::string line;
  while (std::getline(hs, line)) {
    size_t colon = line.find(':');
    if (colon != std::string::npos) {
      if (ToLower(TrimStr(line.substr(0, colon))) == "x-admin-token") {
        token = TrimStr(line.substr(colon + 1));
      }
    }
  }
  const std::string body = raw.substr(hdr_end + 4);
  const HttpResponse res = Dispatch(method, path, token, body);
  return FormatHttpResponse(res.status, res.content_type, res.body);
}

AdminHttpServer::HttpResponse AdminHttpServer::Dispatch(const std::string& method,
                                                        const std::string& path,
                                                        const std::string& token,
                                                        const std::string& body) {
  if (method == "GET" && (path == "/" || path == "/index.html")) {
    return HttpResponse{200, "text/html; charset=utf-8", kAdminUiHtml};
  }

  std::string required_pwd;
  {
    std::lock_guard<std::mutex> lk(cfg_mu_);
    required_pwd = cfg_.admin.password;
  }
  if (!required_pwd.empty() && token != required_pwd) {
    return HttpResponse{401, "application/json", R"({"ok":false,"error":"unauthorized"})"};
  }

  if (path == "/api/status" && method == "GET") return HandleStatus();
  if (path == "/api/config" && method == "GET") return HandleGetConfig();
  if (path == "/api/config" && method == "POST") return HandlePostConfig(body);
  if (path == "/api/turns" && method == "GET") return HandleTurns();
  if (path == "/api/action" && method == "POST") return HandleAction(body);

  return HttpResponse{404, "application/json", R"({"ok":false,"error":"not found"})"};
}

void AdminHttpServer::ReadProcMemoryMb(int* mem_avail_mb, int* vm_rss_mb) {
  *mem_avail_mb = 0;
  *vm_rss_mb = 0;
  {
    std::ifstream ifs("/proc/meminfo");
    std::string k;
    long v = 0, mem_free = 0, buffers = 0, cached = 0, shmem = 0;
    std::string unit;
    while (ifs >> k >> v >> unit) {
      if (k == "MemFree:") mem_free = v;
      else if (k == "Buffers:") buffers = v;
      else if (k == "Cached:") cached = v;
      else if (k == "Shmem:") shmem = v;
    }
    // Reclaimable free + buffers + page cache (excluding tmpfs Shmem) matches net available RAM.
    const long net_kb = std::max<long>(0, mem_free + buffers + cached - shmem);
    *mem_avail_mb = static_cast<int>(net_kb / 1024);
  }
  {
    std::ifstream ifs("/proc/self/status");
    std::string line;
    while (std::getline(ifs, line)) {
      if (line.rfind("VmRSS:", 0) == 0) {
        const long kb = std::strtol(line.c_str() + 6, nullptr, 10);
        *vm_rss_mb = static_cast<int>(kb / 1024);
        break;
      }
    }
  }
}

std::string AdminHttpServer::TailFileLines(const std::string& path, size_t max_lines) {
  std::ifstream ifs(path);
  if (!ifs.is_open()) return "";
  std::deque<std::string> lines;
  std::string line;
  while (std::getline(ifs, line)) {
    lines.push_back(std::move(line));
    if (lines.size() > max_lines) lines.pop_front();
  }
  std::ostringstream os;
  for (const auto& l : lines) os << l << "\n";
  return os.str();
}

AdminHttpServer::HttpResponse AdminHttpServer::HandleStatus() {
  int mem_avail_mb = 0, vm_rss_mb = 0;
  ReadProcMemoryMb(&mem_avail_mb, &vm_rss_mb);

  DailyUsageSnapshot usage;
  nlohmann::json recent_usage = nlohmann::json::array();
  if (meter_) {
    usage = meter_->Snapshot();
    for (const auto& d : meter_->RecentDays(7)) {
      recent_usage.push_back({
          {"date", d.date},
          {"turns", d.turns},
          {"asr_audio_ms", d.asr_audio_ms},
          {"llm_prompt_tokens", d.llm_prompt_tokens},
          {"llm_completion_tokens", d.llm_completion_tokens},
          {"tts_chars", d.tts_chars},
      });
    }
  }

  int s32_shift = 12;
  {
    std::lock_guard<std::mutex> lk(cfg_mu_);
    s32_shift = cfg_.wakeup.s32_shift;
  }

  nlohmann::json j = {
      {"ok", true},
      {"client_connected", app_ ? app_->ClientConnected() : false},
      {"state", app_ ? CascadeStateName(app_->State()) : "UNKNOWN"},
      {"s32_shift", s32_shift},
      {"mem_avail_mb", mem_avail_mb},
      {"vm_rss_mb", vm_rss_mb},
      {"usage",
       {{"date", usage.date},
        {"turns", usage.turns},
        {"asr_audio_ms", usage.asr_audio_ms},
        {"llm_prompt_tokens", usage.llm_prompt_tokens},
        {"llm_completion_tokens", usage.llm_completion_tokens},
        {"tts_chars", usage.tts_chars}}},
      {"recent_usage", std::move(recent_usage)},
  };
  return HttpResponse{200, "application/json; charset=utf-8", j.dump()};
}

AdminHttpServer::HttpResponse AdminHttpServer::HandleGetConfig() {
  std::lock_guard<std::mutex> lk(cfg_mu_);
  const std::string extra_json =
      (!cfg_.llm.extra_body_json.is_null() && cfg_.llm.extra_body_json.is_object() &&
       !cfg_.llm.extra_body_json.empty())
          ? cfg_.llm.extra_body_json.dump()
          : cfg_.llm.extra_body_json_raw;

  nlohmann::json groups = nlohmann::json::array({
      {{"id", "wakeup"},
       {"title", "[wakeup] 唤醒与拾音"},
       {"summary", "shift=" + std::to_string(cfg_.wakeup.s32_shift) +
                       " · th=" + std::to_string(cfg_.wakeup.kws_threshold).substr(0, 4)},
       {"fields",
        nlohmann::json::array({
            MakeField("s32_shift", "远场拾音增益 s32_shift (越小越灵敏)", "select",
                      cfg_.wakeup.s32_shift, false,
                      nlohmann::json::array({{{"v", 12}, {"l", "12 (极高灵敏度)"}},
                                             {{"v", 13}, {"l", "13 (推荐灵敏度)"}},
                                             {{"v", 14}, {"l", "14 (小米原厂)"}}})),
            MakeField("kws_threshold", "唤醒阈值 kws_threshold", "number",
                      cfg_.wakeup.kws_threshold),
            MakeField("exit_playback_threshold", "播报期退出词阈值", "number",
                      cfg_.wakeup.exit_playback_threshold),
            MakeField("kws_num_threads", "KWS 推理线程数", "int", cfg_.wakeup.kws_num_threads),
        })}},
      {{"id", "conversation"},
       {"title", "[conversation] 对话与过渡语"},
       {"summary", "idle=" + std::to_string(cfg_.conversation.idle_seconds) + "s · '" +
                       cfg_.conversation.wake_reply_text + "' / '" +
                       cfg_.conversation.tool_wait_text + "'"},
       {"fields",
        nlohmann::json::array({
            MakeField("idle_seconds", "静默退出秒数 idle_seconds", "int",
                      cfg_.conversation.idle_seconds, true),
            MakeField("wake_reply_text", "唤醒回复语 wake_reply_text", "text",
                      cfg_.conversation.wake_reply_text),
            MakeField("tool_wait_text", "工具过渡语 tool_wait_text", "text",
                      cfg_.conversation.tool_wait_text),
            MakeField("short_silence_ms", "短尾静音判停 (ms)", "int",
                      cfg_.conversation.short_silence_ms),
            MakeField("long_silence_ms", "长尾静音判停 (ms)", "int",
                      cfg_.conversation.long_silence_ms),
            MakeField("max_utterance_seconds", "单句最长说话时长 (s)", "int",
                      cfg_.conversation.max_utterance_seconds),
            MakeField("max_history_turns", "上下文最大轮数", "int",
                      cfg_.conversation.max_history_turns),
            MakeField("max_history_chars", "上下文最大字数", "int",
                      cfg_.conversation.max_history_chars),
            MakeField("history_ttl_seconds", "上下文过期时间 (s)", "int",
                      cfg_.conversation.history_ttl_seconds),
            MakeField("wake_cue_mute_ms", "唤醒静音保护窗 (ms)", "int",
                      cfg_.conversation.wake_cue_mute_ms),
        })}},
      {{"id", "asr"},
       {"title", "[asr] 语音识别"},
       {"summary", cfg_.asr.provider + (cfg_.asr.model.empty() ? "" : (" · " + cfg_.asr.model))},
       {"fields",
        nlohmann::json::array({
            MakeField("provider", "识别引擎 provider", "select", cfg_.asr.provider, false,
                      nlohmann::json::array({{{"v", "volc_sauc"}, {"l", "volc_sauc (火山流式2.0)"}},
                                             {{"v", "openai_http"}, {"l", "openai_http (HTTP兼容)"}}})),
            MakeField("ws_url", "WebSocket URL (火山)", "text", cfg_.asr.ws_url),
            MakeField("resource_id", "Resource ID (火山)", "text", cfg_.asr.resource_id),
            MakeField("base_url", "HTTP Base URL (OpenAI兼容)", "text", cfg_.asr.base_url),
            MakeField("model", "Model (OpenAI兼容)", "text", cfg_.asr.model),
            MakeField("api_key", "API Key (留空/****不改)", "secret", MaskSecret(cfg_.asr.api_key)),
            MakeField("app_id", "App ID (火山双鉴权可选)", "text", cfg_.asr.app_id),
            MakeField("access_key", "Access Key (留空/****不改)", "secret",
                      MaskSecret(cfg_.asr.access_key)),
            MakeField("connect_timeout_ms", "建连超时 (ms)", "int", cfg_.asr.connect_timeout_ms),
            MakeField("final_timeout_ms", "终稿收敛超时 (ms)", "int", cfg_.asr.final_timeout_ms),
        })}},
      {{"id", "llm"},
       {"title", "[llm] 大模型对话"},
       {"summary", cfg_.llm.model},
       {"fields",
        nlohmann::json::array({
            MakeField("system_prompt", "系统人设 system_prompt", "textarea",
                      cfg_.llm.system_prompt, true),
            MakeField("base_url", "Base URL", "text", cfg_.llm.base_url),
            MakeField("model", "模型名称 model", "text", cfg_.llm.model),
            MakeField("api_key", "API Key (留空/****不改)", "secret", MaskSecret(cfg_.llm.api_key)),
            MakeField("extra_body_json", "厂商透传 JSON (如关闭思考)", "text", extra_json),
            MakeField("max_tokens", "最大输出 max_tokens", "int", cfg_.llm.max_tokens),
            MakeField("temperature", "温度 temperature", "number", cfg_.llm.temperature),
            MakeField("request_timeout_ms", "请求超时 (ms)", "int", cfg_.llm.request_timeout_ms),
        })}},
      {{"id", "tts"},
       {"title", "[tts] 语音合成"},
       {"summary", cfg_.tts.provider + " · " + cfg_.tts.voice},
       {"fields",
        nlohmann::json::array({
            MakeField("provider", "合成引擎 provider", "select", cfg_.tts.provider, false,
                      nlohmann::json::array(
                          {{{"v", "volc_bidirection"}, {"l", "volc_bidirection (火山双向3.0)"}},
                           {{"v", "openai_stream"}, {"l", "openai_stream (HTTP流式)"}}})),
            MakeField("voice", "音色 voice", "text", cfg_.tts.voice),
            MakeField("playback_gain", "播报音量增益 playback_gain", "number",
                      cfg_.tts.playback_gain, true),
            MakeField("ws_url", "WebSocket URL (火山)", "text", cfg_.tts.ws_url),
            MakeField("resource_id", "Resource ID (火山)", "text", cfg_.tts.resource_id),
            MakeField("base_url", "HTTP Base URL (OpenAI兼容)", "text", cfg_.tts.base_url),
            MakeField("model", "Model (OpenAI兼容)", "text", cfg_.tts.model),
            MakeField("response_format", "音频格式 (wav/pcm)", "text", cfg_.tts.response_format),
            MakeField("sample_rate", "采样率 sample_rate", "int", cfg_.tts.sample_rate),
            MakeField("api_key", "API Key (留空/****不改)", "secret", MaskSecret(cfg_.tts.api_key)),
            MakeField("app_id", "App ID (火山双鉴权可选)", "text", cfg_.tts.app_id),
            MakeField("access_key", "Access Key (留空/****不改)", "secret",
                      MaskSecret(cfg_.tts.access_key)),
            MakeField("request_timeout_ms", "合成超时 (ms)", "int", cfg_.tts.request_timeout_ms),
        })}},
      {{"id", "weather"},
       {"title", "[weather] 和风天气"},
       {"summary", cfg_.weather.enabled ? ("已启用 · " + cfg_.weather.default_location) : "已关闭"},
       {"fields",
        nlohmann::json::array({
            MakeField("enabled", "启用和风天气工具", "bool", cfg_.weather.enabled),
            MakeField("qweather_url", "和风 API URL (含key，留空/****不改)", "secret",
                      MaskSecret(cfg_.weather.qweather_url)),
            MakeField("default_location", "默认经纬度 (lon,lat)", "text",
                      cfg_.weather.default_location),
            MakeField("timeout_ms", "查询超时 (ms)", "int", cfg_.weather.timeout_ms),
        })}},
      {{"id", "web_search"},
       {"title", "[web_search] 联网搜索"},
       {"summary", cfg_.web_search.enabled ? ("已启用 · " + cfg_.web_search.provider) : "已关闭"},
       {"fields",
        nlohmann::json::array({
            MakeField("enabled", "启用联网搜索工具", "bool", cfg_.web_search.enabled),
            MakeField("provider", "搜索引擎 provider", "select", cfg_.web_search.provider, false,
                      nlohmann::json::array({{{"v", "baidu"}, {"l", "baidu (百度千帆国内直连)"}},
                                             {{"v", "tavily"}, {"l", "tavily (海外搜索)"}}})),
            MakeField("url", "搜索接口 URL", "text", cfg_.web_search.url),
            MakeField("api_key", "API Key (留空/****不改)", "secret",
                      MaskSecret(cfg_.web_search.api_key)),
            MakeField("max_results", "返回条数 max_results", "int", cfg_.web_search.max_results),
            MakeField("search_depth", "搜索深度 (Tavily)", "text", cfg_.web_search.search_depth),
            MakeField("timeout_ms", "搜索超时 (ms)", "int", cfg_.web_search.timeout_ms),
        })}},
      {{"id", "admin"},
       {"title", "[admin] 控制台设置"},
       {"summary", cfg_.admin.listen_addr + ":" + std::to_string(cfg_.admin.listen_port)},
       {"fields",
        nlohmann::json::array({
            MakeField("listen_port", "监听端口 listen_port", "int", cfg_.admin.listen_port),
            MakeField("password", "控制台登录口令 (留空/****不改)", "secret",
                      MaskSecret(cfg_.admin.password)),
        })}},
  });

  nlohmann::json j = {
      {"ok", true},
      {"groups", std::move(groups)},
      // Also keep compact top-level summary for quick-access panel & backward compatibility.
      {"llm",
       {{"system_prompt", cfg_.llm.system_prompt},
        {"api_key_masked", MaskSecret(cfg_.llm.api_key)}}},
      {"wakeup", {{"s32_shift", cfg_.wakeup.s32_shift}}},
      {"tts", {{"playback_gain", cfg_.tts.playback_gain}}},
      {"conversation", {{"idle_seconds", cfg_.conversation.idle_seconds}}},
  };
  return HttpResponse{200, "application/json; charset=utf-8", j.dump()};
}

AdminHttpServer::HttpResponse AdminHttpServer::HandlePostConfig(const std::string& body) {
  nlohmann::json req;
  try {
    req = nlohmann::json::parse(body);
    if (!req.is_object()) throw std::runtime_error("body must be JSON object");
  } catch (const std::exception& e) {
    return HttpResponse{400, "application/json",
                        nlohmann::json({{"ok", false}, {"error", e.what()}}).dump()};
  }

  CascadeConfig next;
  bool restart_required = false;
  {
    std::lock_guard<std::mutex> lk(cfg_mu_);
    next = cfg_;
  }

  auto upd_str = [&](const nlohmann::json& obj, const char* k, std::string* dst, bool hot = false) {
    if (!obj.contains(k) || !obj[k].is_string()) return;
    auto v = obj[k].get<std::string>();
    if (v != *dst) {
      *dst = std::move(v);
      if (!hot) restart_required = true;
    }
  };
  auto upd_secret = [&](const nlohmann::json& obj, const char* k, std::string* dst) {
    if (!obj.contains(k) || !obj[k].is_string()) return;
    auto v = obj[k].get<std::string>();
    if (!IsMaskedOrEmpty(v) && v != *dst) {
      *dst = std::move(v);
      restart_required = true;
    }
  };
  auto upd_int = [&](const nlohmann::json& obj, const char* k, int* dst, int lo, int hi,
                     bool hot = false) {
    if (!obj.contains(k) || !obj[k].is_number()) return;
    int v = static_cast<int>(std::lround(obj[k].get<double>()));
    if (v >= lo && v <= hi && v != *dst) {
      *dst = v;
      if (!hot) restart_required = true;
    }
  };
  auto upd_float = [&](const nlohmann::json& obj, const char* k, float* dst, float lo, float hi,
                       bool hot = false) {
    if (!obj.contains(k) || !obj[k].is_number()) return;
    float v = obj[k].get<float>();
    if (v >= lo && v <= hi && std::fabs(v - *dst) > 1e-4f) {
      *dst = v;
      if (!hot) restart_required = true;
    }
  };
  auto upd_bool = [&](const nlohmann::json& obj, const char* k, bool* dst) {
    if (!obj.contains(k) || !obj[k].is_boolean()) return;
    bool v = obj[k].get<bool>();
    if (v != *dst) {
      *dst = v;
      restart_required = true;
    }
  };

  if (req.contains("wakeup") && req["wakeup"].is_object()) {
    const auto& w = req["wakeup"];
    upd_int(w, "s32_shift", &next.wakeup.s32_shift, 8, 16);
    upd_float(w, "kws_threshold", &next.wakeup.kws_threshold, 0.05f, 0.95f);
    upd_float(w, "exit_playback_threshold", &next.wakeup.exit_playback_threshold, 0.05f, 0.99f);
    upd_int(w, "kws_num_threads", &next.wakeup.kws_num_threads, 1, 4);
  }
  if (req.contains("conversation") && req["conversation"].is_object()) {
    const auto& c = req["conversation"];
    upd_int(c, "idle_seconds", &next.conversation.idle_seconds, 3, 300, true);
    upd_str(c, "wake_reply_text", &next.conversation.wake_reply_text);
    upd_str(c, "tool_wait_text", &next.conversation.tool_wait_text);
    upd_int(c, "short_silence_ms", &next.conversation.short_silence_ms, 150, 3000);
    upd_int(c, "long_silence_ms", &next.conversation.long_silence_ms, 200, 4000);
    upd_int(c, "max_utterance_seconds", &next.conversation.max_utterance_seconds, 5, 60);
    upd_int(c, "max_history_turns", &next.conversation.max_history_turns, 0, 20);
    upd_int(c, "max_history_chars", &next.conversation.max_history_chars, 200, 12000);
    upd_int(c, "history_ttl_seconds", &next.conversation.history_ttl_seconds, 30, 3600);
    upd_int(c, "wake_cue_mute_ms", &next.conversation.wake_cue_mute_ms, 50, 1500);
  }
  if (req.contains("asr") && req["asr"].is_object()) {
    const auto& a = req["asr"];
    upd_str(a, "provider", &next.asr.provider);
    upd_str(a, "ws_url", &next.asr.ws_url);
    upd_str(a, "resource_id", &next.asr.resource_id);
    upd_str(a, "base_url", &next.asr.base_url);
    upd_str(a, "model", &next.asr.model);
    upd_secret(a, "api_key", &next.asr.api_key);
    upd_str(a, "app_id", &next.asr.app_id);
    upd_secret(a, "access_key", &next.asr.access_key);
    upd_int(a, "connect_timeout_ms", &next.asr.connect_timeout_ms, 500, 20000);
    upd_int(a, "final_timeout_ms", &next.asr.final_timeout_ms, 500, 20000);
  }
  if (req.contains("llm") && req["llm"].is_object()) {
    const auto& l = req["llm"];
    upd_str(l, "system_prompt", &next.llm.system_prompt, true);
    upd_str(l, "base_url", &next.llm.base_url);
    upd_str(l, "model", &next.llm.model);
    upd_secret(l, "api_key", &next.llm.api_key);
    upd_int(l, "max_tokens", &next.llm.max_tokens, 32, 4096);
    if (l.contains("temperature") && l["temperature"].is_number()) {
      double v = l["temperature"].get<double>();
      if (v >= 0.0 && v <= 2.0 && std::fabs(v - next.llm.temperature) > 1e-4) {
        next.llm.temperature = v;
        restart_required = true;
      }
    }
    upd_int(l, "request_timeout_ms", &next.llm.request_timeout_ms, 1000, 60000);
    if (l.contains("extra_body_json") && l["extra_body_json"].is_string()) {
      const std::string raw_extra = TrimStr(l["extra_body_json"].get<std::string>());
      const std::string cur_extra =
          (!next.llm.extra_body_json.is_null() && next.llm.extra_body_json.is_object() &&
           !next.llm.extra_body_json.empty())
              ? next.llm.extra_body_json.dump()
              : next.llm.extra_body_json_raw;
      if (raw_extra != cur_extra) {
        if (raw_extra.empty()) {
          next.llm.extra_body_json = nlohmann::json::object();
          next.llm.extra_body_json_raw.clear();
        } else {
          try {
            auto parsed = nlohmann::json::parse(raw_extra);
            if (!parsed.is_object()) throw std::runtime_error("extra_body_json must be JSON object");
            next.llm.extra_body_json = std::move(parsed);
            next.llm.extra_body_json_raw = raw_extra;
          } catch (const std::exception& e) {
            return HttpResponse{400, "application/json",
                                nlohmann::json({{"ok", false}, {"error", e.what()}}).dump()};
          }
        }
        restart_required = true;
      }
    }
  }
  if (req.contains("tts") && req["tts"].is_object()) {
    const auto& t = req["tts"];
    upd_str(t, "provider", &next.tts.provider);
    upd_str(t, "voice", &next.tts.voice);
    upd_float(t, "playback_gain", &next.tts.playback_gain, 0.2f, 5.0f, true);
    upd_str(t, "ws_url", &next.tts.ws_url);
    upd_str(t, "resource_id", &next.tts.resource_id);
    upd_str(t, "base_url", &next.tts.base_url);
    upd_str(t, "model", &next.tts.model);
    upd_str(t, "response_format", &next.tts.response_format);
    upd_int(t, "sample_rate", &next.tts.sample_rate, 8000, 48000);
    upd_secret(t, "api_key", &next.tts.api_key);
    upd_str(t, "app_id", &next.tts.app_id);
    upd_secret(t, "access_key", &next.tts.access_key);
    upd_int(t, "request_timeout_ms", &next.tts.request_timeout_ms, 1000, 30000);
  }
  if (req.contains("weather") && req["weather"].is_object()) {
    const auto& wt = req["weather"];
    upd_bool(wt, "enabled", &next.weather.enabled);
    upd_secret(wt, "qweather_url", &next.weather.qweather_url);
    upd_str(wt, "default_location", &next.weather.default_location);
    upd_int(wt, "timeout_ms", &next.weather.timeout_ms, 500, 20000);
  }
  if (req.contains("web_search") && req["web_search"].is_object()) {
    const auto& ws = req["web_search"];
    upd_bool(ws, "enabled", &next.web_search.enabled);
    upd_str(ws, "provider", &next.web_search.provider);
    upd_str(ws, "url", &next.web_search.url);
    upd_secret(ws, "api_key", &next.web_search.api_key);
    upd_int(ws, "max_results", &next.web_search.max_results, 1, 10);
    upd_str(ws, "search_depth", &next.web_search.search_depth);
    upd_int(ws, "timeout_ms", &next.web_search.timeout_ms, 500, 20000);
  }
  if (req.contains("admin") && req["admin"].is_object()) {
    const auto& ad = req["admin"];
    upd_int(ad, "listen_port", &next.admin.listen_port, 1024, 65535);
    if (ad.contains("password") && ad["password"].is_string()) {
      auto v = ad["password"].get<std::string>();
      if (!IsMaskedOrEmpty(v) && v != next.admin.password) {
        next.admin.password = v;
        // Password change applies immediately in memory and on disk!
      }
    }
  }

  std::string err;
  if (!SaveCascadeConfigAtomic(config_path_, next, &err)) {
    return HttpResponse{400, "application/json",
                        nlohmann::json({{"ok", false}, {"error", err}}).dump()};
  }

  {
    std::lock_guard<std::mutex> lk(cfg_mu_);
    cfg_ = next;
  }
  if (app_) {
    app_->ApplyHotConfig(next.tts.playback_gain, next.conversation.idle_seconds,
                         next.llm.system_prompt);
  }
  spdlog::info("AdminHttpServer: saved config to '{}' (restart_required={})",
               config_path_, restart_required);
  return HttpResponse{200, "application/json; charset=utf-8",
                      nlohmann::json({{"ok", true}, {"restart_required", restart_required}}).dump()};
}

AdminHttpServer::HttpResponse AdminHttpServer::HandleTurns() {
  nlohmann::json arr = nlohmann::json::array();
  if (app_) {
    for (const auto& t : app_->RecentTraces()) {
      arr.push_back(t.ToJson());
    }
  }
  nlohmann::json j = {
      {"ok", true},
      {"turns", std::move(arr)},
      {"logs", TailFileLines(log_path_, 80)},
  };
  return HttpResponse{200, "application/json; charset=utf-8", j.dump()};
}

AdminHttpServer::HttpResponse AdminHttpServer::HandleAction(const std::string& body) {
  nlohmann::json req;
  try {
    req = nlohmann::json::parse(body);
  } catch (const std::exception& e) {
    return HttpResponse{400, "application/json",
                        nlohmann::json({{"ok", false}, {"error", e.what()}}).dump()};
  }
  const std::string action = req.value("action", "");
  if (action == "clear_history") {
    if (app_) app_->ClearHistory();
    spdlog::info("AdminHttpServer: cleared conversation history");
    return HttpResponse{200, "application/json; charset=utf-8",
                        R"({"ok":true,"message":"对话记忆已清空"})"};
  }
  if (action == "restart") {
    spdlog::info("AdminHttpServer: restart requested from web console");
    if (on_restart_request_) on_restart_request_();
    return HttpResponse{200, "application/json; charset=utf-8",
                        R"({"ok":true,"message":"正在重启服务..."})"};
  }
  return HttpResponse{400, "application/json", R"({"ok":false,"error":"unknown action"})"};
}

}  // namespace xiaoai_plus::cascade
