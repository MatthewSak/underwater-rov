#pragma once
#include <Arduino.h>
#include <SPI.h>
#include <AuvCameraLink.h>
#include <atomic>
#include "driver/gpio.h"
#include "esp_system.h"
#include "freertos/semphr.h"
#include "BenchConfig.h"
#include "CameraPipeline.h"
#include "CameraStartupProfile.h"
#include "../AUV_CameraBridge/CameraProtocol.h"

namespace CameraClient {
namespace P = AuvCameraLink;
using Mode = AuvCameraProtocol::Mode;
struct State {
  Mode mode = Mode::unavailable, requestedMode = Mode::unavailable, maximum = Mode::unavailable;
  uint8_t quality = 0, requestedQuality = 12, buffers = 0;
  uint16_t sensorPid = 0;
  bool initialized = false, valid = false, failed = false, pending = false;
  bool psram = false, lamp = false, allocationFallback = false, hasReply = false;
  uint32_t requestedRevision = 0, processedRevision = 0, appliedRevision = 0;
  uint32_t epoch = 0, lastReplyAt = 0, cameraErrors = 0, transportErrors = 0;
  uint32_t cameraBootId = 0;
  bool startupProfileAttempted = false, startupProfilePending = false;
  bool startupProfileConfirmed = false, startupProfileFailed = false;
};
struct Frame { uint32_t id = 0, total = 0; uint16_t width = 0, height = 0; };
struct Chunk { uint32_t id = 0, total = 0, offset = 0; size_t size = 0; };
enum class RequestResult { accepted, invalid, unavailable };

namespace detail {
static SPIClass cameraSpi(HSPI);
static SemaphoreHandle_t rpcMutex = nullptr, maintenanceMutex = nullptr;
static portMUX_TYPE stateMux = portMUX_INITIALIZER_UNLOCKED;
static State state;
static AuvCameraProtocol::Request pending;
static uint32_t pendingGeneration = 0;
static bool hasPending = false, requestFailed = false;
static CameraStartupProfile::Policy startupProfile;
static std::atomic<bool> started{false}, viewing{false}, ethernetUp{false};
static std::atomic<bool> needsFreshStatus{false};
static std::atomic<uint32_t> recoveryGeneration{0};
static uint32_t session = 0, sequence = 0, lastStatusAt = 0;
// Only accessed while rpcMutex is held. No heap growth with frame size.
alignas(4) static uint8_t tx[P::PACKET_BYTES], rx[P::PACKET_BYTES];

inline void error() {
  portENTER_CRITICAL(&stateMux); ++state.transportErrors; portEXIT_CRITICAL(&stateMux);
}
// Called only while rpcMutex is owned, after an uncertain prefetched RELEASE.
// A new-session STATUS is the unchanged camera's explicit cache/lease reset.
// Do not silently retry lamp-ON or issue another GET_FRAME in the old session.
inline void requireFreshSession() {
  const uint32_t previous = session;
  session = esp_random();
  if (!session || session == previous) session = previous == UINT32_MAX ? 1U : previous + 1U;
  sequence = 0;
  needsFreshStatus.store(true);
  recoveryGeneration.fetch_add(1);
  portENTER_CRITICAL(&stateMux);
  state.hasReply = false;
  if (hasPending && pending.hasLamp && pending.lamp) {
    pending.lamp = false; ++pendingGeneration;
    state.pending = true;
  }
  portEXIT_CRITICAL(&stateMux);
}
// Caller holds stateMux. Profile bookkeeping must never issue a nested RPC.
inline void publishStartupProfile() {
  state.cameraBootId = startupProfile.bootId();
  state.startupProfileAttempted = startupProfile.attempted();
  state.startupProfilePending = startupProfile.pending();
  state.startupProfileConfirmed = startupProfile.confirmed();
  state.startupProfileFailed = startupProfile.failed();
}
inline bool exchange(const P::Header &command, uint32_t startedAt) {
  if (!P::encode(tx, command)) return false;
  while (!digitalRead(BenchConfig::CAMERA_READY)) {
    if (millis() - startedAt >= 750) return false;
    delay(1);
  }
  if (millis() - startedAt >= 750) return false;
  cameraSpi.beginTransaction(SPISettings(BenchConfig::CAMERA_SPI_HZ, MSBFIRST, SPI_MODE1));
  digitalWrite(BenchConfig::CAMERA_CS, LOW);
  cameraSpi.transferBytes(tx, rx, P::PACKET_BYTES);
  digitalWrite(BenchConfig::CAMERA_CS, HIGH);
  cameraSpi.endTransaction();
  // Let the slave complete its callback and minimum 1-ms READY-low interval.
  // CRC and request/session matching remain authoritative, even if a wire is
  // disconnected or ROM UART output briefly appears on the READY pin.
  delay(2);
  return true;
}

inline void publish(const P::Header &h, const uint8_t *payload) {
  portENTER_CRITICAL(&stateMux);
  state.hasReply = true; state.lastReplyAt = millis();
  if (h.op == P::Op::status || h.op == P::Op::configure) {
    state.mode = Mode(h.mode); state.requestedMode = Mode(h.requestedMode);
    state.maximum = Mode(h.maximumMode);
    state.quality = h.quality; state.requestedQuality = h.requestedQuality;
    state.buffers = h.frameBuffers; state.sensorPid = h.sensorPid;
    state.initialized = h.flags & P::initialized;
    state.valid = h.flags & P::configurationValid;
    state.failed = requestFailed || (h.flags & P::configurationFailed);
    state.psram = h.flags & P::psram; state.lamp = h.flags & P::lampIsOn;
    state.allocationFallback = h.flags & P::allocationFallback;
    state.requestedRevision = h.requestedRevision;
    state.processedRevision = h.processedRevision;
    state.appliedRevision = h.appliedRevision;
    state.pending = hasPending || (h.flags & P::transitioning) ||
        h.requestedRevision != h.processedRevision;
    if (h.op == P::Op::status && h.payloadBytes == P::STATUS_BYTES) {
      state.cameraErrors = P::get32(payload + 8);
      state.epoch = P::get32(payload + 16);
      CameraStartupProfile::Status observed;
      observed.bootId = P::get32(payload);
      observed.initialized = state.initialized; observed.valid = state.valid;
      observed.transitioning = h.flags & P::transitioning;
      observed.failed = h.flags & P::configurationFailed;
      observed.active = h.mode; observed.requested = h.requestedMode;
      observed.maximum = h.maximumMode; observed.quality = h.quality;
      observed.requestedQuality = h.requestedQuality;
      observed.requestedRevision = h.requestedRevision;
      observed.processedRevision = h.processedRevision;
      observed.appliedRevision = h.appliedRevision;
      if (startupProfile.status(observed, millis())) {
        // A real camera reboot already turned the lamp OFF. Never replay an
        // ON request left over from its previous boot; an OFF is harmless.
        if (hasPending && pending.hasLamp && pending.lamp) {
          pending.lamp = false; ++pendingGeneration;
        }
        requestFailed = false;
        state.failed = h.flags & P::configurationFailed;
      }
      if (hasPending && (pending.hasMode || pending.hasQuality))
        startupProfile.userImageRequest();
      publishStartupProfile();
    }
  }
  portEXIT_CRITICAL(&stateMux);
}

inline bool rpc(P::Header command, P::Header &reply, uint8_t *payload = nullptr,
                size_t capacity = 0) {
  if (!started.load() || xSemaphoreTake(rpcMutex, pdMS_TO_TICKS(1000)) != pdTRUE) return false;
  if (needsFreshStatus.load() && command.op != P::Op::status) {
    xSemaphoreGive(rpcMutex); return false;
  }
  if (++sequence == 0) { sequence = 1; session = esp_random(); if (!session) session = 1; }
  command.kind = P::Kind::command; command.session = session; command.requestId = sequence;
  const uint32_t startedAt = millis();
  bool ok = exchange(command, startedAt);
  P::Header poll; poll.session = session;
  // There is one queued slave transaction and one response of latency. Extra
  // POLLs can drain a stale response after a prior interrupted exchange.
  bool matched = false;
  for (unsigned tries = 0; ok && tries < 4; ++tries) {
    ok = exchange(poll, startedAt);
    if (!ok) break;
    P::Header received;
    if (!P::decode(rx, sizeof(rx), received)) { ok = false; break; }
    if (received.kind != P::Kind::response || received.session != session ||
        received.requestId != command.requestId || received.op != command.op) continue;
    if (received.payloadBytes > capacity || (received.payloadBytes && !payload)) {
      ok = false; break;
    }
    reply = received;
    if (received.payloadBytes) memcpy(payload, rx + P::HEADER_BYTES, received.payloadBytes);
    publish(received, rx + P::HEADER_BYTES);
    if (command.op == P::Op::status && received.result == P::Result::ok &&
        received.payloadBytes == P::STATUS_BYTES) needsFreshStatus.store(false);
    matched = true; break;
  }
  xSemaphoreGive(rpcMutex);
  if (!ok || !matched) error();
  return ok && matched;
}
}

inline State snapshot() {
  portENTER_CRITICAL(&detail::stateMux);
  State s = detail::state;
  portEXIT_CRITICAL(&detail::stateMux);
  return s;
}
inline bool live(const State &s) {
  return detail::started.load() && !detail::needsFreshStatus.load() &&
      s.hasReply && uint32_t(millis() - s.lastReplyAt) <= 2000;
}
inline void setViewing(bool value) { detail::viewing.store(value); }

inline bool begin() {
  if (!BenchConfig::CAMERA_WIRING_CONFIRMED) return false;
  detail::rpcMutex = xSemaphoreCreateMutex();
  detail::maintenanceMutex = xSemaphoreCreateMutex();
  if (!detail::rpcMutex || !detail::maintenanceMutex) return false;
  gpio_set_level(static_cast<gpio_num_t>(BenchConfig::CAMERA_CS), 1);
  pinMode(BenchConfig::CAMERA_CS, OUTPUT); digitalWrite(BenchConfig::CAMERA_CS, HIGH);
  // GPIO34/35 have no internal pulls. Use external 3.3-V-compatible wiring;
  // GPIO35 is only READY input and must not be connected to a 5-V signal.
  pinMode(BenchConfig::CAMERA_READY, INPUT);
  const bool ok = detail::cameraSpi.begin(BenchConfig::CAMERA_SCK, BenchConfig::CAMERA_MISO,
      BenchConfig::CAMERA_MOSI, BenchConfig::CAMERA_CS);
  detail::session = esp_random(); if (!detail::session) detail::session = 1;
  detail::lastStatusAt = millis() - 500;
  detail::started.store(ok);
  return ok;
}

inline RequestResult request(const AuvCameraProtocol::Request &change) {
  const uint32_t recovery = detail::recoveryGeneration.load();
  const State s = snapshot();
  if (!live(s) || ((change.hasMode || change.hasQuality) && !s.initialized))
    return RequestResult::unavailable;
  if ((!change.hasMode && !change.hasQuality && !change.hasLamp) ||
      (change.hasMode && (change.mode == Mode::unavailable || change.mode > s.maximum)) ||
      (change.hasQuality && (change.quality < 10 || change.quality > 30))) return RequestResult::invalid;
  if (change.hasLamp && change.lamp && !detail::ethernetUp.load()) return RequestResult::unavailable;
  portENTER_CRITICAL(&detail::stateMux);
  // An HTTP request may have passed its live() check before recovery. Reject
  // that old request even if a new STATUS has already restored connectivity;
  // otherwise a stale lamp-ON could be queued after recovery cleared it.
  if (detail::needsFreshStatus.load() || recovery != detail::recoveryGeneration.load()) {
    portEXIT_CRITICAL(&detail::stateMux); return RequestResult::unavailable;
  }
  if (change.hasMode || change.hasQuality) {
    detail::startupProfile.userImageRequest();
    detail::publishStartupProfile();
  }
  if (change.hasMode) { detail::pending.hasMode = true; detail::pending.mode = change.mode; }
  if (change.hasQuality) { detail::pending.hasQuality = true; detail::pending.quality = change.quality; }
  if (change.hasLamp) { detail::pending.hasLamp = true; detail::pending.lamp = change.lamp; }
  ++detail::pendingGeneration;
  detail::hasPending = true; detail::state.pending = true;
  portEXIT_CRITICAL(&detail::stateMux);
  return RequestResult::accepted;
}

// Called by idle loop, or by stream task between frame leases. Never invoked
// by the HTTP settings handler, which just publishes a pending request.
inline void maintain() {
  if (!detail::started.load() || xSemaphoreTake(detail::maintenanceMutex, 0) != pdTRUE) return;
  AuvCameraProtocol::Request change;
  uint32_t generation;
  bool pending;
  portENTER_CRITICAL(&detail::stateMux);
  change = detail::pending; generation = detail::pendingGeneration; pending = detail::hasPending;
  portEXIT_CRITICAL(&detail::stateMux);
  if (pending) {
    P::Header command, reply;
    command.op = P::Op::configure;
    if (change.hasMode) { command.flags |= P::hasMode; command.mode = P::Mode(change.mode); }
    if (change.hasQuality) { command.flags |= P::hasQuality; command.quality = change.quality; }
    if (change.hasLamp) {
      command.flags |= P::hasLamp;
      if (change.lamp && detail::ethernetUp.load()) command.flags |= P::lampOn;
    }
    const bool received = detail::rpc(command, reply);
    if (!received && change.hasLamp && change.lamp) {
      // An uncertain ON acknowledgement must never become a fresh automatic
      // ON request after the camera's link timeout/reconnect. Queue OFF and
      // require a new deliberate ON request. Other image fields can retry.
      portENTER_CRITICAL(&detail::stateMux);
      detail::pending.hasLamp = true; detail::pending.lamp = false;
      ++detail::pendingGeneration; detail::hasPending = true;
      detail::requestFailed = true; detail::state.failed = true; detail::state.pending = true;
      portEXIT_CRITICAL(&detail::stateMux);
    } else if (received && reply.result == P::Result::stale &&
        (change.hasMode || change.hasQuality)) {
      // The camera may have rebooted after our previous STATUS. Re-establish
      // its session before retrying explicit image preferences, rather than
      // clearing them and allowing startup defaults to win. Never carry an old
      // lamp-ON into that retry. A newer user generation remains authoritative.
      portENTER_CRITICAL(&detail::stateMux);
      if (generation == detail::pendingGeneration && detail::pending.hasLamp && detail::pending.lamp) {
        detail::pending.lamp = false; ++detail::pendingGeneration;
      }
      detail::state.pending = detail::hasPending || (reply.flags & P::transitioning);
      portEXIT_CRITICAL(&detail::stateMux);
      detail::lastStatusAt = millis() - 500;  // Force STATUS/session recovery below.
    } else if (received && reply.result != P::Result::busy) {
      portENTER_CRITICAL(&detail::stateMux);
      detail::requestFailed = reply.result != P::Result::ok;
      if (generation == detail::pendingGeneration) {
        detail::hasPending = false;
        detail::pending = AuvCameraProtocol::Request{};
      }
      detail::state.failed = detail::requestFailed || (reply.flags & P::configurationFailed);
      detail::state.pending = detail::hasPending || (reply.flags & P::transitioning) ||
          reply.requestedRevision != reply.processedRevision;
      portEXIT_CRITICAL(&detail::stateMux);
    }
  }
  if (detail::needsFreshStatus.load() || millis() - detail::lastStatusAt >= 500) {
    detail::lastStatusAt = millis();
    P::Header command, reply;
    uint8_t body[P::STATUS_BYTES];
    command.op = P::Op::status;
    detail::rpc(command, reply, body, sizeof(body));
  }
  // Startup image preference is one logical command, not a retryable user
  // mailbox entry. It runs only here, between frame leases, after fresh STATUS.
  bool configureStartup = false;
  portENTER_CRITICAL(&detail::stateMux);
  configureStartup = !detail::needsFreshStatus.load() &&
      detail::startupProfile.take(BenchConfig::STARTUP_CAMERA_PROFILE,
      P::Mode(BenchConfig::STARTUP_CAMERA_MODE), uint8_t(BenchConfig::STARTUP_CAMERA_QUALITY), millis());
  detail::publishStartupProfile();
  portEXIT_CRITICAL(&detail::stateMux);
  if (configureStartup) {
    P::Header command, reply;
    command.op = P::Op::configure;
    command.flags = P::hasMode | P::hasQuality;  // Never lamp flags.
    command.mode = P::Mode(BenchConfig::STARTUP_CAMERA_MODE);
    command.quality = uint8_t(BenchConfig::STARTUP_CAMERA_QUALITY);
    const bool received = detail::rpc(command, reply);
    portENTER_CRITICAL(&detail::stateMux);
    detail::startupProfile.acknowledgement(received, reply.result, reply.requestedRevision);
    detail::publishStartupProfile();
    portEXIT_CRITICAL(&detail::stateMux);
  }
  xSemaphoreGive(detail::maintenanceMutex);
}

inline void idleTick(bool ethernetLink) {
  detail::ethernetUp.store(ethernetLink);
  if (!detail::started.load()) return;
  if (!ethernetLink) {
    portENTER_CRITICAL(&detail::stateMux);
    if (detail::state.lamp || (detail::hasPending && detail::pending.hasLamp && detail::pending.lamp)) {
      detail::pending.hasLamp = true; detail::pending.lamp = false;
      ++detail::pendingGeneration; detail::hasPending = true; detail::state.pending = true;
    }
    portEXIT_CRITICAL(&detail::stateMux);
  }
  if (!detail::viewing.load()) maintain();
}

inline bool releaseFrame(uint32_t id);
inline bool getFrame(Frame &frame) {
  frame = Frame{};
  const uint32_t start = millis();
  while (millis() - start < BenchConfig::CAMERA_TIMEOUT_MS) {
    P::Header command, reply; command.op = P::Op::getFrame;
    if (!detail::rpc(command, reply)) return false;
    if (reply.result == P::Result::busy) { delay(1); continue; }
    if (reply.result != P::Result::ok) return false;
    if (!reply.frameId || reply.frameBytes < 4 || reply.frameBytes > BenchConfig::FRAME_MAX_BYTES ||
        !P::validMode(reply.mode) || reply.width != P::width(reply.mode) || reply.height != P::height(reply.mode)) {
      if (reply.frameId) releaseFrame(reply.frameId);
      return false;
    }
    frame = Frame{reply.frameId, reply.frameBytes, reply.width, reply.height};
    return true;
  }
  return false;
}
inline bool readChunk(uint32_t id, uint32_t offset, Chunk &chunk, uint8_t *data, size_t capacity) {
  chunk = Chunk{};
  P::Header command, reply;
  command.op = P::Op::readChunk; command.frameId = id; command.offset = offset;
  if (!detail::rpc(command, reply, data, capacity) || reply.result != P::Result::ok ||
      !reply.payloadBytes || reply.frameId != id || reply.offset != offset) return false;
  chunk = Chunk{reply.frameId, reply.frameBytes, reply.offset, reply.payloadBytes};
  return true;
}
inline bool releaseFrame(uint32_t id) {
  P::Header command, reply; command.op = P::Op::release; command.frameId = id;
  return detail::rpc(command, reply) && reply.result == P::Result::ok;
}

// Scoped stream reader. All methods and destruction must run on the task that
// called begin(); do not call normal camera RPCs/maintain while it owns SPI.
// On any begin failure the caller may safely attempt releaseFrame(frame.id).
// On next() failure or HTTP abort call finish(), which releases and unlocks;
// the destructor is an additional safety net, not a replacement for checking
// finish()'s acknowledgement. No complete JPEG allocation is needed.
class FrameReader {
 public:
  FrameReader() : pipeline_(wire_) {}
  FrameReader(const FrameReader &) = delete;
  FrameReader &operator=(const FrameReader &) = delete;
  ~FrameReader() { if (owns_) finish(); }

