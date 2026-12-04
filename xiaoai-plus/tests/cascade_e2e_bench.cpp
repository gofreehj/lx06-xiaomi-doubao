#include <spdlog/spdlog.h>
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "cascade/asr_openai_http.hpp"
#include "cascade/asr_volc_sauc.hpp"
#include "cascade/cascade_app.hpp"
#include "cascade/cascade_config.hpp"
#include "cascade/cost_meter.hpp"
#include "cascade/https_stream_client.hpp"
#include "cascade/llm_openai_sse.hpp"
#include "cascade/tts_openai_stream.hpp"
#include "cascade/tts_volc_bidi.hpp"
#include "cascade/turn_trace.hpp"
#include "cascade/weather_client.hpp"
#include "cascade/web_search.hpp"

using namespace xiaoai_plus::cascade;

namespace {

bool FileExists(const std::string& p) {
  struct stat st {};
  return ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

void EnsureDir(const std::string& path) {
  std::string cur;
  size_t pos = 0;
  if (!path.empty() && path[0] == '/') {
    cur = "/";
    pos = 1;
  }
  while (pos < path.size()) {
    size_t slash = path.find('/', pos);
    if (slash == std::string::npos) {
      cur += path.substr(pos);
      ::mkdir(cur.c_str(), 0755);
      break;
    }
    cur += path.substr(pos, slash - pos);
    ::mkdir(cur.c_str(), 0755);
    cur += "/";
    pos = slash + 1;
  }
}

// Downsamples 24 kHz mono S16_LE PCM to 16 kHz mono S16_LE PCM (3:2 ratio)
// and appends 750 ms of quiet tail so VadEndpoint triggers silence cleanly.
std::vector<int16_t> Downsample24kTo16kWithTail(const std::vector<uint8_t>& pcm24k) {
  const size_t n24 = pcm24k.size() / 2;
  const auto* in = reinterpret_cast<const int16_t*>(pcm24k.data());
  const size_t n16 = (n24 * 2) / 3;
  std::vector<int16_t> out;
  out.reserve(n16 + 16000);
  // Prepend 120 ms quiet lead-in to prime VAD noise floor
  out.insert(out.end(), 1920, 15);
  for (size_t i = 0; i < n16; ++i) {
    const double src_pos = static_cast<double>(i) * 1.5;
    const size_t idx0 = std::min(static_cast<size_t>(src_pos), n24 > 0 ? n24 - 1 : 0);
    const size_t idx1 = std::min(idx0 + 1, n24 > 0 ? n24 - 1 : 0);
    const double frac = src_pos - static_cast<double>(idx0);
    const double s = static_cast<double>(in[idx0]) * (1.0 - frac) + static_cast<double>(in[idx1]) * frac;
    out.push_back(static_cast<int16_t>(std::lround(std::clamp(s, -32768.0, 32767.0))));
  }
  // Append 800 ms quiet tail
  out.insert(out.end(), 12800, 15);
  return out;
}

std::vector<uint8_t> Pack3ChFrame(const int16_t* mono, size_t samples) {
  std::vector<uint8_t> out(samples * 6);
  auto* dst = reinterpret_cast<int16_t*>(out.data());
  for (size_t i = 0; i < samples; ++i) {
    dst[3 * i + 0] = mono[i];  // ch0: KWS
    dst[3 * i + 1] = mono[i];  // ch1: capture
    dst[3 * i + 2] = 0;        // ch2: ref
  }
  return out;
}

class BenchBridge final : public IBridgeAdapter {
 public:
  bool Start() override { return true; }
  void Stop() override {}

  void SetOnAudioUp(std::function<void(const std::vector<uint8_t>&)> cb) override {
    on_audio_up = std::move(cb);
  }
  void SetOnNativeWake(std::function<void()> cb) override { on_native_wake = std::move(cb); }
  void SetOnStopKey(std::function<void()> cb) override { on_stop_key = std::move(cb); }
  void SetOnClientDisconnect(std::function<void()> cb) override {
    on_client_disconnect = std::move(cb);
  }

  bool NativeBlocked() const override { return false; }
  uint64_t PlayerGeneration() const override { return gen.load(std::memory_order_acquire); }

  bool Play(const std::vector<uint8_t>& chunk, uint64_t g, bool notify) override {
    if (g != gen.load(std::memory_order_acquire)) return false;
    {
      std::lock_guard<std::mutex> lock(mu);
      if (!notify) ++non_notify_chunks;
      if (segments.empty()) segments.emplace_back();
      segments.back().push_back(chunk.size());
    }
    if (notify) {
      std::function<void(size_t)> cb;
      {
        std::lock_guard<std::mutex> lock(mu);
        cb = on_first_notify_pcm;
        on_first_notify_pcm = nullptr;
      }
      if (cb) cb(chunk.size());
    }
    return true;
  }

  bool Interrupt(uint64_t g) override {
    if (g != gen.load(std::memory_order_acquire)) return false;
    gen.fetch_add(1, std::memory_order_acq_rel);
    return true;
  }

  bool Drain(uint64_t, std::chrono::milliseconds) override {
    std::lock_guard<std::mutex> lock(mu);
    ++drain_count;
    segments.emplace_back();
    return true;
  }
  void SendLedMode(xiaoai_plus::device::LedMode) override {}
  void SendLedNativeTakeover() override {}
  void SendMphelperPause() override {}
  void SendVolumeAdjust(int dir) override { last_volume_dir.store(dir, std::memory_order_relaxed); }

  void ArmFirstPcmCallback(std::function<void(size_t)> cb) {
    std::lock_guard<std::mutex> lock(mu);
    on_first_notify_pcm = std::move(cb);
  }

  void ResetTurnPlaybackStats() {
    std::lock_guard<std::mutex> lock(mu);
    non_notify_chunks = 0;
    drain_count = 0;
    segments.clear();
  }

  // Verifies: (1) zero notify=false chunks, (2) every non-tail chunk in every drained
  // playback segment is exactly 4096 B (no uncoalesced small TTS fragments).
  bool CheckPlaybackInvariants(std::string* err) {
    std::lock_guard<std::mutex> lock(mu);
    if (non_notify_chunks > 0) {
      if (err) *err = "non_notify_chunks=" + std::to_string(non_notify_chunks);
      return false;
    }
    for (const auto& seg : segments) {
      if (seg.size() <= 1) continue;
      for (size_t i = 0; i + 1 < seg.size(); ++i) {
        if (seg[i] != 4096) {
          if (err) *err = "fragmented_mid_chunk=" + std::to_string(seg[i]) + "B";
          return false;
        }
      }
    }
    return true;
  }

  std::function<void(const std::vector<uint8_t>&)> on_audio_up;
  std::function<void()> on_native_wake;
  std::function<void()> on_stop_key;
  std::function<void()> on_client_disconnect;
  std::atomic<uint64_t> gen{1};
  std::atomic<int> last_volume_dir{0};

  std::mutex mu;
  std::function<void(size_t)> on_first_notify_pcm;
  size_t non_notify_chunks{0};
  size_t drain_count{0};
  std::vector<std::vector<size_t>> segments;
};

class PassThroughFrontend final : public IAudioFrontend {
 public:
  void AnalyzeReverseStream(const uint8_t*, size_t) override {}
  std::vector<uint8_t> ProcessCaptureStream(const uint8_t* pcm, size_t len) override {
    return std::vector<uint8_t>(pcm, pcm + len);
  }
};

class ScriptedKws final : public xiaoai_plus::wakeup::IKwsEngine {
 public:
  std::optional<xiaoai_plus::wakeup::KwsHit> AcceptPcm16(
      const uint8_t*, size_t, int, int, int) override {
    std::lock_guard<std::mutex> lock(mu);
    if (!hits.empty()) {
      auto h = hits.front();
      hits.erase(hits.begin());
      return h;
    }
    return std::nullopt;
  }
  void Reset() override {}
  void SetExitWordsEnabled(bool) override {}
  void SetExitWordsEnabled(bool, bool) override {}

  void Inject(const std::string& kw) {
    std::lock_guard<std::mutex> lock(mu);
    hits.push_back(xiaoai_plus::wakeup::KwsHit{kw, 1.0f});
  }

  std::mutex mu;
  std::vector<xiaoai_plus::wakeup::KwsHit> hits;
};

struct BenchCase {
  std::string id;
  std::string prompt_text;
  bool require_local_volume{false};
  std::string require_tool;
  bool barge_in_after_100ms{false};
};

struct CaseOutcome {
  std::string id;
  bool skipped{false};
  bool passed{false};
  std::string note;
  TurnTrace trace;
  int64_t barge_cancel_ms{0};
};

bool LoadOrSynthesize16kPcm(const std::string& cache_dir,
                            const BenchCase& bc,
                            TtsProvider* tts,
                            std::vector<int16_t>* out_pcm) {
  EnsureDir(cache_dir);
  const std::string path = cache_dir + "/" + bc.id + "_16k.pcm";
  if (FileExists(path)) {
    std::ifstream ifs(path, std::ios::binary);
    std::vector<char> bytes((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (bytes.size() >= 3200) {
      out_pcm->resize(bytes.size() / 2);
      std::memcpy(out_pcm->data(), bytes.data(), out_pcm->size() * 2);
      return true;
    }
  }

  if (!tts) return false;
  std::cout << "[AudioCache] Synthesizing test utterance for " << bc.id
            << ": \"" << bc.prompt_text << "\"...\n";
  auto cancel = std::make_shared<TurnCancelToken>();
  std::vector<uint8_t> pcm24k;
  if (!tts->BeginTurn(9000, cancel, [&](const uint8_t* data, size_t len) -> bool {
        if (data && len > 0) pcm24k.insert(pcm24k.end(), data, data + len);
        return true;
      })) {
    return false;
  }
  tts->FeedText(bc.prompt_text);
  TtsResult tres = tts->Finish(10000);
  if (!tres.ok || pcm24k.size() < 4800) return false;

  *out_pcm = Downsample24kTo16kWithTail(pcm24k);
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  ofs.write(reinterpret_cast<const char*>(out_pcm->data()),
            static_cast<std::streamsize>(out_pcm->size() * 2));
  return true;
}

bool WaitUntil(const std::function<bool()>& pred, int timeout_ms) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return pred();
}

}  // namespace

int main(int argc, char** argv) {
  std::signal(SIGPIPE, SIG_IGN);
  spdlog::set_level(spdlog::level::warn);

  std::string config_path;
  std::string ca_override;
  std::string cache_dir = ".local/e2e-audio-cache";
  std::string report_path;
  std::string cases_filter;
  int frame_pace_ms = 40;

  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if ((a == "-c" || a == "--config") && i + 1 < argc) config_path = argv[++i];
    else if (a == "--ca-file" && i + 1 < argc) ca_override = argv[++i];
    else if (a == "--audio-cache" && i + 1 < argc) cache_dir = argv[++i];
    else if (a == "--report" && i + 1 < argc) report_path = argv[++i];
    else if (a == "--cases" && i + 1 < argc) cases_filter = argv[++i];
    else if (a == "--pace" && i + 1 < argc) {
      std::string p = argv[++i];
      frame_pace_ms = (p == "fast") ? 10 : 40;
    } else if (a == "--verbose") {
      spdlog::set_level(spdlog::level::info);
    }
  }

  if (config_path.empty()) {
    std::cerr << "Usage: cascade_e2e_bench -c <cascade.ini> [--ca-file <pem>] "
                 "[--audio-cache <dir>] [--report <out.json>] [--cases S1,S2,...] [--pace realtime|fast]\n";
    return 2;
  }

  // S0: Config & TLS SSL_CTX preflight
  CascadeConfig cfg;
  std::string err;
  if (!LoadCascadeConfig(config_path, &cfg, &err, /*check_permissions=*/false)) {
    std::cerr << "[FAIL] S0 Config load failed: " << err << "\n";
    return 1;
  }

  if (!ca_override.empty()) {
    cfg.bridge.ca_file = ca_override;
  } else if (!FileExists(cfg.bridge.ca_file)) {
    const std::string sys_ca = "/etc/ssl/certs/ca-certificates.crt";
    if (FileExists(sys_ca)) {
      cfg.bridge.ca_file = sys_ca;
    }
  }
  // Keep bench tests clean: disable spoken wake reply prewarm so wake mute window is deterministic (60ms)
  cfg.conversation.wake_reply_text.clear();
  cfg.conversation.wake_cue_mute_ms = 60;
  cfg.conversation.usage_dir.clear();

  const auto t_ssl0 = std::chrono::steady_clock::now();
  auto http_client = std::make_shared<HttpsStreamClient>(cfg.bridge.ca_file);
  if (!http_client->Init(&err)) {
    std::cerr << "[FAIL] S0 SSL_CTX init failed: " << err << "\n";
    return 1;
  }
  const auto ssl_init_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - t_ssl0)
                               .count();

