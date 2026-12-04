#include "device/device_control.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#include "common/log.hpp"

extern char** environ;

namespace xiaoai_plus::device {

namespace {
const auto kLog = xiaoai_plus::GetLogger("device");
}  // namespace

void ListeningLed::SetMode(LedMode mode, bool send_command) {
  std::lock_guard<std::mutex> lock(mu_);
  desired_ = mode;
  if (!send_command) {
    applied_ = mode;
    return;
  }
  if (applied_ == desired_ || worker_running_) return;
  worker_running_ = true;
  std::thread([]() {
    while (true) {
      LedMode prev = LedMode::kOff;
      LedMode target = LedMode::kOff;
      {
        std::lock_guard<std::mutex> lock(mu_);
        if (applied_ == desired_) {
          worker_running_ = false;
          return;
        }
        prev = applied_;
        target = desired_;
        applied_ = target;
      }
      auto shut = [](int l) {
        char cmd[64];
        std::snprintf(cmd, sizeof(cmd), "ubus -t 1 call led shut '{\"L\":%d}' >/dev/null 2>&1", l);
        (void)std::system(cmd);
      };
      auto show = [](int l) {
        char cmd[64];
        std::snprintf(cmd, sizeof(cmd), "ubus -t 1 call led show '{\"L\":%d}' >/dev/null 2>&1", l);
        (void)std::system(cmd);
      };
      if (target == LedMode::kOff) {
        shut(1);
        shut(2);
        shut(3);
      } else {
        if (prev != LedMode::kOff && prev != target) shut(static_cast<int>(prev));
        show(static_cast<int>(target));
      }
    }
  }).detach();
}

void ListeningLed::NativeTakeover() {
  std::lock_guard<std::mutex> lock(mu_);
  const bool shut_2 = (applied_ == LedMode::kThink || desired_ == LedMode::kThink);
  const bool shut_3 = (applied_ == LedMode::kSpeak || desired_ == LedMode::kSpeak);
  desired_ = LedMode::kOff;
  applied_ = LedMode::kOff;
  if (shut_2 || shut_3) {
    std::thread([shut_2, shut_3]() {
      if (shut_2) (void)std::system("ubus -t 1 call led shut '{\"L\":2}' >/dev/null 2>&1");
      if (shut_3) (void)std::system("ubus -t 1 call led shut '{\"L\":3}' >/dev/null 2>&1");
    }).detach();
  }
}

void PauseMphelperBounded() {
  pid_t pid = -1;
  char arg0[] = "mphelper";
  char arg1[] = "pause";
  char* argv[] = {arg0, arg1, nullptr};
  const int rc = posix_spawn(&pid, "/usr/bin/mphelper", nullptr, nullptr, argv, environ);
  if (rc != 0 || pid <= 0) {
    kLog->warn("mphelper pause spawn failed");
    return;
  }
  for (int i = 0; i < 20; ++i) {
    int status = 0;
    const pid_t result = waitpid(pid, &status, WNOHANG);
    if (result == pid || result < 0) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  kill(pid, SIGKILL);
  bool reaped = false;
  for (int i = 0; i < 20; ++i) {
    const pid_t result = waitpid(pid, nullptr, WNOHANG);
    if (result == pid || result < 0) {
      reaped = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  kLog->warn("mphelper pause exceeded 1s; killed={}, reaped={}", true, reaped);
}

bool SayRepeatBounded(const std::string& message) {
  pid_t pid = -1;
  char executable[] = "/bin/sh";
  char script[] = "/usr/sbin/tts_play.sh";
  char* argv[] = {executable, script, const_cast<char*>(message.c_str()), nullptr};
  posix_spawnattr_t attr;
  if (posix_spawnattr_init(&attr) != 0) return false;
  (void)posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
  (void)posix_spawnattr_setpgroup(&attr, 0);
  const int rc = posix_spawn(&pid, executable, nullptr, &attr, argv, environ);
  posix_spawnattr_destroy(&attr);
  if (rc || pid <= 0) {
    kLog->warn("repeat speech spawn failed");
    return true;
  }
  bool reaped = false;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
  while (std::chrono::steady_clock::now() < deadline) {
    int status = 0;
    const pid_t result = waitpid(pid, &status, WNOHANG);
    if (result == pid || (result < 0 && errno == ECHILD)) reaped = true;
    if (reaped && kill(-pid, 0) != 0 && errno == ESRCH) {
      kLog->info("repeat speech group finished");
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  // Kill only the private process group created for this feedback. Do not
  // leave a background descendant audible after suppression is released.
  if (kill(-pid, 0) == 0) (void)kill(-pid, SIGKILL);
  kLog->warn("repeat speech killed at bound");
  for (int i = 0; i < 50; ++i) {
    if (!reaped) {
      const pid_t result = waitpid(pid, nullptr, WNOHANG);
      if (result == pid || (result < 0 && errno == ECHILD)) reaped = true;
    }
    if (reaped && kill(-pid, 0) != 0 && errno == ESRCH) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  kLog->warn("repeat speech exceeded bounded wait");
  return false;
}

}  // namespace xiaoai_plus::device
