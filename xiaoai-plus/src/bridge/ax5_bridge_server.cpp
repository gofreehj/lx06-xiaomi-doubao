#include "bridge/ax5_bridge_server.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "common/log.hpp"

namespace xiaoai_plus::bridge {

namespace {
const auto kLog = xiaoai_plus::GetLogger("ax5bridge");

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
}  // namespace

Ax5BridgeServer::Ax5BridgeServer(config::Bridge bridge_cfg, config::Wakeup wakeup_cfg,
                                 config::StopKey stop_key_cfg, int output_queue_frames)
    : bridge_cfg_(std::move(bridge_cfg)),
      wakeup_cfg_(std::move(wakeup_cfg)),
      stop_key_cfg_(std::move(stop_key_cfg)),
      output_queue_frames_(output_queue_frames > 0 ? output_queue_frames : 512) {}

Ax5BridgeServer::~Ax5BridgeServer() { Stop(); }

bool Ax5BridgeServer::Start() {
  if (running_.exchange(true)) return true;

  listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
  if (listen_fd_ < 0) {
    kLog->error("bridge socket create failed: {}", std::strerror(errno));
    running_.store(false);
    return false;
  }

  int one = 1;
  (void)setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(bridge_cfg_.listen_port));
  if (inet_pton(AF_INET, bridge_cfg_.listen_addr.c_str(), &addr.sin_addr) != 1) {
    kLog->error("invalid bridge.listen_addr: {}", bridge_cfg_.listen_addr);
    close(listen_fd_);
    listen_fd_ = -1;
    running_.store(false);
    return false;
  }

  if (bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    kLog->error("bridge bind {}:{} failed: {}", bridge_cfg_.listen_addr, bridge_cfg_.listen_port,
                std::strerror(errno));
    close(listen_fd_);
    listen_fd_ = -1;
    running_.store(false);
    return false;
  }

  if (listen(listen_fd_, 4) != 0) {
    kLog->error("bridge listen failed: {}", std::strerror(errno));
    close(listen_fd_);
    listen_fd_ = -1;
    running_.store(false);
    return false;
  }

  kLog->info("AX5 bridge server listening on {}:{} (allowed_ip={})",
             bridge_cfg_.listen_addr, bridge_cfg_.listen_port,
             bridge_cfg_.allowed_client_ip.empty() ? "*" : bridge_cfg_.allowed_client_ip);
  accept_thread_ = std::thread([this]() { AcceptLoop(); });
  return true;
}

void Ax5BridgeServer::Stop() {
  if (!running_.exchange(false)) return;
  client_alive_.store(false);
  if (listen_fd_ >= 0) {
    (void)shutdown(listen_fd_, SHUT_RDWR);
    close(listen_fd_);
    listen_fd_ = -1;
  }
  {
    std::lock_guard<std::mutex> lk(client_mu_);
    if (active_client_fd_ >= 0) (void)shutdown(active_client_fd_, SHUT_RDWR);
  }
  tx_cv_.notify_all();
  ack_cv_.notify_all();
  if (accept_thread_.joinable()) accept_thread_.join();
}

void Ax5BridgeServer::SetOnAudioUp(
    std::function<void(const std::vector<uint8_t>&, const audio::CaptureStamp&, bool)> cb) {
  std::lock_guard<std::mutex> lk(cb_mu_);
  on_audio_up_ = std::move(cb);
}

void Ax5BridgeServer::SetOnNativeWake(std::function<void()> cb) {
  std::lock_guard<std::mutex> lk(cb_mu_);
  on_native_wake_ = std::move(cb);
}

void Ax5BridgeServer::SetOnStopKey(std::function<void()> cb) {
  std::lock_guard<std::mutex> lk(cb_mu_);
  on_stop_key_ = std::move(cb);
}

void Ax5BridgeServer::SetOnWakeBargeIn(std::function<void()> cb) {
  std::lock_guard<std::mutex> lk(cb_mu_);
  on_wake_barge_in_ = std::move(cb);
}

