#include "cascade/asr_volc_sauc.hpp"

#include <ixwebsocket/IXWebSocket.h>
#include <spdlog/spdlog.h>
#include <zlib.h>

#include <cstring>
#include <nlohmann/json.hpp>
#include <random>

namespace xiaoai_plus::cascade {
namespace {

constexpr uint8_t kSaucHeaderByte0 = 0x11;  // v1, header size = 1 (4 bytes)
constexpr uint8_t kMsgFullClientRequest = 0x1;
constexpr uint8_t kMsgAudioOnlyRequest = 0x2;
constexpr uint8_t kMsgFullServerResponse = 0x9;
constexpr uint8_t kMsgErrorInfo = 0xF;

constexpr uint8_t kFlagNone = 0x0;
constexpr uint8_t kFlagHasSeq = 0x1;
constexpr uint8_t kFlagLastNoSeq = 0x2;
constexpr uint8_t kFlagLastWithSeq = 0x3;

constexpr uint8_t kSerRaw = 0x0;
constexpr uint8_t kSerJson = 0x1;
constexpr uint8_t kCompNone = 0x0;
constexpr uint8_t kCompGzip = 0x1;

// 100 ms of 16 kHz mono S16_LE PCM
constexpr size_t kSaucChunkBytes = 3200;

void AppendBe32(std::vector<uint8_t>* out, uint32_t v) {
  out->push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
  out->push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
  out->push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
  out->push_back(static_cast<uint8_t>(v & 0xFFu));
}

uint32_t ReadBe32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

bool GunzipBuffer(const uint8_t* data, size_t len, std::string* out) {
  if (!data || len == 0 || !out) return false;
  z_stream zs {};
  if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) return false;
  zs.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(data));
  zs.avail_in = static_cast<uInt>(len);

  out->clear();
  uint8_t buf[4096];
  int ret = Z_OK;
  while (ret == Z_OK) {
    zs.next_out = buf;
    zs.avail_out = sizeof(buf);
    ret = inflate(&zs, Z_NO_FLUSH);
    const size_t produced = sizeof(buf) - zs.avail_out;
    if (produced > 0) {
      out->append(reinterpret_cast<const char*>(buf), produced);
    }
  }
  inflateEnd(&zs);
  return ret == Z_STREAM_END;
}

}  // namespace

VolcSaucAsr::VolcSaucAsr(AsrConfig cfg,
                         std::string ca_file,
                         std::shared_ptr<CostMeter> cost_meter)
    : cfg_(std::move(cfg)), ca_file_(std::move(ca_file)), meter_(std::move(cost_meter)) {}

VolcSaucAsr::~VolcSaucAsr() {
  Abort();
}

std::string VolcSaucAsr::GenerateUuid() {
  static thread_local std::mt19937_64 rng(std::random_device{}());
  std::uniform_int_distribution<uint64_t> dist;
  uint64_t a = dist(rng);
  uint64_t b = dist(rng);
  char buf[40] = {0};
  std::snprintf(buf, sizeof(buf), "%08x-%04x-%04x-%04x-%012llx",
                static_cast<uint32_t>(a >> 32),
                static_cast<uint16_t>((a >> 16) & 0xFFFFu),
                static_cast<uint16_t>(((a & 0x0FFFu) | 0x4000u)),
                static_cast<uint16_t>(((b >> 48) & 0x3FFFu) | 0x8000u),
                static_cast<unsigned long long>(b & 0xFFFFFFFFFFFFULL));
  return std::string(buf);
}

std::vector<uint8_t> VolcSaucAsr::BuildFullClientRequest(const std::string& json_payload) {
  std::vector<uint8_t> out;
  out.reserve(8 + json_payload.size());
  out.push_back(kSaucHeaderByte0);
  out.push_back(static_cast<uint8_t>((kMsgFullClientRequest << 4) | kFlagNone));
  out.push_back(static_cast<uint8_t>((kSerJson << 4) | kCompNone));
  out.push_back(0x00);
  AppendBe32(&out, static_cast<uint32_t>(json_payload.size()));
  out.insert(out.end(), json_payload.begin(), json_payload.end());
  return out;
}

