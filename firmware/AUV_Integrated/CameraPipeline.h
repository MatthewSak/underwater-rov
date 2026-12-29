#pragma once
#include <AuvCameraLink.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Master-only pipeline for the existing camera protocol. Wire must provide
// now(), exchange(command, startedAt), received(), publish(header, payload),
// error(), and requireFreshSession(). Its caller owns the SPI mutex from begin
// through finish. requireFreshSession() invalidates the host session and blocks
// non-STATUS traffic until new-session STATUS has discarded any uncertain lease.
// No buffers or frame-sized allocations are owned here.
namespace CameraPipeline {
namespace P = AuvCameraLink;
struct Chunk {
  uint32_t id = 0, total = 0, offset = 0;
  size_t size = 0;
};

inline uint32_t chunkCount(uint32_t bytes) {
  return bytes ? 1U + (bytes - 1U) / uint32_t(P::PAYLOAD_BYTES) : 0;
}

template <class Wire> class Reader {
 public:
  explicit Reader(Wire &wire) : wire_(wire) {}
  Reader(const Reader &) = delete;
  Reader &operator=(const Reader &) = delete;

  // firstRequest through firstRequest+chunkCount(total)+1 are reserved by the
  // caller before begin: chunk IDs, RELEASE, and optional speculative GET_FRAME.
  // Unused IDs are skipped on abort; IDs never repeat within a session.
  // A failed prime still needs finish: a timed-out command may have arrived.
  bool begin(uint32_t frame, uint32_t total, uint16_t width, uint16_t height,
             uint32_t session, uint32_t firstRequest, uint32_t frameTimeoutMs) {
    if (active_ || !frame || total < 4 || total > P::MAX_FRAME_BYTES ||
        !width || !height || !session || !firstRequest || !frameTimeoutMs ||
        firstRequest > UINT32_MAX - chunkCount(total) - 1U) return false;
    frame_ = frame; total_ = total; width_ = width; height_ = height;
    session_ = session; firstRequest_ = firstRequest;
    releaseRequest_ = firstRequest + chunkCount(total);
    offset_ = 0; failed_ = false; released_ = false; active_ = true;
    mode_ = P::Mode::unavailable; quality_ = 0;
    frameTimeoutMs_ = frameTimeoutMs; startedAt_ = wire_.now();
    if (!wire_.exchange(readCommand(0), startedAt_)) return fail();
    // The priming transaction receives an older response. It is deliberately
    // discarded, never published or copied to the viewer.
    return true;
  }

  bool next(Chunk &chunk, uint8_t *data, size_t capacity) {
    chunk = Chunk{};
    if (!active_ || failed_ || complete()) return false;
    const size_t count = expectedSize();
    if (!data || capacity < count || wire_.now() - startedAt_ >= frameTimeoutMs_)
      return fail();

    const uint32_t following = offset_ + uint32_t(count);
    P::Header outgoing;
    outgoing.session = session_;
    if (following < total_) outgoing = readCommand(following);
    // A final POLL clocks out the last chunk. Intermediate transactions send
    // READ_CHUNK N+1 while receiving READ_CHUNK N's immutable leased bytes.
    if (!wire_.exchange(outgoing, wire_.now())) return fail();
    P::Header reply;
    if (!P::decode(wire_.received(), P::PACKET_BYTES, reply) ||
        reply.kind != P::Kind::response || reply.op != P::Op::readChunk ||
        reply.result != P::Result::ok || reply.session != session_ ||
        reply.requestId != firstRequest_ + offset_ / uint32_t(P::PAYLOAD_BYTES) ||
        reply.frameId != frame_ || reply.frameBytes != total_ || reply.offset != offset_ ||
        reply.payloadBytes != count || reply.width != width_ || reply.height != height_ ||
        !P::validMode(reply.mode) || P::width(reply.mode) != width_ ||
        P::height(reply.mode) != height_ || reply.quality < 10 || reply.quality > 30 ||
        (mode_ != P::Mode::unavailable && (reply.mode != mode_ || reply.quality != quality_)))
      return fail();
    // A slow exchange may itself have crossed the whole-frame deadline.
    if (wire_.now() - startedAt_ >= frameTimeoutMs_) return fail();
    mode_ = reply.mode; quality_ = reply.quality;
    const uint8_t *payload = wire_.received() + P::HEADER_BYTES;
    memcpy(data, payload, count);
    wire_.publish(reply, payload);
    chunk.id = frame_; chunk.total = total_; chunk.offset = offset_; chunk.size = count;
    offset_ = following;
    return true;
  }

  bool complete() const { return active_ && !failed_ && offset_ == total_; }
  bool active() const { return active_; }

  // Discard any prefetched chunk while sending a newer RELEASE. Normally POLL
  // drains its acknowledgement, leaving IDLE queued. After a successfully sent
  // JPEG, prefetch=true instead sends GET_FRAME in that first ACK cell to start
  // the next capture sooner. The next normal RPC discards its queued response.
  // Early structural EOI may enable this even when raw complete() is false.
  // Always bounded by one 750-ms exchange window and four acknowledgement
  // polls. Failure is reported, never hidden; the peer's lease/link timeouts
  // remain the backstop when hardware is disconnected or replies are corrupt.
  bool finish(bool prefetch = false) {
    if (!active_) return released_;
    P::Header release;
    release.op = P::Op::release; release.session = session_;
    release.requestId = releaseRequest_; release.frameId = frame_;
    const uint32_t start = wire_.now();
    bool acknowledged = false;
    if (wire_.exchange(release, start)) {
      P::Header poll; poll.session = session_;
      for (unsigned tries = 0; tries < 4; ++tries) {
        P::Header outgoing = poll;
        if (prefetch && !failed_ && tries == 0) {
          outgoing.op = P::Op::getFrame;
          outgoing.requestId = releaseRequest_ + 1U;
        }
        // Only the first cell speculates. A corrupt ACK never replays a command.
        if (!wire_.exchange(outgoing, start)) break;
        P::Header reply;
        if (!P::decode(wire_.received(), P::PACKET_BYTES, reply)) continue;
        if (reply.kind != P::Kind::response || reply.session != session_ ||
            reply.requestId != releaseRequest_ || reply.op != P::Op::release) continue;
        acknowledged = reply.result == P::Result::ok && reply.payloadBytes == 0;
        if (acknowledged) wire_.publish(reply, wire_.received() + P::HEADER_BYTES);
        break;
      }
    }
    active_ = false; released_ = acknowledged;
    if (!acknowledged) {
      wire_.error();
      // GET_FRAME went out before RELEASE's result could be known. If release
      // did not execute it might have leased/reused a frame. Never let idle
      // STATUS keep such a hidden lease alive: the wrapper must recover with a
      // NEW session (camera discards its cache), not merely retry the old one.
      if (prefetch) wire_.requireFreshSession();
    }
    return acknowledged;
  }

 private:
  size_t expectedSize() const {
    const uint32_t remaining = total_ - offset_;
    return remaining < P::PAYLOAD_BYTES ? remaining : P::PAYLOAD_BYTES;
  }
  P::Header readCommand(uint32_t offset) const {
    P::Header command;
    command.op = P::Op::readChunk; command.session = session_;
    command.requestId = firstRequest_ + offset / uint32_t(P::PAYLOAD_BYTES);
    command.frameId = frame_; command.offset = offset;
    return command;
  }
  bool fail() {
    if (!failed_) wire_.error();
    failed_ = true;
    return false;
  }
  Wire &wire_;
  uint32_t frame_ = 0, total_ = 0, offset_ = 0, session_ = 0;
  uint32_t firstRequest_ = 0, releaseRequest_ = 0, startedAt_ = 0, frameTimeoutMs_ = 0;
  uint16_t width_ = 0, height_ = 0;
  P::Mode mode_ = P::Mode::unavailable;
  uint8_t quality_ = 0;
  bool active_ = false, failed_ = false, released_ = false;
};
}  // namespace CameraPipeline
