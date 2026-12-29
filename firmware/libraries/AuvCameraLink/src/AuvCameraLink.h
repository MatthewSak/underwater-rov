#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Wire format, not a C/C++ struct dump. All integers are little-endian. Every
// transaction is exactly4096 bytes, mode1, MSB-first, initially4MHz. Commands
// are header-only. The response to a command is returned in the NEXT transfer:
// send command, awaitREADY, sendPOLL to receive response. POLL producesIDLE.
// READY is set only once a transaction is installed in hardware, cleared on
// completion. One master task/mutex must own a whole command+POLL exchange.
namespace AuvCameraLink {
constexpr size_t PACKET_BYTES = 4096;
constexpr size_t HEADER_BYTES = 64;
constexpr size_t PAYLOAD_BYTES = PACKET_BYTES - HEADER_BYTES;
constexpr uint32_t MAX_FRAME_BYTES = 384U * 1024U;
constexpr uint32_t MAGIC = 0x314d4341U;  // ASCII ACM1 on the wire.
constexpr uint8_t VERSION = 1;
constexpr uint32_t LINK_TIMEOUT_MS = 2000;
constexpr uint32_t LEASE_TIMEOUT_MS = 20000;
enum class Kind : uint8_t { command = 1, response = 2 };
enum class Op : uint8_t { poll = 0, status = 1, getFrame = 2, readChunk = 3,
                         release = 4, configure = 5 };
enum class Result : uint8_t { ok = 0, busy = 1, invalid = 2, unavailable = 3,
                             stale = 4, failure = 5, idle = 6 };
enum class Mode : uint8_t { unavailable = 0, qvga = 1, vga = 2, svga = 3,
                           xga = 4, sxga = 5, uxga = 6 };
enum CommandFlag : uint16_t { hasMode = 1, hasQuality = 2, hasLamp = 4, lampOn = 8 };
enum StatusFlag : uint16_t { initialized = 1, configurationValid = 2,
    transitioning = 4, configurationFailed = 8, lampIsOn = 16, psram = 32,
    allocationFallback = 64, transportReady = 128, frameLeased = 256 };

struct Header {
  Kind kind = Kind::command;
  Op op = Op::poll;
  Result result = Result::ok;
  uint32_t session = 0, requestId = 0, frameId = 0, frameBytes = 0, offset = 0;
  uint16_t payloadBytes = 0, flags = 0, width = 0, height = 0;
  Mode mode = Mode::unavailable;
  uint8_t quality = 0;
  Mode maximumMode = Mode::unavailable, requestedMode = Mode::unavailable;
  uint8_t requestedQuality = 0, frameBuffers = 0;
  uint16_t sensorPid = 0;
  uint32_t requestedRevision = 0, processedRevision = 0, appliedRevision = 0;
};

inline uint16_t get16(const uint8_t *p) { return uint16_t(p[0]) | (uint16_t(p[1]) << 8); }
inline uint32_t get32(const uint8_t *p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
inline void put16(uint8_t *p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
inline void put32(uint8_t *p, uint32_t v) {
  p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);
}
inline uint32_t crc32(const uint8_t *p, size_t n) {
  // Same reflected CRC-32/ISO-HDLC polynomial, initial value and final XOR as
  // the original bitwise implementation. Two 4-bit steps replace eight 1-bit
  // steps per byte; only 64 bytes of read-only table, no aligned loads or heap.
  // Existing camera firmware may keep the bitwise code: wire CRCs are identical.
  static const uint32_t nibble[16] = {
    0x00000000U, 0x1db71064U, 0x3b6e20c8U, 0x26d930acU,
    0x76dc4190U, 0x6b6b51f4U, 0x4db26158U, 0x5005713cU,
    0xedb88320U, 0xf00f9344U, 0xd6d6a3e8U, 0xcb61b38cU,
    0x9b64c2b0U, 0x86d3d2d4U, 0xa00ae278U, 0xbdbdf21cU
  };
  uint32_t crc = 0xffffffffU;
  for (size_t i = 0; i < n; ++i) {
    crc ^= p[i];
    crc = (crc >> 4) ^ nibble[crc & 15U];
    crc = (crc >> 4) ^ nibble[crc & 15U];
  }
  return ~crc;
}
inline bool validMode(Mode mode) { return mode >= Mode::qvga && mode <= Mode::uxga; }
inline const char *modeName(Mode mode) {
  switch (mode) {
    case Mode::qvga: return "qvga"; case Mode::vga: return "vga";
    case Mode::svga: return "svga"; case Mode::xga: return "xga";
    case Mode::sxga: return "sxga"; case Mode::uxga: return "uxga";
    default: return "unavailable";
  }
}
inline Mode parseMode(const char *name) {
  if (name) for (uint8_t n = 1; n <= 6; ++n)
    if (strcmp(name, modeName(static_cast<Mode>(n))) == 0) return static_cast<Mode>(n);
  return Mode::unavailable;
}
inline uint16_t width(Mode mode) {
  const uint16_t values[] = {0, 320, 640, 800, 1024, 1280, 1600};
  return static_cast<uint8_t>(mode) <= 6 ? values[static_cast<uint8_t>(mode)] : 0;
}
inline uint16_t height(Mode mode) {
  const uint16_t values[] = {0, 240, 480, 600, 768, 1024, 1200};
  return static_cast<uint8_t>(mode) <= 6 ? values[static_cast<uint8_t>(mode)] : 0;
}

// payload may point at packet+HEADER_BYTES. Zero unused bytes before framing;
// decode rejects nonzero padding, protecting commands without a payload too.
inline bool encode(uint8_t *packet, const Header &h, const uint8_t *payload = nullptr) {
  if (!packet || h.payloadBytes > PAYLOAD_BYTES || (h.payloadBytes && !payload)) return false;
  if (h.payloadBytes) memmove(packet + HEADER_BYTES, payload, h.payloadBytes);
  memset(packet, 0, HEADER_BYTES);
  memset(packet + HEADER_BYTES + h.payloadBytes, 0, PAYLOAD_BYTES - h.payloadBytes);
  put32(packet, MAGIC); packet[4] = VERSION;
  packet[5] = uint8_t(h.kind); packet[6] = uint8_t(h.op); packet[7] = uint8_t(h.result);
  put32(packet + 8, h.session); put32(packet + 12, h.requestId);
  put32(packet + 16, h.frameId); put32(packet + 20, h.frameBytes); put32(packet + 24, h.offset);
  put16(packet + 28, h.payloadBytes); put16(packet + 30, h.flags);
  put16(packet + 32, h.width); put16(packet + 34, h.height);
  packet[36] = uint8_t(h.mode); packet[37] = h.quality;
  packet[38] = uint8_t(h.maximumMode); packet[39] = uint8_t(h.requestedMode);
  packet[40] = h.requestedQuality; packet[41] = h.frameBuffers; put16(packet + 42, h.sensorPid);
  put32(packet + 44, h.requestedRevision); put32(packet + 48, h.processedRevision);
  put32(packet + 52, h.appliedRevision);
  put32(packet + 56, crc32(packet + HEADER_BYTES, h.payloadBytes));
  put32(packet + 60, crc32(packet, 60));
  return true;
}

inline bool decode(const uint8_t *packet, size_t count, Header &h) {
  h = Header{};
  if (!packet || count != PACKET_BYTES || get32(packet) != MAGIC || packet[4] != VERSION ||
      packet[5] < 1 || packet[5] > 2 || packet[6] > 5 || packet[7] > 6 ||
      packet[36] > 6 || packet[38] > 6 || packet[39] > 6 ||
      get32(packet + 60) != crc32(packet, 60)) return false;
  const uint16_t length = get16(packet + 28);
  if (length > PAYLOAD_BYTES || get32(packet + 56) != crc32(packet + HEADER_BYTES, length)) return false;
  for (size_t n = HEADER_BYTES + length; n < PACKET_BYTES; ++n) if (packet[n]) return false;
  h.kind = Kind(packet[5]); h.op = Op(packet[6]); h.result = Result(packet[7]);
  h.session = get32(packet + 8); h.requestId = get32(packet + 12);
  h.frameId = get32(packet + 16); h.frameBytes = get32(packet + 20); h.offset = get32(packet + 24);
  h.payloadBytes = length; h.flags = get16(packet + 30);
  h.width = get16(packet + 32); h.height = get16(packet + 34);
  h.mode = Mode(packet[36]); h.quality = packet[37]; h.maximumMode = Mode(packet[38]);
  h.requestedMode = Mode(packet[39]); h.requestedQuality = packet[40]; h.frameBuffers = packet[41];
  h.sensorPid = get16(packet + 42); h.requestedRevision = get32(packet + 44);
  h.processedRevision = get32(packet + 48); h.appliedRevision = get32(packet + 52);
  return true;
}

// Reject flags/metadata in commands that a sender should never populate. All
// non-POLL commands need a nonzero monotonic requestId and nonzero session.
inline bool validCommand(const Header &h) {
  if (h.kind != Kind::command || h.result != Result::ok || !h.session || h.payloadBytes ||
      h.frameBytes || h.width || h.height || h.maximumMode != Mode::unavailable ||
      h.requestedMode != Mode::unavailable || h.requestedQuality || h.frameBuffers || h.sensorPid ||
      h.requestedRevision || h.processedRevision || h.appliedRevision) return false;
  if (h.op != Op::poll && !h.requestId) return false;
  if (h.op == Op::configure) {
    if (!(h.flags & (hasMode | hasQuality | hasLamp)) || (h.flags & ~uint16_t(15)) ||
        ((h.flags & lampOn) && !(h.flags & hasLamp)) || h.frameId || h.offset) return false;
    if ((h.flags & hasMode) ? !validMode(h.mode) : h.mode != Mode::unavailable) return false;
    if ((h.flags & hasQuality) ? h.quality < 10 || h.quality > 30 : h.quality != 0) return false;
    return true;
  }
  if (h.flags || h.mode != Mode::unavailable || h.quality) return false;
  if (h.op == Op::readChunk) return h.frameId && h.offset < MAX_FRAME_BYTES;
  if (h.op == Op::release) return h.frameId && !h.offset;
  return !h.frameId && !h.offset;
}

// STATUS response has24 payload bytes, six little-endian uint32_t values:
// bootId, uptimeMs, cameraErrors, capturedFrames, configurationEpoch, frameAgeMs.
// UINT32_MAX frameAgeMs means unavailable. Frame and chunk headers describe the
// LEASED frame, which may predate a current setting request. Header revisions
// always describe current camera configuration acknowledgement, not frame age.
constexpr size_t STATUS_BYTES = 24;
}  // namespace AuvCameraLink
