#include "cascade/https_stream_client.hpp"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <deque>
#include <sstream>

namespace xiaoai_plus::cascade {
namespace {

struct ParsedUrl {
  bool is_https{true};
  std::string host;
  int port{443};
  std::string path{"/"};
};

bool ParseUrl(const std::string& url, ParsedUrl* out) {
  if (!out) return false;
  size_t pos = 0;
  if (url.rfind("https://", 0) == 0) {
    out->is_https = true;
    out->port = 443;
    pos = 8;
  } else if (url.rfind("http://", 0) == 0) {
    out->is_https = false;
    out->port = 80;
    pos = 7;
  } else {
    return false;
  }

  size_t slash = url.find('/', pos);
  std::string authority = (slash == std::string::npos) ? url.substr(pos) : url.substr(pos, slash - pos);
  out->path = (slash == std::string::npos) ? "/" : url.substr(slash);

  size_t colon = authority.rfind(':');
  if (colon != std::string::npos) {
    out->host = authority.substr(0, colon);
    try {
      out->port = std::stoi(authority.substr(colon + 1));
    } catch (...) {
      return false;
    }
  } else {
    out->host = authority;
  }
  return !out->host.empty() && out->port > 0 && out->port <= 65535;
}

std::string ToLower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}

std::string Trim(std::string s) {
  size_t b = 0;
  while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return s.substr(b, e - b);
}

void SetSocketTimeout(int fd, int timeout_ms) {
  if (fd < 0 || timeout_ms <= 0) return;
  struct timeval tv {};
  tv.tv_sec = timeout_ms / 1000;
  tv.tv_usec = (timeout_ms % 1000) * 1000;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

struct PooledConn {
  std::string key;
  int fd{-1};
  SSL* ssl{nullptr};
  std::chrono::steady_clock::time_point last_used{};

  void Close() {
    if (ssl) {
      SSL_shutdown(ssl);
      SSL_free(ssl);
      ssl = nullptr;
    }
    if (fd >= 0) {
      ::close(fd);
      fd = -1;
    }
  }
};

bool IsSocketAlive(int fd) {
  char byte = 0;
  ssize_t n = ::recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
  if (n == 0) return false;  // peer closed
  if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) return false;
  return true;
}

}  // namespace

struct HttpsStreamClient::Impl {
  explicit Impl(std::string ca) : ca_file(std::move(ca)) {}

  ~Impl() {
    ClearPool();
    if (ssl_ctx) {
      SSL_CTX_free(ssl_ctx);
      ssl_ctx = nullptr;
    }
  }

