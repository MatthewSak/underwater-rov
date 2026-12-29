#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace AuvLink {
constexpr size_t MAX_PAYLOAD = 3072;
constexpr size_t MAX_FRAME = MAX_PAYLOAD + 10;  // JSON + '*' + 8 hex + LF
constexpr uint32_t BAUD = 460800;

inline uint32_t crc32(const char *data, size_t length) {
  uint32_t crc = 0xffffffffu;
  for (size_t i = 0; i < length; ++i) {
    crc ^= static_cast<uint8_t>(data[i]);
    for (unsigned j = 0; j < 8; ++j)
      crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
  }
  return crc ^ 0xffffffffu;
}

inline size_t encodeLine(const char *payload, size_t length, char *out, size_t capacity) {
  if (!payload || !out || !length || length > MAX_PAYLOAD || capacity < length + 10)
    return 0;
  for (size_t i = 0; i < length; ++i)
    if (payload[i] == '\n' || payload[i] == '\r' || payload[i] == '\0') return 0;
  const uint32_t crc = crc32(payload, length);
  memcpy(out, payload, length);
  out[length] = '*';
  constexpr char HEX_DIGITS[] = "0123456789abcdef";
  for (unsigned i = 0; i < 8; ++i) out[length + 1 + i] = HEX_DIGITS[(crc >> (28 - 4 * i)) & 15];
  out[length + 9] = '\n';
  return length + 10;
}

enum class DecodeResult { None, Ready, Error };

class LineDecoder {
 public:
  void reset() { used_ = length_ = 0; dropping_ = false; }
  DecodeResult feed(char value) {
    if (value != '\n') {
      if (dropping_) return DecodeResult::None;
      if (value == '\0' || value == '\r' || used_ >= MAX_FRAME - 1) {
        dropping_ = true;
        return DecodeResult::None;
      }
      buffer_[used_++] = value;
      return DecodeResult::None;
    }
    const size_t received = used_;
    used_ = 0;
    if (dropping_) { dropping_ = false; return DecodeResult::Error; }
    if (received < 10 || buffer_[received - 9] != '*') return DecodeResult::Error;
    const size_t n = received - 9;
    uint32_t expected = 0;
    for (size_t i = received - 8; i < received; ++i) {
      const char c = buffer_[i];
      unsigned digit;
      if (c >= '0' && c <= '9') digit = c - '0';
      else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
      else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
      else return DecodeResult::Error;
      expected = (expected << 4) | digit;
    }
    if (crc32(buffer_, n) != expected) return DecodeResult::Error;
    buffer_[n] = '\0';
    length_ = n;
    return DecodeResult::Ready;
  }
  const char *payload() const { return buffer_; }
  size_t length() const { return length_; }
 private:
  char buffer_[MAX_FRAME] = {};
  size_t used_ = 0, length_ = 0;
  bool dropping_ = false;
};

constexpr uint32_t STARTUP_MS = 5000;
constexpr uint32_t CHALLENGE_MAX_AGE_MS = 400;
constexpr uint32_t OUTPUT_LEASE_MS = 750;
struct Command {
  uint32_t bootId = 0, challengeId = 0, sequence = 0;
  uint16_t leftUs = 1000, rightUs = 1000;
  bool pump = false;
};
enum class AcceptResult { Accepted, Startup, WrongBoot, StaleChallenge, Replay, Range };
inline const char *resultName(AcceptResult r) {
  switch (r) {
    case AcceptResult::Accepted: return "accepted";
    case AcceptResult::Startup: return "startup_gate";
    case AcceptResult::WrongBoot: return "wrong_boot";
    case AcceptResult::StaleChallenge: return "stale_challenge";
    case AcceptResult::Replay: return "replayed_sequence";
    case AcceptResult::Range: return "out_of_range";
  }
  return "invalid";
}