void Ax5BridgeServer::SetOnClientConnect(std::function<void(uint16_t, bool)> cb) {
  std::lock_guard<std::mutex> lk(cb_mu_);
  on_client_connect_ = std::move(cb);
}

void Ax5BridgeServer::SetOnClientDisconnect(std::function<void()> cb) {
  std::lock_guard<std::mutex> lk(cb_mu_);
  on_client_disconnect_ = std::move(cb);
}

void Ax5BridgeServer::SetOnScopedChunkProcessed(std::function<void(uint64_t, ChunkResult)> cb) {
  std::lock_guard<std::mutex> lk(cb_mu_);
  on_scoped_chunk_processed_ = std::move(cb);
}

void Ax5BridgeServer::SetOnChunkProcessed(std::function<void(bool)> cb) {
  std::lock_guard<std::mutex> lk(cb_mu_);
  on_chunk_processed_ = std::move(cb);
}

void Ax5BridgeServer::SetOnWriteProgress(std::function<void()> cb) {
  std::lock_guard<std::mutex> lk(cb_mu_);
  on_write_progress_ = std::move(cb);
}

bool Ax5BridgeServer::NativeBlocked() const {
  std::lock_guard<std::mutex> lk(native_mu_);
  return Clock::now() < native_hold_until_;
}

bool Ax5BridgeServer::Play(const std::vector<uint8_t>& chunk, uint64_t generation, bool notify) {
  if (chunk.empty()) return true;
  if (!client_alive_.load()) return false;

  std::lock_guard<std::mutex> lk(tx_mu_);
  if (!running_.load() || !client_alive_.load() || generation != play_generation_.load()) {
    return false;
  }
  if (static_cast<int>(play_queue_.size()) >= output_queue_frames_) {
    return false;
  }
  const uint32_t seq = ++next_chunk_seq_;
  play_queue_.push_back(PlayItem{chunk, generation, seq, notify});
  tx_cv_.notify_one();
  return true;
}

bool Ax5BridgeServer::Interrupt(uint64_t generation) {
  uint64_t new_gen = 0;
  std::deque<PlayItem> canceled_queued;
  std::deque<InflightChunk> canceled_inflight;
  {
    std::lock_guard<std::mutex> lk(tx_mu_);
    if (generation != play_generation_.load()) return false;
    new_gen = ++play_generation_;
    canceled_queued.swap(play_queue_);
    canceled_inflight.swap(inflight_chunks_);
    avail_credits_bytes_ = init_credits_bytes_;
    if (client_alive_.load()) {
      tx_ctrl_queue_.push_back(OutCtrl{
          FrameType::kAudioInterrupt, static_cast<uint32_t>(new_gen), ++ctrl_seq_,
          last_up_seq_.load(), 0, {}});
    }
  }
  tx_cv_.notify_all();
  ack_cv_.notify_all();

  for (const auto& item : canceled_queued) {
    NotifyChunkProcessed(item.generation, ChunkResult::kCanceled, item.notify);
  }
  for (const auto& item : canceled_inflight) {
    NotifyChunkProcessed(item.generation, ChunkResult::kCanceled, item.notify);
  }
  return true;
}