  bool EnsureCtx(std::string* error) {
    std::lock_guard<std::mutex> lock(ctx_mu);
    if (ssl_ctx) return true;
    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) {
      if (error) *error = "SSL_CTX_new failed";
      return false;
    }
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    if (!ca_file.empty()) {
      if (SSL_CTX_load_verify_locations(ctx, ca_file.c_str(), nullptr) != 1) {
        SSL_CTX_free(ctx);
        if (error) *error = "failed to load ca_file: " + ca_file;
        return false;
      }
      SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
    } else {
      SSL_CTX_set_default_verify_paths(ctx);
      SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
    }
    ssl_ctx = ctx;
    return true;
  }

  void ClearPool() {
    std::lock_guard<std::mutex> lock(pool_mu);
    for (auto& c : pool) c.Close();
    pool.clear();
  }

  bool AcquireConn(const ParsedUrl& u, int timeout_ms, TurnCancelToken* cancel,
                   PooledConn* out, bool* reused, std::string* error) {
    const std::string key = (u.is_https ? "https://" : "http://") + u.host + ":" + std::to_string(u.port);
    const auto now = std::chrono::steady_clock::now();

    {
      std::lock_guard<std::mutex> lock(pool_mu);
      for (auto it = pool.begin(); it != pool.end();) {
        const auto age = std::chrono::duration_cast<std::chrono::seconds>(now - it->last_used).count();
        if (age > 30 || !IsSocketAlive(it->fd)) {
          it->Close();
          it = pool.erase(it);
          continue;
        }
        if (it->key == key) {
          *out = *it;
          pool.erase(it);
          SetSocketTimeout(out->fd, timeout_ms);
          *reused = true;
          return true;
        }
        ++it;
      }
    }

    *reused = false;
    if (u.is_https && !EnsureCtx(error)) return false;

    struct addrinfo hints {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    const std::string port_str = std::to_string(u.port);
    if (::getaddrinfo(u.host.c_str(), port_str.c_str(), &hints, &res) != 0 || !res) {
      if (error) *error = "DNS resolution failed for " + u.host;
      return false;
    }

    int fd = -1;
    for (struct addrinfo* p = res; p != nullptr; p = p->ai_next) {
      if (cancel && cancel->IsCancelled()) break;
      fd = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
      if (fd < 0) continue;
      SetSocketTimeout(fd, timeout_ms);
      int nodelay = 1;
      ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
      TurnCancelToken::ScopedFd guard(cancel, fd);
      if (::connect(fd, p->ai_addr, p->ai_addrlen) == 0) {
        break;
      }
      ::close(fd);
      fd = -1;
    }
    ::freeaddrinfo(res);

    if (fd < 0) {
      if (error) *error = (cancel && cancel->IsCancelled()) ? "cancelled" : ("connect failed to " + key);
      return false;
    }

    SSL* ssl = nullptr;
    if (u.is_https) {
      ssl = SSL_new(ssl_ctx);
      if (!ssl) {
        ::close(fd);
        if (error) *error = "SSL_new failed";
        return false;
      }
      SSL_set_tlsext_host_name(ssl, u.host.c_str());
      X509_VERIFY_PARAM* param = SSL_get0_param(ssl);
      X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
      X509_VERIFY_PARAM_set1_host(param, u.host.c_str(), u.host.size());
      SSL_set_fd(ssl, fd);
      TurnCancelToken::ScopedFd guard(cancel, fd);
      if (SSL_connect(ssl) != 1) {
        unsigned long err_code = ERR_get_error();
        char err_buf[256] = {0};
        ERR_error_string_n(err_code, err_buf, sizeof(err_buf));
        SSL_free(ssl);
        ::close(fd);
        if (error) *error = std::string("TLS handshake failed: ") + err_buf;
        return false;
      }
    }

    out->key = key;
    out->fd = fd;
    out->ssl = ssl;
    out->last_used = now;
    return true;
  }

  void ReleaseConn(PooledConn conn) {
    conn.last_used = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(pool_mu);
    while (pool.size() >= 4) {
      pool.front().Close();
      pool.pop_front();
    }
    pool.push_back(conn);
  }

  static bool WriteAll(const PooledConn& c, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
      ssize_t n = c.ssl ? SSL_write(c.ssl, data + sent, static_cast<int>(len - sent))
                        : ::send(c.fd, data + sent, len - sent, 0);
      if (n <= 0) return false;
      sent += static_cast<size_t>(n);
    }
    return true;
  }

  static ssize_t ReadSome(const PooledConn& c, uint8_t* buf, size_t cap) {
    return c.ssl ? SSL_read(c.ssl, buf, static_cast<int>(cap))
                 : ::recv(c.fd, buf, cap, 0);
  }

  HttpResponseMeta ExecuteRequest(
      const std::string& method,
      const std::string& url,
      const std::map<std::string, std::string>& headers,
      const std::string& content_type,
      const std::string& body,
      int timeout_ms,
      TurnCancelToken* cancel,
      const std::function<bool(const uint8_t*, size_t)>& on_body_chunk) {
    HttpResponseMeta meta;
    ParsedUrl u;
    if (!ParseUrl(url, &u)) {
      meta.error = "invalid URL: " + url;
      return meta;
    }

    std::ostringstream req;
    req << method << " " << u.path << " HTTP/1.1\r\n"
        << "Host: " << u.host;
    if ((u.is_https && u.port != 443) || (!u.is_https && u.port != 80)) {
      req << ":" << u.port;
    }
    req << "\r\n"
        << "Connection: keep-alive\r\n";
    if (!content_type.empty()) {
      req << "Content-Type: " << content_type << "\r\n";
    }
    if (method != "GET" || !body.empty()) {
      req << "Content-Length: " << body.size() << "\r\n";
    }
    for (const auto& [k, v] : headers) {
      req << k << ": " << v << "\r\n";
    }
    req << "\r\n";
    const std::string req_head = req.str();

    for (int attempt = 0; attempt < 2; ++attempt) {
      if (cancel && cancel->IsCancelled()) {
        meta.cancelled = true;
        meta.error = "cancelled";
        return meta;
      }

      PooledConn conn;
      bool reused = false;
      std::string err;
      if (!AcquireConn(u, timeout_ms, cancel, &conn, &reused, &err)) {
        meta.cancelled = (cancel && cancel->IsCancelled());
        meta.error = err;
        return meta;
      }

      TurnCancelToken::ScopedFd guard(cancel, conn.fd);

      bool sent_ok = WriteAll(conn, req_head.data(), req_head.size()) &&
                     (body.empty() || WriteAll(conn, body.data(), body.size()));
      if (!sent_ok) {
        conn.Close();
        if (reused && attempt == 0 && !(cancel && cancel->IsCancelled())) continue;
        meta.cancelled = (cancel && cancel->IsCancelled());
        meta.error = meta.cancelled ? "cancelled" : "failed to send HTTP request";
        return meta;
      }

      // Read HTTP response headers
      std::string raw;
      uint8_t buf[4096];
      size_t header_end = std::string::npos;
      bool should_retry = false;
      while (header_end == std::string::npos) {
        ssize_t n = ReadSome(conn, buf, sizeof(buf));
        if (n <= 0) {
          conn.Close();
          if (reused && raw.empty() && attempt == 0 && !(cancel && cancel->IsCancelled())) {
            should_retry = true;
            break;
          }
          meta.cancelled = (cancel && cancel->IsCancelled());
          meta.error = meta.cancelled ? "cancelled" : "connection closed before response headers";
          return meta;
        }
        raw.append(reinterpret_cast<const char*>(buf), static_cast<size_t>(n));
        header_end = raw.find("\r\n\r\n");
        if (raw.size() > 65536 && header_end == std::string::npos) {
          conn.Close();
          meta.error = "response header too large";
          return meta;
        }
      }
      if (should_retry) continue;

      // Parse status line & headers
      std::istringstream hss(raw.substr(0, header_end));
      std::string status_line;
      std::getline(hss, status_line);
      {
        std::istringstream sls(status_line);
        std::string http_ver;
        sls >> http_ver >> meta.status_code;
      }

      bool chunked = false;
      bool conn_close = false;
      int64_t content_length = -1;
      std::string hline;
      while (std::getline(hss, hline)) {
        if (!hline.empty() && hline.back() == '\r') hline.pop_back();
        size_t col = hline.find(':');
        if (col == std::string::npos) continue;
        std::string k = ToLower(Trim(hline.substr(0, col)));
        std::string v = Trim(hline.substr(col + 1));
        if (k == "transfer-encoding" && ToLower(v).find("chunked") != std::string::npos) {
          chunked = true;
        } else if (k == "content-length") {
          try { content_length = std::stoll(v); } catch (...) {}
        } else if (k == "connection" && ToLower(v).find("close") != std::string::npos) {
          conn_close = true;
        } else if (k == "content-type") {
          meta.content_type = v;
        }
      }

      std::string pending = raw.substr(header_end + 4);
      bool keep_alive_ok = !conn_close;
      bool stopped_early = false;

      if (chunked) {
        while (true) {
          size_t crlf = pending.find("\r\n");
          while (crlf == std::string::npos) {
            ssize_t n = ReadSome(conn, buf, sizeof(buf));
            if (n <= 0) {
              keep_alive_ok = false;
              goto done_body;
            }
            pending.append(reinterpret_cast<const char*>(buf), static_cast<size_t>(n));
            crlf = pending.find("\r\n");
          }
          std::string size_str = Trim(pending.substr(0, crlf));
          size_t semi = size_str.find(';');
          if (semi != std::string::npos) size_str.resize(semi);
          size_t chunk_len = 0;
          try {
            chunk_len = std::stoull(size_str, nullptr, 16);
          } catch (...) {
            keep_alive_ok = false;
            meta.error = "malformed chunk size";
            break;
          }
          pending.erase(0, crlf + 2);
          if (chunk_len == 0) {
            // Drain final CRLF if available
            while (pending.size() < 2) {
              ssize_t n = ReadSome(conn, buf, sizeof(buf));
              if (n <= 0) {
                keep_alive_ok = false;
                break;
              }
              pending.append(reinterpret_cast<const char*>(buf), static_cast<size_t>(n));
            }
            break;
          }
          size_t remaining = chunk_len;
          while (remaining > 0) {
            if (pending.empty()) {
              ssize_t n = ReadSome(conn, buf, sizeof(buf));
              if (n <= 0) {
                keep_alive_ok = false;
                goto done_body;
              }
              pending.append(reinterpret_cast<const char*>(buf), static_cast<size_t>(n));
            }
            const size_t take = std::min(remaining, pending.size());
            if (on_body_chunk && !on_body_chunk(reinterpret_cast<const uint8_t*>(pending.data()), take)) {
              stopped_early = true;
              keep_alive_ok = false;
              goto done_body;
            }
            pending.erase(0, take);
            remaining -= take;
          }
          // Consume trailing \r\n after chunk data
          while (pending.size() < 2) {
            ssize_t n = ReadSome(conn, buf, sizeof(buf));
            if (n <= 0) {
              keep_alive_ok = false;
              goto done_body;
            }
            pending.append(reinterpret_cast<const char*>(buf), static_cast<size_t>(n));
          }
          pending.erase(0, 2);
        }
      } else if (content_length >= 0) {
        int64_t remaining = content_length;
        if (!pending.empty() && remaining > 0) {
          const size_t take = static_cast<size_t>(std::min<int64_t>(remaining, static_cast<int64_t>(pending.size())));
          if (on_body_chunk && !on_body_chunk(reinterpret_cast<const uint8_t*>(pending.data()), take)) {
            stopped_early = true;
            keep_alive_ok = false;
            remaining = 0;
          } else {
            remaining -= static_cast<int64_t>(take);
          }
        }
        while (remaining > 0) {
          ssize_t n = ReadSome(conn, buf, std::min<size_t>(sizeof(buf), static_cast<size_t>(remaining)));
          if (n <= 0) {
            keep_alive_ok = false;
            break;
          }
          if (on_body_chunk && !on_body_chunk(buf, static_cast<size_t>(n))) {
            stopped_early = true;
            keep_alive_ok = false;
            break;
          }
          remaining -= n;
        }
      } else {
        // Read until EOF
        keep_alive_ok = false;
        if (!pending.empty()) {
          if (on_body_chunk && !on_body_chunk(reinterpret_cast<const uint8_t*>(pending.data()), pending.size())) {
            stopped_early = true;
          }
        }
        while (!stopped_early) {
          ssize_t n = ReadSome(conn, buf, sizeof(buf));
          if (n <= 0) break;
          if (on_body_chunk && !on_body_chunk(buf, static_cast<size_t>(n))) {
            stopped_early = true;
            break;
          }
        }
      }

    done_body:
      if (cancel && cancel->IsCancelled()) {
        meta.cancelled = true;
        conn.Close();
      } else if (keep_alive_ok && !stopped_early) {
        ReleaseConn(conn);
      } else {
        conn.Close();
      }
      return meta;
    }

    return meta;
  }

  std::string ca_file;
  std::mutex ctx_mu;
  SSL_CTX* ssl_ctx{nullptr};
  std::mutex pool_mu;
  std::deque<PooledConn> pool;
};