// All calls and physical actuator writes belong to ONE control task. The
// camera does not use this class: it remains an opaque byte transport.
class SafetyGate {
 public:
  void begin(uint32_t bootId, uint32_t now) {
    boot_ = bootId ? bootId : 1;
    born_ = now;
    sequence_ = challengeCounter_ = lastChallenge_ = 0;
    next_ = 0;
    stop();
  }
  uint32_t issueChallenge(uint32_t now) {
    if (++challengeCounter_ == 0) ++challengeCounter_;
    tokens_[next_] = Token{challengeCounter_, now, true};
    next_ = (next_ + 1) % 8;
    return lastChallenge_ = challengeCounter_;
  }
  bool ready(uint32_t now) const { return uint32_t(now - born_) >= STARTUP_MS; }
  AcceptResult apply(const Command &c, uint32_t now) {
    const AcceptResult result = validate(c, now, true);
    if (result != AcceptResult::Accepted) { stop(); return result; }
    const Token *token = findToken(c.challengeId);
    sequence_ = c.sequence;
    left_ = c.leftUs;
    right_ = c.rightUs;
    pump_ = c.pump;
    // Lease starts when the controller issued the token, NOT on delayed receipt.
    leaseIssuedAt_ = token->issuedAt;
    lease_ = true;
    return result;
  }
  // Explicit non-actuating commissioning authority. It can configure a device
  // during the startup gate, but can never start/renew an output lease. Both
  // successful and failed attempts invalidate existing command challenges.
  AcceptResult authorizeConfiguration(const Command &c, uint32_t now) {
    AcceptResult result = validate(c, now, false);
    if (result == AcceptResult::Accepted &&
        (c.leftUs != 1000 || c.rightUs != 1000 || c.pump)) result = AcceptResult::Range;
    if (result == AcceptResult::Accepted) sequence_ = c.sequence;
    stop();
    return result;
  }
  bool tick(uint32_t now) {
    if (!lease_ || uint32_t(now - leaseIssuedAt_) < OUTPUT_LEASE_MS) return false;
    stop();
    return true;
  }
  void stop() {
    left_ = right_ = 1000;
    pump_ = lease_ = false;
    lastChallenge_ = 0;
    for (auto &token : tokens_) token.valid = false;
  }
  uint32_t bootId() const { return boot_; }
  uint32_t challengeId() const { return lastChallenge_; }
  uint32_t lastSequence() const { return sequence_; }
  uint16_t leftUs() const { return left_; }
  uint16_t rightUs() const { return right_; }
  bool pump() const { return pump_; }
  bool active() const { return left_ != 1000 || right_ != 1000 || pump_; }
 private:
  struct Token { uint32_t id = 0, issuedAt = 0; bool valid = false; };
  const Token *findToken(uint32_t id) const {
    for (const auto &candidate : tokens_)
      if (candidate.valid && candidate.id == id) return &candidate;
    return nullptr;
  }
  AcceptResult validate(const Command &c, uint32_t now, bool startup) const {
    const Token *token = findToken(c.challengeId);
    if (startup && !ready(now)) return AcceptResult::Startup;
    if (c.bootId != boot_) return AcceptResult::WrongBoot;
    if (!token || uint32_t(now - token->issuedAt) > CHALLENGE_MAX_AGE_MS)
      return AcceptResult::StaleChallenge;
    if (c.sequence == 0 || c.sequence <= sequence_) return AcceptResult::Replay;
    if (c.leftUs < 1000 || c.leftUs > 1800 || c.rightUs < 1000 || c.rightUs > 1800)
      return AcceptResult::Range;
    return AcceptResult::Accepted;
  }
  Token tokens_[8];
  size_t next_ = 0;
  uint32_t boot_ = 1, born_ = 0, sequence_ = 0, challengeCounter_ = 0;
  uint32_t lastChallenge_ = 0, leaseIssuedAt_ = 0;
  uint16_t left_ = 1000, right_ = 1000;
  bool pump_ = false, lease_ = false;
};
}  // namespace AuvLink
