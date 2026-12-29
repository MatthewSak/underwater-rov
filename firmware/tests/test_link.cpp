#include "AuvLink.h"

#include <cstdlib>
#include <iostream>
#include <limits>
#include <string>

using namespace AuvLink;

#define CHECK(expression) do { if (!(expression)) { \
  std::cerr << __FILE__ << ':' << __LINE__ << ": " #expression "\n"; \
  std::exit(1); \
} } while (false)

static std::string frame(const std::string &payload) {
  char output[MAX_FRAME];
  const size_t n = encodeLine(payload.data(), payload.size(), output, sizeof(output));
  CHECK(n == payload.size() + 10);
  return std::string(output, n);
}

static DecodeResult feed(LineDecoder &decoder, const std::string &bytes) {
  DecodeResult result = DecodeResult::None;
  for (char byte : bytes) result = decoder.feed(byte);
  return result;
}

static Command command(uint32_t token, uint32_t seq = 1, uint32_t boot = 42) {
  Command c;
  c.bootId = boot;
  c.challengeId = token;
  c.sequence = seq;
  c.leftUs = 1200;
  c.rightUs = 1400;
  c.pump = true;
  return c;
}

static void idle(const SafetyGate &gate) {
  CHECK(gate.leftUs() == 1000);
  CHECK(gate.rightUs() == 1000);
  CHECK(!gate.pump());
  CHECK(!gate.active());
  CHECK(gate.challengeId() == 0);
}

static void testFraming() {
  CHECK(crc32("123456789", 9) == 0xcbf43926u);
  CHECK(frame("{}") == "{}*a3a6bf43\n");
  LineDecoder decoder;
  const std::string payload = "{\"value\":\"asterisk* and escaped \\n\"}";
  const std::string encoded = frame(payload);
  for (size_t i = 0; i + 1 < encoded.size(); ++i)
    CHECK(decoder.feed(encoded[i]) == DecodeResult::None);
  CHECK(decoder.feed('\n') == DecodeResult::Ready);
  CHECK(std::string(decoder.payload(), decoder.length()) == payload);

  std::string maxPayload(MAX_PAYLOAD, 'x');
  CHECK(feed(decoder, frame(maxPayload)) == DecodeResult::Ready);
  CHECK(decoder.length() == MAX_PAYLOAD);
  char buffer[MAX_FRAME];
  CHECK(encodeLine(maxPayload.data(), maxPayload.size(), buffer, sizeof(buffer) - 1) == 0);
  CHECK(encodeLine(maxPayload.data(), maxPayload.size() + 1, buffer, sizeof(buffer)) == 0);
  CHECK(encodeLine("", 0, buffer, sizeof(buffer)) == 0);
  CHECK(encodeLine(nullptr, 1, buffer, sizeof(buffer)) == 0);
  CHECK(encodeLine("x", 1, nullptr, sizeof(buffer)) == 0);
  for (char invalid : {'\n', '\r', '\0'}) {
    const char input[] = {'x', invalid, 'y'};
    CHECK(encodeLine(input, sizeof(input), buffer, sizeof(buffer)) == 0);
  }

  const std::string good = frame("{}");
  std::string corrupt = good;
  corrupt[0] = '[';
  CHECK(feed(decoder, corrupt) == DecodeResult::Error);
  CHECK(feed(decoder, good) == DecodeResult::Ready);
  std::string upper = good;
  for (char &c : upper) if (c >= 'a' && c <= 'f') c = char(c - 'a' + 'A');
  CHECK(feed(decoder, upper) == DecodeResult::Ready);
  std::string badHex = good;
  badHex[badHex.size() - 2] = 'g';
  CHECK(feed(decoder, badHex) == DecodeResult::Error);
  CHECK(feed(decoder, "\n") == DecodeResult::Error);
  CHECK(feed(decoder, "short\n") == DecodeResult::Error);
  for (char invalid : {'\r', '\0'}) {
    std::string bad = good;
    bad.insert(1, 1, invalid);
    CHECK(feed(decoder, bad) == DecodeResult::Error);
    CHECK(feed(decoder, good) == DecodeResult::Ready);
  }
  CHECK(feed(decoder, std::string(MAX_FRAME * 4, 'x')) == DecodeResult::None);
  CHECK(decoder.feed('\n') == DecodeResult::Error);
  CHECK(feed(decoder, good) == DecodeResult::Ready);
  feed(decoder, "partial");
  decoder.reset();
  CHECK(feed(decoder, good) == DecodeResult::Ready);
}

