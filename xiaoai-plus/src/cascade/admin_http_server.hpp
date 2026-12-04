#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "cascade/cascade_app.hpp"
#include "cascade/cascade_config.hpp"
#include "cascade/cost_meter.hpp"

namespace xiaoai_plus::cascade {

// Ultra-lightweight single-threaded embedded HTTP/1.1 admin console for Redmi AX5.
// Zero third-party HTTP dependencies; uses poll() on a single LAN socket (<1 MB RAM, 0% idle CPU).
class AdminHttpServer {
 public:
  AdminHttpServer(std::string config_path,
                  CascadeConfig initial_cfg,
                  CascadeApp* app,
                  std::shared_ptr<CostMeter> meter,
                  std::function<void()> on_restart_request,
                  std::string log_path = "/tmp/xiaoai-cascade.log");
  ~AdminHttpServer();

  AdminHttpServer(const AdminHttpServer&) = delete;
  AdminHttpServer& operator=(const AdminHttpServer&) = delete;

  bool Start();
  void Stop();

  // Exposed for offline unit tests (handles a raw HTTP/1.1 request and returns raw HTTP response).
  std::string HandleRawHttpForTest(const std::string& raw_request);

 private:
  void ServeLoop();
  void HandleClient(int cfd);

  struct HttpResponse {
    int status{200};
    std::string content_type{"application/json; charset=utf-8"};
    std::string body;
  };

  HttpResponse Dispatch(const std::string& method,
                        const std::string& path,
                        const std::string& token,
                        const std::string& body);

  HttpResponse HandleStatus();
  HttpResponse HandleGetConfig();
  HttpResponse HandlePostConfig(const std::string& body);
  HttpResponse HandleTurns();
  HttpResponse HandleAction(const std::string& body);

  static void ReadProcMemoryMb(int* mem_avail_mb, int* vm_rss_mb);
  static std::string TailFileLines(const std::string& path, size_t max_lines);

  std::string config_path_;
  std::string log_path_;
  CascadeApp* app_{nullptr};
  std::shared_ptr<CostMeter> meter_;
  std::function<void()> on_restart_request_;

  mutable std::mutex cfg_mu_;
  CascadeConfig cfg_;

  std::atomic<bool> running_{false};
  int listen_fd_{-1};
  std::thread thread_;
};

}  // namespace xiaoai_plus::cascade
