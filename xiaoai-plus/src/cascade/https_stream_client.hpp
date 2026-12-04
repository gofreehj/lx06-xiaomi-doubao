#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "cascade/cancel_token.hpp"

namespace xiaoai_plus::cascade {

struct HttpResponseMeta {
  int status_code{0};
  std::string content_type;
  std::string error;
  bool cancelled{false};
};

struct MultipartPart {
  std::string name;
  std::string filename;
  std::string content_type;
  std::string data;
};

// Lightweight HTTPS/HTTP streaming client designed for embedded AX5:
// - Single process-wide SSL_CTX (loads ca_file once, avoiding 307ms per-request overhead).
// - Per-host Keep-Alive connection pool (30s idle TTL).
// - Immediate cancellation via TurnCancelToken::ScopedFd -> shutdown(fd, SHUT_RDWR).
class HttpsStreamClient {
 public:
  explicit HttpsStreamClient(std::string ca_file = {});
  ~HttpsStreamClient();

  HttpsStreamClient(const HttpsStreamClient&) = delete;
  HttpsStreamClient& operator=(const HttpsStreamClient&) = delete;

  // Initializes the shared SSL_CTX (idempotent). Safe to call explicitly at startup.
  bool Init(std::string* error = nullptr);

  // POST JSON and stream Server-Sent Events (`data: ...` lines).
  // on_data receives the trimmed payload after `data:`; return false to stop early.
  HttpResponseMeta PostSseStream(
      const std::string& url,
      const std::map<std::string, std::string>& headers,
      const std::string& json_body,
      int timeout_ms,
      TurnCancelToken* cancel,
      const std::function<bool(const std::string& data_payload)>& on_data);

  // POST JSON and stream raw binary response body chunks (e.g., OpenAI TTS audio).
  // on_chunk returns false to stop early.
  HttpResponseMeta PostBinaryStream(
      const std::string& url,
      const std::map<std::string, std::string>& headers,
      const std::string& json_body,
      int timeout_ms,
      TurnCancelToken* cancel,
      const std::function<bool(const uint8_t* data, size_t len)>& on_chunk);

  // POST multipart/form-data and collect full response body (e.g., OpenAI Whisper/SenseVoice ASR).
  HttpResponseMeta PostMultipart(
      const std::string& url,
      const std::map<std::string, std::string>& headers,
      const std::vector<MultipartPart>& parts,
      int timeout_ms,
      TurnCancelToken* cancel,
      std::string* response_body);

  // HTTP/HTTPS GET and collect full response body (reuses global SSL_CTX & Keep-Alive pool).
  HttpResponseMeta Get(
      const std::string& url,
      const std::map<std::string, std::string>& headers,
      int timeout_ms,
      TurnCancelToken* cancel,
      std::string* response_body);

  // Closes all idle pooled connections.
  void ClearPool();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace xiaoai_plus::cascade
