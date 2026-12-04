#pragma once

#include <cstdint>
#include <string>

#include <nlohmann/json.hpp>

namespace xiaoai_plus::cascade {

struct BridgeConfig {
  std::string mode{"server"};
  std::string listen_addr{"192.168.31.1"};
  int listen_port{5100};
  std::string allowed_client_ip{"192.168.31.85"};
  std::string token;
  std::string ca_file{"assets/ca-certificates.crt"};
};

struct WakeupConfig {
  std::string keywords_file{"assets/keywords.txt"};
  std::string tokens_path{"assets/tokens.txt"};
  std::string encoder_path{"assets/encoder.onnx"};
  std::string decoder_path{"assets/decoder.onnx"};
  std::string joiner_path{"assets/joiner.onnx"};
  float kws_threshold{0.12f};
  float exit_playback_threshold{0.45f};
  int kws_num_threads{2};
  int s32_shift{12};
};

struct ConversationConfig {
  int idle_seconds{8};
  int short_silence_ms{450};
  int long_silence_ms{650};
  int max_utterance_seconds{15};
  int max_history_turns{6};
  int max_history_chars{2000};
  int history_ttl_seconds{300};
  std::string usage_dir{"/tmp/xiaoai-cascade/usage"};
  int wake_cue_mute_ms{220};
  std::string wake_reply_text{"在呢"};
  std::string tool_wait_text{"稍等"};
};

struct AsrConfig {
  std::string provider{"volc_sauc"};  // volc_sauc | openai_http | mock
  std::string ws_url{"wss://openspeech.bytedance.com/api/v3/sauc/bigmodel_async"};
  std::string resource_id{"volc.seedasr.sauc.duration"};
  std::string base_url;
  std::string api_key;
  std::string app_id;
  std::string access_key;
  std::string model;
  int connect_timeout_ms{4000};
  int final_timeout_ms{5000};
};

struct LlmConfig {
  std::string provider{"openai_sse"};  // openai_sse | mock
  std::string base_url{"https://ark.cn-beijing.volces.com/api/v3"};
  std::string api_key;
  std::string model{"doubao-seed-2.0-lite"};
  std::string extra_body_json_raw;
  nlohmann::json extra_body_json;
  std::string system_prompt{
      "你是小爱音箱上的语音助手，请用自然、简洁、口语化的中文回答，通常1到3句话，不要使用Markdown或列表。"};
  int max_tokens{300};
  double temperature{0.5};
  int request_timeout_ms{15000};
};

struct TtsConfig {
  std::string provider{"volc_bidirection"};  // volc_bidirection | openai_stream | mock
  std::string ws_url{"wss://openspeech.bytedance.com/api/v3/tts/bidirection"};
  std::string resource_id{"seed-tts-2.0"};
  std::string base_url;
  std::string api_key;
  std::string app_id;
  std::string access_key;
  std::string model;
  std::string voice{"zh_female_vv_uranus_bigtts"};
  std::string response_format{"wav"};
  int sample_rate{24000};
  float playback_gain{2.2f};
  int request_timeout_ms{10000};
};

struct WebSearchConfig {
  bool enabled{false};
  std::string provider{"tavily"};  // tavily
  std::string url{"https://api.tavily.com/search"};
  std::string api_key;
  int max_results{3};
  std::string search_depth{"basic"};
  int timeout_ms{6000};
};

struct WeatherConfig {
  bool enabled{false};
  std::string qweather_url;
  std::string default_location;
  int timeout_ms{5000};
};

struct AdminConfig {
  bool enabled{false};
  std::string listen_addr{"192.168.31.1"};
  int listen_port{8088};
  std::string password;
};

struct CascadeConfig {
  BridgeConfig bridge;
  WakeupConfig wakeup;
  ConversationConfig conversation;
  AsrConfig asr;
  LlmConfig llm;
  TtsConfig tts;
  WebSearchConfig web_search;
  WeatherConfig weather;
  AdminConfig admin;
};

// Loads and validates cascade.ini.
// When check_permissions is true, enforces regular file, owner == euid or root, and mode & 0077 == 0.
bool LoadCascadeConfig(const std::string& path, CascadeConfig* out, std::string* error,
                       bool check_permissions = true);

// Atomically writes CascadeConfig to disk with 0600 permissions (tmp -> fsync -> rename).
bool SaveCascadeConfigAtomic(const std::string& path, const CascadeConfig& cfg, std::string* error);

// Masks a secret string for safe UI display (e.g. "****8b34").
std::string MaskSecret(const std::string& secret);

// Parses INI text directly (useful for unit tests).
bool ParseCascadeConfigText(const std::string& ini_text, CascadeConfig* out, std::string* error);

// Validates a populated CascadeConfig (auth rules, ranges, extra_body_json).
bool ValidateCascadeConfig(const CascadeConfig& cfg, std::string* error);

}  // namespace xiaoai_plus::cascade