bool Ax5BridgeServer::Drain(uint64_t generation, std::chrono::milliseconds timeout) {
  const auto deadline = Clock::now() + timeout;
  {
    std::unique_lock<std::mutex> lk(tx_mu_);
    if (!tx_cv_.wait_until(lk, deadline, [&]() {
          return !running_.load() || !client_alive_.load() ||
                 generation != play_generation_.load() ||
                 (play_queue_.empty() && inflight_chunks_.empty());
        })) {
      return false;
    }
    if (!running_.load() || !client_alive_.load() || generation != play_generation_.load()) {
      return false;
    }
  }

  const auto remain_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             deadline - Clock::now())
                             .count();
  const uint32_t remote_timeout = remain_ms > 100 ? static_cast<uint32_t>(remain_ms) : 100;
  const uint32_t seq = ++ctrl_seq_;
  {
    std::lock_guard<std::mutex> lk(ack_mu_);
    waiting_drain_seq_ = seq;
    drain_done_ = false;
    drain_ok_ = false;
  }
  std::vector<uint8_t> pl(sizeof(uint32_t));
  std::memcpy(pl.data(), &remote_timeout, sizeof(remote_timeout));
  EnqueueCtrl(OutCtrl{FrameType::kAudioDrain, static_cast<uint32_t>(generation), seq, 0, 0,
                      std::move(pl)});

  std::unique_lock<std::mutex> lk(ack_mu_);
  const bool got = ack_cv_.wait_until(lk, deadline, [&]() {
    return drain_done_ || !client_alive_.load() || generation != play_generation_.load();
  });
  waiting_drain_seq_ = 0;
  return got && drain_done_ && drain_ok_;
}

void Ax5BridgeServer::SendLedMode(device::LedMode mode) {
  std::vector<uint8_t> pl{static_cast<uint8_t>(mode)};
  EnqueueCtrl(OutCtrl{FrameType::kLedCmd, 0, ++ctrl_seq_, last_up_seq_.load(), 0, std::move(pl)});
}

void Ax5BridgeServer::SendLedNativeTakeover() {
  std::vector<uint8_t> pl{static_cast<uint8_t>(LedOp::kNativeTakeover)};
  EnqueueCtrl(OutCtrl{FrameType::kLedCmd, 0, ++ctrl_seq_, last_up_seq_.load(), 0, std::move(pl)});
}

void Ax5BridgeServer::SendMphelperPause() {
  EnqueueCtrl(OutCtrl{FrameType::kMphelperPause, 0, ++ctrl_seq_, last_up_seq_.load(), 0, {}});
}

void Ax5BridgeServer::SendVolumeAdjust(int direction) {
  std::vector<uint8_t> pl{static_cast<uint8_t>(static_cast<int8_t>(direction))};
  EnqueueCtrl(OutCtrl{FrameType::kVolumeCmd, 0, ++ctrl_seq_, last_up_seq_.load(), 0, std::move(pl)});
}

bool Ax5BridgeServer::SendSayRepeat(const std::string& message) {
  if (!client_alive_.load()) return false;
  const uint32_t seq = ++ctrl_seq_;
  {
    std::lock_guard<std::mutex> lk(ack_mu_);
    waiting_repeat_seq_ = seq;
    repeat_done_ = false;
    repeat_ok_ = false;
  }
  std::vector<uint8_t> pl(message.begin(), message.end());
  EnqueueCtrl(OutCtrl{FrameType::kSayRepeat, 0, seq, 0, 0, std::move(pl)});

  std::unique_lock<std::mutex> lk(ack_mu_);
  const bool got = ack_cv_.wait_for(lk, std::chrono::seconds(9), [&]() {
    return repeat_done_ || !client_alive_.load() || !running_.load();
  });
  waiting_repeat_seq_ = 0;
  return got && repeat_done_ && repeat_ok_;
}

void Ax5BridgeServer::SendSessionEnd() {
  EnqueueCtrl(OutCtrl{FrameType::kSessionEnd, 0, ++ctrl_seq_, last_up_seq_.load(), 0, {}});
}

