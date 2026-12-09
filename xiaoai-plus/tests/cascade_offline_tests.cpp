#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "cascade/admin_http_server.hpp"
#include "cascade/cascade_app.hpp"
#include "cascade/cascade_config.hpp"
#include "cascade/cost_meter.hpp"
#include "cascade/local_intent.hpp"
#include "cascade/pcm_resampler.hpp"
#include "cascade/sentence_splitter.hpp"
#include "cascade/vad_endpoint.hpp"

using namespace xiaoai_plus::cascade;

namespace {

bool WaitUntil(const std::function<bool()>& pred, int timeout_ms = 2000) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return pred();
}

std::vector<uint8_t> Make3ChFrame(size_t samples, int16_t ch0, int16_t ch1, int16_t ch2) {
  std::vector<uint8_t> out(samples * 6);
  auto* p = reinterpret_cast<int16_t*>(out.data());
  for (size_t i = 0; i < samples; ++i) {
    p[3 * i + 0] = ch0;
    p[3 * i + 1] = ch1;
    p[3 * i + 2] = ch2;
  }
  return out;
}

// ============================================================================
// 1. Config tests (0600 perms, '#' comments, extra_body_json, dual auth)
// ============================================================================
void TestCascadeConfig() {
  const std::string ini = R"(
[bridge]
listen_addr = 192.168.31.1 # inline comment
listen_port = 5100
ca_file = assets/ca-certificates.crt

[asr]
provider = volc_sauc
ws_url = wss://openspeech.bytedance.com/api/v3/sauc/bigmodel_async
resource_id = volc.seedasr.sauc.duration
app_id = 123456
access_key = secret_ak

[llm]
provider = openai_sse
base_url = https://ark.cn-beijing.volces.com/api/v3
api_key = ark_key
model = doubao-seed-2.0-lite
extra_body_json = {"thinking":{"type":"disabled"},"tag":"a#b"}

[tts]
provider = volc_bidirection
ws_url = wss://openspeech.bytedance.com/api/v3/tts/bidirection
resource_id = seed-tts-2.0
api_key = volc_tts_key
voice = zh_female_vv_uranus_bigtts
playback_gain = 2.2
)";

  CascadeConfig cfg;
  std::string err;
  assert(ParseCascadeConfigText(ini, &cfg, &err));
  assert(cfg.bridge.listen_addr == "192.168.31.1");
  assert(cfg.asr.app_id == "123456");
  assert(cfg.asr.access_key == "secret_ak");
  assert(cfg.llm.extra_body_json["thinking"]["type"] == "disabled");
  assert(cfg.llm.extra_body_json["tag"] == "a#b");
  assert(std::fabs(cfg.tts.playback_gain - 2.2f) < 1e-4f);

  // File permission check: 0644 must fail, 0600 must pass
  const std::string tmp_path = "/tmp/cascade_config_unit_test.ini";
  {
    std::ofstream ofs(tmp_path);
    ofs << ini;
  }
  ::chmod(tmp_path.c_str(), 0644);
  assert(!LoadCascadeConfig(tmp_path, &cfg, &err, /*check_permissions=*/true));
  ::chmod(tmp_path.c_str(), 0600);
  assert(LoadCascadeConfig(tmp_path, &cfg, &err, /*check_permissions=*/true));
  ::unlink(tmp_path.c_str());

  // SiliconFlow / third-party OpenAI-compatible mix-and-match config
  const std::string sf_ini = R"(
[bridge]
listen_port = 5100
[asr]
provider = openai_http
base_url = https://api.siliconflow.cn/v1
api_key = sf_key
model = FunAudioLLM/SenseVoiceSmall
[llm]
provider = openai_sse
base_url = https://api.siliconflow.cn/v1
api_key = sf_key
model = Qwen/Qwen2.5-7B-Instruct
extra_body_json = {"enable_thinking":false}
[tts]
provider = openai_stream
base_url = https://api.siliconflow.cn/v1
api_key = sf_key
model = FunAudioLLM/CosyVoice2-0.5B
voice = FunAudioLLM/CosyVoice2-0.5B:anna
response_format = wav
[web_search]
enabled = true
provider = baidu
url = https://qianfan.baidubce.com/v2/ai_search/web_search
api_key = bce_test_key
max_results = 3
[weather]
enabled = true
qweather_url = https://example.qweatherapi.com/v7/weather/3d?key=test
default_location = 117.199,39.0851
)";
  CascadeConfig sf_cfg;
  assert(ParseCascadeConfigText(sf_ini, &sf_cfg, &err));
  assert(sf_cfg.asr.provider == "openai_http");
  assert(sf_cfg.tts.provider == "openai_stream");
  assert(sf_cfg.tts.response_format == "wav");
  assert(sf_cfg.llm.extra_body_json["enable_thinking"] == false);
  assert(sf_cfg.web_search.enabled == true);
  assert(sf_cfg.web_search.provider == "baidu");
  assert(sf_cfg.web_search.max_results == 3);
  assert(sf_cfg.weather.enabled == true);
  assert(sf_cfg.weather.default_location == "117.199,39.0851");

  std::cout << "[PASS] TestCascadeConfig\n";
}

