#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "cascade/asr_provider.hpp"
#include "cascade/cascade_config.hpp"
#include "cascade/cost_meter.hpp"

namespace ix {
class WebSocket;
}

namespace xiaoai_plus::cascade {

struct SaucDecodedFrame {
  bool valid{false};
  uint8_t msg_type{0};
  uint8_t flags{0};
  uint8_t serialization{0};
  uint8_t compression{0};
  bool is_last{false};
  std::optional<int32_t> sequence;
  uint32_t error_code{0};
  std::string payload_str;
};

// Volcengine SeedASR 2.0 streaming WebSocket provider (api/v3/sauc/bigmodel_async).
// Uses standalone SAUC binary framing (flags 0x0/0x1/0x2/0x3, no HasEvent 0x4)
// with raw uncompressed PCM uplink to save AX5 CPU and gzip-capable downlink decoding.
class VolcSaucAsr final : public AsrProvider {
 public:
  VolcSaucAsr(AsrConfig cfg,
              std::string ca_file,
              std::shared_ptr<CostMeter> cost_meter = nullptr);
  ~VolcSaucAsr() override;

  const char* Name() const override { return "volc_sauc"; }

  bool BeginSession(uint64_t turn_id,
                    std::shared_ptr<TurnCancelToken> cancel,
                    PartialCallback on_partial) override;

  void FeedPcm16k(const int16_t* samples, size_t count) override;

  AsrResult FinishAndGetFinal(int timeout_ms) override;

  void Abort() override;

  // Standalone SAUC binary framing helpers (exposed for unit tests).
  static std::vector<uint8_t> BuildFullClientRequest(const std::string& json_payload);
  static std::vector<uint8_t> BuildAudioRequest(const uint8_t* pcm_bytes, size_t len, bool is_last);
  static SaucDecodedFrame DecodeServerFrame(const uint8_t* data, size_t len);

 private:
  void SendFullRequestLocked();
  void FlushPcmBufferLocked(bool force_all);
  void CleanupSocket();
  static std::string GenerateUuid();

  AsrConfig cfg_;
  std::string ca_file_;
  std::shared_ptr<CostMeter> meter_;

  std::mutex mu_;
  std::condition_variable cv_;
  std::unique_ptr<ix::WebSocket> ws_;
  std::shared_ptr<TurnCancelToken> cancel_;
  PartialCallback on_partial_;

  uint64_t turn_id_{0};
  bool active_{false};
  bool ws_open_{false};
  bool finished_{false};
  bool failed_{false};
  std::string latest_text_;
  std::string error_msg_;
  uint64_t total_audio_ms_{0};
  std::vector<uint8_t> pcm_buf_;
};

}  // namespace xiaoai_plus::cascade
