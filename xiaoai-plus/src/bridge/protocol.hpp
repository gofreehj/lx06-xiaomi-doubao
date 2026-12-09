#pragma once

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace xiaoai_plus::bridge {

inline constexpr uint8_t kMagic0 = 0xA5;
inline constexpr uint8_t kMagic1 = 0x5A;
inline constexpr uint16_t kProtocolVersion = 1;
inline constexpr uint32_t kMaxPayloadBytes = 256 * 1024;
inline constexpr uint32_t kDefaultCreditBytes = 73728;  // ~1.5s @ 24kHz mono S16_LE

// Frame header flags
inline constexpr uint8_t kFlagNotify = 0x01;
inline constexpr uint8_t kFlagRefPlaying = 0x02;
inline constexpr uint8_t kFlagExternalWake = 0x04;

enum class FrameType : uint8_t {
  kHello = 0x01,
  kHelloAck = 0x02,
  kAudioUp = 0x10,
  kAudioDown = 0x11,
  kAudioInterrupt = 0x12,
  kAudioDrain = 0x13,
  kChunkAck = 0x14,
  kDrainAck = 0x15,
  kSessionEnd = 0x16,
  kLedCmd = 0x20,
  kMphelperPause = 0x21,
  kVolumeCmd = 0x22,
  kSayRepeat = 0x23,
  kVolumeAck = 0x24,
  kSayRepeatAck = 0x25,
  kNativeWake = 0x30,
  kKeyEvent = 0x31,
  kLocalRpcReq = 0x32,
  kLocalRpcResp = 0x33,
  kWakeBargeIn = 0x34,
  kPing = 0x40,
  kPong = 0x41,
};

enum class LedOp : uint8_t {
  kOff = 0,
  kListen = 1,
  kThink = 2,
  kSpeak = 3,
  kNativeTakeover = 4,
};

struct FrameHeader {
  uint8_t magic[2]{kMagic0, kMagic1};
  uint8_t type{0};
  uint8_t flags{0};
  uint32_t generation{0};
  uint32_t seq{0};
  uint32_t trigger_seq{0};
  uint32_t payload_len{0};
};
static_assert(sizeof(FrameHeader) == 20, "Bridge FrameHeader must be 20 bytes");

struct HelloPayload {
  uint16_t version{kProtocolVersion};
  uint16_t up_channels{3};
  uint32_t up_sample_rate{16000};
  uint32_t down_sample_rate{24000};
  uint32_t init_credits_bytes{kDefaultCreditBytes};
  int32_t s32_shift{13};
  int32_t input_channel{-1};
  char token[64]{};
};

struct HelloAckPayload {
  uint8_t accepted{0};
  uint8_t reserved[3]{};
  int32_t s32_shift{13};
  int32_t input_channel{-1};
  int32_t stop_key_code{-1};
  char stop_key_device[64]{};
};

struct AudioUpMeta {
  uint64_t capture_generation{0};
  uint64_t first_sample{0};
};
static_assert(sizeof(AudioUpMeta) == 16, "AudioUpMeta must be 16 bytes");

struct ChunkAckPayload {
  uint8_t result{0};  // 0=kWritten, 1=kCanceled, 2=kFailed
  uint8_t reserved[3]{};
  uint32_t freed_bytes{0};
};

inline bool ReadExact(int fd, void* dst, size_t len, int timeout_ms = 10000) {
  auto* out = static_cast<uint8_t*>(dst);
  size_t got = 0;
  while (got < len) {
    if (timeout_ms >= 0) {
      pollfd pfd{};
      pfd.fd = fd;
      pfd.events = POLLIN;
      const int pr = poll(&pfd, 1, timeout_ms);
      if (pr <= 0) {
        if (pr < 0 && errno == EINTR) continue;
        return false;
      }
    }
    const ssize_t n = recv(fd, out + got, len - got, 0);
    if (n > 0) {
      got += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    return false;
  }
  return true;
}

inline bool WriteExact(int fd, const void* src, size_t len, int timeout_ms = 5000) {
  const auto* in = static_cast<const uint8_t*>(src);
  size_t sent = 0;
  while (sent < len) {
    if (timeout_ms >= 0) {
      pollfd pfd{};
      pfd.fd = fd;
      pfd.events = POLLOUT;
      const int pr = poll(&pfd, 1, timeout_ms);
      if (pr <= 0) {
        if (pr < 0 && errno == EINTR) continue;
        return false;
      }
    }
    const ssize_t n = send(fd, in + sent, len - sent, MSG_NOSIGNAL);
    if (n > 0) {
      sent += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && (errno == EINTR)) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
    return false;
  }
  return true;
}

inline bool ReadFrame(int fd, FrameHeader* hdr, std::vector<uint8_t>* payload,
                      int timeout_ms = 10000) {
  if (!ReadExact(fd, hdr, sizeof(FrameHeader), timeout_ms)) return false;
  if (hdr->magic[0] != kMagic0 || hdr->magic[1] != kMagic1) return false;
  if (hdr->payload_len > kMaxPayloadBytes) return false;
  payload->resize(hdr->payload_len);
  if (hdr->payload_len == 0) return true;
  return ReadExact(fd, payload->data(), hdr->payload_len, timeout_ms);
}

inline bool WriteFrame(int fd, FrameType type, const void* payload, uint32_t payload_len,
                       uint32_t generation = 0, uint32_t seq = 0, uint32_t trigger_seq = 0,
                       uint8_t flags = 0, int timeout_ms = 5000) {
  if (payload_len > kMaxPayloadBytes) return false;
  FrameHeader hdr{};
  hdr.type = static_cast<uint8_t>(type);
  hdr.flags = flags;
  hdr.generation = generation;
  hdr.seq = seq;
  hdr.trigger_seq = trigger_seq;
  hdr.payload_len = payload_len;
  if (!WriteExact(fd, &hdr, sizeof(hdr), timeout_ms)) return false;
  if (payload_len > 0 && payload != nullptr) {
    return WriteExact(fd, payload, payload_len, timeout_ms);
  }
  return true;
}

}  // namespace xiaoai_plus::bridge