static void testStartupAndFreshness() {
  SafetyGate gate;
  gate.begin(42, 100);
  idle(gate);
  CHECK(!gate.ready(5099));
  CHECK(gate.ready(5100));
  auto token = gate.issueChallenge(5099);
  CHECK(gate.apply(command(token), 5099) == AcceptResult::Startup);
  idle(gate);
  CHECK(gate.apply(command(token), 5100) == AcceptResult::StaleChallenge);
  token = gate.issueChallenge(5100);
  CHECK(gate.apply(command(token), 5500) == AcceptResult::Accepted);
  CHECK(gate.active());
  CHECK(!gate.tick(5849));
  CHECK(gate.tick(5850));  // 750 ms after issuance, only 350 ms after receipt.
  idle(gate);
  CHECK(!gate.tick(5851));
  token = gate.issueChallenge(6000);
  CHECK(gate.apply(command(token, 2), 6401) == AcceptResult::StaleChallenge);
  idle(gate);

  token = gate.issueChallenge(7000);
  CHECK(gate.apply(command(token, 2), 7000) == AcceptResult::Accepted);
  CHECK(gate.apply(command(token, 3), 7400) == AcceptResult::Accepted);
  gate.issueChallenge(7490);  // Telemetry alone never renews the active lease.
  CHECK(!gate.tick(7749));
  CHECK(gate.tick(7750));  // Reusing a token cannot extend its original lease.
  idle(gate);
}

static void testRejectionStopsAndInvalidates() {
  SafetyGate gate;
  gate.begin(42, 0);
  uint32_t token = gate.issueChallenge(5000);
  CHECK(gate.apply(command(token, 10), 5000) == AcceptResult::Accepted);
  const uint32_t pending = gate.issueChallenge(5001);
  CHECK(gate.apply(command(pending, 11, 43), 5001) == AcceptResult::WrongBoot);
  idle(gate);
  CHECK(gate.apply(command(pending, 11), 5002) == AcceptResult::StaleChallenge);
  CHECK(gate.lastSequence() == 10);

  for (uint32_t replay : {0u, 9u, 10u}) {
    token = gate.issueChallenge(5100);
    CHECK(gate.apply(command(token, replay), 5100) == AcceptResult::Replay);
    idle(gate);
  }
  for (uint16_t bad : {uint16_t(0), uint16_t(999), uint16_t(1801), uint16_t(65535)}) {
    for (bool left : {false, true}) {
      token = gate.issueChallenge(5200);
      Command c = command(token, 11);
      if (left) c.leftUs = bad; else c.rightUs = bad;
      CHECK(gate.apply(c, 5200) == AcceptResult::Range);
      idle(gate);
    }
  }
  token = gate.issueChallenge(5300);
  Command boundaries = command(token, 11);
  boundaries.leftUs = 1000;
  boundaries.rightUs = 1800;
  CHECK(gate.apply(boundaries, 5300) == AcceptResult::Accepted);
  const auto beforeStop = gate.issueChallenge(5301);
  gate.stop();
  idle(gate);
  CHECK(gate.apply(command(beforeStop, 12), 5301) == AcceptResult::StaleChallenge);
  token = gate.issueChallenge(5400);
  CHECK(gate.apply(command(token, 12), 5400) == AcceptResult::Accepted);

  gate.begin(43, 6000);
  idle(gate);
  CHECK(gate.lastSequence() == 0);
  token = gate.issueChallenge(11000);
  CHECK(gate.apply(command(token, 1, 42), 11000) == AcceptResult::WrongBoot);
  token = gate.issueChallenge(11001);
  CHECK(gate.apply(command(token, 1, 43), 11001) == AcceptResult::Accepted);
}

static void testTokenWindowAndRollover() {
  SafetyGate gate;
  gate.begin(42, 0);
  const auto evicted = gate.issueChallenge(5000);
  for (uint32_t i = 1; i <= 8; ++i) gate.issueChallenge(5000 + i);
  CHECK(gate.apply(command(evicted), 5010) == AcceptResult::StaleChallenge);

  const uint32_t born = std::numeric_limits<uint32_t>::max() - 2000;
  gate.begin(42, born);
  CHECK(!gate.ready(born + 4999u));
  CHECK(gate.ready(born + 5000u));
  auto token = gate.issueChallenge(born + 5000u);
  CHECK(gate.apply(command(token), born + 5400u) == AcceptResult::Accepted);
  CHECK(!gate.tick(born + 5749u));
  CHECK(gate.tick(born + 5750u));
  idle(gate);

  const uint32_t nearWrap = std::numeric_limits<uint32_t>::max() - 200;
  gate.begin(42, nearWrap - 5000u);
  token = gate.issueChallenge(nearWrap);
  CHECK(gate.apply(command(token), nearWrap + 400u) == AcceptResult::Accepted);
  CHECK(!gate.tick(nearWrap + 749u));
  CHECK(gate.tick(nearWrap + 750u));
  idle(gate);
}

int main() {
  testFraming();
  testStartupAndFreshness();
  testRejectionStopsAndInvalidates();
  testTokenWindowAndRollover();
  std::cout << "C++ framing and SafetyGate regressions passed\n";
}