HttpsStreamClient::HttpsStreamClient(std::string ca_file)
    : impl_(std::make_unique<Impl>(std::move(ca_file))) {}

HttpsStreamClient::~HttpsStreamClient() = default;

bool HttpsStreamClient::Init(std::string* error) {
  return impl_->EnsureCtx(error);
}

void HttpsStreamClient::ClearPool() {
  impl_->ClearPool();
}

HttpResponseMeta HttpsStreamClient::PostSseStream(
    const std::string& url,
    const std::map<std::string, std::string>& headers,
    const std::string& json_body,
    int timeout_ms,
    TurnCancelToken* cancel,
    const std::function<bool(const std::string& data_payload)>& on_data) {
  std::string line_buf;
  auto chunk_cb = [&](const uint8_t* data, size_t len) -> bool {
    line_buf.append(reinterpret_cast<const char*>(data), len);
    size_t nl = std::string::npos;
    while ((nl = line_buf.find('\n')) != std::string::npos) {
      std::string line = line_buf.substr(0, nl);
      line_buf.erase(0, nl + 1);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (line.rfind("data:", 0) == 0) {
        std::string payload = Trim(line.substr(5));
        if (on_data && !on_data(payload)) return false;
      }
    }
    return true;
  };
  return impl_->ExecuteRequest("POST", url, headers, "application/json", json_body, timeout_ms, cancel, chunk_cb);
}

