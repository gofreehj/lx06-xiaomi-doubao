#include "cascade/cascade_config.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace xiaoai_plus::cascade {
namespace {

std::string Trim(std::string s) {
  size_t b = 0;
  while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return s.substr(b, e - b);
}

// Strips trailing '#' comments only when outside double-quoted strings and preceded
// by whitespace (or at position 0), so JSON strings and URLs with '#' are preserved.
std::string StripCommentSafe(const std::string& line) {
  bool in_quotes = false;
  bool escaped = false;
  for (size_t i = 0; i < line.size(); ++i) {
    char c = line[i];
    if (in_quotes) {
      if (escaped) {
        escaped = false;
      } else if (c == '\\') {
        escaped = true;
      } else if (c == '"') {
        in_quotes = false;
      }
      continue;
    }
    if (c == '"') {
      in_quotes = true;
      continue;
    }
    if (c == '#') {
      if (i == 0 || std::isspace(static_cast<unsigned char>(line[i - 1]))) {
        return line.substr(0, i);
      }
    }
  }
  return line;
}

bool ParseInt(const std::string& v, int* out) {
  try {
    size_t idx = 0;
    int val = std::stoi(v, &idx);
    if (idx != v.size()) return false;
    *out = val;
    return true;
  } catch (...) {
    return false;
  }
}

bool ParseFloat(const std::string& v, float* out) {
  try {
    size_t idx = 0;
    float val = std::stof(v, &idx);
    if (idx != v.size()) return false;
    *out = val;
    return true;
  } catch (...) {
    return false;
  }
}

bool ParseDouble(const std::string& v, double* out) {
  try {
    size_t idx = 0;
    double val = std::stod(v, &idx);
    if (idx != v.size()) return false;
    *out = val;
    return true;
  } catch (...) {
    return false;
  }
}

bool HasVolcAuth(const std::string& api_key, const std::string& app_id,
                 const std::string& access_key) {
  if (!api_key.empty()) return true;
  return !app_id.empty() && !access_key.empty();
}

}  // namespace