bool Ax5BridgeServer::CallLocalRpc(const std::string& req_json, std::string* resp_json,
                                   std::chrono::milliseconds timeout,
                                   const std::function<bool()>& is_canceled) {
  if (!client_alive_.load() || req_json.empty()) return false;
  if (is_canceled && is_canceled()) return false;
  std::lock_guard<std::mutex> rpc_guard(rpc_mu_);
  if (!client_alive_.load() || (is_canceled && is_canceled())) return false;
  const uint32_t seq = ++ctrl_seq_;
  {
    std::lock_guard<std::mutex> lk(ack_mu_);
    waiting_rpc_seq_ = seq;
    rpc_done_ = false;
    rpc_resp_json_.clear();
  }
  std::vector<uint8_t> pl(req_json.begin(), req_json.end());
  EnqueueCtrl(OutCtrl{FrameType::kLocalRpcReq, 0, seq, 0, 0, std::move(pl)});

  const auto deadline = std::chrono::steady_clock::now() + timeout;
  std::unique_lock<std::mutex> lk(ack_mu_);
  bool got = false;
  while (true) {
    if (rpc_done_ || !client_alive_.load() || !running_.load() ||
        (is_canceled && is_canceled())) {
      got = rpc_done_;
      break;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) break;
    const auto step = std::min(std::chrono::milliseconds(100),
                               std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now));
    ack_cv_.wait_for(lk, step > std::chrono::milliseconds(0) ? step : std::chrono::milliseconds(1),
                     [&]() {
                       return rpc_done_ || !client_alive_.load() || !running_.load();
                     });
  }
  waiting_rpc_seq_ = 0;
  if (got && rpc_done_) {
    if (resp_json) *resp_json = rpc_resp_json_;
    return true;
  }
  return false;
}

void Ax5BridgeServer::EnqueueCtrl(OutCtrl frame) {
  if (!client_alive_.load()) return;
  {
    std::lock_guard<std::mutex> lk(tx_mu_);
    tx_ctrl_queue_.push_back(std::move(frame));
  }
  tx_cv_.notify_one();
}

void Ax5BridgeServer::NotifyChunkProcessed(uint64_t generation, ChunkResult res, bool notify) {
  std::function<void(uint64_t, ChunkResult)> scoped;
  std::function<void(bool)> simple;
  {
    std::lock_guard<std::mutex> lk(cb_mu_);
    scoped = on_scoped_chunk_processed_;
    simple = on_chunk_processed_;
  }
  if (notify && scoped) scoped(generation, res);
  else if (notify && simple) simple(res == ChunkResult::kWritten);
}

