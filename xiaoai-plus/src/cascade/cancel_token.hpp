#pragma once

#include <sys/socket.h>

#include <algorithm>
#include <atomic>
#include <functional>
#include <mutex>
#include <vector>

namespace xiaoai_plus::cascade {

// Per-turn cooperative + immediate socket-shutdown cancellation token.
// Safe to share across FsmActorThread and TurnPipelineThread/worker threads.
class TurnCancelToken {
 public:
  TurnCancelToken() = default;

  bool IsCancelled() const { return cancelled_.load(std::memory_order_acquire); }

  // Marks cancelled, shuts down all registered active sockets immediately, and
  // fires any registered cancel callbacks (e.g., to abort an active WebSocket).
  void Cancel() {
    if (cancelled_.exchange(true, std::memory_order_acq_rel)) return;
    std::vector<int> fds;
    std::vector<std::function<void()>> cbs;
    {
      std::lock_guard<std::mutex> lock(mu_);
      fds = active_fds_;
      cbs.swap(callbacks_);
    }
    for (int fd : fds) {
      if (fd >= 0) {
        ::shutdown(fd, SHUT_RDWR);
      }
    }
    for (auto& cb : cbs) {
      if (cb) cb();
    }
  }

  // Registers an active socket fd to be immediately shut down on Cancel().
  // If already cancelled, shuts down fd immediately.
  void RegisterFd(int fd) {
    if (fd < 0) return;
    bool already = false;
    {
      std::lock_guard<std::mutex> lock(mu_);
      already = cancelled_.load(std::memory_order_acquire);
      if (!already) active_fds_.push_back(fd);
    }
    if (already) {
      ::shutdown(fd, SHUT_RDWR);
    }
  }

  void UnregisterFd(int fd) {
    if (fd < 0) return;
    std::lock_guard<std::mutex> lock(mu_);
    active_fds_.erase(std::remove(active_fds_.begin(), active_fds_.end(), fd), active_fds_.end());
  }

  // Registers a one-shot callback invoked upon Cancel() (or immediately if already cancelled).
  void OnCancel(std::function<void()> cb) {
    if (!cb) return;
    bool already = false;
    {
      std::lock_guard<std::mutex> lock(mu_);
      already = cancelled_.load(std::memory_order_acquire);
      if (!already) callbacks_.push_back(std::move(cb));
    }
    if (already) cb();
  }

  class ScopedFd {
   public:
    ScopedFd(TurnCancelToken* token, int fd) : token_(token), fd_(fd) {
      if (token_ && fd_ >= 0) token_->RegisterFd(fd_);
    }
    ~ScopedFd() {
      if (token_ && fd_ >= 0) token_->UnregisterFd(fd_);
    }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;

   private:
    TurnCancelToken* token_;
    int fd_;
  };

 private:
  std::atomic<bool> cancelled_{false};
  std::mutex mu_;
  std::vector<int> active_fds_;
  std::vector<std::function<void()>> callbacks_;
};

}  // namespace xiaoai_plus::cascade