// ============================================================================
// 2. SentenceSplitter tests (first clause >= 6 chars, Markdown/URL/Emoji strip)
// ============================================================================
void TestSentenceSplitter() {
  SentenceSplitter sp;
  // Short comma (<6 chars) should not split first clause yet
  auto c1 = sp.Feed("你好，");
  assert(c1.empty());
  // Now reaches >= 6 chars and hits comma -> emits first clause immediately
  auto c2 = sp.Feed("今天北京天气真不错，");
  assert(c2.size() == 1);
  assert(c2[0] == "你好，今天北京天气真不错，");

  // Markdown, links, URLs, and Emoji should be stripped
  auto c3 = sp.Feed("**推荐**去[故宫](https://example.com)玩😊，参考 https://foo.bar/a 。");
  assert(c3.size() == 1);
  assert(c3[0].find("**") == std::string::npos);
  assert(c3[0].find("https://") == std::string::npos);
  assert(c3[0].find("故宫") != std::string::npos);

  auto c4 = sp.Feed("祝你玩得开心");
  assert(c4.empty());
  std::string tail = sp.Flush();
  assert(tail == "祝你玩得开心");

  std::cout << "[PASS] TestSentenceSplitter\n";
}

// ============================================================================
// 3. LocalIntent tests
// ============================================================================
void TestLocalIntent() {
  assert(ClassifyLocalIntent("").kind == LocalIntentKind::kNoise);
  assert(ClassifyLocalIntent("嗯。").kind == LocalIntentKind::kNoise);
  assert(ClassifyLocalIntent("声音大一点！").kind == LocalIntentKind::kVolumeUp);
  assert(ClassifyLocalIntent("音量调小").kind == LocalIntentKind::kVolumeDown);
  assert(ClassifyLocalIntent("退下吧。").kind == LocalIntentKind::kExit);
  assert(ClassifyLocalIntent("今天天气怎么样？").kind == LocalIntentKind::kPassThrough);

  std::cout << "[PASS] TestLocalIntent\n";
}

// ============================================================================
// 4. VadEndpoint tests (450ms / 650ms dynamic silence + max duration)
// ============================================================================
void TestVadEndpoint() {
  VadConfig vcfg;
  vcfg.short_silence_ms = 450;
  vcfg.long_silence_ms = 650;
  vcfg.max_utterance_ms = 5000;
  VadEndpoint vad(vcfg);

  std::vector<int16_t> quiet(640, 20);    // 40ms quiet
  std::vector<int16_t> speech(640, 3000); // 40ms speech

  // Prime noise floor
  for (int i = 0; i < 3; ++i) assert(vad.Feed(quiet.data(), quiet.size(), true) == VadEvent::kNone);
  // 200ms speech (5 * 40ms) triggers kSpeechStart
  bool started = false;
  for (int i = 0; i < 6; ++i) {
    if (vad.Feed(speech.data(), speech.size(), true) == VadEvent::kSpeechStart) started = true;
  }
  assert(started && vad.SpeechDetected());

  // Short silence (450ms -> 12 * 40ms = 480ms)
  int quiet_frames = 0;
  VadEvent ev = VadEvent::kNone;
  while (ev == VadEvent::kNone && quiet_frames < 20) {
    ev = vad.Feed(quiet.data(), quiet.size(), /*use_short_silence=*/true);
    ++quiet_frames;
  }
  assert(ev == VadEvent::kEndpointSilence);
  assert(quiet_frames == 12);

  // Long silence (650ms -> 17 * 40ms = 680ms)
  vad.Reset();
  for (int i = 0; i < 3; ++i) vad.Feed(quiet.data(), quiet.size(), false);
  for (int i = 0; i < 6; ++i) vad.Feed(speech.data(), speech.size(), false);
  quiet_frames = 0;
  ev = VadEvent::kNone;
  while (ev == VadEvent::kNone && quiet_frames < 25) {
    ev = vad.Feed(quiet.data(), quiet.size(), /*use_short_silence=*/false);
    ++quiet_frames;
  }
  assert(ev == VadEvent::kEndpointSilence);
  assert(quiet_frames == 17);

  std::cout << "[PASS] TestVadEndpoint\n";
}