  // Construct real production providers
  std::shared_ptr<AsrProvider> asr;
  if (cfg.asr.provider == "volc_sauc") {
    asr = std::make_shared<VolcSaucAsr>(cfg.asr, cfg.bridge.ca_file);
  } else if (cfg.asr.provider == "openai_http") {
    asr = std::make_shared<OpenAiHttpAsr>(cfg.asr, http_client);
  } else {
    std::cerr << "[FAIL] Unsupported asr.provider: " << cfg.asr.provider << "\n";
    return 1;
  }

  auto web_search = std::make_shared<WebSearchClient>(cfg.web_search, http_client);
  auto weather = std::make_shared<WeatherClient>(cfg.weather, http_client);
  auto llm = std::make_shared<OpenAiSseLlm>(cfg.llm, cfg.conversation, http_client, nullptr, web_search, weather);

  std::shared_ptr<TtsProvider> tts;
  if (cfg.tts.provider == "volc_bidirection") {
    tts = std::make_shared<VolcBidirectionTts>(cfg.tts, cfg.bridge.ca_file);
  } else if (cfg.tts.provider == "openai_stream") {
    tts = std::make_shared<OpenAiStreamTts>(cfg.tts, http_client);
  } else {
    std::cerr << "[FAIL] Unsupported tts.provider: " << cfg.tts.provider << "\n";
    return 1;
  }

