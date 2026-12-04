#include "cascade/tts_volc_bidi.hpp"

#include <ixwebsocket/IXWebSocket.h>
#include <spdlog/spdlog.h>

#include <nlohmann/json.hpp>
#include <random>

#include "realtime/frame_codec.hpp"

namespace xiaoai_plus::cascade {
namespace {
using namespace xiaoai_plus::realtime::protocol;
}

VolcBidirectionTts::VolcBidirectionTts(TtsConfig cfg,
                                       std::string ca_file,
                                       std::shared_ptr<CostMeter> cost_meter)
    : cfg_(std::move(cfg)), ca_file_(std::move(ca_file)), meter_(std::move(cost_meter)) {}

VolcBidirectionTts::~VolcBidirectionTts() {
  Abort();
}

std::string VolcBidirectionTts::GenerateUuid() {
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

size_t VolcBidirectionTts::CountUtf8Chars(const std::string& s) {
  size_t n = 0;
  for (unsigned char c : s) {
    if ((c & 0xC0u) != 0x80u) ++n;
  }
  return n;
}

void VolcBidirectionTts::CleanupSocket() {
  std::unique_ptr<ix::WebSocket> old_ws;
  {
    std::lock_guard<std::mutex> lock(mu_);
    old_ws = std::move(ws_);
    active_ = false;
    conn_started_ = false;
    session_started_ = false;
  }
  if (old_ws) {
    old_ws->setOnMessageCallback([](const ix::WebSocketMessagePtr&) {});
    old_ws->stop();
  }
}

bool VolcBidirectionTts::BeginTurn(uint64_t turn_id,
                                   std::shared_ptr<TurnCancelToken> cancel,
                                   Pcm24kCallback on_pcm24k) {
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
  headers["X-Api-Connect-Id"] = GenerateUuid();
  ws->setExtraHeaders(headers);

  const std::string sid = GenerateUuid();
  {
    std::lock_guard<std::mutex> lock(mu_);
    turn_id_ = turn_id;
    session_id_ = sid;
    cancel_ = cancel;
    on_pcm24k_ = std::move(on_pcm24k);
    active_ = true;
    conn_started_ = false;
    session_started_ = false;
    session_finished_ = false;
    failed_ = false;
    error_msg_.clear();
    total_chars_ = 0;
    total_pcm_bytes_ = 0;
    ws_ = std::move(ws);
  }

  ws_->setOnMessageCallback([this, turn_id, sid](const ix::WebSocketMessagePtr& msg) {
    if (!msg) return;
    if (msg->type == ix::WebSocketMessageType::Open) {
      std::lock_guard<std::mutex> lock(mu_);
      if (!active_ || turn_id_ != turn_id || !ws_) return;
      auto start_conn = BuildJsonFrame(MessageType::kFullClientRequest,
                                       EventId::kStartConnection,
                                       nlohmann::json::object(),
                                       std::nullopt);
      ws_->sendBinary(std::string(reinterpret_cast<const char*>(start_conn.data()), start_conn.size()));
    } else if (msg->type == ix::WebSocketMessageType::Message) {
      std::vector<uint8_t> raw(msg->str.begin(), msg->str.end());
      Frame f;
      try {
        f = DecodeFrame(raw);
      } catch (const std::exception& e) {
        spdlog::warn("VolcBidirectionTts decode error: {}", e.what());
        return;
      }

      if (f.message_type == MessageType::kErrorInfo) {
        std::lock_guard<std::mutex> lock(mu_);
        if (!active_ || turn_id_ != turn_id) return;
        failed_ = true;
        session_finished_ = true;
        error_msg_ = "TTS error " + std::to_string(f.error_code.value_or(0));
        cv_.notify_all();
        return;
      }

      if (!f.event_id.has_value()) return;
      const EventId ev = *f.event_id;

      if (ev == EventId::kConnectionStarted) {
        std::lock_guard<std::mutex> lock(mu_);
        if (!active_ || turn_id_ != turn_id || !ws_) return;
        conn_started_ = true;
        nlohmann::json start_sess_json = {
            {"user", {{"uid", "xiaoai_cascade_ax5"}}},
            {"event", static_cast<uint32_t>(EventId::kStartSession)},
            {"namespace", "BidirectionalTTS"},
            {"req_params",
             {{"speaker", cfg_.voice},
              {"audio_params",
               {{"format", "pcm"}, {"sample_rate", cfg_.sample_rate}}}}},
        };
        auto start_sess = BuildJsonFrame(MessageType::kFullClientRequest,
                                         EventId::kStartSession,
                                         start_sess_json,
                                         sid);
        ws_->sendBinary(std::string(reinterpret_cast<const char*>(start_sess.data()), start_sess.size()));
      } else if (ev == EventId::kSessionStarted) {
        {
          std::lock_guard<std::mutex> lock(mu_);
          if (!active_ || turn_id_ != turn_id) return;
          session_started_ = true;
        }
        cv_.notify_all();
      } else if (ev == EventId::kTtsResponse) {
        Pcm24kCallback cb_copy;
        {
          std::lock_guard<std::mutex> lock(mu_);
          if (!active_ || turn_id_ != turn_id) return;
          total_pcm_bytes_ += f.payload.size();
          cb_copy = on_pcm24k_;
        }
        if (cb_copy && !f.payload.empty()) {
          if (!cb_copy(f.payload.data(), f.payload.size())) {
            std::lock_guard<std::mutex> lock(mu_);
            session_finished_ = true;
            cv_.notify_all();
          }
        }
      } else if (ev == EventId::kTtsSentenceStart || ev == EventId::kTtsSentenceEnd) {
        // Expected sentence boundary markers; no action needed.
      } else if (ev == EventId::kSessionFinished || ev == EventId::kConnectionFinished) {
        {
          std::lock_guard<std::mutex> lock(mu_);
          if (!active_ || turn_id_ != turn_id) return;
          session_finished_ = true;
        }
        cv_.notify_all();
      } else if (ev == EventId::kConnectionFailed || ev == EventId::kSessionFailed) {
        {
          std::lock_guard<std::mutex> lock(mu_);
          if (!active_ || turn_id_ != turn_id) return;
          failed_ = true;
          session_finished_ = true;
          error_msg_ = "TTS session/connection failed (event=" + std::to_string(static_cast<uint32_t>(ev)) + ")";
        }
        cv_.notify_all();
      }
    } else if (msg->type == ix::WebSocketMessageType::Error) {
      std::lock_guard<std::mutex> lock(mu_);
      if (!active_ || turn_id_ != turn_id) return;
      failed_ = true;
      session_finished_ = true;
      error_msg_ = "HTTP " + std::to_string(msg->errorInfo.http_status) + " " + msg->errorInfo.reason;
      spdlog::error("VolcBidirectionTts: turn={} WS error: {}", turn_id, error_msg_);
      cv_.notify_all();
    } else if (msg->type == ix::WebSocketMessageType::Close) {
      std::lock_guard<std::mutex> lock(mu_);
      if (!active_ || turn_id_ != turn_id) return;
      session_finished_ = true;
      cv_.notify_all();
    }
  });

  if (cancel) {
    cancel->OnCancel([this]() {
      {
        std::lock_guard<std::mutex> lock(mu_);
        session_finished_ = true;
      }
      cv_.notify_all();
    });
  }

  ws_->start();

  // Wait for SessionStarted (bounded by 4s or cancel)
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(4000);
  std::unique_lock<std::mutex> lock(mu_);
  cv_.wait_until(lock, deadline, [this]() {
    return session_started_ || session_finished_ || failed_ || (cancel_ && cancel_->IsCancelled());
  });

  if (!session_started_ || failed_ || (cancel_ && cancel_->IsCancelled())) {
    spdlog::error("VolcBidirectionTts BeginTurn failed: {}", error_msg_.empty() ? "timeout/cancelled" : error_msg_);
    lock.unlock();
    CleanupSocket();
    return false;
  }
  return true;
}

bool VolcBidirectionTts::FeedText(const std::string& clause) {
  if (clause.empty()) return true;
  std::lock_guard<std::mutex> lock(mu_);
  if (!active_ || !session_started_ || session_finished_ || failed_ || !ws_) return false;
  if (cancel_ && cancel_->IsCancelled()) return false;

  nlohmann::json req = {
      {"event", static_cast<uint32_t>(EventId::kTaskRequest)},
      {"namespace", "BidirectionalTTS"},
      {"req_params", {{"text", clause}}},
  };
  auto frame = BuildJsonFrame(MessageType::kFullClientRequest,
                              EventId::kTaskRequest,
                              req,
                              session_id_);
  ws_->sendBinary(std::string(reinterpret_cast<const char*>(frame.data()), frame.size()));
  total_chars_ += CountUtf8Chars(clause);
  return true;
}

TtsResult VolcBidirectionTts::Finish(int timeout_ms) {
  TtsResult res;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);

  {
    std::unique_lock<std::mutex> lock(mu_);
    if (!active_) {
      res.error = "TTS session not active";
      return res;
    }

    if (session_started_ && !session_finished_ && ws_) {
      auto finish_sess = BuildJsonFrame(MessageType::kFullClientRequest,
                                        EventId::kFinishSession,
                                        nlohmann::json::object(),
                                        session_id_);
      ws_->sendBinary(std::string(reinterpret_cast<const char*>(finish_sess.data()), finish_sess.size()));
    }

    cv_.wait_until(lock, deadline, [this]() {
      return session_finished_ || (cancel_ && cancel_->IsCancelled());
    });

    if (ws_ && conn_started_ && !(cancel_ && cancel_->IsCancelled())) {
      auto finish_conn = BuildJsonFrame(MessageType::kFullClientRequest,
                                        EventId::kFinishConnection,
                                        nlohmann::json::object(),
                                        std::nullopt);
      ws_->sendBinary(std::string(reinterpret_cast<const char*>(finish_conn.data()), finish_conn.size()));
    }

    res.total_chars = total_chars_;
    res.total_pcm_bytes = total_pcm_bytes_;
    if (cancel_ && cancel_->IsCancelled()) {
      res.cancelled = true;
      res.error = "cancelled";
    } else if (failed_) {
      res.ok = false;
      res.error = error_msg_;
    } else if (!session_finished_) {
      res.ok = false;
      res.error = "TTS FinishSession timeout";
    } else {
      res.ok = true;
    }
  }

  if (meter_ && res.total_chars > 0) {
    meter_->RecordTts(res.total_chars);
  }

  CleanupSocket();
  return res;
}

void VolcBidirectionTts::Abort() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    session_finished_ = true;
  }
  cv_.notify_all();
  CleanupSocket();
}

}  // namespace xiaoai_plus::cascade