bool ParseCascadeConfigText(const std::string& ini_text, CascadeConfig* out, std::string* error) {
  if (!out) {
    if (error) *error = "null output config";
    return false;
  }
  CascadeConfig cfg;
  std::istringstream iss(ini_text);
  std::string raw_line;
  std::string section;
  int line_no = 0;

  while (std::getline(iss, raw_line)) {
    ++line_no;
    if (!raw_line.empty() && raw_line.back() == '\r') raw_line.pop_back();
    std::string trimmed = Trim(raw_line);
    if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';') continue;

    if (trimmed.front() == '[') {
      size_t close = trimmed.find(']');
      if (close == std::string::npos) {
        if (error) *error = "line " + std::to_string(line_no) + ": malformed section header";
        return false;
      }
      section = Trim(trimmed.substr(1, close - 1));
      continue;
    }

    size_t eq = trimmed.find('=');
    if (eq == std::string::npos) {
      if (error) *error = "line " + std::to_string(line_no) + ": missing '='";
      return false;
    }

    std::string key = Trim(trimmed.substr(0, eq));
    std::string raw_val = trimmed.substr(eq + 1);
    // Preserve raw JSON values verbatim for extra_body_json; strip comments safely elsewhere.
    std::string val = (section == "llm" && key == "extra_body_json")
                          ? Trim(raw_val)
                          : Trim(StripCommentSafe(raw_val));

    auto bad_num = [&](const char* name) {
      if (error) {
        *error = "line " + std::to_string(line_no) + ": invalid numeric value for " + name +
                 "='" + val + "'";
      }
      return false;
    };

    if (section == "bridge") {
      if (key == "mode") cfg.bridge.mode = val;
      else if (key == "listen_addr") cfg.bridge.listen_addr = val;
      else if (key == "listen_port") { if (!ParseInt(val, &cfg.bridge.listen_port)) return bad_num("listen_port"); }
      else if (key == "allowed_client_ip") cfg.bridge.allowed_client_ip = val;
      else if (key == "token") cfg.bridge.token = val;
      else if (key == "ca_file") cfg.bridge.ca_file = val;
    } else if (section == "wakeup") {
      if (key == "keywords_file") cfg.wakeup.keywords_file = val;
      else if (key == "tokens_path") cfg.wakeup.tokens_path = val;
      else if (key == "encoder_path") cfg.wakeup.encoder_path = val;
      else if (key == "decoder_path") cfg.wakeup.decoder_path = val;
      else if (key == "joiner_path") cfg.wakeup.joiner_path = val;
      else if (key == "kws_threshold") { if (!ParseFloat(val, &cfg.wakeup.kws_threshold)) return bad_num("kws_threshold"); }
      else if (key == "exit_playback_threshold") { if (!ParseFloat(val, &cfg.wakeup.exit_playback_threshold)) return bad_num("exit_playback_threshold"); }
      else if (key == "kws_num_threads") { if (!ParseInt(val, &cfg.wakeup.kws_num_threads)) return bad_num("kws_num_threads"); }
      else if (key == "s32_shift") {
        if (!ParseInt(val, &cfg.wakeup.s32_shift) || cfg.wakeup.s32_shift < 8 || cfg.wakeup.s32_shift > 16) {
          return bad_num("s32_shift");
        }
      }
    } else if (section == "conversation") {
      if (key == "idle_seconds") { if (!ParseInt(val, &cfg.conversation.idle_seconds)) return bad_num("idle_seconds"); }
      else if (key == "short_silence_ms") { if (!ParseInt(val, &cfg.conversation.short_silence_ms)) return bad_num("short_silence_ms"); }
      else if (key == "long_silence_ms") { if (!ParseInt(val, &cfg.conversation.long_silence_ms)) return bad_num("long_silence_ms"); }
      else if (key == "max_utterance_seconds") { if (!ParseInt(val, &cfg.conversation.max_utterance_seconds)) return bad_num("max_utterance_seconds"); }
      else if (key == "max_history_turns") { if (!ParseInt(val, &cfg.conversation.max_history_turns)) return bad_num("max_history_turns"); }
      else if (key == "max_history_chars") { if (!ParseInt(val, &cfg.conversation.max_history_chars)) return bad_num("max_history_chars"); }
      else if (key == "history_ttl_seconds") { if (!ParseInt(val, &cfg.conversation.history_ttl_seconds)) return bad_num("history_ttl_seconds"); }
      else if (key == "usage_dir") cfg.conversation.usage_dir = val;
      else if (key == "wake_cue_mute_ms") { if (!ParseInt(val, &cfg.conversation.wake_cue_mute_ms)) return bad_num("wake_cue_mute_ms"); }
      else if (key == "wake_reply_text") cfg.conversation.wake_reply_text = val;
      else if (key == "tool_wait_text") cfg.conversation.tool_wait_text = val;
    } else if (section == "asr") {
      if (key == "provider") cfg.asr.provider = val;
      else if (key == "ws_url") cfg.asr.ws_url = val;
      else if (key == "resource_id") cfg.asr.resource_id = val;
      else if (key == "base_url") cfg.asr.base_url = val;
      else if (key == "api_key") cfg.asr.api_key = val;
      else if (key == "app_id") cfg.asr.app_id = val;
      else if (key == "access_key") cfg.asr.access_key = val;
      else if (key == "model") cfg.asr.model = val;
      else if (key == "connect_timeout_ms") { if (!ParseInt(val, &cfg.asr.connect_timeout_ms)) return bad_num("connect_timeout_ms"); }
      else if (key == "final_timeout_ms") { if (!ParseInt(val, &cfg.asr.final_timeout_ms)) return bad_num("final_timeout_ms"); }
    } else if (section == "llm") {
      if (key == "provider") cfg.llm.provider = val;
      else if (key == "base_url") cfg.llm.base_url = val;
      else if (key == "api_key") cfg.llm.api_key = val;
      else if (key == "model") cfg.llm.model = val;
      else if (key == "extra_body_json") cfg.llm.extra_body_json_raw = val;
      else if (key == "system_prompt") cfg.llm.system_prompt = val;
      else if (key == "max_tokens") { if (!ParseInt(val, &cfg.llm.max_tokens)) return bad_num("max_tokens"); }
      else if (key == "temperature") { if (!ParseDouble(val, &cfg.llm.temperature)) return bad_num("temperature"); }
      else if (key == "request_timeout_ms") { if (!ParseInt(val, &cfg.llm.request_timeout_ms)) return bad_num("request_timeout_ms"); }
    } else if (section == "tts") {
      if (key == "provider") cfg.tts.provider = val;
      else if (key == "ws_url") cfg.tts.ws_url = val;
      else if (key == "resource_id") cfg.tts.resource_id = val;
      else if (key == "base_url") cfg.tts.base_url = val;
      else if (key == "api_key") cfg.tts.api_key = val;
      else if (key == "app_id") cfg.tts.app_id = val;
      else if (key == "access_key") cfg.tts.access_key = val;
      else if (key == "model") cfg.tts.model = val;
      else if (key == "voice") cfg.tts.voice = val;
      else if (key == "response_format") cfg.tts.response_format = val;
      else if (key == "sample_rate") { if (!ParseInt(val, &cfg.tts.sample_rate)) return bad_num("sample_rate"); }
      else if (key == "playback_gain") { if (!ParseFloat(val, &cfg.tts.playback_gain)) return bad_num("playback_gain"); }
      else if (key == "request_timeout_ms") { if (!ParseInt(val, &cfg.tts.request_timeout_ms)) return bad_num("request_timeout_ms"); }
    } else if (section == "web_search") {
      if (key == "enabled") cfg.web_search.enabled = (val == "true" || val == "1" || val == "on" || val == "yes");
      else if (key == "provider") cfg.web_search.provider = val;
      else if (key == "url") cfg.web_search.url = val;
      else if (key == "api_key") cfg.web_search.api_key = val;
      else if (key == "max_results") { if (!ParseInt(val, &cfg.web_search.max_results)) return bad_num("max_results"); }
      else if (key == "search_depth") cfg.web_search.search_depth = val;
      else if (key == "timeout_ms") { if (!ParseInt(val, &cfg.web_search.timeout_ms)) return bad_num("timeout_ms"); }
    } else if (section == "weather") {
      if (key == "enabled") cfg.weather.enabled = (val == "true" || val == "1" || val == "on" || val == "yes");
      else if (key == "qweather_url") cfg.weather.qweather_url = val;
      else if (key == "default_location") cfg.weather.default_location = val;
      else if (key == "timeout_ms") { if (!ParseInt(val, &cfg.weather.timeout_ms)) return bad_num("timeout_ms"); }
    } else if (section == "admin") {
      if (key == "enabled") cfg.admin.enabled = (val == "true" || val == "1" || val == "on" || val == "yes");
      else if (key == "listen_addr") cfg.admin.listen_addr = val;
      else if (key == "listen_port") { if (!ParseInt(val, &cfg.admin.listen_port)) return bad_num("listen_port"); }
      else if (key == "password") cfg.admin.password = val;
    }
  }

  if (!cfg.llm.extra_body_json_raw.empty()) {
    try {
      cfg.llm.extra_body_json = nlohmann::json::parse(cfg.llm.extra_body_json_raw);
      if (!cfg.llm.extra_body_json.is_object()) {
        if (error) *error = "llm.extra_body_json must be a JSON object";
        return false;
      }
    } catch (const std::exception& e) {
      if (error) *error = std::string("llm.extra_body_json parse failed: ") + e.what();
      return false;
    }
  }

  if (!ValidateCascadeConfig(cfg, error)) return false;
  *out = std::move(cfg);
  return true;
}