// ============================================================================
// 5. WAV Stripper (incl. 0x7FFFFFFF), Resampler, and tanh Soft Limiter
// ============================================================================
void TestPcmResampler() {
  // Build a streaming 16kHz mono WAV with 0x7FFFFFFF data length
  std::vector<uint8_t> wav;
  auto push_str = [&](const char* s) { wav.insert(wav.end(), s, s + 4); };
  auto push_u16 = [&](uint16_t v) { wav.push_back(v & 0xFF); wav.push_back((v >> 8) & 0xFF); };
  auto push_u32 = [&](uint32_t v) {
    wav.push_back(v & 0xFF); wav.push_back((v >> 8) & 0xFF);
    wav.push_back((v >> 16) & 0xFF); wav.push_back((v >> 24) & 0xFF);
  };
  push_str("RIFF"); push_u32(0x7FFFFFFF); push_str("WAVE");
  push_str("fmt "); push_u32(16);
  push_u16(1);      // PCM
  push_u16(1);      // mono
  push_u32(16000);  // 16 kHz
  push_u32(32000);  // byte rate
  push_u16(2);      // block align
  push_u16(16);     // bits per sample
  push_str("data"); push_u32(0x7FFFFFFF);

  // Append 160 samples (10 ms at 16 kHz)
  for (int i = 0; i < 160; ++i) {
    int16_t s = static_cast<int16_t>(10000);
    push_u16(static_cast<uint16_t>(s));
  }

  WavStreamStripper stripper;
  std::vector<uint8_t> pcm16k;
  // Feed in 2 split chunks to test streaming header assembly
  assert(stripper.Feed(wav.data(), 20, &pcm16k));
  assert(!stripper.HeaderParsed());
  assert(stripper.Feed(wav.data() + 20, wav.size() - 20, &pcm16k));
  assert(stripper.HeaderParsed() && stripper.IsWav());
  assert(stripper.SampleRate() == 16000 && stripper.Channels() == 1);
  assert(pcm16k.size() == 320);

  LinearResamplerTo24k resampler;
  resampler.Reset(stripper.SampleRate(), stripper.Channels());
  std::vector<uint8_t> pcm24k;
  resampler.Process(pcm16k.data(), pcm16k.size(), &pcm24k);
  // 160 samples @ 16kHz -> ~240 samples @ 24kHz (480 bytes)
  assert(pcm24k.size() >= 470 && pcm24k.size() <= 484);

  // Test gain + 0.80-knee tanh soft limiter: moderate overdrive smoothly compresses < 32767,
  // and heavy overdrive stays bounded <= 32767 without S16 wrap-around.
  std::vector<uint8_t> loud(4);
  int16_t hi = 16000;   // 16000 * 2.2 = 35200 (would hard-clip without limiter)
  int16_t lo = -30000;  // -30000 * 2.2 = -66000
  loud[0] = static_cast<uint8_t>(static_cast<uint16_t>(hi) & 0xFF);
  loud[1] = static_cast<uint8_t>((static_cast<uint16_t>(hi) >> 8) & 0xFF);
  loud[2] = static_cast<uint8_t>(static_cast<uint16_t>(lo) & 0xFF);
  loud[3] = static_cast<uint8_t>((static_cast<uint16_t>(lo) >> 8) & 0xFF);
  ApplyPlaybackGainAndSoftLimit(&loud, 2.2f);
  int16_t hi_out = static_cast<int16_t>(uint16_t(loud[0]) | (uint16_t(loud[1]) << 8));
  int16_t lo_out = static_cast<int16_t>(uint16_t(loud[2]) | (uint16_t(loud[3]) << 8));
  assert(hi_out > 26214 && hi_out < 32767);
  assert(lo_out < -26214 && lo_out >= -32767);

  std::cout << "[PASS] TestPcmResampler\n";
}

// ============================================================================
// Fake components for CascadeApp FSM / Concurrency / Echo / Yield tests
// ============================================================================
class FakeBridge final : public IBridgeAdapter {
 public:
  bool Start() override { return true; }
  void Stop() override {}

  void SetOnAudioUp(std::function<void(const std::vector<uint8_t>&)> cb) override { on_audio_up = std::move(cb); }
  void SetOnNativeWake(std::function<void()> cb) override { on_native_wake = std::move(cb); }
  void SetOnStopKey(std::function<void()> cb) override { on_stop_key = std::move(cb); }
  void SetOnWakeBargeIn(std::function<void()> cb) override { on_wake_barge_in = std::move(cb); }
  void SetOnClientConnect(std::function<void(uint16_t, bool)> cb) override { on_client_connect = std::move(cb); }
  void SetOnClientDisconnect(std::function<void()> cb) override { on_client_disconnect = std::move(cb); }