  bool begin(const Frame &frame) {
    if (owns_ || !detail::started.load() || !detail::rpcMutex || !frame.id ||
        frame.total < 4 || frame.total > BenchConfig::FRAME_MAX_BYTES ||
        !frame.width || !frame.height ||
        xSemaphoreTake(detail::rpcMutex, pdMS_TO_TICKS(1000)) != pdTRUE) return false;
    owns_ = true; finished_ = false; owner_ = xTaskGetCurrentTaskHandle();
    // Reserve every chunk ID plus RELEASE and optional GET_FRAME while owning
    // the global sequence. Unused prefetch IDs are deliberately skipped.
    // Never rotate sessions mid-lease. Near sequence wrap, reject this frame;
    // normal status/RPC handling can establish a new session afterwards.
    const uint32_t commands = CameraPipeline::chunkCount(frame.total) + 2U;
    if (!detail::session || detail::needsFreshStatus.load() ||
        detail::sequence > UINT32_MAX - commands) {
      detail::error(); unlock(); return false;
    }
    const uint32_t first = detail::sequence + 1U;
    detail::sequence += commands;
    if (!pipeline_.begin(frame.id, frame.total, frame.width, frame.height,
        detail::session, first, BenchConfig::FRAME_TIMEOUT_MS)) {
      finish(); return false;
    }
    return true;
  }
  bool next(Chunk &chunk, uint8_t *data, size_t capacity) {
    chunk = Chunk{};
    if (!owns_ || owner_ != xTaskGetCurrentTaskHandle()) return false;
    CameraPipeline::Chunk received;
    if (!pipeline_.next(received, data, capacity)) return false;
    chunk = Chunk{received.id, received.total, received.offset, received.size};
    return true;
  }
  bool complete() const { return owns_ && pipeline_.complete(); }
  // Opt in only after valid JPEG bytes were successfully sent. Default and
  // destructor cleanup never start an unsolicited next capture.
  bool finish(bool prefetch = false) {
    if (!owns_) return finished_;
    if (owner_ != xTaskGetCurrentTaskHandle()) return false;
    finished_ = pipeline_.finish(prefetch);
    unlock();
    return finished_;
  }

 private:
  struct Wire {
    uint32_t now() const { return millis(); }
    bool exchange(const P::Header &command, uint32_t start) {
      return detail::exchange(command, start);
    }
    const uint8_t *received() const { return detail::rx; }
    void publish(const P::Header &header, const uint8_t *payload) {
      detail::publish(header, payload);
    }
    void error() { detail::error(); }
    void requireFreshSession() { detail::requireFreshSession(); }
  } wire_;
  CameraPipeline::Reader<Wire> pipeline_;
  TaskHandle_t owner_ = nullptr;
  bool owns_ = false, finished_ = false;
  void unlock() {
    xSemaphoreGive(detail::rpcMutex);
    owns_ = false; owner_ = nullptr;
  }
};
}