std::vector<uint8_t> VolcSaucAsr::BuildAudioRequest(const uint8_t* pcm_bytes, size_t len, bool is_last) {
  std::vector<uint8_t> out;
  out.reserve(8 + len);
  out.push_back(kSaucHeaderByte0);
  out.push_back(static_cast<uint8_t>((kMsgAudioOnlyRequest << 4) | (is_last ? kFlagLastNoSeq : kFlagNone)));
  out.push_back(static_cast<uint8_t>((kSerRaw << 4) | kCompNone));
  out.push_back(0x00);
  AppendBe32(&out, static_cast<uint32_t>(len));
  if (pcm_bytes && len > 0) {
    out.insert(out.end(), pcm_bytes, pcm_bytes + len);
  }
  return out;
}

SaucDecodedFrame VolcSaucAsr::DecodeServerFrame(const uint8_t* data, size_t len) {
  SaucDecodedFrame f;
  if (!data || len < 8) return f;

  const size_t header_bytes = static_cast<size_t>(data[0] & 0x0Fu) * 4;
  if (header_bytes < 4 || len < header_bytes + 4) return f;

  f.msg_type = static_cast<uint8_t>((data[1] >> 4) & 0x0Fu);
  f.flags = static_cast<uint8_t>(data[1] & 0x0Fu);
  f.serialization = static_cast<uint8_t>((data[2] >> 4) & 0x0Fu);
  f.compression = static_cast<uint8_t>(data[2] & 0x0Fu);

  size_t off = header_bytes;
  if (f.msg_type == kMsgErrorInfo) {
    if (off + 8 > len) return f;
    f.error_code = ReadBe32(data + off);
    off += 4;
    const uint32_t psize = ReadBe32(data + off);
    off += 4;
    if (off + psize > len) return f;
    f.payload_str.assign(reinterpret_cast<const char*>(data + off), psize);
    f.valid = true;
    f.is_last = true;
    return f;
  }

  if (f.msg_type == kMsgFullServerResponse) {
    if (f.flags == kFlagHasSeq || f.flags == kFlagLastWithSeq) {
      if (off + 4 > len) return f;
      const int32_t seq = static_cast<int32_t>(ReadBe32(data + off));
      f.sequence = seq;
      off += 4;
      if (seq < 0 || f.flags == kFlagLastWithSeq) f.is_last = true;
    } else if (f.flags == kFlagLastNoSeq) {
      f.is_last = true;
    }

    if (off + 4 > len) return f;
    const uint32_t psize = ReadBe32(data + off);
    off += 4;
    if (off + psize > len) return f;

    if (f.compression == kCompGzip) {
      if (!GunzipBuffer(data + off, psize, &f.payload_str)) return f;
    } else {
      f.payload_str.assign(reinterpret_cast<const char*>(data + off), psize);
    }
    f.valid = true;
    return f;
  }

  return f;
}

void VolcSaucAsr::SendFullRequestLocked() {
  if (!ws_ || !ws_open_) return;
  nlohmann::json req = {
      {"user", {{"uid", "xiaoai_cascade_ax5"}}},
      {"audio",
       {{"format", "pcm"}, {"rate", 16000}, {"bits", 16}, {"channel", 1}}},
      {"request",
       {{"model_name", "bigmodel"},
        {"enable_itn", true},
        {"enable_punc", true},
        {"result_type", "single"}}},
  };
  const auto frame = BuildFullClientRequest(req.dump());
  std::string bin(reinterpret_cast<const char*>(frame.data()), frame.size());
  ws_->sendBinary(bin);
}

void VolcSaucAsr::FlushPcmBufferLocked(bool force_all) {
  if (!ws_ || !ws_open_) return;
  while (pcm_buf_.size() >= kSaucChunkBytes) {
    const auto frame = BuildAudioRequest(pcm_buf_.data(), kSaucChunkBytes, /*is_last=*/false);
    ws_->sendBinary(std::string(reinterpret_cast<const char*>(frame.data()), frame.size()));
    pcm_buf_.erase(pcm_buf_.begin(), pcm_buf_.begin() + static_cast<std::ptrdiff_t>(kSaucChunkBytes));
  }
  if (force_all && !pcm_buf_.empty()) {
    const auto frame = BuildAudioRequest(pcm_buf_.data(), pcm_buf_.size(), /*is_last=*/false);
    ws_->sendBinary(std::string(reinterpret_cast<const char*>(frame.data()), frame.size()));
    pcm_buf_.clear();
  }
}