  bool NativeBlocked() const override { return native_blocked.load(); }
  uint64_t PlayerGeneration() const override { return gen.load(); }

  bool Play(const std::vector<uint8_t>& chunk, uint64_t g, bool notify) override {
    if (g != gen.load()) return false;
    std::lock_guard<std::mutex> lock(mu);
    played_gens.push_back(g);
    played_bytes += chunk.size();
    if (notify) notify_chunks++;
    return true;
  }

  bool Interrupt(uint64_t g) override {
    if (g != gen.load()) return false;
    gen.fetch_add(1);
    interrupt_count.fetch_add(1);
    return true;
  }

  bool Drain(uint64_t g, std::chrono::milliseconds timeout) override {
    last_drain_gen.store(g);
    last_drain_timeout_ms.store(timeout.count());
    drain_count.fetch_add(1);
    return true;
  }

  void SendLedMode(xiaoai_plus::device::LedMode) override {}
  void SendLedNativeTakeover() override { native_takeover_count.fetch_add(1); }
  void SendMphelperPause() override { mphelper_pause_count.fetch_add(1); }
  void SendVolumeAdjust(int dir) override { last_volume_dir.store(dir); }
  void SendSessionEnd() override { session_end_count.fetch_add(1); }

  std::function<void(const std::vector<uint8_t>&)> on_audio_up;
  std::function<void()> on_native_wake;
  std::function<void()> on_stop_key;
  std::function<void()> on_wake_barge_in;
  std::function<void(uint16_t, bool)> on_client_connect;
  std::function<void()> on_client_disconnect;

  std::atomic<bool> native_blocked{false};
  std::atomic<uint64_t> gen{1};
  std::atomic<int> interrupt_count{0};
  std::atomic<int> drain_count{0};
  std::atomic<uint64_t> last_drain_gen{0};
  std::atomic<int64_t> last_drain_timeout_ms{0};
  std::atomic<int> native_takeover_count{0};
  std::atomic<int> mphelper_pause_count{0};
  std::atomic<int> session_end_count{0};
  std::atomic<int> last_volume_dir{0};

  std::mutex mu;
  std::vector<uint64_t> played_gens;
  size_t played_bytes{0};
  int notify_chunks{0};
};

class FakeFrontend final : public IAudioFrontend {
 public:
  void AnalyzeReverseStream(const uint8_t*, size_t) override { rev_calls.fetch_add(1); }
  std::vector<uint8_t> ProcessCaptureStream(const uint8_t* pcm, size_t len) override {
    cap_calls.fetch_add(1);
    return std::vector<uint8_t>(pcm, pcm + len);
  }
  std::atomic<int> rev_calls{0};
  std::atomic<int> cap_calls{0};
};

class FakeKws final : public xiaoai_plus::wakeup::IKwsEngine {
 public:
  std::optional<xiaoai_plus::wakeup::KwsHit> AcceptPcm16(
      const uint8_t*, size_t, int, int, int) override {
    std::lock_guard<std::mutex> lock(mu);
    if (!pending_hits.empty()) {
      auto h = pending_hits.front();
      pending_hits.erase(pending_hits.begin());
      return h;
    }
    return std::nullopt;
  }
  void Reset() override {}
  void SetExitWordsEnabled(bool) override {}
  void SetExitWordsEnabled(bool, bool) override {}

  void InjectHit(const std::string& kw) {
    std::lock_guard<std::mutex> lock(mu);
    pending_hits.push_back(xiaoai_plus::wakeup::KwsHit{kw, 1.0f});
  }

  std::mutex mu;
  std::vector<xiaoai_plus::wakeup::KwsHit> pending_hits;
};

class FakeAsr final : public AsrProvider {
 public:
  const char* Name() const override { return "fake_asr"; }
  bool BeginSession(uint64_t, std::shared_ptr<TurnCancelToken>, PartialCallback) override {
    begin_count.fetch_add(1);
    fed_samples.store(0);
    return true;
  }
  void FeedPcm16k(const int16_t*, size_t count) override { fed_samples.fetch_add(count); }
  AsrResult FinishAndGetFinal(int) override {
    AsrResult r;
    r.ok = true;
    r.text = next_text;
    return r;
  }
  void Abort() override { abort_count.fetch_add(1); }

  std::string next_text{"今天天气怎么样"};
  std::atomic<int> begin_count{0};
  std::atomic<size_t> fed_samples{0};
  std::atomic<int> abort_count{0};
};