bool ValidateCascadeConfig(const CascadeConfig& cfg, std::string* error) {
  auto fail = [&](const std::string& msg) {
    if (error) *error = msg;
    return false;
  };

  if (cfg.bridge.listen_port <= 0 || cfg.bridge.listen_port > 65535) {
    return fail("bridge.listen_port out of range");
  }
  if (cfg.conversation.short_silence_ms < 100 || cfg.conversation.long_silence_ms < cfg.conversation.short_silence_ms) {
    return fail("invalid conversation silence thresholds");
  }
  if (cfg.conversation.max_utterance_seconds < 2 || cfg.conversation.max_utterance_seconds > 60) {
    return fail("conversation.max_utterance_seconds must be in [2, 60]");
  }
  if (cfg.tts.sample_rate <= 0 || cfg.tts.playback_gain <= 0.0f || cfg.tts.playback_gain > 8.0f) {
    return fail("invalid tts.sample_rate or tts.playback_gain");
  }

  if (cfg.asr.provider == "volc_sauc") {
    if (cfg.asr.ws_url.empty() || cfg.asr.resource_id.empty()) {
      return fail("asr.volc_sauc requires ws_url and resource_id");
    }
    if (!HasVolcAuth(cfg.asr.api_key, cfg.asr.app_id, cfg.asr.access_key)) {
      return fail("asr.volc_sauc requires api_key or (app_id + access_key)");
    }
  } else if (cfg.asr.provider == "openai_http") {
    if (cfg.asr.base_url.empty() || cfg.asr.api_key.empty() || cfg.asr.model.empty()) {
      return fail("asr.openai_http requires base_url, api_key, and model");
    }
  } else if (cfg.asr.provider != "mock") {
    return fail("unsupported asr.provider: " + cfg.asr.provider);
  }

  if (cfg.llm.provider == "openai_sse") {
    if (cfg.llm.base_url.empty() || cfg.llm.api_key.empty() || cfg.llm.model.empty()) {
      return fail("llm.openai_sse requires base_url, api_key, and model");
    }
  } else if (cfg.llm.provider != "mock") {
    return fail("unsupported llm.provider: " + cfg.llm.provider);
  }

  if (cfg.tts.provider == "volc_bidirection") {
    if (cfg.tts.ws_url.empty() || cfg.tts.resource_id.empty() || cfg.tts.voice.empty()) {
      return fail("tts.volc_bidirection requires ws_url, resource_id, and voice");
    }
    if (!HasVolcAuth(cfg.tts.api_key, cfg.tts.app_id, cfg.tts.access_key)) {
      return fail("tts.volc_bidirection requires api_key or (app_id + access_key)");
    }
  } else if (cfg.tts.provider == "openai_stream") {
    if (cfg.tts.base_url.empty() || cfg.tts.api_key.empty() || cfg.tts.model.empty() || cfg.tts.voice.empty()) {
      return fail("tts.openai_stream requires base_url, api_key, model, and voice");
    }
  } else if (cfg.tts.provider != "mock") {
    return fail("unsupported tts.provider: " + cfg.tts.provider);
  }

  if (cfg.web_search.enabled) {
    if (cfg.web_search.provider != "tavily" && cfg.web_search.provider != "baidu") {
      return fail("unsupported web_search.provider: " + cfg.web_search.provider);
    }
    if (cfg.web_search.url.empty() || cfg.web_search.api_key.empty()) {
      return fail("web_search requires url and api_key when enabled");
    }
  }
  if (cfg.weather.enabled) {
    if (cfg.weather.qweather_url.empty()) {
      return fail("weather requires qweather_url when enabled");
    }
  }
  if (cfg.admin.enabled) {
    if (cfg.admin.listen_port <= 0 || cfg.admin.listen_port > 65535) {
      return fail("admin.listen_port out of range");
    }
  }

  return true;
}