  std::vector<BenchCase> all_cases = {
      {"S1_ColdChat", "用一句话介绍你自己", false, "", false},
      {"S2_WarmChat", "再给我讲一个十个字以内的冷笑话", false, "", false},
      {"S3_LocalIntent", "把声音调大一点", true, "", false},
      {"S4_WeatherTool", "今天天气怎么样", false, "get_weather", false},
      {"S5_WebSearchTool", "今天天津汽车限行尾号是多少", false, "web_search", false},
      {"S6_MidStreamBargeIn", "给我详细讲讲太阳系八大行星的特点", false, "", true},
      {"S7_PostBargeRecovery", "你好，请回复收到", false, "", false},
  };

  std::set<std::string> filter_set;
  if (!cases_filter.empty()) {
    std::istringstream iss(cases_filter);
    std::string tok;
    while (std::getline(iss, tok, ',')) {
      if (!tok.empty()) filter_set.insert(tok);
    }
  }

  auto case_selected = [&](const std::string& id) {
    if (filter_set.empty()) return true;
    if (filter_set.count(id)) return true;
    // Also match prefix like "S1" for "S1_ColdChat"
    size_t us = id.find('_');
    if (us != std::string::npos && filter_set.count(id.substr(0, us))) return true;
    return false;
  };

  // Pre-load / synthesize all needed 16kHz test PCMs before starting timed benchmark
  std::map<std::string, std::vector<int16_t>> audio_bank;
  for (const auto& bc : all_cases) {
    if (!case_selected(bc.id)) continue;
    if (bc.require_tool == "get_weather" && !weather->Enabled()) continue;
    if (bc.require_tool == "web_search" && !web_search->Enabled()) continue;
    std::vector<int16_t> pcm16;
    if (!LoadOrSynthesize16kPcm(cache_dir, bc, tts.get(), &pcm16)) {
      std::cerr << "[FAIL] Could not prepare test audio for " << bc.id << "\n";
      return 1;
    }
    audio_bank[bc.id] = std::move(pcm16);
  }
  // Clear HTTP pool after audio bootstrap so S1 truly measures cold TLS connect
  http_client->ClearPool();

