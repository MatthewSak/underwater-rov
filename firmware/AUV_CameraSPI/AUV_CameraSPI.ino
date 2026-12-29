#include <Arduino.h>
#include <atomic>
#include <AuvCameraLink.h>
#include "driver/gpio.h"
#include "driver/spi_slave.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "CameraEngine.h"

#ifndef AUV_CAMERA_SPI_WIRING_CONFIRMED
#define AUV_CAMERA_SPI_WIRING_CONFIRMED 0
#endif

// NEW communications bench only: no Ethernet, Wi-Fi, UART protocol, SD card,
// motors or sensors on this board. Keep the old camera bridge sketch intact.
namespace Bench {
namespace Link = AuvCameraLink;
constexpr char VERSION[] = "AUV-CAMERA-SPI-0.1-BENCH";
constexpr bool WIRING_CONFIRMED = AUV_CAMERA_SPI_WIRING_CONFIRMED != 0;
constexpr gpio_num_t LAMP = GPIO_NUM_4;
constexpr gpio_num_t READY = GPIO_NUM_1;
constexpr spi_host_device_t HOST = SPI2_HOST;
constexpr int SCK = 14, MOSI = 13, MISO = 2, CS = 15;
constexpr size_t DMA_BYTES = Link::PACKET_BYTES + 4;
std::atomic<bool> lamp{false}, transportReady{false};
std::atomic<uint32_t> capturedFrames{0}, transportErrors{0};
uint32_t bootId = 0;

void lampOffAtBoot() {
  gpio_set_level(LAMP, 0);
  pinMode(int(LAMP), OUTPUT);
  gpio_set_level(LAMP, 0);
  lamp.store(false);
}
void setLamp(bool on) {
  // Only setup and the SPI worker call this. It is never controlled by camera
  // frame acquisition, which can block inside the camera driver.
  gpio_set_level(LAMP, on ? 1 : 0);
  lamp.store(on);
}

enum class CacheState : uint8_t { empty, building, ready, leased };
struct FrameInfo {
  uint32_t id = 0, bytes = 0, capturedAt = 0, leasedAt = 0;
  Link::Mode mode = Link::Mode::unavailable;
  uint8_t quality = 0;
  uint16_t width = 0, height = 0;
};
uint8_t *frameCache = nullptr;
size_t frameCapacity = 0;
portMUX_TYPE cacheMux = portMUX_INITIALIZER_UNLOCKED;
CacheState cacheState = CacheState::empty;
FrameInfo cachedFrame;
uint32_t cacheGeneration = 0, nextFrameId = 0;
bool captureWanted = false;

// The SPI worker owns leases and copies chunks from them. The camera worker
// owns the cache only while building. A reset during a capture invalidates its
// generation, not the memory being copied, avoiding buffer races/use-after-free.
void discardCache(bool keepLease = false) {
  portENTER_CRITICAL(&cacheMux);
  if (!keepLease || cacheState != CacheState::leased) {
    ++cacheGeneration;
    captureWanted = false;
    if (cacheState != CacheState::building) {
      cacheState = CacheState::empty;
      cachedFrame = FrameInfo{};
    }
  }
  portEXIT_CRITICAL(&cacheMux);
}

FrameInfo frameSnapshot(bool *leased = nullptr) {
  portENTER_CRITICAL(&cacheMux);
  const bool available = cacheState == CacheState::ready || cacheState == CacheState::leased;
  const FrameInfo result = available ? cachedFrame : FrameInfo{};
  if (leased) *leased = cacheState == CacheState::leased;
  portEXIT_CRITICAL(&cacheMux);
  return result;
}

void captureWorker(void *) {
  // All camera initialization/settings/capture functions run in this task.
  // Even initialization failure leaves SPI status and lamp-off control alive.
  AuvCamera::begin();
  for (;;) {
    AuvCamera::detail::applyPendingConfiguration();
    const auto settings = AuvCamera::configuration();
    uint32_t generation = 0;
    bool capture = false;
    portENTER_CRITICAL(&cacheMux);
    if (frameCache && captureWanted && cacheState == CacheState::empty && settings.valid) {
      cacheState = CacheState::building;
      generation = cacheGeneration;
      capture = true;
    }
    portEXIT_CRITICAL(&cacheMux);
    if (!capture) { delay(5); continue; }

    // The no-PSRAM single-buffer WHEN_EMPTY mode can retain a driver frame
    // throughout a long idle. Return that first buffer before requesting the
    // new on-demand image; do not give an old image a fresh cache timestamp.
    bool canCapture = true;
    if (!AuvCamera::hasPsram()) {
      camera_fb_t *old = esp_camera_fb_get();
      canCapture = old != nullptr;
      if (old) esp_camera_fb_return(old);
    }
    camera_fb_t *frame = canCapture ? esp_camera_fb_get() : nullptr;
    const bool valid = frame && frame->len <= frameCapacity && frame->len > 0 &&
        AuvCamera::detail::matches(frame, settings.active);
    FrameInfo result;
    if (valid) {
      memcpy(frameCache, frame->buf, frame->len);
      result.bytes = static_cast<uint32_t>(frame->len);
      result.width = AuvCameraProtocol::width(settings.active);
      result.height = AuvCameraProtocol::height(settings.active);
      result.mode = static_cast<Link::Mode>(settings.active);
      result.quality = settings.quality;
      result.capturedAt = millis();
    } else {
      AuvCamera::detail::errorCount.fetch_add(1);
    }
    if (frame) esp_camera_fb_return(frame);

    portENTER_CRITICAL(&cacheMux);
    if (valid && generation == cacheGeneration && captureWanted) {
      result.id = ++nextFrameId;
      if (!result.id) result.id = ++nextFrameId;
      cachedFrame = result;
      cacheState = CacheState::ready;
      capturedFrames.fetch_add(1);
    } else {
      cacheState = CacheState::empty;
      cachedFrame = FrameInfo{};
    }
    portEXIT_CRITICAL(&cacheMux);
    delay(1);
  }
}

void fillStatus(Link::Header &response) {
  const auto s = AuvCamera::configuration();
  response.mode = static_cast<Link::Mode>(s.active);
  response.quality = s.quality;
  response.maximumMode = static_cast<Link::Mode>(s.maximum);
  response.requestedMode = static_cast<Link::Mode>(s.requested);
  response.requestedQuality = s.requestedQuality;
  response.frameBuffers = s.buffers;
  response.sensorPid = s.sensorPid;
  response.requestedRevision = s.requestRevision;
  response.processedRevision = s.processedRevision;
  response.appliedRevision = s.appliedRevision;
  response.width = Link::width(response.mode);
  response.height = Link::height(response.mode);
  bool leased = false;
  frameSnapshot(&leased);
  response.flags = (AuvCamera::initialised() ? Link::initialized : 0) |
      (s.valid ? Link::configurationValid : 0) |
      (s.transitioning ? Link::transitioning : 0) |
      (s.failed ? Link::configurationFailed : 0) |
      (lamp.load() ? Link::lampIsOn : 0) |
      (AuvCamera::hasPsram() ? Link::psram : 0) |
      (s.allocationFallback ? Link::allocationFallback : 0) |
      (transportReady.load() ? Link::transportReady : 0) |
      (leased ? Link::frameLeased : 0);
}

void describeFrame(Link::Header &response, const FrameInfo &frame) {
  response.frameId = frame.id; response.frameBytes = frame.bytes;
  response.width = frame.width; response.height = frame.height;
  response.mode = frame.mode; response.quality = frame.quality;
}

struct Session {
  uint32_t id = 0, lastRequest = 0, lastSeen = 0;
  bool active = false;
};

void expire(Session &session) {
  const uint32_t now = millis();
  if (session.active && now - session.lastSeen >= Link::LINK_TIMEOUT_MS) {
    session.active = false;
    setLamp(false);
    discardCache();
  }
  bool leased = false;
  const FrameInfo frame = frameSnapshot(&leased);
  if (leased && now - frame.leasedAt >= Link::LEASE_TIMEOUT_MS) discardCache();
  // A viewer can time out before GET_FRAME returns an ID. STATUS keepalives
  // must not preserve that abandoned, unleased image for the next viewer.
  else if (!leased && frame.id && now - frame.capturedAt >= 1000) discardCache();
}

void idlePacket(uint8_t *tx) {
  Link::Header h;
  h.kind = Link::Kind::response; h.result = Link::Result::idle;
  fillStatus(h);
  Link::encode(tx, h);
}

void process(const Link::Header &request, uint8_t *tx, Session &session) {
  Link::Header response;
  response.kind = Link::Kind::response; response.op = request.op;
  response.session = request.session; response.requestId = request.requestId;
  fillStatus(response);
  // Establish/change a host session only through STATUS, never through a stray
  // POLL or a delayed lamp command. New sessions always extinguish the lamp.
  if (session.id != request.session) {
    if (request.op != Link::Op::status) {
      response.result = Link::Result::stale;
      Link::encode(tx, response); return;
    }
    setLamp(false); discardCache();
    session = Session{}; session.id = request.session;
  }
  if (request.op == Link::Op::poll) {
    if (session.active) session.lastSeen = millis();
    idlePacket(tx); return;
  }
  // A duplicate or old request is never re-executed: notably it cannot turn a
  // timed-out lamp back on. The host should query status after uncertain ACKs.
  if (session.lastRequest && static_cast<int32_t>(request.requestId - session.lastRequest) <= 0) {
    response.result = Link::Result::stale;
    Link::encode(tx, response); return;
  }
  if (!session.active && request.op != Link::Op::status) {
    response.result = Link::Result::stale;
    Link::encode(tx, response); return;
  }
  session.lastRequest = request.requestId;
  session.lastSeen = millis(); session.active = true;

  switch (request.op) {
    case Link::Op::status: {
      uint8_t status[Link::STATUS_BYTES] = {};
      const auto s = AuvCamera::configuration();
      const FrameInfo frame = frameSnapshot();
      Link::put32(status, bootId); Link::put32(status + 4, millis());
      Link::put32(status + 8, AuvCamera::errors() + transportErrors.load());
      Link::put32(status + 12, capturedFrames.load());
      Link::put32(status + 16, s.epoch);
      Link::put32(status + 20, frame.id ? millis() - frame.capturedAt : UINT32_MAX);
      fillStatus(response); response.payloadBytes = Link::STATUS_BYTES;
      Link::encode(tx, response, status); return;
    }
    case Link::Op::getFrame: {
      if (!frameCache || !AuvCamera::initialised()) {
        response.result = Link::Result::unavailable; break;
      }
      FrameInfo frame;
      portENTER_CRITICAL(&cacheMux);
      captureWanted = true;
      if (cacheState == CacheState::ready) {
        cacheState = CacheState::leased; cachedFrame.leasedAt = millis();
      }
      if (cacheState == CacheState::leased) frame = cachedFrame;
      portEXIT_CRITICAL(&cacheMux);
      if (!frame.id) response.result = Link::Result::busy;
      else { describeFrame(response, frame); response.flags |= Link::frameLeased; }
      break;
    }
    case Link::Op::readChunk: {
      bool leased = false;
      const FrameInfo frame = frameSnapshot(&leased);
      if (!leased || request.frameId != frame.id || request.offset >= frame.bytes) {
        response.result = Link::Result::stale; break;
      }
      describeFrame(response, frame); response.offset = request.offset;
      response.payloadBytes = static_cast<uint16_t>(min(size_t(Link::PAYLOAD_BYTES),
          size_t(frame.bytes - request.offset)));
      // Lease ownership prevents the capture task writing this memory. The
      // response copies into a separate DMA buffer before it is queued.
      Link::encode(tx, response, frameCache + request.offset); return;
    }
    case Link::Op::release: {
      bool leased = false;
      const FrameInfo frame = frameSnapshot(&leased);
      if (!leased || frame.id != request.frameId) response.result = Link::Result::stale;
      else { discardCache(); response.flags &= ~uint16_t(Link::frameLeased); }
      break;
    }
    case Link::Op::configure: {
      if (request.flags & (Link::hasMode | Link::hasQuality)) {
        AuvCameraProtocol::Request change;
        change.hasMode = request.flags & Link::hasMode;
        change.hasQuality = request.flags & Link::hasQuality;
        change.mode = static_cast<AuvCameraProtocol::Mode>(request.mode);
        change.quality = request.quality;
        const auto accepted = AuvCamera::requestConfiguration(change);
        if (accepted != AuvCamera::RequestResult::accepted) {
          response.result = accepted == AuvCamera::RequestResult::unavailable ?
              Link::Result::unavailable : Link::Result::invalid;
          break;
        }
        discardCache(true);  // An existing frame lease remains immutable.
      }
      if (request.flags & Link::hasLamp) setLamp(request.flags & Link::lampOn);
      fillStatus(response); break;
    }
    default: response.result = Link::Result::invalid; break;
  }
  Link::encode(tx, response);
}

void IRAM_ATTR transactionInstalled(spi_slave_transaction_t *) { gpio_set_level(READY, 1); }
void IRAM_ATTR transactionFinished(spi_slave_transaction_t *) { gpio_set_level(READY, 0); }

void spiWorker(void *) {
  uint8_t *tx = static_cast<uint8_t *>(heap_caps_calloc(1, DMA_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
  uint8_t *rx = static_cast<uint8_t *>(heap_caps_calloc(1, DMA_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
  if (!tx || !rx) {
    if (tx) heap_caps_free(tx); if (rx) heap_caps_free(rx);
    transportErrors.fetch_add(1); vTaskDelete(nullptr); return;
  }
  // GPIO1 is now READY, never UART TX. ROM boot text can appear before setup;
  // the host must reject nonprotocol data regardless of this pin's level.
  gpio_set_level(READY, 0); pinMode(int(READY), OUTPUT); gpio_set_level(READY, 0);
  gpio_set_direction(static_cast<gpio_num_t>(CS), GPIO_MODE_INPUT);
  gpio_set_pull_mode(static_cast<gpio_num_t>(CS), GPIO_PULLUP_ONLY);
  spi_bus_config_t bus = {};
  bus.mosi_io_num = MOSI; bus.miso_io_num = MISO; bus.sclk_io_num = SCK;
  bus.quadwp_io_num = -1; bus.quadhd_io_num = -1;
  bus.max_transfer_sz = DMA_BYTES;
  spi_slave_interface_config_t slave = {};
  slave.spics_io_num = CS; slave.mode = 1; slave.queue_size = 1;
  slave.post_setup_cb = transactionInstalled; slave.post_trans_cb = transactionFinished;
  if (spi_slave_initialize(HOST, &bus, &slave, SPI_DMA_CH_AUTO) != ESP_OK) {
    heap_caps_free(tx); heap_caps_free(rx); transportErrors.fetch_add(1);
    vTaskDelete(nullptr); return;
  }
  transportReady.store(true);
  Session session;
  idlePacket(tx);
  spi_slave_transaction_t transaction = {};
  // One extra word lets us reject a too-long transfer rather than accepting a
  // silently capped4096-byte trans_len. The host still clocks EXACTLY4096.
  transaction.length = DMA_BYTES * 8; transaction.tx_buffer = tx; transaction.rx_buffer = rx;
  for (;;) {
    // Hold low long enough to avoid a fast master observing the previous HIGH.
    // Still validate every response: READY is not identity/integrity evidence.
    gpio_set_level(READY, 0); delay(1);
    expire(session);
    memset(rx, 0, DMA_BYTES);
    transaction.trans_len = 0;
    if (spi_slave_queue_trans(HOST, &transaction, 0) != ESP_OK) {
      transportErrors.fetch_add(1); setLamp(false); delay(10); continue;
    }
    spi_slave_transaction_t *finished = nullptr;
    for (;;) {
      const esp_err_t result = spi_slave_get_trans_result(HOST, &finished, pdMS_TO_TICKS(5));
      expire(session);
      if (result == ESP_OK) break;
      if (result != ESP_ERR_TIMEOUT) {
        // Ownership after an unexpected driver failure is uncertain. Do not
        // requeue/free/reuse these buffers; stay failed with lamp off instead.
        transportReady.store(false); transportErrors.fetch_add(1); setLamp(false);
        gpio_set_level(READY, 0);
        for (;;) delay(100);
      }
    }
    Link::Header request;
    if (finished != &transaction || transaction.trans_len != Link::PACKET_BYTES * 8 ||
        !Link::decode(rx, Link::PACKET_BYTES, request) || !Link::validCommand(request)) {
      transportErrors.fetch_add(1); idlePacket(tx); continue;
    }
    process(request, tx, session);
  }
}
}  // namespace Bench

void setup() {
  Bench::lampOffAtBoot();  // First action, even when the commissioning guard is off.
  esp_log_level_set("*", ESP_LOG_NONE);
  Bench::bootId = esp_random();
  if (!Bench::bootId) Bench::bootId = 1;
  if (!Bench::WIRING_CONFIRMED) return;
  Bench::frameCapacity = psramFound() ? AuvCameraLink::MAX_FRAME_BYTES : 32768;
  Bench::frameCache = static_cast<uint8_t *>(heap_caps_malloc(Bench::frameCapacity,
      psramFound() ? MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT : MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  if (!Bench::frameCache) Bench::transportErrors.fetch_add(1);
  // Both tasks have independent failure paths. Status/lamp remain accessible
  // if camera init or frame-cache allocation fails. No recurring reflashes are
  // needed for supported mode/quality/lamp requests once commissioned.
  if (xTaskCreatePinnedToCore(Bench::spiWorker, "camera_spi", 6144, nullptr, 3, nullptr, 1) != pdPASS)
    Bench::transportErrors.fetch_add(1);
  if (xTaskCreatePinnedToCore(Bench::captureWorker, "camera_capture", 6144, nullptr, 2, nullptr, 0) != pdPASS)
    Bench::transportErrors.fetch_add(1);
}

void loop() { delay(100); }
