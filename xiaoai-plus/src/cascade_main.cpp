#include <spdlog/spdlog.h>

#include <atomic>
#include <csignal>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include "audio/aec_webrtc.hpp"
#include "bridge/ax5_bridge_server.hpp"
#include "cascade/admin_http_server.hpp"
#include "cascade/asr_openai_http.hpp"
#include "cascade/asr_volc_sauc.hpp"
#include "cascade/cascade_app.hpp"
#include "cascade/cascade_config.hpp"
#include "cascade/cost_meter.hpp"
#include "cascade/https_stream_client.hpp"
#include "cascade/llm_openai_sse.hpp"
#include "cascade/tts_openai_stream.hpp"
#include "cascade/tts_volc_bidi.hpp"
#include "cascade/weather_client.hpp"
#include "cascade/web_search.hpp"
#include "wakeup/kws_zipformer.hpp"

namespace {

std::atomic<bool> g_stop_requested{false};

void HandleSignal(int) {
  g_stop_requested.store(true, std::memory_order_release);
}

// Production zero-copy adapter over Ax5BridgeServer.
class Ax5BridgeAdapter final : public xiaoai_plus::cascade::IBridgeAdapter {
 public:
  explicit Ax5BridgeAdapter(const xiaoai_plus::cascade::CascadeConfig& cfg) {
    xiaoai_plus::config::Bridge bcfg;
    bcfg.mode = cfg.bridge.mode;
    bcfg.listen_addr = cfg.bridge.listen_addr;
    bcfg.listen_port = cfg.bridge.listen_port;
    bcfg.allowed_client_ip = cfg.bridge.allowed_client_ip;
    bcfg.token = cfg.bridge.token;

    xiaoai_plus::config::Wakeup wcfg;
    wcfg.keywords_file = cfg.wakeup.keywords_file;
    wcfg.tokens_path = cfg.wakeup.tokens_path;
    wcfg.encoder_path = cfg.wakeup.encoder_path;
    wcfg.decoder_path = cfg.wakeup.decoder_path;
    wcfg.joiner_path = cfg.wakeup.joiner_path;
    wcfg.kws_threshold = cfg.wakeup.kws_threshold;
    wcfg.exit_playback_threshold = cfg.wakeup.exit_playback_threshold;
    wcfg.kws_num_threads = cfg.wakeup.kws_num_threads;
    wcfg.s32_shift = cfg.wakeup.s32_shift;

    xiaoai_plus::config::StopKey scfg;
    server_ = std::make_unique<xiaoai_plus::bridge::Ax5BridgeServer>(bcfg, wcfg, scfg, 512);
  }

  bool Start() override { return server_->Start(); }
  void Stop() override { server_->Stop(); }

  void SetOnAudioUp(std::function<void(const std::vector<uint8_t>&)> cb) override {
    server_->SetOnAudioUp([cb = std::move(cb)](const std::vector<uint8_t>& pcm,
                                               const xiaoai_plus::audio::CaptureStamp&, bool) {
      if (cb) cb(pcm);
    });
  }
  void SetOnNativeWake(std::function<void()> cb) override { server_->SetOnNativeWake(std::move(cb)); }
  void SetOnStopKey(std::function<void()> cb) override { server_->SetOnStopKey(std::move(cb)); }
  void SetOnWakeBargeIn(std::function<void()> cb) override {
    server_->SetOnWakeBargeIn(std::move(cb));
  }
  void SetOnClientConnect(std::function<void(uint16_t, bool)> cb) override {
    server_->SetOnClientConnect(std::move(cb));
  }
  void SetOnClientDisconnect(std::function<void()> cb) override {
    server_->SetOnClientDisconnect(std::move(cb));
  }

  bool NativeBlocked() const override { return server_->NativeBlocked(); }
  bool ClientConnected() const override { return server_->ClientConnected(); }
  bool SupportsLocalRpc() const override {
    return server_->ClientConnected() && server_->ClientExternalWake();
  }
  uint64_t PlayerGeneration() const override { return server_->PlayerGeneration(); }
  bool Play(const std::vector<uint8_t>& chunk, uint64_t generation, bool notify) override {
    return server_->Play(chunk, generation, notify);
  }
  bool Interrupt(uint64_t generation) override { return server_->Interrupt(generation); }
  bool Drain(uint64_t generation, std::chrono::milliseconds timeout) override {
    return server_->Drain(generation, timeout);
  }

  void SendLedMode(xiaoai_plus::device::LedMode mode) override { server_->SendLedMode(mode); }
  void SendLedNativeTakeover() override { server_->SendLedNativeTakeover(); }
  void SendMphelperPause() override { server_->SendMphelperPause(); }
  void SendVolumeAdjust(int direction) override { server_->SendVolumeAdjust(direction); }
  void SendSessionEnd() override { server_->SendSessionEnd(); }
  bool CallLocalRpc(const std::string& req_json, std::string* resp_json,
                    std::chrono::milliseconds timeout,
                    const std::function<bool()>& is_canceled) override {
    return server_->CallLocalRpc(req_json, resp_json, timeout, is_canceled);
  }

 private:
  std::unique_ptr<xiaoai_plus::bridge::Ax5BridgeServer> server_;
};

// Production wrapper over dsp::AecWebrtc.
class WebRtcFrontendAdapter final : public xiaoai_plus::cascade::IAudioFrontend {
 public:
  WebRtcFrontendAdapter() : aec_(16000, 1) {}
  void AnalyzeReverseStream(const uint8_t* pcm, size_t size_bytes) override {
    aec_.AnalyzeReverseStream(pcm, size_bytes);
  }
  std::vector<uint8_t> ProcessCaptureStream(const uint8_t* pcm, size_t size_bytes) override {
    return aec_.ProcessCaptureStream(pcm, size_bytes);
  }