std::string MaskSecret(const std::string& secret) {
  if (secret.empty()) return "";
  if (secret.size() <= 6) return "****";
  return "****" + secret.substr(secret.size() - 4);
}

bool SaveCascadeConfigAtomic(const std::string& path, const CascadeConfig& cfg, std::string* error) {
  std::string val_err;
  if (!ValidateCascadeConfig(cfg, &val_err)) {
    if (error) *error = val_err;
    return false;
  }

  auto sanitize_line = [](std::string s) {
    for (char& c : s) {
      if (c == '\r' || c == '\n') c = ' ';
    }
    return s;
  };
  auto emit_opt = [&](std::ostringstream& os, const char* k, const std::string& v) {
    if (!v.empty()) os << k << " = " << sanitize_line(v) << "\n";
  };

  std::ostringstream os;
  os << std::fixed << std::setprecision(2);
  os << "[bridge]\n";
  os << "mode = " << sanitize_line(cfg.bridge.mode) << "\n";
  os << "listen_addr = " << sanitize_line(cfg.bridge.listen_addr) << "\n";
  os << "listen_port = " << cfg.bridge.listen_port << "\n";
  emit_opt(os, "allowed_client_ip", cfg.bridge.allowed_client_ip);
  emit_opt(os, "token", cfg.bridge.token);
  emit_opt(os, "ca_file", cfg.bridge.ca_file);

  os << "\n[wakeup]\n";
  os << "keywords_file = " << sanitize_line(cfg.wakeup.keywords_file) << "\n";
  os << "tokens_path = " << sanitize_line(cfg.wakeup.tokens_path) << "\n";
  os << "encoder_path = " << sanitize_line(cfg.wakeup.encoder_path) << "\n";
  os << "decoder_path = " << sanitize_line(cfg.wakeup.decoder_path) << "\n";
  os << "joiner_path = " << sanitize_line(cfg.wakeup.joiner_path) << "\n";
  os << "kws_threshold = " << cfg.wakeup.kws_threshold << "\n";
  os << "exit_playback_threshold = " << cfg.wakeup.exit_playback_threshold << "\n";
  os << "kws_num_threads = " << cfg.wakeup.kws_num_threads << "\n";
  os << "s32_shift = " << cfg.wakeup.s32_shift << "\n";

  os << "\n[conversation]\n";
  os << "idle_seconds = " << cfg.conversation.idle_seconds << "\n";
  os << "short_silence_ms = " << cfg.conversation.short_silence_ms << "\n";
  os << "long_silence_ms = " << cfg.conversation.long_silence_ms << "\n";
  os << "max_utterance_seconds = " << cfg.conversation.max_utterance_seconds << "\n";
  os << "max_history_turns = " << cfg.conversation.max_history_turns << "\n";
  os << "max_history_chars = " << cfg.conversation.max_history_chars << "\n";
  os << "history_ttl_seconds = " << cfg.conversation.history_ttl_seconds << "\n";
  os << "usage_dir = " << sanitize_line(cfg.conversation.usage_dir) << "\n";
  os << "wake_cue_mute_ms = " << cfg.conversation.wake_cue_mute_ms << "\n";
  os << "wake_reply_text = " << sanitize_line(cfg.conversation.wake_reply_text) << "\n";
  os << "tool_wait_text = " << sanitize_line(cfg.conversation.tool_wait_text) << "\n";

  os << "\n[asr]\n";
  os << "provider = " << sanitize_line(cfg.asr.provider) << "\n";
  emit_opt(os, "ws_url", cfg.asr.ws_url);
  emit_opt(os, "resource_id", cfg.asr.resource_id);
  emit_opt(os, "base_url", cfg.asr.base_url);
  emit_opt(os, "api_key", cfg.asr.api_key);
  emit_opt(os, "app_id", cfg.asr.app_id);
  emit_opt(os, "access_key", cfg.asr.access_key);
  emit_opt(os, "model", cfg.asr.model);
  os << "connect_timeout_ms = " << cfg.asr.connect_timeout_ms << "\n";
  os << "final_timeout_ms = " << cfg.asr.final_timeout_ms << "\n";

  os << "\n[llm]\n";
  os << "provider = " << sanitize_line(cfg.llm.provider) << "\n";
  emit_opt(os, "base_url", cfg.llm.base_url);
  emit_opt(os, "api_key", cfg.llm.api_key);
  emit_opt(os, "model", cfg.llm.model);
  if (!cfg.llm.extra_body_json.is_null() && cfg.llm.extra_body_json.is_object() &&
      !cfg.llm.extra_body_json.empty()) {
    os << "extra_body_json = " << cfg.llm.extra_body_json.dump() << "\n";
  } else if (!cfg.llm.extra_body_json_raw.empty()) {
    os << "extra_body_json = " << sanitize_line(cfg.llm.extra_body_json_raw) << "\n";
  }
  os << "system_prompt = " << sanitize_line(cfg.llm.system_prompt) << "\n";
  os << "max_tokens = " << cfg.llm.max_tokens << "\n";
  os << "temperature = " << cfg.llm.temperature << "\n";
  os << "request_timeout_ms = " << cfg.llm.request_timeout_ms << "\n";

  os << "\n[tts]\n";
  os << "provider = " << sanitize_line(cfg.tts.provider) << "\n";
  emit_opt(os, "ws_url", cfg.tts.ws_url);
  emit_opt(os, "resource_id", cfg.tts.resource_id);
  emit_opt(os, "base_url", cfg.tts.base_url);
  emit_opt(os, "api_key", cfg.tts.api_key);
  emit_opt(os, "app_id", cfg.tts.app_id);
  emit_opt(os, "access_key", cfg.tts.access_key);
  emit_opt(os, "model", cfg.tts.model);
  emit_opt(os, "voice", cfg.tts.voice);
  emit_opt(os, "response_format", cfg.tts.response_format);
  os << "sample_rate = " << cfg.tts.sample_rate << "\n";
  os << "playback_gain = " << cfg.tts.playback_gain << "\n";
  os << "request_timeout_ms = " << cfg.tts.request_timeout_ms << "\n";

  os << "\n[web_search]\n";
  os << "enabled = " << (cfg.web_search.enabled ? "true" : "false") << "\n";
  emit_opt(os, "provider", cfg.web_search.provider);
  emit_opt(os, "url", cfg.web_search.url);
  emit_opt(os, "api_key", cfg.web_search.api_key);
  os << "max_results = " << cfg.web_search.max_results << "\n";
  emit_opt(os, "search_depth", cfg.web_search.search_depth);
  os << "timeout_ms = " << cfg.web_search.timeout_ms << "\n";

  os << "\n[weather]\n";
  os << "enabled = " << (cfg.weather.enabled ? "true" : "false") << "\n";
  emit_opt(os, "qweather_url", cfg.weather.qweather_url);
  emit_opt(os, "default_location", cfg.weather.default_location);
  os << "timeout_ms = " << cfg.weather.timeout_ms << "\n";

  os << "\n[admin]\n";
  os << "enabled = " << (cfg.admin.enabled ? "true" : "false") << "\n";
  emit_opt(os, "listen_addr", cfg.admin.listen_addr);
  os << "listen_port = " << cfg.admin.listen_port << "\n";
  emit_opt(os, "password", cfg.admin.password);

  const std::string data = os.str();
  const std::string tmp_path = path + ".tmp";
  const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) {
    if (error) *error = "open tmp config failed: " + std::string(std::strerror(errno));
    return false;
  }
  ::fchmod(fd, 0600);
  size_t written = 0;
  while (written < data.size()) {
    const ssize_t n = ::write(fd, data.data() + written, data.size() - written);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (error) *error = "write tmp config failed: " + std::string(std::strerror(errno));
      ::close(fd);
      ::unlink(tmp_path.c_str());
      return false;
    }
    written += static_cast<size_t>(n);
  }
  (void)::fsync(fd);
  ::close(fd);
  if (::rename(tmp_path.c_str(), path.c_str()) != 0) {
    if (error) *error = "rename tmp config failed: " + std::string(std::strerror(errno));
    ::unlink(tmp_path.c_str());
    return false;
  }
  return true;
}

bool LoadCascadeConfig(const std::string& path, CascadeConfig* out, std::string* error,
                       bool check_permissions) {
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0) {
    if (error) *error = "cannot stat config '" + path + "': " + std::strerror(errno);
    return false;
  }
  if (!S_ISREG(st.st_mode)) {
    if (error) *error = "config path is not a regular file: " + path;
    return false;
  }
  if (check_permissions) {
    const uid_t euid = ::geteuid();
    if (st.st_uid != euid && st.st_uid != 0) {
      if (error) *error = "config file owner mismatch (must be current user or root): " + path;
      return false;
    }
    if ((st.st_mode & 0077) != 0) {
      if (error) *error = "config file permissions too open (expected 0600): " + path;
      return false;
    }
  }

  std::ifstream ifs(path);
  if (!ifs.is_open()) {
    if (error) *error = "cannot open config file: " + path;
    return false;
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  return ParseCascadeConfigText(oss.str(), out, error);
}

}  // namespace xiaoai_plus::cascade
