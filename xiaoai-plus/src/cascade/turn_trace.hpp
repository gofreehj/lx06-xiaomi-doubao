#pragma once

#include <algorithm>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <string>

namespace xiaoai_plus::cascade {

// Unified per-turn latency & diagnostics trace shared between production CascadeApp
// logs and the host black-box integration benchmark (cascade_e2e_bench).
struct TurnTrace {
  uint64_t turn_id{0};
  uint64_t wake_id{0};
  uint32_t turn_in_wake{0};
  bool ok{false};
  bool cancelled{false};
  bool local_bypassed{false};
  std::string local_intent;
  std::string asr_text;
  std::string llm_text;
  std::string tool_name;
  std::string error;

  // All durations in milliseconds relative to VAD endpoint (t_endpoint = 0) unless noted.
  int64_t asr_audio_ms{0};
  int64_t asr_final_ms{0};          // t_asr_final - t_endpoint
  int64_t llm_r0_ttft_ms{0};        // Round 0 first SSE packet (content or tool_calls) - t_asr_final
  int64_t tool_ms{0};               // get_weather / web_search duration
  int64_t llm_first_text_ms{0};     // Final spoken first content delta - t_asr_final
  int64_t first_clause_ms{0};       // First clause emitted (>=6 chars) - t_asr_final
  int64_t tts_connect_ms{0};        // TTS BeginTurn ready - t_asr_final
  int64_t tts_exposed_wait_ms{0};   // max(0, tts_connect_ms - first_clause_ms)
  int64_t tts_first_pcm_ms{0};      // First 24kHz PCM chunk - t_endpoint (core E2E metric)
  int64_t tts_synth_first_ms{0};    // First PCM - max(first_clause, tts_ready)
  int64_t turn_total_ms{0};         // Full turn finish - t_endpoint

  size_t pushed_pcm_bytes{0};
  int prompt_tokens{0};
  int completion_tokens{0};

  int64_t ClauseWaitMs() const {
    return (first_clause_ms > llm_first_text_ms) ? (first_clause_ms - llm_first_text_ms) : 0;
  }
  int64_t AudioDurationMs() const {
    return static_cast<int64_t>((static_cast<uint64_t>(pushed_pcm_bytes) * 1000ULL) / 48000ULL);
  }

  nlohmann::json ToJson() const {
    return {
        {"turn_id", turn_id},
        {"wake_id", wake_id},
        {"turn_in_wake", turn_in_wake},
        {"ok", ok},
        {"cancelled", cancelled},
        {"local_bypassed", local_bypassed},
        {"local_intent", local_intent},
        {"asr_text", asr_text},
        {"llm_text", llm_text},
        {"tool_name", tool_name},
        {"error", error},
        {"asr_audio_ms", asr_audio_ms},
        {"asr_final_ms", asr_final_ms},
        {"llm_r0_ttft_ms", llm_r0_ttft_ms},
        {"tool_ms", tool_ms},
        {"llm_first_text_ms", llm_first_text_ms},
        {"clause_wait_ms", ClauseWaitMs()},
        {"tts_connect_ms", tts_connect_ms},
        {"tts_exposed_wait_ms", tts_exposed_wait_ms},
        {"tts_synth_first_ms", tts_synth_first_ms},
        {"e2e_first_pcm_ms", tts_first_pcm_ms},
        {"turn_total_ms", turn_total_ms},
        {"pcm_ms", AudioDurationMs()},
        {"prompt_tokens", prompt_tokens},
        {"completion_tokens", completion_tokens},
    };
  }
};

}  // namespace xiaoai_plus::cascade