 private:
  xiaoai_plus::dsp::AecWebrtc aec_;
};

}  // namespace

int main(int argc, char** argv) {
  std::signal(SIGINT, HandleSignal);
  std::signal(SIGTERM, HandleSignal);
  std::signal(SIGPIPE, SIG_IGN);

  std::string config_path = "cascade.ini";
  bool skip_perm_check = false;
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if ((arg == "-c" || arg == "--config") && i + 1 < argc) {
      config_path = argv[++i];
    } else if (arg == "--no-perm-check") {
      skip_perm_check = true;
    }
  }

  xiaoai_plus::cascade::CascadeConfig cfg;
  std::string err;
  if (!xiaoai_plus::cascade::LoadCascadeConfig(config_path, &cfg, &err, !skip_perm_check)) {
    spdlog::error("Failed to load config '{}': {}", config_path, err);
    return 1;
  }

  auto http_client = std::make_shared<xiaoai_plus::cascade::HttpsStreamClient>(cfg.bridge.ca_file);
  if (!http_client->Init(&err)) {
    spdlog::warn("HTTPS SSL_CTX pre-init warning: {}", err);
  }
  auto cost_meter = std::make_shared<xiaoai_plus::cascade::CostMeter>(cfg.conversation.usage_dir);

  xiaoai_plus::config::Wakeup wcfg;
  wcfg.keywords_file = cfg.wakeup.keywords_file;
  wcfg.tokens_path = cfg.wakeup.tokens_path;
  wcfg.encoder_path = cfg.wakeup.encoder_path;
  wcfg.decoder_path = cfg.wakeup.decoder_path;
  wcfg.joiner_path = cfg.wakeup.joiner_path;
  wcfg.kws_threshold = cfg.wakeup.kws_threshold;
  wcfg.exit_playback_threshold = cfg.wakeup.exit_playback_threshold;
  wcfg.kws_num_threads = cfg.wakeup.kws_num_threads;
  wcfg.s32_shift = cfg.wakeup.s32_shift;

  auto bridge = std::make_shared<Ax5BridgeAdapter>(cfg);
  auto frontend = std::make_shared<WebRtcFrontendAdapter>();
  auto kws = std::make_shared<xiaoai_plus::wakeup::ZipformerKwsEngine>(wcfg);

  std::shared_ptr<xiaoai_plus::cascade::AsrProvider> asr;
  if (cfg.asr.provider == "volc_sauc") {
    asr = std::make_shared<xiaoai_plus::cascade::VolcSaucAsr>(cfg.asr, cfg.bridge.ca_file, cost_meter);
  } else if (cfg.asr.provider == "openai_http") {
    asr = std::make_shared<xiaoai_plus::cascade::OpenAiHttpAsr>(cfg.asr, http_client, cost_meter);
  } else {
    spdlog::error("Unsupported asr.provider: {}", cfg.asr.provider);
    return 1;
  }

  auto web_search = std::make_shared<xiaoai_plus::cascade::WebSearchClient>(
      cfg.web_search, http_client);
  auto weather = std::make_shared<xiaoai_plus::cascade::WeatherClient>(
      cfg.weather, http_client);

  std::shared_ptr<xiaoai_plus::cascade::LlmProvider> llm;
  if (cfg.llm.provider == "openai_sse") {
    auto local_rpc = [bridge](const std::string& req_json, std::string* resp_json,
                              std::chrono::milliseconds timeout,
                              const std::function<bool()>& is_canceled) {
      return bridge->CallLocalRpc(req_json, resp_json, timeout, is_canceled);
    };
    auto local_rpc_avail = [bridge]() { return bridge->SupportsLocalRpc(); };
    llm = std::make_shared<xiaoai_plus::cascade::OpenAiSseLlm>(
        cfg.llm, cfg.conversation, http_client, cost_meter, web_search, weather,
        std::move(local_rpc), std::move(local_rpc_avail));
  } else {
    spdlog::error("Unsupported llm.provider: {}", cfg.llm.provider);
    return 1;
  }

  std::shared_ptr<xiaoai_plus::cascade::TtsProvider> tts;
  if (cfg.tts.provider == "volc_bidirection") {
    tts = std::make_shared<xiaoai_plus::cascade::VolcBidirectionTts>(
        cfg.tts, cfg.bridge.ca_file, cost_meter);
  } else if (cfg.tts.provider == "openai_stream") {
    tts = std::make_shared<xiaoai_plus::cascade::OpenAiStreamTts>(cfg.tts, http_client, cost_meter);
  } else {
    spdlog::error("Unsupported tts.provider: {}", cfg.tts.provider);
    return 1;
  }

  spdlog::info("xiaoai_cascade_server starting (asr={}, llm={}, tts={})",
               asr->Name(), llm->Name(), tts->Name());

  xiaoai_plus::cascade::CascadeApp app(cfg, bridge, frontend, kws, asr, llm, tts, cost_meter);
  if (!app.Start()) {
    spdlog::error("Failed to start CascadeApp");
    return 1;
  }

  std::unique_ptr<xiaoai_plus::cascade::AdminHttpServer> admin_server;
  if (cfg.admin.enabled) {
    admin_server = std::make_unique<xiaoai_plus::cascade::AdminHttpServer>(
        config_path, cfg, &app, cost_meter,
        []() { g_stop_requested.store(true, std::memory_order_release); });
    if (!admin_server->Start()) {
      spdlog::warn("AdminHttpServer failed to start; continuing without web console");
    }
  }

  while (!g_stop_requested.load(std::memory_order_acquire)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }

  spdlog::info("Shutting down xiaoai_cascade_server...");
  if (admin_server) admin_server->Stop();
  app.Stop();
  return 0;
}