  auto bridge = std::make_shared<BenchBridge>();
  auto frontend = std::make_shared<PassThroughFrontend>();
  auto kws = std::make_shared<ScriptedKws>();
  CascadeApp app(cfg, bridge, frontend, kws, asr, llm, tts);

  std::mutex trace_mu;
  std::condition_variable trace_cv;
  std::optional<TurnTrace> latest_trace;
  app.SetOnTurnTrace([&](const TurnTrace& tr) {
    {
      std::lock_guard<std::mutex> lock(trace_mu);
      latest_trace = tr;
    }
    trace_cv.notify_all();
  });

  if (!app.Start()) {
    std::cerr << "[FAIL] CascadeApp::Start failed\n";
    return 1;
  }

  std::vector<CaseOutcome> outcomes;
  const std::vector<int16_t> quiet_frame(640, 15);

  for (const auto& bc : all_cases) {
    if (!case_selected(bc.id)) continue;

    CaseOutcome out;
    out.id = bc.id;
    if (bc.require_tool == "get_weather" && !weather->Enabled()) {
      out.skipped = true;
      out.passed = true;
      out.note = "skipped (weather disabled)";
      outcomes.push_back(out);
      continue;
    }
    if (bc.require_tool == "web_search" && !web_search->Enabled()) {
      out.skipped = true;
      out.passed = true;
      out.note = "skipped (web_search disabled)";
      outcomes.push_back(out);
      continue;
    }

    {
      std::lock_guard<std::mutex> lock(trace_mu);
      latest_trace.reset();
    }
    bridge->last_volume_dir.store(0);

    // Ensure clean wake into LISTENING
    kws->Inject("豆包豆包");
    bridge->on_audio_up(Pack3ChFrame(quiet_frame.data(), quiet_frame.size()));
    if (!WaitUntil([&]() { return app.State() == CascadeState::kListening; }, 2000)) {
      out.note = "failed to enter LISTENING";
      outcomes.push_back(out);
      continue;
    }
    // Wait past deterministic 60ms wake mute window
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    bridge->ResetTurnPlaybackStats();

    std::atomic<int64_t> cancel_req_ms{0};
    std::thread barge_thread;
    if (bc.barge_in_after_100ms) {
      bridge->ArmFirstPcmCallback([&](size_t) {
        barge_thread = std::thread([&]() {
          std::this_thread::sleep_for(std::chrono::milliseconds(100));
          cancel_req_ms.store(
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now().time_since_epoch())
                  .count(),
              std::memory_order_release);
          kws->Inject("豆包豆包");
          bridge->on_audio_up(Pack3ChFrame(quiet_frame.data(), quiet_frame.size()));
        });
      });
    } else {
      bridge->ArmFirstPcmCallback(nullptr);
    }