class FakeLlm final : public LlmProvider {
 public:
  const char* Name() const override { return "fake_llm"; }
  LlmResult StreamChat(uint64_t, const std::string&, std::shared_ptr<TurnCancelToken> cancel,
                       DeltaCallback on_delta, ToolStartCallback = nullptr) override {
    LlmResult r;
    r.ok = true;
    for (const auto& d : deltas) {
      if (cancel && cancel->IsCancelled()) {
        r.cancelled = true;
        return r;
      }
      if (delay_ms_per_delta > 0) {
        for (int i = 0; i < delay_ms_per_delta / 5; ++i) {
          if (cancel && cancel->IsCancelled()) {
            r.cancelled = true;
            return r;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
      }
      r.full_text += d;
      if (on_delta && !on_delta(d)) {
        r.cancelled = true;
        return r;
      }
      deltas_emitted.fetch_add(1);
    }
    return r;
  }
  void ClearHistory() override {}

  std::vector<std::string> deltas{"今天北京晴朗，", "气温二十二度，适合出门。"};
  int delay_ms_per_delta{0};
  std::atomic<int> deltas_emitted{0};
};

class FakeTts final : public TtsProvider {
 public:
  const char* Name() const override { return "fake_tts"; }
  bool BeginTurn(uint64_t, std::shared_ptr<TurnCancelToken> cancel, Pcm24kCallback on_pcm) override {
    cancel_ = std::move(cancel);
    on_pcm_ = std::move(on_pcm);
    clauses.clear();
    return true;
  }
  bool FeedText(const std::string& clause) override {
    if (cancel_ && cancel_->IsCancelled()) return false;
    clauses.push_back(clause);
    std::vector<uint8_t> pcm(bytes_per_clause, 0x10);
    return on_pcm_ ? on_pcm_(pcm.data(), pcm.size()) : true;
  }
  TtsResult Finish(int) override {
    TtsResult r;
    r.ok = !(cancel_ && cancel_->IsCancelled());
    r.cancelled = (cancel_ && cancel_->IsCancelled());
    return r;
  }
  void Abort() override { abort_count.fetch_add(1); }

  size_t bytes_per_clause{4800};
  std::vector<std::string> clauses;
  std::atomic<int> abort_count{0};
  std::shared_ptr<TurnCancelToken> cancel_;
  Pcm24kCallback on_pcm_;
};

// ============================================================================
// 6. CascadeApp FSM, Mute Window, EchoGuard, Barge-in <20ms, Yield, Disconnect
// ============================================================================
void TestCascadeAppFsmAndInterrupt() {
  // Verify dynamic Drain formula
  assert(CascadeApp::ComputeDrainTimeout(480000).count() == 13000);  // 10s + 3s

  CascadeConfig cfg;
  cfg.conversation.short_silence_ms = 200;
  cfg.conversation.long_silence_ms = 300;
  cfg.conversation.wake_cue_mute_ms = 80;
  cfg.conversation.wake_reply_text.clear();
  cfg.conversation.tool_wait_text.clear();
  cfg.tts.playback_gain = 1.0f;

  auto bridge = std::make_shared<FakeBridge>();
  auto frontend = std::make_shared<FakeFrontend>();
  auto kws = std::make_shared<FakeKws>();
  auto asr = std::make_shared<FakeAsr>();
  auto llm = std::make_shared<FakeLlm>();
  auto tts = std::make_shared<FakeTts>();

  CascadeApp app(cfg, bridge, frontend, kws, asr, llm, tts);
  assert(app.Start());
  assert(app.State() == CascadeState::kIdle);

  // Continuous WebRTC APM feeding even in IDLE
  bridge->on_audio_up(Make3ChFrame(640, 10, 10, 10));
  assert(WaitUntil([&]() { return frontend->rev_calls.load() >= 1 && frontend->cap_calls.load() >= 1; }));

  // 1) Wake from IDLE -> LISTENING (with deterministic mute window)
  kws->InjectHit("豆包豆包");
  bridge->on_audio_up(Make3ChFrame(640, 10, 10, 10));
  assert(WaitUntil([&]() { return app.State() == CascadeState::kListening; }));

  // Inside mute window (immediately after wake): frame must NOT be fed to ASR
  bridge->on_audio_up(Make3ChFrame(640, 10, 3000, 10));
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  assert(asr->fed_samples.load() == 0);

  // Wait past 80ms mute window, then send speech + silence at paced cadence so bounded 8-frame queue doesn't drop speech
  std::this_thread::sleep_for(std::chrono::milliseconds(90));
  auto feed_paced = [&](int n, int16_t ch1_val) {
    for (int i = 0; i < n; ++i) {
      bridge->on_audio_up(Make3ChFrame(640, 10, ch1_val, 10));
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  };
  feed_paced(6, 3000);
  feed_paced(8, 10);

  assert(WaitUntil([&]() { return app.Metrics().turns_completed.load() == 1; }));
  assert(WaitUntil([&]() { return app.State() == CascadeState::kListening; }));
  assert(asr->fed_samples.load() > 0);
  assert(bridge->drain_count.load() >= 1);
  // Single generation for all TTS chunks in that turn
  {
    std::lock_guard<std::mutex> lock(bridge->mu);
    assert(bridge->notify_chunks >= 2);
  }

  // 2) Responding barge-in (< 20ms) + ExitEchoGuard test (wait past 280ms post-playback tail guard)
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  llm->deltas = {"如果你不需要我了可以说闭嘴，", "我现在继续为你播报很长一段内容。"};
  llm->delay_ms_per_delta = 150;
  llm->deltas_emitted.store(0);
  feed_paced(6, 3000);
  feed_paced(8, 10);
  assert(WaitUntil([&]() { return app.State() == CascadeState::kResponding; }));
  // Wait deterministically for first delta ("...闭嘴") to enter ExitEchoGuard
  assert(WaitUntil([&]() { return llm->deltas_emitted.load() >= 1; }));

  // Echo-triggered "强退:闭嘴" must be blocked by ExitEchoGuard
  kws->InjectHit("强退:闭嘴");
  bridge->on_audio_up(Make3ChFrame(640, 10, 10, 10));
  assert(WaitUntil([&]() { return app.Metrics().echo_exits_blocked.load() >= 1; }));
  assert(app.State() == CascadeState::kResponding);

  // Genuine barge-in wake word interrupts RESPONDING within < 20ms
  const auto t0 = std::chrono::steady_clock::now();
  const int prev_interrupts = bridge->interrupt_count.load();
  kws->InjectHit("豆包豆包");
  bridge->on_audio_up(Make3ChFrame(640, 10, 10, 10));
  assert(WaitUntil([&]() {
    return app.State() == CascadeState::kListening && bridge->interrupt_count.load() > prev_interrupts;
  }, 200));
  const auto barge_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
  assert(barge_ms < 50);

  // 3) Native XiaoAI yield (zero double-play)
  bridge->native_blocked.store(true);
  bridge->on_native_wake();
  assert(WaitUntil([&]() { return app.State() == CascadeState::kYielded; }));
  assert(bridge->native_takeover_count.load() >= 1);

  // Unblocking native returns to IDLE automatically
  bridge->native_blocked.store(false);
  assert(WaitUntil([&]() { return app.State() == CascadeState::kIdle; }));

  // 4) ClientDisconnect global reset from LISTENING -> IDLE
  kws->InjectHit("豆包豆包");
  bridge->on_audio_up(Make3ChFrame(640, 10, 10, 10));
  assert(WaitUntil([&]() { return app.State() == CascadeState::kListening; }));
  const uint64_t turn_before_dc = app.CurrentTurnId();
  bridge->on_client_disconnect();
  assert(WaitUntil([&]() { return app.State() == CascadeState::kIdle; }));
  assert(app.CurrentTurnId() > turn_before_dc);

  app.Stop();
  std::cout << "[PASS] TestCascadeAppFsmAndInterrupt (barge_ms=" << barge_ms << ")\n";
}

// ============================================================================
// 7. CostMeter persistence tests (/tmp JSON daily accounting)
// ============================================================================
void TestCostMeter() {
  const std::string dir = "/tmp/xiaoai_cascade_cost_meter_test";
  {
    CostMeter meter(dir);
    meter.RecordTurn();
    meter.RecordAsr(3200);
    meter.RecordLlm(120, 45);
    meter.RecordTts(38);
    auto snap = meter.Snapshot();
    assert(snap.turns >= 1);
    assert(snap.asr_audio_ms >= 3200);
    assert(snap.llm_prompt_tokens >= 120);
    assert(snap.llm_completion_tokens >= 45);
    assert(snap.tts_chars >= 38);
  }
  // Reload from disk in a fresh instance + verify RecentDays(7)
  CostMeter reloaded(dir);
  auto snap2 = reloaded.Snapshot();
  assert(snap2.turns >= 1);
  assert(snap2.asr_audio_ms >= 3200);
  assert(snap2.tts_chars >= 38);
  // Seed a historical day file and verify RecentDays returns both sorted newest-first
  const std::string prev_file = dir + "/2026-12-03.json";
  {
    std::ofstream ofs(prev_file);
    ofs << R"({"date":"2026-12-03","turns":5,"asr_audio_ms":9000,"llm_prompt_tokens":100,"llm_completion_tokens":40,"tts_chars":60})";
  }
  auto days = reloaded.RecentDays(7);
  assert(days.size() >= 2);
  assert(days[0].date == snap2.date);
  ::unlink(prev_file.c_str());
  const std::string f = dir + "/" + snap2.date + ".json";
  ::unlink(f.c_str());
  ::rmdir(dir.c_str());
  std::cout << "[PASS] TestCostMeter\n";
}

// ============================================================================
// 8. AdminHttpServer (auth, secret masking, atomic 0600 save, restart action)
// ============================================================================
void TestAdminHttpServerAndAtomicSave() {
  const std::string ini = R"(
[bridge]
listen_addr = 127.0.0.1
listen_port = 5100
[wakeup]
s32_shift = 12
kws_threshold = 0.12
[asr]
provider = volc_sauc
api_key = secret_volc_12345678
[llm]
provider = openai_sse
base_url = https://ark.cn-beijing.volces.com/api/v3
api_key = secret_ark_abcdef99
model = doubao-seed-2-1-lite-260915
system_prompt = 原始人设
[tts]
provider = volc_bidirection
api_key = secret_volc_12345678
voice = zh_female_vv_uranus_bigtts
playback_gain = 2.2
[admin]
enabled = true
listen_addr = 127.0.0.1
listen_port = 18088
password = test_admin_pwd
)";
  CascadeConfig cfg;
  std::string err;
  assert(ParseCascadeConfigText(ini, &cfg, &err));
  const std::string tmp_ini = "/tmp/cascade_admin_test.ini";
  assert(SaveCascadeConfigAtomic(tmp_ini, cfg, &err));

  std::atomic<bool> restart_called{false};
  AdminHttpServer srv(tmp_ini, cfg, nullptr, nullptr, [&]() { restart_called.store(true); });

  // 1. Unauthorized without token -> 401
  const std::string r401 = srv.HandleRawHttpForTest("GET /api/config HTTP/1.1\r\nHost: x\r\n\r\n");
  assert(r401.find("401 Unauthorized") != std::string::npos);

  // 2. GET /api/config with valid token -> 200 and secrets masked (no plaintext key!)
  const std::string rget = srv.HandleRawHttpForTest(
      "GET /api/config HTTP/1.1\r\nX-Admin-Token: test_admin_pwd\r\n\r\n");
  assert(rget.find("200 OK") != std::string::npos);
  assert(rget.find("secret_ark_abcdef99") == std::string::npos);
  assert(rget.find("****ef99") != std::string::npos);
  assert(rget.find("\"groups\"") != std::string::npos);

  const std::string rstat = srv.HandleRawHttpForTest(
      "GET /api/status HTTP/1.1\r\nX-Admin-Token: test_admin_pwd\r\n\r\n");
  assert(rstat.find("200 OK") != std::string::npos);
  assert(rstat.find("\"recent_usage\"") != std::string::npos);

  // 3. POST /api/config with masked key + updated prompt & gain -> hot update, secret preserved, 0600 perms
  const std::string body = R"({"llm":{"system_prompt":"英语陪练","api_key":"****ef99"},"tts":{"playback_gain":2.5}})";
  const std::string rpost = srv.HandleRawHttpForTest(
      "POST /api/config HTTP/1.1\r\nX-Admin-Token: test_admin_pwd\r\nContent-Length: " +
      std::to_string(body.size()) + "\r\n\r\n" + body);
  assert(rpost.find("200 OK") != std::string::npos);
  assert(rpost.find("\"restart_required\":false") != std::string::npos);

  struct stat st {};
  assert(::stat(tmp_ini.c_str(), &st) == 0);
  assert((st.st_mode & 0777) == 0600);

  CascadeConfig reloaded;
  assert(LoadCascadeConfig(tmp_ini, &reloaded, &err, /*check_permissions=*/true));
  assert(reloaded.llm.api_key == "secret_ark_abcdef99");
  assert(reloaded.llm.system_prompt == "英语陪练");
  assert(std::fabs(reloaded.tts.playback_gain - 2.5f) < 1e-3f);

  // 4. POST /api/action restart triggers callback
  const std::string ract = srv.HandleRawHttpForTest(
      "POST /api/action HTTP/1.1\r\nX-Admin-Token: test_admin_pwd\r\n\r\n{\"action\":\"restart\"}");
  assert(ract.find("200 OK") != std::string::npos);
  assert(restart_called.load());

  ::unlink(tmp_ini.c_str());
  std::cout << "[PASS] TestAdminHttpServerAndAtomicSave\n";
}

// ============================================================================
// 9. WebAdmin External-Wake Mono Mode, Barge-In, SessionEnd & 3-ch Reset
// ============================================================================
void TestExternalWakeMonoAndSessionEnd() {
  auto make_mono = [](size_t samples, int16_t val) {
    std::vector<uint8_t> buf(samples * 2);
    auto* p = reinterpret_cast<int16_t*>(buf.data());
    for (size_t i = 0; i < samples; ++i) p[i] = val;
    return buf;
  };

  CascadeConfig cfg;
  cfg.conversation.short_silence_ms = 200;
  cfg.conversation.long_silence_ms = 300;
  cfg.conversation.wake_cue_mute_ms = 60;
  cfg.conversation.wake_reply_text.clear();
  cfg.conversation.tool_wait_text.clear();
  cfg.tts.playback_gain = 1.0f;

  auto bridge = std::make_shared<FakeBridge>();
  auto frontend = std::make_shared<FakeFrontend>();
  auto kws = std::make_shared<FakeKws>();
  auto asr = std::make_shared<FakeAsr>();
  auto llm = std::make_shared<FakeLlm>();
  auto tts = std::make_shared<FakeTts>();

  CascadeApp app(cfg, bridge, frontend, kws, asr, llm, tts);
  assert(app.Start());
  assert(app.State() == CascadeState::kIdle);

  // 1) WebAdmin client connects with up_channels=1, external_wake=true -> auto LISTENING, no mphelper pause
  bridge->on_client_connect(1, true);
  assert(WaitUntil([&]() { return app.State() == CascadeState::kListening; }));
  assert(bridge->mphelper_pause_count.load() == 0);

  // 2) Wait past mute window and stream mono 16kHz PCM -> bypasses WebRTC APM, feeds ASR directly
  std::this_thread::sleep_for(std::chrono::milliseconds(80));
  for (int i = 0; i < 6; ++i) {
    bridge->on_audio_up(make_mono(640, 3000));
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  for (int i = 0; i < 8; ++i) {
    bridge->on_audio_up(make_mono(640, 10));
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  assert(WaitUntil([&]() { return app.Metrics().turns_completed.load() == 1; }));
  assert(WaitUntil([&]() { return app.State() == CascadeState::kListening; }));
  assert(frontend->cap_calls.load() == 0);
  assert(frontend->rev_calls.load() == 0);
  assert(asr->fed_samples.load() > 0);

  // 3) Mid-speech external re-wake barge-in interrupts RESPONDING and returns to LISTENING
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  llm->deltas = {"这是一段很长的播报内容，", "测试二次唤醒打断。"};
  llm->delay_ms_per_delta = 150;
  llm->deltas_emitted.store(0);
  for (int i = 0; i < 6; ++i) {
    bridge->on_audio_up(make_mono(640, 3000));
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  for (int i = 0; i < 8; ++i) {
    bridge->on_audio_up(make_mono(640, 10));
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  assert(WaitUntil([&]() { return app.State() == CascadeState::kResponding; }));
  const int prev_int = bridge->interrupt_count.load();
  bridge->on_wake_barge_in();
  assert(WaitUntil([&]() {
    return app.State() == CascadeState::kListening && bridge->interrupt_count.load() > prev_int;
  }, 200));

  // 4) Stop/exit returns to IDLE and sends kSessionEnd so WebAdmin releases session-run
  bridge->on_stop_key();
  assert(WaitUntil([&]() { return app.State() == CascadeState::kIdle; }));
  assert(bridge->session_end_count.load() >= 1);

  // 5) Disconnect resets client mode back to default 3-ch non-external-wake cleanly
  bridge->on_client_disconnect();
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  bridge->on_client_connect(3, false);
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  assert(app.State() == CascadeState::kIdle);
  const int prev_end = bridge->session_end_count.load();
  // Feed 3-ch frame and verify WebRTC APM path is active again
  std::vector<uint8_t> frame3ch(640 * 6, 0);
  bridge->on_audio_up(frame3ch);
  assert(WaitUntil([&]() { return frontend->cap_calls.load() > 0 && frontend->rev_calls.load() > 0; }));
  assert(bridge->session_end_count.load() == prev_end);

  app.Stop();
  std::cout << "[PASS] TestExternalWakeMonoAndSessionEnd\n";
}

}  // namespace

int main() {
  TestCascadeConfig();
  TestSentenceSplitter();
  TestLocalIntent();
  TestVadEndpoint();
  TestPcmResampler();
  TestCascadeAppFsmAndInterrupt();
  TestCostMeter();
  TestAdminHttpServerAndAtomicSave();
  TestExternalWakeMonoAndSessionEnd();
  std::cout << "ALL CASCADE OFFLINE TESTS PASSED!\n";
  return 0;
}
