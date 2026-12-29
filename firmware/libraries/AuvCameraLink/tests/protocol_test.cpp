#include <AuvCameraLink.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
namespace P = AuvCameraLink;
static unsigned checks = 0;
static void require(bool value, const char *label) {
  ++checks;
  if (!value) { std::fprintf(stderr, "FAIL: %s\n", label); std::exit(1); }
}
int main() {
  require(P::crc32(reinterpret_cast<const uint8_t *>("123456789"), 9) == 0xcbf43926U, "CRC32 check vector");
  require(P::crc32(nullptr, 0) == 0, "empty CRC");
  std::vector<uint8_t> packet(P::PACKET_BYTES), backup(P::PACKET_BYTES);
  P::Header h, parsed;
  h.session = 0x10203040; h.requestId = 1; h.op = P::Op::status;
  require(P::validCommand(h), "status command");
  require(P::encode(packet.data(), h), "encode status");
  require(P::decode(packet.data(), packet.size(), parsed), "decode status");
  require(parsed.session == h.session && parsed.requestId == h.requestId && parsed.op == h.op,
      "fields roundtrip");
  require(packet[8] == 0x40 && packet[9] == 0x30 && packet[10] == 0x20 && packet[11] == 0x10,
      "little-endian format");
  require(!P::decode(nullptr, P::PACKET_BYTES, parsed), "null decode");
  require(!P::decode(packet.data(), P::PACKET_BYTES - 1, parsed), "short transfer");
  require(!P::decode(packet.data(), P::PACKET_BYTES + 1, parsed), "long transfer");
  backup = packet;
  for (size_t n = 0; n < packet.size(); ++n) {
    packet = backup; packet[n] ^= 1;
    require(!P::decode(packet.data(), packet.size(), parsed), "corruption of any command byte");
  }
  h.kind = P::Kind::response; h.op = P::Op::readChunk;
  h.frameId = 91; h.frameBytes = 10000; h.offset = 4032; h.payloadBytes = P::PAYLOAD_BYTES;
  h.mode = P::Mode::vga; h.quality = 12; h.width = 640; h.height = 480;
  h.maximumMode = P::Mode::uxga; h.requestedMode = P::Mode::svga; h.requestedQuality = 15;
  h.frameBuffers = 2; h.sensorPid = 0x3660; h.flags = P::initialized | P::configurationValid;
  h.requestedRevision = 0xffffffff; h.processedRevision = 0xfffffffe; h.appliedRevision = 72;
  std::vector<uint8_t> payload(P::PAYLOAD_BYTES);
  for (size_t n = 0; n < payload.size(); ++n) payload[n] = uint8_t(n * 13);
  require(P::encode(packet.data(), h, payload.data()), "encode full payload");
  require(P::decode(packet.data(), packet.size(), parsed), "decode full payload");
  require(parsed.offset == 4032 && parsed.frameBytes == 10000 && parsed.payloadBytes == payload.size() &&
      parsed.sensorPid == 0x3660 && parsed.maximumMode == P::Mode::uxga &&
      parsed.requestedRevision == 0xffffffff && parsed.appliedRevision == 72,
      "response metadata roundtrip");
  require(std::memcmp(packet.data() + P::HEADER_BYTES, payload.data(), payload.size()) == 0, "payload roundtrip");
  backup = packet;
  for (size_t n = P::HEADER_BYTES; n < packet.size(); ++n) {
    packet = backup; packet[n] ^= 0x80;
    require(!P::decode(packet.data(), packet.size(), parsed), "corruption of any image payload byte");
  }
  packet = backup;
  require(P::encode(packet.data(), h, packet.data() + P::HEADER_BYTES), "encode permits payload alias");
  require(P::decode(packet.data(), packet.size(), parsed), "aliased payload intact");
  h.payloadBytes = P::PAYLOAD_BYTES + 1;
  require(!P::encode(packet.data(), h, payload.data()), "oversize payload refused");
  h.payloadBytes = 1;
  require(!P::encode(packet.data(), h), "null payload refused");
  h = P::Header{}; h.session = 3; h.requestId = 5; h.op = P::Op::configure;
  h.flags = P::hasLamp | P::lampOn;
  require(P::validCommand(h), "lamp only");
  h.flags = P::hasMode; h.mode = P::Mode::uxga;
  require(P::validCommand(h), "mode only");
  h.flags = P::hasQuality; h.mode = P::Mode::unavailable;
  for (unsigned q = 0; q <= 255; ++q) {
    h.quality = uint8_t(q);
    require(P::validCommand(h) == (q >= 10 && q <= 30), "strict quality limits");
  }
  h.quality = 0; h.flags = P::hasLamp;
  require(P::validCommand(h), "explicit lamp off");
  h.flags = P::lampOn; require(!P::validCommand(h), "lamp value without presence refused");
  h.flags = P::hasLamp | 16; require(!P::validCommand(h), "unknown config flag refused");
  h.flags = 0; require(!P::validCommand(h), "empty configuration refused");
  h = P::Header{}; h.session = 3; h.requestId = 5; h.op = P::Op::readChunk; h.frameId = 8;
  require(P::validCommand(h), "chunk start");
  h.offset = P::MAX_FRAME_BYTES - 1; require(P::validCommand(h), "last legal chunk offset");
  h.offset = P::MAX_FRAME_BYTES; require(!P::validCommand(h), "oversize chunk offset");
  h.offset = 0; h.frameId = 0; require(!P::validCommand(h), "chunk needs frame id");
  h.frameId = 8; h.op = P::Op::release;
  require(P::validCommand(h), "release frame");
  h.offset = 1; require(!P::validCommand(h), "release cannot carry offset");
  h = P::Header{}; h.session = 3;
  require(P::validCommand(h), "poll may have zero request id");
  h.op = P::Op::status; require(!P::validCommand(h), "action needs request id");
  h.requestId = 8; h.session = 0; require(!P::validCommand(h), "session must be nonzero");
  h.session = 3; h.payloadBytes = 1; require(!P::validCommand(h), "commands have no payload");
  for (uint8_t n = 1; n <= 6; ++n) {
    const auto mode = static_cast<P::Mode>(n);
    require(P::validMode(mode) && P::parseMode(P::modeName(mode)) == mode && P::width(mode) && P::height(mode),
        "all supported modes");
  }
  require(P::parseMode(nullptr) == P::Mode::unavailable && P::parseMode("1080p") == P::Mode::unavailable,
      "unsupported mode refused");
  std::printf("PASS: %u protocol checks\n", checks);
}