void VolcSaucAsr::CleanupSocket() {
  std::unique_ptr<ix::WebSocket> old_ws;
  {
    std::lock_guard<std::mutex> lock(mu_);
    old_ws = std::move(ws_);
    active_ = false;
    ws_open_ = false;
    pcm_buf_.clear();
  }
  if (old_ws) {
    old_ws->setOnMessageCallback([](const ix::WebSocketMessagePtr&) {});
    old_ws->stop();
  }
}

bool VolcSaucAsr::BeginSession(uint64_t turn_id,
                               std::shared_ptr<TurnCancelToken> cancel,
                               PartialCallback on_partial) {
  CleanupSocket();

  auto ws = std::make_unique<ix::WebSocket>();
  ws->setUrl(cfg_.ws_url);
  ws->disableAutomaticReconnection();
  ws->disablePerMessageDeflate();

  if (!ca_file_.empty()) {
    ix::SocketTLSOptions tls;
    tls.caFile = ca_file_;
    ws->setTLSOptions(tls);
  }

  ix::WebSocketHttpHeaders headers;
  if (!cfg_.api_key.empty()) {
    headers["X-Api-Key"] = cfg_.api_key;
  } else {
    headers["X-Api-App-Key"] = cfg_.app_id;
    headers["X-Api-Access-Key"] = cfg_.access_key;
  }
  headers["X-Api-Resource-Id"] = cfg_.resource_id;
  headers["X-Api-Request-Id"] = GenerateUuid();
  ws->setExtraHeaders(headers);

  {
    std::lock_guard<std::mutex> lock(mu_);
    turn_id_ = turn_id;
    cancel_ = cancel;
    on_partial_ = std::move(on_partial);
    active_ = true;
    ws_open_ = false;
    finished_ = false;
    failed_ = false;
    latest_text_.clear();
    error_msg_.clear();
    total_audio_ms_ = 0;
    pcm_buf_.clear();
    ws_ = std::move(ws);
  }

  ws_->setOnMessageCallback([this, turn_id](const ix::WebSocketMessagePtr& msg) {
    if (!msg) return;
    if (msg->type == ix::WebSocketMessageType::Open) {
      std::lock_guard<std::mutex> lock(mu_);
      if (!active_ || turn_id_ != turn_id) return;
      spdlog::info("VolcSaucAsr: turn={} WS connected", turn_id);
      ws_open_ = true;
      SendFullRequestLocked();
      FlushPcmBufferLocked(/*force_all=*/false);
      cv_.notify_all();
    } else if (msg->type == ix::WebSocketMessageType::Message) {
      const auto* bytes = reinterpret_cast<const uint8_t*>(msg->str.data());
      const SaucDecodedFrame f = DecodeServerFrame(bytes, msg->str.size());
      if (!f.valid) return;

      PartialCallback cb_copy;
      std::string partial_text;
      bool definite = false;
      {
        std::lock_guard<std::mutex> lock(mu_);
        if (!active_ || turn_id_ != turn_id) return;
        if (f.msg_type == kMsgErrorInfo) {
          failed_ = true;
          finished_ = true;
          error_msg_ = "SAUC error " + std::to_string(f.error_code) + ": " + f.payload_str;
          cv_.notify_all();
          return;
        }
        try {
          auto j = nlohmann::json::parse(f.payload_str);
          if (j.contains("result") && j["result"].is_object()) {
            const auto& r = j["result"];
            if (r.contains("text") && r["text"].is_string()) {
              latest_text_ = r["text"].get<std::string>();
              partial_text = latest_text_;
            }
            if (r.contains("utterances") && r["utterances"].is_array()) {
              for (const auto& u : r["utterances"]) {
                if (u.is_object() && u.value("definite", false)) {
                  definite = true;
                  break;
                }
              }
            }
          }
        } catch (...) {
        }
        if (f.is_last) {
          finished_ = true;
          cv_.notify_all();
        }
        cb_copy = on_partial_;
      }
      if (cb_copy && !partial_text.empty()) {
        cb_copy(partial_text, definite);
      }
    } else if (msg->type == ix::WebSocketMessageType::Error) {
      std::lock_guard<std::mutex> lock(mu_);
      if (!active_ || turn_id_ != turn_id) return;
      failed_ = true;
      finished_ = true;
      error_msg_ = "HTTP " + std::to_string(msg->errorInfo.http_status) + " " + msg->errorInfo.reason;
      spdlog::error("VolcSaucAsr: turn={} WS error: {}", turn_id, error_msg_);
      cv_.notify_all();
    } else if (msg->type == ix::WebSocketMessageType::Close) {
      std::lock_guard<std::mutex> lock(mu_);
      if (!active_ || turn_id_ != turn_id) return;
      spdlog::info("VolcSaucAsr: turn={} WS closed (code={}, reason='{}')",
                   turn_id, msg->closeInfo.code, msg->closeInfo.reason);
      finished_ = true;
      cv_.notify_all();
    }
  });

  if (cancel) {
    cancel->OnCancel([this]() {
      {
        std::lock_guard<std::mutex> lock(mu_);
        finished_ = true;
      }
      cv_.notify_all();
    });
  }

  ws_->start();
  return true;
}

