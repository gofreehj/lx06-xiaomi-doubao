#include "cascade/cascade_app.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstring>

#include "audio/kws_preprocess.hpp"
#include "audio/session_cue.hpp"
#include "cascade/local_intent.hpp"
#include "cascade/pcm_resampler.hpp"
#include "cascade/sentence_splitter.hpp"

namespace xiaoai_plus::cascade {
namespace {

int64_t NowSteadyMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

bool EndsWithPunctuation(const std::string& text) {
  if (text.empty()) return false;
  const char last = text.back();
  if (last == '.' || last == '!' || last == '?' || last == ',' || last == ';') return true;
  if (text.size() >= 3) {
    const std::string tail = text.substr(text.size() - 3);
    if (tail == "。" || tail == "！" || tail == "？" || tail == "，" || tail == "；") {
      return true;
    }
  }
  return false;
}

}  // namespace

CascadeApp::CascadeApp(CascadeConfig cfg,
                       std::shared_ptr<IBridgeAdapter> bridge,
                       std::shared_ptr<IAudioFrontend> frontend,
                       std::shared_ptr<wakeup::IKwsEngine> kws,
                       std::shared_ptr<AsrProvider> asr,
                       std::shared_ptr<LlmProvider> llm,
                       std::shared_ptr<TtsProvider> tts,
                       std::shared_ptr<CostMeter> cost_meter)
    : cfg_(std::move(cfg)),
      bridge_(std::move(bridge)),
      frontend_(std::move(frontend)),
      kws_(std::move(kws)),
      asr_(std::move(asr)),
      llm_(std::move(llm)),
      tts_(std::move(tts)),
      meter_(std::move(cost_meter)),
      vad_(VadConfig{16000,
                     cfg_.conversation.short_silence_ms,
                     cfg_.conversation.long_silence_ms,
                     cfg_.conversation.max_utterance_seconds * 1000}),
      hot_playback_gain_(cfg_.tts.playback_gain),
      hot_idle_seconds_(cfg_.conversation.idle_seconds) {}

CascadeApp::~CascadeApp() {
  Stop();
}

std::vector<TurnTrace> CascadeApp::RecentTraces() const {
  std::lock_guard<std::mutex> lock(trace_cb_mu_);
  return std::vector<TurnTrace>(recent_traces_.begin(), recent_traces_.end());
}

void CascadeApp::ClearHistory() {
  if (llm_) llm_->ClearHistory();
}

void CascadeApp::ApplyHotConfig(float playback_gain, int idle_seconds,
                                const std::string& system_prompt) {
  if (playback_gain >= 0.2f && playback_gain <= 5.0f) {
    hot_playback_gain_.store(playback_gain, std::memory_order_release);
  }
  if (idle_seconds >= 3 && idle_seconds <= 300) {
    hot_idle_seconds_.store(idle_seconds, std::memory_order_release);
  }
  if (llm_ && !system_prompt.empty()) {
    llm_->UpdateSystemPrompt(system_prompt);
  }
}

std::chrono::milliseconds CascadeApp::ComputeDrainTimeout(size_t pushed_pcm_bytes) {
  // 24 kHz mono S16_LE = 48,000 bytes/sec
  const uint64_t play_ms = (static_cast<uint64_t>(pushed_pcm_bytes) * 1000ULL) / 48000ULL;
  return std::chrono::milliseconds(play_ms + 3000ULL);
}

bool CascadeApp::Start() {
  if (running_.exchange(true)) return true;

  bridge_->SetOnAudioUp([this](const std::vector<uint8_t>& frame) {
    OnAudioUpFromBridge(frame);
  });
  bridge_->SetOnNativeWake([this]() {
    PostEvent(FsmEvent{EventType::kNativeWake, 0, "native_wake"});
  });
  bridge_->SetOnStopKey([this]() {
    PostEvent(FsmEvent{EventType::kStopKey, 0, "stop_key"});
  });
  bridge_->SetOnWakeBargeIn([this]() {
    PostEvent(FsmEvent{EventType::kKwsWake, 0, "external_wake_barge_in"});
  });
  bridge_->SetOnClientConnect([this](uint16_t up_channels, bool external_wake) {
    client_up_channels_.store(up_channels == 1 ? 1 : 3, std::memory_order_release);
    client_external_wake_.store(external_wake, std::memory_order_release);
    spdlog::info("CascadeApp: bridge client connected (up_channels={}, external_wake={})",
                 up_channels, external_wake);
    if (external_wake) {
      PostEvent(FsmEvent{EventType::kKwsWake, 0, "external_wake"});
    }
  });
  bridge_->SetOnClientDisconnect([this]() {
    client_up_channels_.store(3, std::memory_order_release);
    client_external_wake_.store(false, std::memory_order_release);
    {
      std::lock_guard<std::mutex> alk(audio_mu_);
      audio_queue_.clear();
    }
    PostEvent(FsmEvent{EventType::kClientDisconnect, 0, "client_disconnect"});
  });

  if (!bridge_->Start()) {
    running_.store(false);
    return false;
  }

  fsm_thread_ = std::thread(&CascadeApp::FsmActorLoop, this);
  pipeline_thread_ = std::thread(&CascadeApp::TurnPipelineLoop, this);
  audio_thread_ = std::thread(&CascadeApp::AudioFrontLoop, this);
  return true;
}

void CascadeApp::Stop() {
  if (!running_.exchange(false)) return;

  {
    std::lock_guard<std::mutex> lock(fsm_mu_);
    CancelActiveTurnLocked();
  }
  if (bridge_) bridge_->Stop();

  audio_cv_.notify_all();
  fsm_cv_.notify_all();
  pipe_cv_.notify_all();

  if (audio_thread_.joinable()) audio_thread_.join();
  if (pipeline_thread_.joinable()) pipeline_thread_.join();
  if (fsm_thread_.joinable()) fsm_thread_.join();
}

void CascadeApp::PostEvent(FsmEvent ev) {
  {
    std::lock_guard<std::mutex> lock(fsm_mu_);
    fsm_events_.push_back(std::move(ev));
  }
  fsm_cv_.notify_one();
}

void CascadeApp::OnAudioUpFromBridge(const std::vector<uint8_t>& frame3ch) {
  if (!running_.load(std::memory_order_acquire)) return;
  metrics_.audio_frames_in.fetch_add(1, std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> lock(audio_mu_);
    if (audio_queue_.size() >= kMaxAudioQueueFrames) {
      audio_queue_.pop_front();
      metrics_.audio_frames_dropped.fetch_add(1, std::memory_order_relaxed);
    }
    audio_queue_.push_back(frame3ch);
  }
  audio_cv_.notify_one();
}

void CascadeApp::AudioFrontLoop() {
  audio::KwsAgc kws_agc;
  std::vector<uint8_t> ch0_bytes;
  std::vector<uint8_t> ch1_bytes;
  std::vector<uint8_t> ch2_bytes;
  std::atomic<bool> partial_has_punct{false};
  std::atomic<bool> asr_saw_text{false};
  std::atomic<bool> asr_definite_fired{false};

  while (running_.load(std::memory_order_acquire)) {
    std::vector<uint8_t> frame3ch;
    {
      std::unique_lock<std::mutex> lock(audio_mu_);
      audio_cv_.wait(lock, [this]() {
        return !running_.load(std::memory_order_acquire) || !audio_queue_.empty();
      });
      if (!running_.load(std::memory_order_acquire)) break;
      frame3ch = std::move(audio_queue_.front());
      audio_queue_.pop_front();
    }

    const uint16_t up_ch = client_up_channels_.load(std::memory_order_acquire);
    const bool ext_wake = client_external_wake_.load(std::memory_order_acquire);
    std::vector<uint8_t> clean_pcm;
    size_t n_samples = 0;

    if (up_ch == 1) {
      // WebAdmin mono mode: input is already 16kHz mono S16_LE post-AEC/DNN stream from processed-mic-read.
      if (frame3ch.size() < 2 || (frame3ch.size() % 2) != 0) continue;
      n_samples = frame3ch.size() / 2;
      clean_pcm = std::move(frame3ch);
    } else {
      // Standard 3-ch mode: interleaved 3-ch 16kHz S16_LE (6 bytes per sample frame)
      if (frame3ch.size() < 6 || (frame3ch.size() % 6) != 0) continue;
      n_samples = frame3ch.size() / 6;
      const size_t mono_bytes = n_samples * 2;

      ch0_bytes.resize(mono_bytes);
      ch1_bytes.resize(mono_bytes);
      ch2_bytes.resize(mono_bytes);

      const auto* in = reinterpret_cast<const int16_t*>(frame3ch.data());
      auto* c0 = reinterpret_cast<int16_t*>(ch0_bytes.data());
      auto* c1 = reinterpret_cast<int16_t*>(ch1_bytes.data());
      auto* c2 = reinterpret_cast<int16_t*>(ch2_bytes.data());
      for (size_t i = 0; i < n_samples; ++i) {
        c0[i] = in[3 * i + 0];  // KWS beam
        c1[i] = in[3 * i + 1];  // Capture beam
        c2[i] = in[3 * i + 2];  // ch7 playback reference
      }

      // 1. Continuously feed WebRTC APM across ALL states so adaptive AEC stays hot.
      clean_pcm = ch1_bytes;
      if (frontend_) {
        frontend_->AnalyzeReverseStream(ch2_bytes.data(), ch2_bytes.size());
        auto processed = frontend_->ProcessCaptureStream(ch1_bytes.data(), ch1_bytes.size());
        if (!processed.empty()) clean_pcm = std::move(processed);
      }
    }

    const CascadeState cur_state = state_.load(std::memory_order_acquire);

    // 2. KWS detection (disabled while YIELDED to native XiaoAI).
    // In external-wake mono mode, wake is owned by WebAdmin; only allow strong exit words during active turns.
    if (kws_ && cur_state != CascadeState::kYielded) {
      if (up_ch == 1 && ext_wake) {
        if (cur_state == CascadeState::kResponding) {
          if (auto hit = kws_->AcceptPcm16(clean_pcm.data(), clean_pcm.size(), 16000, 1, 16)) {
            const bool is_exit = !wakeup::StrongExitWord(hit->keyword).empty();
            if (is_exit) {
              if (echo_guard_.Contains(hit->keyword)) {
                metrics_.echo_exits_blocked.fetch_add(1, std::memory_order_relaxed);
                spdlog::info("CascadeApp: blocked echo-triggered exit keyword '{}'", hit->keyword);
              } else {
                PostEvent(FsmEvent{EventType::kKwsExit, turn_id_.load(std::memory_order_acquire), hit->keyword});
              }
            }
          }
        }
      } else if (up_ch == 3) {
        auto* c0 = reinterpret_cast<int16_t*>(ch0_bytes.data());
        kws_agc.Process(c0, n_samples);
        if (auto hit = kws_->AcceptPcm16(ch0_bytes.data(), ch0_bytes.size(), 16000, 1, 16)) {
          const bool is_exit = !wakeup::StrongExitWord(hit->keyword).empty();
          if (is_exit) {
            if (cur_state == CascadeState::kResponding && echo_guard_.Contains(hit->keyword)) {
              metrics_.echo_exits_blocked.fetch_add(1, std::memory_order_relaxed);
              spdlog::info("CascadeApp: blocked echo-triggered exit keyword '{}'", hit->keyword);
            } else if (cur_state == CascadeState::kListening || cur_state == CascadeState::kResponding) {
              PostEvent(FsmEvent{EventType::kKwsExit, turn_id_.load(std::memory_order_acquire), hit->keyword});
            }
          } else {
            // Wake word hit (e.g. "豆包豆包")
            PostEvent(FsmEvent{EventType::kKwsWake, turn_id_.load(std::memory_order_acquire), hit->keyword});
          }
        }
      }
    }

    // 3. Listening state: enforce deterministic post-wake mute window, then feed VAD + streaming ASR.
    if (cur_state == CascadeState::kListening) {
      const int64_t now_ms = NowSteadyMs();
      if (now_ms < listen_mute_until_ms_.load(std::memory_order_acquire)) {
        continue;
      }

      const uint64_t cur_turn = turn_id_.load(std::memory_order_acquire);
      std::shared_ptr<TurnCancelToken> turn_cancel;
      {
        std::lock_guard<std::mutex> lock(fsm_mu_);
        if (state_.load(std::memory_order_acquire) != CascadeState::kListening ||
            turn_id_.load(std::memory_order_acquire) != cur_turn) {
          continue;
        }
        turn_cancel = active_cancel_;
      }

      std::lock_guard<std::mutex> feed_lock(asr_feed_mu_);
      if (active_asr_turn_id_.load(std::memory_order_acquire) != cur_turn) {
        vad_.Reset();
        partial_has_punct.store(false, std::memory_order_relaxed);
        asr_saw_text.store(false, std::memory_order_relaxed);
        asr_definite_fired.store(false, std::memory_order_relaxed);
        bool started = false;
        if (asr_) {
          started = asr_->BeginSession(
              cur_turn, turn_cancel,
              [this, cur_turn, &partial_has_punct, &asr_saw_text, &asr_definite_fired](
                  const std::string& partial, bool definite) {
                if (!partial.empty()) {
                  asr_saw_text.store(true, std::memory_order_relaxed);
                  partial_has_punct.store(EndsWithPunctuation(partial), std::memory_order_relaxed);
                  if (definite && !asr_definite_fired.exchange(true)) {
                    PostEvent(FsmEvent{EventType::kVadEndpoint, cur_turn, "asr_definite"});
                  }
                }
              });
        }
        asr_session_ready_.store(started, std::memory_order_release);
        active_asr_turn_id_.store(cur_turn, std::memory_order_release);
      }

      const auto* clean_s16 = reinterpret_cast<const int16_t*>(clean_pcm.data());
      const size_t clean_samples = clean_pcm.size() / 2;
      if (asr_ && asr_session_ready_.load(std::memory_order_acquire)) {
        asr_->FeedPcm16k(clean_s16, clean_samples);
      }

      const bool use_short = (vad_.SpeechDurationMs() < 1500) || partial_has_punct.load(std::memory_order_relaxed);
      const VadEvent vev = vad_.Feed(clean_s16, clean_samples, use_short);
      if (vev == VadEvent::kEndpointSilence || vev == VadEvent::kMaxDuration) {
        spdlog::info("CascadeVAD: turn={} endpoint={} speech_ms={} max_rms={:.1f} floor={:.1f}",
                     cur_turn, vev == VadEvent::kMaxDuration ? "max_duration" : "silence",
                     vad_.SpeechDurationMs(), vad_.MaxRms(), vad_.NoiseFloorRms());
        PostEvent(FsmEvent{EventType::kVadEndpoint, cur_turn,
                           vev == VadEvent::kMaxDuration ? "max_duration" : "silence"});
      } else if (!vad_.SpeechDetected() &&
                 vad_.ElapsedMs() >= hot_idle_seconds_.load(std::memory_order_acquire) * 1000) {
        if (asr_saw_text.load(std::memory_order_relaxed)) {
          spdlog::info("CascadeVAD: turn={} fallback endpoint via ASR text (max_rms={:.1f} floor={:.1f})",
                       cur_turn, vad_.MaxRms(), vad_.NoiseFloorRms());
          PostEvent(FsmEvent{EventType::kVadEndpoint, cur_turn, "asr_text_timeout"});
        } else {
          spdlog::info("CascadeVAD: turn={} idle_timeout (max_rms={:.1f} floor={:.1f})",
                       cur_turn, vad_.MaxRms(), vad_.NoiseFloorRms());
          PostEvent(FsmEvent{EventType::kIdleTimeout, cur_turn, "idle_timeout"});
        }
      }
    }
  }
}

void CascadeApp::CancelActiveTurnLocked() {
  if (active_cancel_) {
    active_cancel_->Cancel();
    active_cancel_.reset();
    metrics_.turns_cancelled.fetch_add(1, std::memory_order_relaxed);
  }
  if (bridge_) {
    const uint64_t cur_gen = bridge_->PlayerGeneration();
    bridge_->Interrupt(cur_gen);
  }
  if (asr_) asr_->Abort();
  if (tts_) tts_->Abort();
  echo_guard_.Reset();
}

void CascadeApp::EnterIdleLocked(const char* reason) {
  const CascadeState prev = state_.load(std::memory_order_acquire);
  turn_id_.fetch_add(1, std::memory_order_acq_rel);
  CancelActiveTurnLocked();
  asr_session_ready_.store(false, std::memory_order_release);
  state_.store(CascadeState::kIdle, std::memory_order_release);
  state_entered_at_ = std::chrono::steady_clock::now();
  if (kws_) kws_->SetExitWordsEnabled(false, false);
  if (bridge_) {
    bridge_->SendLedMode(device::LedMode::kOff);
    if (client_external_wake_.load(std::memory_order_acquire) &&
        prev != CascadeState::kIdle &&
        std::strcmp(reason, "client_disconnect") != 0) {
      bridge_->SendSessionEnd();
    }
  }
  spdlog::info("CascadeFSM: {} -> IDLE ({})", CascadeStateName(prev), reason);
}

void CascadeApp::EnterListeningLocked(bool play_wake_cue, const char* reason) {
  const CascadeState prev = state_.load(std::memory_order_acquire);
  const uint64_t new_turn = turn_id_.fetch_add(1, std::memory_order_acq_rel) + 1;
  uint64_t cur_wake = wake_id_.load(std::memory_order_acquire);
  if (prev == CascadeState::kIdle || prev == CascadeState::kYielded || play_wake_cue || cur_wake == 0) {
    cur_wake = wake_id_.fetch_add(1, std::memory_order_acq_rel) + 1;
    turn_in_wake_.store(0, std::memory_order_release);
  }
  CancelActiveTurnLocked();
  active_cancel_ = std::make_shared<TurnCancelToken>();
  asr_session_ready_.store(false, std::memory_order_release);
  state_.store(CascadeState::kListening, std::memory_order_release);
  state_entered_at_ = std::chrono::steady_clock::now();

  if (kws_) kws_->SetExitWordsEnabled(true, false);
  if (bridge_) {
    if (!client_external_wake_.load(std::memory_order_acquire)) {
      // In WebAdmin external-wake mode, session-run handles uniform 13ms music ducking and auto-resume.
      bridge_->SendMphelperPause();
    }
    bridge_->SendLedMode(device::LedMode::kListen);
    if (play_wake_cue) {
      std::vector<uint8_t> reply_pcm;
      int reply_ms = 0;
      {
        std::lock_guard<std::mutex> rlock(wake_reply_mu_);
        reply_pcm = wake_reply_pcm_;
        reply_ms = wake_reply_duration_ms_;
      }
      const uint64_t gen = bridge_->PlayerGeneration();
      if (!reply_pcm.empty()) {
        size_t offset = 0;
        while (offset < reply_pcm.size()) {
          const size_t chunk_len = std::min(kPlayChunkBytes, reply_pcm.size() - offset);
          std::vector<uint8_t> chunk(reply_pcm.begin() + static_cast<std::ptrdiff_t>(offset),
                                     reply_pcm.begin() + static_cast<std::ptrdiff_t>(offset + chunk_len));
          bridge_->Play(chunk, gen, true);
          offset += chunk_len;
        }
        listen_mute_until_ms_.store(NowSteadyMs() + reply_ms + 100,
                                    std::memory_order_release);
      } else {
        auto cue = audio::MakeSessionCue(audio::SessionCue::kWake, cfg_.tts.playback_gain);
        if (!cue.empty()) {
          bridge_->Play(cue, gen, true);
        }
        listen_mute_until_ms_.store(NowSteadyMs() + cfg_.conversation.wake_cue_mute_ms,
                                    std::memory_order_release);
      }
    } else {
      // Short post-playback tail guard (280ms) prevents room reverb from triggering empty ASR.
      listen_mute_until_ms_.store(NowSteadyMs() + 280, std::memory_order_release);
    }
  }
  spdlog::info("CascadeFSM: {} -> LISTENING wake={} turn={} cue={} ({})",
               CascadeStateName(prev), wake_id_.load(std::memory_order_acquire),
               new_turn, play_wake_cue, reason);
}

void CascadeApp::EnterRespondingLocked(const char* reason) {
  const CascadeState prev = state_.load(std::memory_order_acquire);
  const uint64_t cur_turn = turn_id_.load(std::memory_order_acquire);
  state_.store(CascadeState::kResponding, std::memory_order_release);
  state_entered_at_ = std::chrono::steady_clock::now();
  metrics_.turns_started.fetch_add(1, std::memory_order_relaxed);
  if (kws_) kws_->SetExitWordsEnabled(true, false);
  if (bridge_) bridge_->SendLedMode(device::LedMode::kThink);

  const uint64_t cur_wake = wake_id_.load(std::memory_order_acquire);
  const uint32_t cur_seq = turn_in_wake_.fetch_add(1, std::memory_order_acq_rel) + 1;

  PipelineJob job;
  job.turn_id = cur_turn;
  job.wake_id = cur_wake;
  job.turn_in_wake = cur_seq;
  job.cancel = active_cancel_;
  job.asr_session_started = asr_session_ready_.load(std::memory_order_acquire);
  {
    std::lock_guard<std::mutex> plock(pipe_mu_);
    pipe_jobs_.push_back(std::move(job));
  }
  pipe_cv_.notify_one();
  spdlog::info("CascadeFSM: {} -> RESPONDING turn={} ({})", CascadeStateName(prev), cur_turn, reason);
}

void CascadeApp::EnterYieldedLocked() {
  const CascadeState prev = state_.load(std::memory_order_acquire);
  turn_id_.fetch_add(1, std::memory_order_acq_rel);
  CancelActiveTurnLocked();
  asr_session_ready_.store(false, std::memory_order_release);
  state_.store(CascadeState::kYielded, std::memory_order_release);
  state_entered_at_ = std::chrono::steady_clock::now();
  if (kws_) kws_->SetExitWordsEnabled(false, false);
  if (bridge_) bridge_->SendLedNativeTakeover();
  spdlog::info("CascadeFSM: {} -> YIELDED (native_wake)", CascadeStateName(prev));
}

void CascadeApp::FsmActorLoop() {
  while (running_.load(std::memory_order_acquire)) {
    std::optional<FsmEvent> ev;
    {
      std::unique_lock<std::mutex> lock(fsm_mu_);
      fsm_cv_.wait_for(lock, std::chrono::milliseconds(100), [this]() {
        return !running_.load(std::memory_order_acquire) || !fsm_events_.empty();
      });
      if (!running_.load(std::memory_order_acquire)) break;
      if (!fsm_events_.empty()) {
        ev = std::move(fsm_events_.front());
        fsm_events_.pop_front();
      }
    }

    std::lock_guard<std::mutex> lock(fsm_mu_);
    const CascadeState cur = state_.load(std::memory_order_acquire);

    if (!ev.has_value()) {
      // Periodic housekeeping: exit YIELDED once NativeBlocked clears.
      if (cur == CascadeState::kYielded && bridge_ && !bridge_->NativeBlocked()) {
        EnterIdleLocked("native_unblocked");
      }
      continue;
    }

    const uint64_t cur_turn = turn_id_.load(std::memory_order_acquire);
    switch (ev->type) {
      case EventType::kClientDisconnect:
        EnterIdleLocked("client_disconnect");
        break;

      case EventType::kNativeWake:
        EnterYieldedLocked();
        break;

      case EventType::kNativeUnblocked:
        if (cur == CascadeState::kYielded) {
          EnterIdleLocked("native_unblocked");
        }
        break;

      case EventType::kStopKey:
        if (cur != CascadeState::kIdle) {
          EnterIdleLocked("stop_key");
        }
        break;

      case EventType::kKwsExit:
        if (cur == CascadeState::kListening || cur == CascadeState::kResponding) {
          EnterIdleLocked("kws_exit");
        }
        break;

      case EventType::kKwsWake:
        if (cur == CascadeState::kYielded) break;
        if (bridge_ && bridge_->NativeBlocked()) {
          EnterYieldedLocked();
          break;
        }
        EnterListeningLocked(/*play_wake_cue=*/true, "kws_wake");
        break;

      case EventType::kVadEndpoint:
        if (cur == CascadeState::kListening && ev->turn_id == cur_turn) {
          EnterRespondingLocked(ev->detail.c_str());
        }
        break;

      case EventType::kIdleTimeout:
        if (cur == CascadeState::kListening && ev->turn_id == cur_turn) {
          EnterIdleLocked("idle_timeout");
        }
        break;

      case EventType::kTurnFinished:
      case EventType::kTurnResumeListening:
        if (cur == CascadeState::kResponding && ev->turn_id == cur_turn) {
          EnterListeningLocked(/*play_wake_cue=*/false, ev->detail.c_str());
        }
        break;

      case EventType::kTurnToIdle:
        if (cur == CascadeState::kResponding && ev->turn_id == cur_turn) {
          EnterIdleLocked(ev->detail.c_str());
        }
        break;
    }
  }
}

void CascadeApp::PrewarmWakeReply() {
  if (!tts_) return;
  auto synth_to_ram = [&](const std::string& text, std::vector<uint8_t>* out_pcm, int* out_ms) {
    if (text.empty() || !out_pcm) return;
    auto cancel = std::make_shared<TurnCancelToken>();
    std::vector<uint8_t> pcm;
    pcm.reserve(48000);
    const bool started = tts_->BeginTurn(
        0, cancel,
        [&](const uint8_t* data, size_t len) -> bool {
          if (!running_.load(std::memory_order_acquire)) return false;
          if (data && len > 0 && pcm.size() < 48000 * 3) {
            pcm.insert(pcm.end(), data, data + len);
          }
          return true;
        });
    if (!started) {
      spdlog::warn("CascadeApp: prewarm '{}' BeginTurn failed", text);
      return;
    }
    tts_->FeedText(text);
    tts_->Finish(5000);
    if (pcm.size() >= 1920) {
      ApplyPlaybackGainAndSoftLimit(&pcm, cfg_.tts.playback_gain);
      const int duration_ms = static_cast<int>((static_cast<uint64_t>(pcm.size()) * 1000ULL) / 48000ULL);
      {
        std::lock_guard<std::mutex> lock(wake_reply_mu_);
        *out_pcm = std::move(pcm);
        if (out_ms) *out_ms = duration_ms;
      }
      spdlog::info("CascadeApp: prewarmed cue '{}' ({}ms, {}B)", text, duration_ms, out_pcm->size());
    }
  };

  synth_to_ram(cfg_.conversation.wake_reply_text, &wake_reply_pcm_, &wake_reply_duration_ms_);
  synth_to_ram(cfg_.conversation.tool_wait_text, &tool_wait_pcm_, nullptr);
}

void CascadeApp::TurnPipelineLoop() {
  PrewarmWakeReply();
  while (running_.load(std::memory_order_acquire)) {
    PipelineJob job;
    {
      std::unique_lock<std::mutex> lock(pipe_mu_);
      pipe_cv_.wait(lock, [this]() {
        return !running_.load(std::memory_order_acquire) || !pipe_jobs_.empty();
      });
      if (!running_.load(std::memory_order_acquire)) break;
      job = std::move(pipe_jobs_.front());
      pipe_jobs_.pop_front();
    }
    ExecuteTurnJob(job);
  }
}

void CascadeApp::ExecuteTurnJob(const PipelineJob& job) {
  auto is_stale = [&]() {
    return !running_.load(std::memory_order_acquire) ||
           (job.cancel && job.cancel->IsCancelled()) ||
           turn_id_.load(std::memory_order_acquire) != job.turn_id;
  };

  if (is_stale()) return;

  // 1. Finalize ASR transcript
  const int64_t t_turn_start = NowSteadyMs();
  TurnTrace trace;
  trace.turn_id = job.turn_id;
  trace.wake_id = job.wake_id;
  trace.turn_in_wake = job.turn_in_wake;

  auto emit_trace = [&]() {
    trace.turn_total_ms = NowSteadyMs() - t_turn_start;
    std::function<void(const TurnTrace&)> cb;
    {
      std::lock_guard<std::mutex> lock(trace_cb_mu_);
      recent_traces_.push_back(trace);
      while (recent_traces_.size() > 20) recent_traces_.pop_front();
      cb = on_turn_trace_;
    }
    if (cb) cb(trace);
  };

  AsrResult asr_res;
  if (asr_ && job.asr_session_started) {
    asr_res = asr_->FinishAndGetFinal(cfg_.asr.final_timeout_ms);
  }
  if (is_stale()) {
    trace.cancelled = true;
    emit_trace();
    return;
  }

  const int64_t t_asr_done = NowSteadyMs();
  trace.asr_final_ms = t_asr_done - t_turn_start;
  trace.asr_audio_ms = asr_res.audio_ms;
  trace.asr_text = asr_res.text;
  if (!asr_res.ok || asr_res.text.empty()) {
    trace.error = asr_res.error;
    spdlog::warn("CascadeTurn: turn={} ASR empty/failed ({}ms, ok={}, err='{}')",
                 job.turn_id, trace.asr_final_ms, asr_res.ok, asr_res.error);
    emit_trace();
    PostEvent(FsmEvent{EventType::kTurnResumeListening, job.turn_id, "asr_empty"});
    return;
  }
  spdlog::info("CascadeTurn: turn={} ASR final ({}ms, audio={}ms): '{}'",
               job.turn_id, trace.asr_final_ms, asr_res.audio_ms, asr_res.text);

  // 2. 0ms Local Intent Router
  const LocalIntentResult intent = ClassifyLocalIntent(asr_res.text);
  if (intent.kind == LocalIntentKind::kNoise) {
    trace.ok = true;
    trace.local_bypassed = true;
    trace.local_intent = "noise";
    emit_trace();
    PostEvent(FsmEvent{EventType::kTurnResumeListening, job.turn_id, "local_noise"});
    return;
  }
  if (intent.kind == LocalIntentKind::kVolumeUp || intent.kind == LocalIntentKind::kVolumeDown) {
    if (bridge_) {
      bridge_->SendVolumeAdjust(intent.kind == LocalIntentKind::kVolumeUp ? +1 : -1);
    }
    trace.ok = true;
    trace.local_bypassed = true;
    trace.local_intent = (intent.kind == LocalIntentKind::kVolumeUp) ? "volume_up" : "volume_down";
    emit_trace();
    PostEvent(FsmEvent{EventType::kTurnResumeListening, job.turn_id, "local_volume"});
    return;
  }
  if (intent.kind == LocalIntentKind::kExit) {
    if (bridge_) {
      auto cue = audio::MakeSessionCue(audio::SessionCue::kExit, cfg_.tts.playback_gain);
      if (!cue.empty()) {
        const uint64_t gen = bridge_->PlayerGeneration();
        bridge_->Play(cue, gen, true);
        bridge_->Drain(gen, ComputeDrainTimeout(cue.size()));
      }
    }
    trace.ok = true;
    trace.local_bypassed = true;
    trace.local_intent = "exit";
    emit_trace();
    PostEvent(FsmEvent{EventType::kTurnToIdle, job.turn_id, "local_exit"});
    return;
  }

  // 3. Launch TTS handshake in parallel with streaming LLM to eliminate 500-700ms serial latency.
  if (!llm_ || !tts_ || !bridge_) {
    trace.error = "missing_provider";
    emit_trace();
    PostEvent(FsmEvent{EventType::kTurnResumeListening, job.turn_id, "missing_provider"});
    return;
  }

  const uint64_t play_gen = bridge_->PlayerGeneration();
  std::atomic<size_t> pushed_pcm_bytes{0};
  std::atomic<bool> speaking_led_sent{false};
  std::atomic<int64_t> t_tts_ready{0};
  std::atomic<int64_t> t_tts_first_pcm{0};

  // Async drain handle for the prewarmed tool-wait cue ("稍等"): lets web_search/LLM run
  // in parallel while LX06 finishes the cue and cleanly closes aplay (zero underrun gap).
  std::mutex tool_drain_mu;
  std::thread tool_drain_thread;
  auto join_tool_drain = [&]() {
    std::thread t;
    {
      std::lock_guard<std::mutex> lk(tool_drain_mu);
      t = std::move(tool_drain_thread);
    }
    if (t.joinable()) t.join();
  };
  struct ScopedJoin {
    std::function<void()> fn;
    ~ScopedJoin() {
      if (fn) fn();
    }
  } tool_drain_guard{join_tool_drain};

  // Per-turn PCM coalescer + 256ms (12,288 B @ 24kHz) startup pre-roll buffer.
  // Feeds LX06 fixed 4096 B (85ms) chunks so ALSA never starves on small TTS fragments.
  constexpr size_t kPlayPrerollBytes = 12288;
  std::mutex pcm_buf_mu;
  std::vector<uint8_t> pcm_buf;
  pcm_buf.reserve(kPlayPrerollBytes + kPlayChunkBytes);
  bool preroll_flushed = false;

  auto flush_pcm_buf = [&](bool flush_all) -> bool {
    std::vector<std::vector<uint8_t>> to_send;
    bool need_join_tool = false;
    {
      std::lock_guard<std::mutex> lk(pcm_buf_mu);
      if (!preroll_flushed) {
        if (!flush_all && pcm_buf.size() < kPlayPrerollBytes) {
          return true;
        }
        if (pcm_buf.empty()) return true;
        preroll_flushed = true;
        need_join_tool = true;
      }
      size_t offset = 0;
      while (pcm_buf.size() - offset >= kPlayChunkBytes) {
        to_send.emplace_back(pcm_buf.begin() + static_cast<std::ptrdiff_t>(offset),
                             pcm_buf.begin() + static_cast<std::ptrdiff_t>(offset + kPlayChunkBytes));
        offset += kPlayChunkBytes;
      }
      if (flush_all && offset < pcm_buf.size()) {
        to_send.emplace_back(pcm_buf.begin() + static_cast<std::ptrdiff_t>(offset), pcm_buf.end());
        offset = pcm_buf.size();
      }
      if (offset > 0) {
        pcm_buf.erase(pcm_buf.begin(), pcm_buf.begin() + static_cast<std::ptrdiff_t>(offset));
      }
    }
    if (need_join_tool) {
      join_tool_drain();
      if (!is_stale()) {
        bridge_->SendLedMode(device::LedMode::kSpeak);
      }
    }
    for (const auto& chunk : to_send) {
      if (is_stale()) return false;
      if (!bridge_->Play(chunk, play_gen, true)) {
        return false;
      }
      pushed_pcm_bytes.fetch_add(chunk.size(), std::memory_order_relaxed);
    }
    return true;
  };

  std::atomic<bool> tts_started{false};
  std::thread tts_connect_thread([&]() {
    const bool ok = tts_->BeginTurn(
        job.turn_id, job.cancel,
        [&](const uint8_t* pcm_bytes, size_t len) -> bool {
          if (is_stale()) return false;
          if (!pcm_bytes || len == 0) return true;

          std::vector<uint8_t> scaled(pcm_bytes, pcm_bytes + len);
          ApplyPlaybackGainAndSoftLimit(&scaled, hot_playback_gain_.load(std::memory_order_acquire));

          if (!speaking_led_sent.exchange(true)) {
            const int64_t now_ms = NowSteadyMs();
            t_tts_first_pcm.store(now_ms, std::memory_order_release);
            spdlog::info("CascadeTurn: turn={} TTS first_pcm ({}ms from endpoint)",
                         job.turn_id, now_ms - t_turn_start);
          }

          {
            std::lock_guard<std::mutex> lk(pcm_buf_mu);
            pcm_buf.insert(pcm_buf.end(), scaled.begin(), scaled.end());
          }
          return flush_pcm_buf(/*flush_all=*/false);
        });
    if (ok) {
      t_tts_ready.store(NowSteadyMs(), std::memory_order_release);
    }
    tts_started.store(ok, std::memory_order_release);
  });

  bool tts_joined = false;
  auto ensure_tts_ready = [&]() -> bool {
    if (!tts_joined) {
      if (tts_connect_thread.joinable()) tts_connect_thread.join();
      tts_joined = true;
    }
    return tts_started.load(std::memory_order_acquire);
  };

  SentenceSplitter splitter;
  const std::string turn_id_str = std::to_string(job.turn_id);
  bool first_delta = true;
  int64_t t_first_clause = 0;

  std::atomic<bool> tool_cue_played{false};
  LlmResult llm_res = llm_->StreamChat(
      job.turn_id, asr_res.text, job.cancel,
      [&](const std::string& delta) -> bool {
        if (is_stale()) return false;
        if (first_delta) {
          const int64_t now_ms = NowSteadyMs();
          trace.llm_first_text_ms = now_ms - t_asr_done;
          spdlog::info("CascadeTurn: turn={} LLM first_delta ({}ms from endpoint)",
                       job.turn_id, now_ms - t_turn_start);
        }
        echo_guard_.Update(turn_id_str, delta, /*done=*/false, /*created=*/first_delta);
        first_delta = false;

        auto clauses = splitter.Feed(delta);
        for (const auto& c : clauses) {
          if (is_stale()) return false;
          if (t_first_clause == 0) {
            t_first_clause = NowSteadyMs();
            trace.first_clause_ms = t_first_clause - t_asr_done;
          }
          if (!ensure_tts_ready()) return false;
          if (!tts_->FeedText(c)) return false;
        }
        return true;
      },
      [&](const std::string& tool_name) {
        if (is_stale() || tool_cue_played.exchange(true)) return;
        std::vector<uint8_t> wait_pcm;
        {
          std::lock_guard<std::mutex> lock(wake_reply_mu_);
          wait_pcm = tool_wait_pcm_;
        }
        if (wait_pcm.empty()) return;
        spdlog::info("CascadeTurn: turn={} playing prewarmed tool cue '{}' for {}",
                     job.turn_id, cfg_.conversation.tool_wait_text, tool_name);
        bridge_->SendLedMode(device::LedMode::kSpeak);
        size_t offset = 0;
        while (offset < wait_pcm.size()) {
          if (is_stale()) return;
          const size_t chunk_len = std::min(kPlayChunkBytes, wait_pcm.size() - offset);
          std::vector<uint8_t> chunk(wait_pcm.begin() + static_cast<std::ptrdiff_t>(offset),
                                     wait_pcm.begin() + static_cast<std::ptrdiff_t>(offset + chunk_len));
          if (!bridge_->Play(chunk, play_gen, true)) return;
          offset += chunk_len;
        }
        const auto cue_timeout = ComputeDrainTimeout(wait_pcm.size());
        std::lock_guard<std::mutex> lk(tool_drain_mu);
        if (!is_stale()) {
          tool_drain_thread = std::thread([this, play_gen, cue_timeout]() {
            bridge_->Drain(play_gen, cue_timeout);
          });
        }
      });
  trace.llm_r0_ttft_ms = llm_res.r0_first_packet_ms;
  trace.tool_name = llm_res.tool_name;
  trace.tool_ms = llm_res.tool_ms;
  trace.llm_text = llm_res.full_text;
  trace.prompt_tokens = llm_res.prompt_tokens;
  trace.completion_tokens = llm_res.completion_tokens;
  if (!llm_res.ok && !llm_res.cancelled) {
    trace.error = llm_res.error;
    spdlog::error("CascadeTurn: turn={} LLM failed: {}", job.turn_id, llm_res.error);
  }

  const bool tts_ok = ensure_tts_ready();
  if (!is_stale() && tts_ok) {
    std::string tail = splitter.Flush();
    if (!tail.empty()) {
      if (t_first_clause == 0) {
        t_first_clause = NowSteadyMs();
        trace.first_clause_ms = t_first_clause - t_asr_done;
      }
      tts_->FeedText(tail);
    }
    if (!llm_res.full_text.empty()) {
      echo_guard_.Update(turn_id_str, llm_res.full_text, /*done=*/true, /*created=*/false);
    }
    tts_->Finish(cfg_.tts.request_timeout_ms);
    if (!is_stale()) {
      flush_pcm_buf(/*flush_all=*/true);
    }
  }

  const int64_t ready_ms = t_tts_ready.load(std::memory_order_acquire);
  if (ready_ms > 0) {
    trace.tts_connect_ms = ready_ms - t_asr_done;
    if (t_first_clause > 0 && ready_ms > t_first_clause) {
      trace.tts_exposed_wait_ms = ready_ms - t_first_clause;
    }
  }
  const int64_t first_pcm_ms = t_tts_first_pcm.load(std::memory_order_acquire);
  if (first_pcm_ms > 0) {
    trace.tts_first_pcm_ms = first_pcm_ms - t_turn_start;
    const int64_t synth_base = std::max(t_first_clause, ready_ms);
    if (synth_base > 0 && first_pcm_ms >= synth_base) {
      trace.tts_synth_first_ms = first_pcm_ms - synth_base;
    }
  }
  trace.pushed_pcm_bytes = pushed_pcm_bytes.load(std::memory_order_relaxed);

  if (is_stale()) {
    trace.cancelled = true;
    emit_trace();
    return;
  }

  // 4. Dynamic Drain timeout based on actual pushed PCM duration + 3000ms buffer.
  const size_t total_bytes = trace.pushed_pcm_bytes;
  if (total_bytes > 0) {
    const auto drain_timeout = ComputeDrainTimeout(total_bytes);
    metrics_.last_drain_timeout_ms.store(static_cast<uint64_t>(drain_timeout.count()),
                                         std::memory_order_relaxed);
    bridge_->Drain(play_gen, drain_timeout);
  }

  if (is_stale()) {
    trace.cancelled = true;
    emit_trace();
    return;
  }
  trace.ok = llm_res.ok && tts_ok && (total_bytes > 0);
  emit_trace();
  spdlog::info(
      "CascadeTrace: wake={}.{} turn={} asr={}ms r0_ttft={}ms tool={}({}ms) clause={}ms tts_conn={}ms "
      "tts_wait={}ms tts_1st={}ms e2e_1st={}ms pcm={}ms",
      trace.wake_id, trace.turn_in_wake, trace.turn_id, trace.asr_final_ms, trace.llm_r0_ttft_ms,
      trace.tool_name.empty() ? "none" : trace.tool_name, trace.tool_ms,
      trace.ClauseWaitMs(), trace.tts_connect_ms, trace.tts_exposed_wait_ms,
      trace.tts_synth_first_ms, trace.tts_first_pcm_ms, trace.AudioDurationMs());
  metrics_.turns_completed.fetch_add(1, std::memory_order_relaxed);
  if (meter_) meter_->RecordTurn();
  PostEvent(FsmEvent{EventType::kTurnFinished, job.turn_id, "turn_complete"});
}

}  // namespace xiaoai_plus::cascade