void Ax5BridgeServer::AcceptLoop() {
  while (running_.load()) {
    pollfd pfd{};
    pfd.fd = listen_fd_;
    pfd.events = POLLIN;
    const int pr = poll(&pfd, 1, 500);
    if (pr <= 0) continue;

    sockaddr_in peer{};
    socklen_t peer_len = sizeof(peer);
    const int cfd = accept(listen_fd_, reinterpret_cast<sockaddr*>(&peer), &peer_len);
    if (cfd < 0) continue;

    char ip_buf[INET_ADDRSTRLEN]{};
    inet_ntop(AF_INET, &peer.sin_addr, ip_buf, sizeof(ip_buf));
    const std::string peer_ip(ip_buf);

    if (!bridge_cfg_.allowed_client_ip.empty() && peer_ip != bridge_cfg_.allowed_client_ip) {
      kLog->warn("rejecting bridge connection from unauthorized IP: {}", peer_ip);
      close(cfd);
      continue;
    }

    // Drain any newer queued connections from the same allowed peer so we never
    // stall on stale half-closed backlog entries after a Wi-Fi blip.
    int latest_fd = cfd;
    std::string latest_ip = peer_ip;
    while (running_.load()) {
      pollfd drain_pfd{};
      drain_pfd.fd = listen_fd_;
      drain_pfd.events = POLLIN;
      if (poll(&drain_pfd, 1, 0) <= 0) break;
      sockaddr_in next_peer{};
      socklen_t next_len = sizeof(next_peer);
      const int next_fd = accept(listen_fd_, reinterpret_cast<sockaddr*>(&next_peer), &next_len);
      if (next_fd < 0) break;
      char next_ip_buf[INET_ADDRSTRLEN]{};
      inet_ntop(AF_INET, &next_peer.sin_addr, next_ip_buf, sizeof(next_ip_buf));
      const std::string next_ip(next_ip_buf);
      if (!bridge_cfg_.allowed_client_ip.empty() && next_ip != bridge_cfg_.allowed_client_ip) {
        kLog->warn("rejecting bridge connection from unauthorized IP: {}", next_ip);
        close(next_fd);
        continue;
      }
      kLog->info("dropping stale queued bridge connection from {} in favor of newer reconnect",
                 latest_ip);
      close(latest_fd);
      latest_fd = next_fd;
      latest_ip = next_ip;
    }

    int one = 1;
    (void)setsockopt(latest_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    (void)setsockopt(latest_fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
#ifdef TCP_USER_TIMEOUT
    unsigned int user_timeout_ms = 5000;
    (void)setsockopt(latest_fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &user_timeout_ms, sizeof(user_timeout_ms));
#endif

    // Single-client preemption: if another client is active, close it first (handled sequentially here).
    RunClientSession(latest_fd, latest_ip);
  }
}

void Ax5BridgeServer::RunClientSession(int client_fd, const std::string& peer_ip) {
  kLog->info("bridge client connecting from {}", peer_ip);

  // Handshake: wait HELLO
  FrameHeader hdr{};
  std::vector<uint8_t> payload;
  if (!ReadFrame(client_fd, &hdr, &payload, 5000) ||
      hdr.type != static_cast<uint8_t>(FrameType::kHello) ||
      payload.size() < sizeof(HelloPayload)) {
    kLog->warn("bridge client {} failed HELLO handshake", peer_ip);
    close(client_fd);
    return;
  }

  HelloPayload hello{};
  std::memcpy(&hello, payload.data(), sizeof(hello));
  const std::string peer_token(hello.token, strnlen(hello.token, sizeof(hello.token)));
  const bool token_ok = bridge_cfg_.token.empty() || peer_token == bridge_cfg_.token;
  const bool fmt_ok = (hello.version == kProtocolVersion &&
                       (hello.up_channels == 3 || hello.up_channels == 1) &&
                       hello.up_sample_rate == 16000 && hello.down_sample_rate == 24000);
  const bool external_wake = (hdr.flags & kFlagExternalWake) != 0;

  HelloAckPayload ack{};
  ack.accepted = (token_ok && fmt_ok) ? 1 : 0;
  ack.s32_shift = wakeup_cfg_.s32_shift;
  ack.input_channel = wakeup_cfg_.input_channel;
  ack.stop_key_code = stop_key_cfg_.key_code;
  std::strncpy(ack.stop_key_device, stop_key_cfg_.device.c_str(), sizeof(ack.stop_key_device) - 1);
  if (!WriteFrame(client_fd, FrameType::kHelloAck, &ack, sizeof(ack), 0, 0, 0, 0, 3000)) {
    kLog->warn("bridge client {} failed sending HELLO_ACK", peer_ip);
    close(client_fd);
    return;
  }

  if (!ack.accepted) {
    kLog->warn("bridge client {} rejected (token_ok={}, fmt_ok={})", peer_ip, token_ok, fmt_ok);
    close(client_fd);
    return;
  }

  {
    std::lock_guard<std::mutex> lk(client_mu_);
    active_client_fd_ = client_fd;
  }
  {
    std::lock_guard<std::mutex> lk(tx_mu_);
    tx_ctrl_queue_.clear();
    play_queue_.clear();
    inflight_chunks_.clear();
    init_credits_bytes_ =
        (hello.init_credits_bytes >= 16384 && hello.init_credits_bytes <= 262144)
            ? hello.init_credits_bytes
            : kDefaultCreditBytes;
    avail_credits_bytes_ = init_credits_bytes_;
  }
  ++capture_generation_;
  last_up_seq_.store(0);
  total_seq_gaps_ = 0;
  client_up_channels_.store(hello.up_channels);
  client_external_wake_.store(external_wake);
  last_rx_ms_.store(NowMs());
  client_alive_.store(true);
  kLog->info("bridge client {} connected (up_ch={}, ext_wake={}, credits={} B, s32_shift={}, input_channel={})",
             peer_ip, hello.up_channels, external_wake, init_credits_bytes_, ack.s32_shift,
             ack.input_channel);

  {
    std::function<void(uint16_t, bool)> on_conn;
    {
      std::lock_guard<std::mutex> lk(cb_mu_);
      on_conn = on_client_connect_;
    }
    if (on_conn) on_conn(hello.up_channels, external_wake);
  }

  std::thread write_thread([this, client_fd]() { ClientWriteLoop(client_fd); });
  ClientReadLoop(client_fd);

  client_alive_.store(false);
  client_up_channels_.store(3);
  client_external_wake_.store(false);
  (void)shutdown(client_fd, SHUT_RDWR);
  tx_cv_.notify_all();
  ack_cv_.notify_all();
  if (write_thread.joinable()) write_thread.join();

  {
    std::lock_guard<std::mutex> lk(client_mu_);
    active_client_fd_ = -1;
  }
  close(client_fd);

  // Fail any pending playback chunks so App state machine resets cleanly.
  std::deque<PlayItem> dropped_q;
  std::deque<InflightChunk> dropped_in;
  {
    std::lock_guard<std::mutex> lk(tx_mu_);
    dropped_q.swap(play_queue_);
    dropped_in.swap(inflight_chunks_);
    tx_ctrl_queue_.clear();
  }
  for (const auto& item : dropped_q) {
    NotifyChunkProcessed(item.generation, ChunkResult::kFailed, item.notify);
  }
  for (const auto& item : dropped_in) {
    NotifyChunkProcessed(item.generation, ChunkResult::kFailed, item.notify);
  }

  kLog->info("bridge client {} disconnected (seq_gaps={})", peer_ip, total_seq_gaps_);
  std::function<void()> on_disc;
  {
    std::lock_guard<std::mutex> lk(cb_mu_);
    on_disc = on_client_disconnect_;
  }
  if (on_disc) on_disc();
}

void Ax5BridgeServer::ClientWriteLoop(int client_fd) {
  while (running_.load() && client_alive_.load()) {
    bool send_ctrl = false;
    OutCtrl ctrl{};
    PlayItem play{};
    bool send_play = false;

    {
      std::unique_lock<std::mutex> lk(tx_mu_);
      auto can_send_play = [&]() {
        if (play_queue_.empty()) return false;
        const auto sz = static_cast<int64_t>(play_queue_.front().bytes.size());
        return avail_credits_bytes_ >= sz || inflight_chunks_.empty();
      };
      tx_cv_.wait_for(lk, std::chrono::milliseconds(500), [&]() {
        if (!running_.load() || !client_alive_.load()) return true;
        if (!tx_ctrl_queue_.empty()) return true;
        return can_send_play();
      });
      if (!running_.load() || !client_alive_.load()) break;
      if (!tx_ctrl_queue_.empty()) {
        ctrl = std::move(tx_ctrl_queue_.front());
        tx_ctrl_queue_.pop_front();
        send_ctrl = true;
      } else if (can_send_play()) {
        play = std::move(play_queue_.front());
        play_queue_.pop_front();
        avail_credits_bytes_ -= static_cast<int64_t>(play.bytes.size());
        inflight_chunks_.push_back(InflightChunk{
            play.generation, play.seq, static_cast<uint32_t>(play.bytes.size()), play.notify});
        send_play = true;
      }
    }

    if (send_ctrl) {
      if (!WriteFrame(client_fd, ctrl.type, ctrl.payload.empty() ? nullptr : ctrl.payload.data(),
                      static_cast<uint32_t>(ctrl.payload.size()), ctrl.generation, ctrl.seq,
                      ctrl.trigger_seq, ctrl.flags, 4000)) {
        client_alive_.store(false);
        break;
      }
    } else if (send_play) {
      // Always request kChunkAck from LX06 so every downlink chunk returns its
      // flow-control credits and pops inflight_chunks_ (LX06 AplayPlayer skips
      // OnLocalChunkProcessed when notify==false, which permanently leaks credits).
      // Upper-layer callbacks on AX5 still honor matched.notify.
      const uint8_t flags = kFlagNotify;
      if (!WriteFrame(client_fd, FrameType::kAudioDown, play.bytes.data(),
                      static_cast<uint32_t>(play.bytes.size()),
                      static_cast<uint32_t>(play.generation), play.seq, 0, flags, 4000)) {
        client_alive_.store(false);
        break;
      }
    }
  }
}

void Ax5BridgeServer::ClientReadLoop(int client_fd) {
  FrameHeader hdr{};
  std::vector<uint8_t> payload;
  uint32_t expected_seq = 0;

  while (running_.load() && client_alive_.load()) {
    if (!ReadFrame(client_fd, &hdr, &payload, 3000)) {
      if (!running_.load() || !client_alive_.load()) break;
      // Distinguish peer EOF/error from a benign poll timeout so half-closed
      // connections exit immediately instead of spinning for 10s.
      uint8_t peek = 0;
      const ssize_t pr = recv(client_fd, &peek, 1, MSG_PEEK | MSG_DONTWAIT);
      if (pr == 0 || (pr < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
        kLog->info("bridge client closed connection (peer EOF/reset)");
        break;
      }
      // Single-client preemption: if a newer reconnect is already waiting on listen_fd_
      // and this session has been silent > 2s, yield immediately instead of waiting 10s.
      if (listen_fd_ >= 0 && NowMs() - last_rx_ms_.load() > 2000) {
        pollfd lpfd{};
        lpfd.fd = listen_fd_;
        lpfd.events = POLLIN;
        if (poll(&lpfd, 1, 0) > 0) {
          kLog->warn("preempting silent bridge session for waiting reconnect");
          break;
        }
      }
      if (NowMs() - last_rx_ms_.load() <= 10000) continue;
      kLog->warn("bridge client heartbeat timeout (>10s)");
      break;
    }
    last_rx_ms_.store(NowMs());
    const auto type = static_cast<FrameType>(hdr.type);
    switch (type) {
      case FrameType::kPing:
        EnqueueCtrl(OutCtrl{FrameType::kPong, 0, hdr.seq, 0, 0, {}});
        break;
      case FrameType::kPong:
        break;
      case FrameType::kAudioUp: {
        if (payload.size() < sizeof(AudioUpMeta)) break;
        if (expected_seq != 0 && hdr.seq > expected_seq) {
          total_seq_gaps_ += (hdr.seq - expected_seq);
          if (total_seq_gaps_ <= 5 || total_seq_gaps_ % 50 == 0) {
            kLog->warn("uplink audio seq gap detected (total_gaps={})", total_seq_gaps_);
          }
        }
        expected_seq = hdr.seq + 1;
        last_up_seq_.store(hdr.seq);

        AudioUpMeta meta{};
        std::memcpy(&meta, payload.data(), sizeof(meta));
        audio::CaptureStamp stamp{};
        stamp.generation = capture_generation_.load();
        stamp.first_sample = meta.first_sample;
        stamp.first_read_ns = static_cast<uint64_t>(NowMs()) * 1000000ULL;

        std::vector<uint8_t> pcm(payload.begin() + sizeof(AudioUpMeta), payload.end());
        const bool ref_playing = (hdr.flags & kFlagRefPlaying) != 0;

        std::function<void(const std::vector<uint8_t>&, const audio::CaptureStamp&, bool)> cb;
        {
          std::lock_guard<std::mutex> lk(cb_mu_);
          cb = on_audio_up_;
        }
        if (cb) cb(pcm, stamp, ref_playing);
        break;
      }
      case FrameType::kChunkAck: {
        if (payload.size() < sizeof(ChunkAckPayload)) break;
        ChunkAckPayload ack{};
        std::memcpy(&ack, payload.data(), sizeof(ack));

        InflightChunk matched{};
        bool found = false;
        {
          std::lock_guard<std::mutex> lk(tx_mu_);
          avail_credits_bytes_ += static_cast<int64_t>(ack.freed_bytes);
          if (avail_credits_bytes_ > static_cast<int64_t>(init_credits_bytes_)) {
            avail_credits_bytes_ = init_credits_bytes_;
          }
          for (auto it = inflight_chunks_.begin(); it != inflight_chunks_.end(); ++it) {
            if (it->seq == hdr.seq) {
              matched = *it;
              inflight_chunks_.erase(it);
              found = true;
              break;
            }
          }
        }
        tx_cv_.notify_all();

        std::function<void()> on_prog;
        {
          std::lock_guard<std::mutex> lk(cb_mu_);
          on_prog = on_write_progress_;
        }
        if (on_prog) on_prog();

        if (found) {
          ChunkResult res = ChunkResult::kWritten;
          if (ack.result == 1) res = ChunkResult::kCanceled;
          else if (ack.result == 2) res = ChunkResult::kFailed;
          NotifyChunkProcessed(matched.generation, res, matched.notify);
        }
        break;
      }
      case FrameType::kDrainAck: {
        if (payload.size() < 1) break;
        std::lock_guard<std::mutex> lk(ack_mu_);
        if (waiting_drain_seq_ == hdr.seq) {
          drain_ok_ = (payload[0] != 0);
          drain_done_ = true;
          ack_cv_.notify_all();
        }
        break;
      }
      case FrameType::kSayRepeatAck: {
        if (payload.size() < 1) break;
        std::lock_guard<std::mutex> lk(ack_mu_);
        if (waiting_repeat_seq_ == hdr.seq) {
          repeat_ok_ = (payload[0] != 0);
          repeat_done_ = true;
          ack_cv_.notify_all();
        }
        break;
      }
      case FrameType::kLocalRpcResp: {
        std::lock_guard<std::mutex> lk(ack_mu_);
        if (waiting_rpc_seq_ == hdr.seq) {
          rpc_resp_json_.assign(reinterpret_cast<const char*>(payload.data()), payload.size());
          rpc_done_ = true;
          ack_cv_.notify_all();
        }
        break;
      }
      case FrameType::kVolumeAck: {
        if (payload.size() >= 5) {
          const bool applied = (payload[0] != 0);
          int32_t vol = -1;
          std::memcpy(&vol, payload.data() + 1, sizeof(vol));
          kLog->info("remote volume ack applied={} shared_volume={}", applied, vol);
        }
        break;
      }
      case FrameType::kNativeWake: {
        bool fire = false;
        {
          std::lock_guard<std::mutex> lk(native_mu_);
          const auto now = Clock::now();
          const bool dup = native_last_wake_at_.time_since_epoch().count() != 0 &&
                           (now - native_last_wake_at_) < std::chrono::seconds(3);
          if (!dup) {
            fire = true;
            native_last_wake_at_ = now;
          }
          native_hold_until_ = now + std::chrono::seconds(2);
        }
        if (fire) {
          std::function<void()> cb;
          {
            std::lock_guard<std::mutex> lk(cb_mu_);
            cb = on_native_wake_;
          }
          if (cb) cb();
        }
        break;
      }
      case FrameType::kKeyEvent: {
        std::function<void()> cb;
        {
          std::lock_guard<std::mutex> lk(cb_mu_);
          cb = on_stop_key_;
        }
        if (cb) cb();
        break;
      }
      case FrameType::kWakeBargeIn: {
        std::function<void()> cb;
        {
          std::lock_guard<std::mutex> lk(cb_mu_);
          cb = on_wake_barge_in_;
        }
        if (cb) cb();
        break;
      }
      default:
        break;
    }
  }
}

}  // namespace xiaoai_plus::bridge