void VolcSaucAsr::FeedPcm16k(const int16_t* samples, size_t count) {
  if (!samples || count == 0) return;
  std::lock_guard<std::mutex> lock(mu_);
  if (!active_ || finished_) return;
  if (cancel_ && cancel_->IsCancelled()) return;

  const auto* bytes = reinterpret_cast<const uint8_t*>(samples);
  const size_t nbytes = count * 2;
  pcm_buf_.insert(pcm_buf_.end(), bytes, bytes + nbytes);
  total_audio_ms_ += (static_cast<uint64_t>(count) * 1000ULL) / 16000ULL;

  // Cap pre-open buffer at 4 seconds (128 KB) to bound RAM on AX5.
  constexpr size_t kMaxBufBytes = 128000;
  if (pcm_buf_.size() > kMaxBufBytes) {
    pcm_buf_.erase(pcm_buf_.begin(), pcm_buf_.begin() + static_cast<std::ptrdiff_t>(pcm_buf_.size() - kMaxBufBytes));
  }

  if (ws_open_) {
    FlushPcmBufferLocked(/*force_all=*/false);
  }
}

AsrResult VolcSaucAsr::FinishAndGetFinal(int timeout_ms) {
  AsrResult res;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);

  {
    std::unique_lock<std::mutex> lock(mu_);
    if (!active_) {
      res.error = "ASR session not active";
      return res;
    }

    // Wait briefly for WS open if handshake is still completing.
    cv_.wait_until(lock, deadline, [this]() {
      return ws_open_ || finished_ || (cancel_ && cancel_->IsCancelled());
    });

    if (cancel_ && cancel_->IsCancelled()) {
      res.cancelled = true;
      res.error = "cancelled";
      lock.unlock();
      CleanupSocket();
      return res;
    }

    if (ws_open_ && !finished_ && ws_) {
      // Send final audio packet (with remaining PCM bytes, or empty payload with last flag).
      const auto last_frame = BuildAudioRequest(pcm_buf_.data(), pcm_buf_.size(), /*is_last=*/true);
      pcm_buf_.clear();
      ws_->sendBinary(std::string(reinterpret_cast<const char*>(last_frame.data()), last_frame.size()));
    }

    cv_.wait_until(lock, deadline, [this]() {
      return finished_ || (cancel_ && cancel_->IsCancelled());
    });

    res.audio_ms = static_cast<int>(total_audio_ms_);
    if (cancel_ && cancel_->IsCancelled()) {
      res.cancelled = true;
      res.error = "cancelled";
    } else if (failed_) {
      res.ok = false;
      res.error = error_msg_;
    } else if (!latest_text_.empty()) {
      res.ok = true;
      res.text = latest_text_;
    } else if (!finished_) {
      res.ok = false;
      res.error = "SAUC final timeout";
    } else {
      res.ok = true;
      res.text = latest_text_;
    }
  }

  if (meter_ && res.audio_ms > 0) {
    meter_->RecordAsr(static_cast<uint64_t>(res.audio_ms));
  }

  CleanupSocket();
  return res;
}

void VolcSaucAsr::Abort() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    finished_ = true;
  }
  cv_.notify_all();
  CleanupSocket();
}

}  // namespace xiaoai_plus::cascade
