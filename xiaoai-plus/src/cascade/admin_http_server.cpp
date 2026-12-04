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
              content_length = static_cast<size_t>(std::strtoul(line.substr(colon + 1).c_str(), nullptr, 10));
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
    long v = 0, mem_free = 0, buffers = 0, cached = 0, mem_avail = -1;
    std::string unit;
    while (ifs >> k >> v >> unit) {
      if (k == "MemAvailable:") mem_avail = v;
      else if (k == "MemFree:") mem_free = v;
      else if (k == "Buffers:") buffers = v;
      else if (k == "Cached:") cached = v;
    }
    const long kb = (mem_avail >= 0) ? mem_avail : (mem_free + buffers + cached);
    *mem_avail_mb = static_cast<int>(kb / 1024);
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
  if (meter_) usage = meter_->Snapshot();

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
  };
  return HttpResponse{200, "application/json; charset=utf-8", j.dump()};
}

AdminHttpServer::HttpResponse AdminHttpServer::HandleGetConfig() {
  std::lock_guard<std::mutex> lk(cfg_mu_);
  nlohmann::json j = {
      {"ok", true},
      {"wakeup",
       {{"s32_shift", cfg_.wakeup.s32_shift},
        {"kws_threshold", cfg_.wakeup.kws_threshold},
        {"exit_playback_threshold", cfg_.wakeup.exit_playback_threshold}}},
      {"conversation",
       {{"idle_seconds", cfg_.conversation.idle_seconds},
        {"wake_reply_text", cfg_.conversation.wake_reply_text},
        {"tool_wait_text", cfg_.conversation.tool_wait_text}}},
      {"asr",
       {{"provider", cfg_.asr.provider},
        {"api_key_masked", MaskSecret(cfg_.asr.api_key)}}},
      {"llm",
       {{"provider", cfg_.llm.provider},
        {"base_url", cfg_.llm.base_url},
        {"model", cfg_.llm.model},
        {"system_prompt", cfg_.llm.system_prompt},
        {"api_key_masked", MaskSecret(cfg_.llm.api_key)}}},
      {"tts",
       {{"provider", cfg_.tts.provider},
        {"voice", cfg_.tts.voice},
        {"playback_gain", cfg_.tts.playback_gain},
        {"api_key_masked", MaskSecret(cfg_.tts.api_key)}}},
      {"weather",
       {{"enabled", cfg_.weather.enabled},
        {"default_location", cfg_.weather.default_location}}},
      {"web_search",
       {{"enabled", cfg_.web_search.enabled},
        {"provider", cfg_.web_search.provider},
        {"api_key_masked", MaskSecret(cfg_.web_search.api_key)}}},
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

  if (req.contains("wakeup") && req["wakeup"].is_object()) {
    const auto& w = req["wakeup"];
    if (w.contains("s32_shift") && w["s32_shift"].is_number_integer()) {
      int v = w["s32_shift"].get<int>();
      if (v >= 8 && v <= 16 && v != next.wakeup.s32_shift) {
        next.wakeup.s32_shift = v;
        restart_required = true;
      }
    }
    if (w.contains("kws_threshold") && w["kws_threshold"].is_number()) {
      float v = w["kws_threshold"].get<float>();
      if (v >= 0.05f && v <= 0.95f && std::abs(v - next.wakeup.kws_threshold) > 1e-4f) {
        next.wakeup.kws_threshold = v;
        restart_required = true;
      }
    }
  }
  if (req.contains("conversation") && req["conversation"].is_object()) {
    const auto& c = req["conversation"];
    if (c.contains("idle_seconds") && c["idle_seconds"].is_number_integer()) {
      int v = c["idle_seconds"].get<int>();
      if (v >= 3 && v <= 300) next.conversation.idle_seconds = v;
    }
    if (c.contains("wake_reply_text") && c["wake_reply_text"].is_string()) {
      auto v = c["wake_reply_text"].get<std::string>();
      if (v != next.conversation.wake_reply_text) {
        next.conversation.wake_reply_text = v;
        restart_required = true;
      }
    }
    if (c.contains("tool_wait_text") && c["tool_wait_text"].is_string()) {
      auto v = c["tool_wait_text"].get<std::string>();
      if (v != next.conversation.tool_wait_text) {
        next.conversation.tool_wait_text = v;
        restart_required = true;
      }
    }
  }
  if (req.contains("llm") && req["llm"].is_object()) {
    const auto& l = req["llm"];
    if (l.contains("system_prompt") && l["system_prompt"].is_string()) {
      next.llm.system_prompt = l["system_prompt"].get<std::string>();
    }
    if (l.contains("model") && l["model"].is_string()) {
      auto v = l["model"].get<std::string>();
      if (!v.empty() && v != next.llm.model) {
        next.llm.model = v;
        restart_required = true;
      }
    }
    if (l.contains("base_url") && l["base_url"].is_string()) {
      auto v = l["base_url"].get<std::string>();
      if (!v.empty() && v != next.llm.base_url) {
        next.llm.base_url = v;
        restart_required = true;
      }
    }
    if (l.contains("api_key") && l["api_key"].is_string()) {
      auto v = l["api_key"].get<std::string>();
      if (!IsMaskedOrEmpty(v) && v != next.llm.api_key) {
        next.llm.api_key = v;
        restart_required = true;
      }
    }
  }
  if (req.contains("tts") && req["tts"].is_object()) {
    const auto& t = req["tts"];
    if (t.contains("playback_gain") && t["playback_gain"].is_number()) {
      float v = t["playback_gain"].get<float>();
      if (v >= 0.2f && v <= 5.0f) next.tts.playback_gain = v;
    }
    if (t.contains("voice") && t["voice"].is_string()) {
      auto v = t["voice"].get<std::string>();
      if (!v.empty() && v != next.tts.voice) {
        next.tts.voice = v;
        restart_required = true;
      }
    }
    if (t.contains("api_key") && t["api_key"].is_string()) {
      auto v = t["api_key"].get<std::string>();
      if (!IsMaskedOrEmpty(v) && v != next.tts.api_key) {
        next.tts.api_key = v;
        restart_required = true;
      }
    }
  }
  if (req.contains("asr") && req["asr"].is_object()) {
    const auto& a = req["asr"];
    if (a.contains("api_key") && a["api_key"].is_string()) {
      auto v = a["api_key"].get<std::string>();
      if (!IsMaskedOrEmpty(v) && v != next.asr.api_key) {
        next.asr.api_key = v;
        restart_required = true;
      }
    }
  }
  if (req.contains("weather") && req["weather"].is_object()) {
    const auto& wt = req["weather"];
    if (wt.contains("enabled") && wt["enabled"].is_boolean()) {
      bool v = wt["enabled"].get<bool>();
      if (v != next.weather.enabled) {
        next.weather.enabled = v;
        restart_required = true;
      }
    }
  }
  if (req.contains("web_search") && req["web_search"].is_object()) {
    const auto& ws = req["web_search"];
    if (ws.contains("enabled") && ws["enabled"].is_boolean()) {
      bool v = ws["enabled"].get<bool>();
      if (v != next.web_search.enabled) {
        next.web_search.enabled = v;
        restart_required = true;
      }
    }
    if (ws.contains("api_key") && ws["api_key"].is_string()) {
      auto v = ws["api_key"].get<std::string>();
      if (!IsMaskedOrEmpty(v) && v != next.web_search.api_key) {
        next.web_search.api_key = v;
        restart_required = true;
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