    // Stream 16kHz audio in 40ms (640-sample) chunks
    const auto& pcm16 = audio_bank[bc.id];
    for (size_t off = 0; off + 640 <= pcm16.size(); off += 640) {
      if (app.State() != CascadeState::kListening) break;
      bridge->on_audio_up(Pack3ChFrame(pcm16.data() + off, 640));
      std::this_thread::sleep_for(std::chrono::milliseconds(frame_pace_ms));
    }

    // Wait for TurnTrace completion (or cancellation)
    {
      std::unique_lock<std::mutex> lock(trace_mu);
      trace_cv.wait_for(lock, std::chrono::seconds(20), [&]() { return latest_trace.has_value(); });
      if (latest_trace.has_value()) {
        out.trace = *latest_trace;
      }
    }
    if (barge_thread.joinable()) barge_thread.join();

    if (bc.barge_in_after_100ms) {
      const int64_t done_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch())
                                  .count();
      const int64_t req_ms = cancel_req_ms.load(std::memory_order_acquire);
      out.barge_cancel_ms = (req_ms > 0 && done_ms >= req_ms) ? (done_ms - req_ms) : -1;
      out.passed = out.trace.cancelled && out.barge_cancel_ms >= 0 && out.barge_cancel_ms <= 250;
      out.note = "cancel=" + std::to_string(out.barge_cancel_ms) + "ms";
    } else if (bc.require_local_volume) {
      out.passed = out.trace.local_bypassed && out.trace.local_intent == "volume_up" &&
                   bridge->last_volume_dir.load() == +1;
      out.note = out.passed ? "bypassed(volume_up)" : ("asr='" + out.trace.asr_text + "'");
    } else if (!bc.require_tool.empty()) {
      std::string pb_err;
      const bool pb_ok = bridge->CheckPlaybackInvariants(&pb_err);
      out.passed = out.trace.ok && out.trace.tool_name == bc.require_tool &&
                   out.trace.pushed_pcm_bytes > 4800 && pb_ok;
      out.note = !pb_ok ? ("playback:" + pb_err)
                        : (out.trace.tool_name.empty() ? "tool_not_called" : out.trace.tool_name);
    } else {
      std::string pb_err;
      const bool pb_ok = bridge->CheckPlaybackInvariants(&pb_err);
      out.passed = out.trace.ok && out.trace.pushed_pcm_bytes > 4800 && pb_ok;
      out.note = !pb_ok ? ("playback:" + pb_err)
                        : (out.passed ? (bc.id == "S1_ColdChat" ? "cold TLS" : "keep-alive")
                                      : out.trace.error);
    }

    outcomes.push_back(out);
    // Return to IDLE cleanly before next case
    bridge->on_stop_key();
    WaitUntil([&]() { return app.State() == CascadeState::kIdle; }, 1000);
  }

  app.Stop();

  // Print Waterfall Summary Table
  std::cout << "\n=== Cascade E2E Benchmark Report ===\n";
  std::cout << "Config: " << config_path
            << " (asr=" << cfg.asr.provider
            << ", llm=" << cfg.llm.provider << "[" << cfg.llm.model << "]"
            << ", tts=" << cfg.tts.provider << ")\n";
  std::cout << "Tools : weather=" << (weather->Enabled() ? "ON(qweather)" : "OFF")
            << ", web_search=" << (web_search->Enabled() ? ("ON(" + cfg.web_search.provider + ")") : "OFF")
            << " | SSL_CTX init=" << ssl_init_ms << "ms\n\n";

  std::cout << std::left << std::setw(22) << "Case"
            << std::setw(8) << "Status"
            << std::right << std::setw(8) << "ASR_End"
            << std::setw(9) << "R0_TTFT"
            << std::setw(9) << "Tool_ms"
            << std::setw(8) << "Clause"
            << std::setw(9) << "TTS_Wait"
            << std::setw(9) << "TTS_1st"
            << std::setw(11) << "E2E_1stPCM"
            << std::setw(8) << "PCM_ms"
            << "  Note\n";
  std::cout << std::string(118, '-') << "\n";

  int passed_cnt = 0;
  int total_cnt = 0;
  std::vector<std::string> diagnostics;
  nlohmann::json report_cases = nlohmann::json::array();

  for (const auto& o : outcomes) {
    if (!o.skipped) {
      ++total_cnt;
      if (o.passed) ++passed_cnt;
    }
    const char* st = o.skipped ? "SKIP" : (o.passed ? "PASS" : "FAIL");
    std::cout << std::left << std::setw(22) << o.id
              << std::setw(8) << st
              << std::right << std::setw(6) << o.trace.asr_final_ms << "ms"
              << std::setw(7) << o.trace.llm_r0_ttft_ms << "ms"
              << std::setw(7) << o.trace.tool_ms << "ms"
              << std::setw(6) << o.trace.ClauseWaitMs() << "ms"
              << std::setw(7) << o.trace.tts_exposed_wait_ms << "ms"
              << std::setw(7) << o.trace.tts_synth_first_ms << "ms"
              << std::setw(9) << o.trace.tts_first_pcm_ms << "ms"
              << std::setw(6) << o.trace.AudioDurationMs() << "ms"
              << "  " << o.note << "\n";

    if (!o.skipped && o.passed && !o.trace.local_bypassed && !o.trace.cancelled) {
      if (o.trace.tts_exposed_wait_ms > 50) {
        diagnostics.push_back("[WARN] " + o.id + ": TTS handshake exposed wait " +
                              std::to_string(o.trace.tts_exposed_wait_ms) + "ms");
      }
      if (o.trace.asr_final_ms > 300) {
        diagnostics.push_back("[WARN] " + o.id + ": ASR final slow (" +
                              std::to_string(o.trace.asr_final_ms) + "ms)");
      }
      if (o.trace.ClauseWaitMs() > 450) {
        diagnostics.push_back("[WARN] " + o.id + ": First clause split slow (" +
                              std::to_string(o.trace.ClauseWaitMs()) + "ms)");
      }
      if (o.id == "S2_WarmChat" && o.trace.llm_r0_ttft_ms > 800) {
        diagnostics.push_back("[WARN] S2_WarmChat: Warm LLM R0 TTFT high (" +
                              std::to_string(o.trace.llm_r0_ttft_ms) + "ms)");
      }
      if (o.trace.tts_synth_first_ms > 500) {
        diagnostics.push_back("[WARN] " + o.id + ": TTS first chunk synthesis slow (" +
                              std::to_string(o.trace.tts_synth_first_ms) + "ms)");
      }
    }

    nlohmann::json cj = o.trace.ToJson();
    cj["case_id"] = o.id;
    cj["passed"] = o.passed;
    cj["skipped"] = o.skipped;
    cj["note"] = o.note;
    cj["barge_cancel_ms"] = o.barge_cancel_ms;
    report_cases.push_back(std::move(cj));
  }

  std::cout << "\nSummary: " << passed_cnt << "/" << total_cnt << " PASSED\n";
  if (diagnostics.empty()) {
    std::cout << "Diagnostics:\n  [OK] No bottleneck warnings triggered across all passed cases.\n";
  } else {
    std::cout << "Diagnostics:\n";
    for (const auto& d : diagnostics) std::cout << "  " << d << "\n";
  }

  if (!report_path.empty()) {
    size_t sl = report_path.rfind('/');
    if (sl != std::string::npos) EnsureDir(report_path.substr(0, sl));
    nlohmann::json rep = {
        {"config", config_path},
        {"asr_provider", cfg.asr.provider},
        {"llm_provider", cfg.llm.provider},
        {"llm_model", cfg.llm.model},
        {"tts_provider", cfg.tts.provider},
        {"ssl_init_ms", ssl_init_ms},
        {"passed", passed_cnt},
        {"total", total_cnt},
        {"diagnostics", diagnostics},
        {"cases", report_cases},
    };
    std::ofstream ofs(report_path, std::ios::trunc);
    ofs << rep.dump(2) << "\n";
    std::cout << "Report saved: " << report_path << "\n";
  }

  return (passed_cnt == total_cnt) ? 0 : 1;
}