HttpResponseMeta HttpsStreamClient::PostBinaryStream(
    const std::string& url,
    const std::map<std::string, std::string>& headers,
    const std::string& json_body,
    int timeout_ms,
    TurnCancelToken* cancel,
    const std::function<bool(const uint8_t* data, size_t len)>& on_chunk) {
  return impl_->ExecuteRequest("POST", url, headers, "application/json", json_body, timeout_ms, cancel, on_chunk);
}

HttpResponseMeta HttpsStreamClient::PostMultipart(
    const std::string& url,
    const std::map<std::string, std::string>& headers,
    const std::vector<MultipartPart>& parts,
    int timeout_ms,
    TurnCancelToken* cancel,
    std::string* response_body) {
  const std::string boundary = "----XiaoaiCascadeBoundary7MA4YWxkTrZu0gW";
  std::ostringstream body;
  for (const auto& part : parts) {
    body << "--" << boundary << "\r\n";
    body << "Content-Disposition: form-data; name=\"" << part.name << "\"";
    if (!part.filename.empty()) {
      body << "; filename=\"" << part.filename << "\"";
    }
    body << "\r\n";
    if (!part.content_type.empty()) {
      body << "Content-Type: " << part.content_type << "\r\n";
    }
    body << "\r\n";
    body.write(part.data.data(), static_cast<std::streamsize>(part.data.size()));
    body << "\r\n";
  }
  body << "--" << boundary << "--\r\n";

  if (response_body) response_body->clear();
  auto cb = [&](const uint8_t* data, size_t len) -> bool {
    if (response_body) response_body->append(reinterpret_cast<const char*>(data), len);
    return true;
  };
  return impl_->ExecuteRequest("POST", url, headers, "multipart/form-data; boundary=" + boundary,
                               body.str(), timeout_ms, cancel, cb);
}

HttpResponseMeta HttpsStreamClient::Get(
    const std::string& url,
    const std::map<std::string, std::string>& headers,
    int timeout_ms,
    TurnCancelToken* cancel,
    std::string* response_body) {
  if (response_body) response_body->clear();
  auto cb = [&](const uint8_t* data, size_t len) -> bool {
    if (response_body && response_body->size() < 262144) {
      response_body->append(reinterpret_cast<const char*>(data), len);
    }
    return true;
  };
  return impl_->ExecuteRequest("GET", url, headers, "", "", timeout_ms, cancel, cb);
}

}  // namespace xiaoai_plus::cascade
