#include <Arduino.h>
#include <ETH.h>
#include <SPI.h>
#include <atomic>
#include <errno.h>
#include "driver/gpio.h"
#include "esp_http_server.h"
#include "lwip/sockets.h"
#include "lwip/tcp.h"
#include "BenchConfig.h"
#include "CameraClient.h"
#include "FrameChecks.h"
#include "JpegBoundary.h"
#include "IntegratedConfig.h"
#include "IntegratedControl.h"

// Ordinary ESP32-WROOM integrated controller. Operating builds initialize fixed
// outputs at idle only after tether connection; bench builds require explicit
// commissioning. Calibration lives in NVS; network recovery does not reboot the
// MCU or reload/clear the in-memory leak interlock. Camera SPI is unchanged.
#if !defined(ETH_SPI_SUPPORTS_NO_IRQ) || !ETH_SPI_SUPPORTS_NO_IRQ
#error "Requires Arduino-ESP32 W5500 polling support; compiled with core 3.3.11."
#endif

namespace Bench {
static SPIClass ethernetSpi(VSPI);
static httpd_handle_t statusServer = nullptr, streamServer = nullptr;
static std::atomic<bool> ethernetReady{false};
static TaskHandle_t networkWorkerTask = nullptr;
static AuvNetworkRecovery::Policy networkPolicy;
static std::atomic<bool> statusReady{false}, streamReady{false}, viewing{false};
static std::atomic<uint32_t> sentFrames{0}, fps10{0}, lastFrameAt{0}, streamErrors{0};
static std::atomic<uint32_t> lastFrameBytes{0}, frameAcquireMs{0}, frameTransferMs{0};
static std::atomic<uint32_t> rawFrameBytes{0}, trimmedFrames{0}, discardedTailBytes{0};
static std::atomic<uint32_t> jpegParseErrors{0};
static std::atomic<uint32_t> maxAcquireMs{0}, maxTransferMs{0}, maxRawFrameBytes{0};
static std::atomic<bool> streamNoDelay{false};
// The stream server has a single handler task. Only it accesses this buffer;
// the SPI client copies into it before releasing its bus mutex.
static uint8_t jpegChunk[4032];
static uint32_t sendStartedAt = 0;
inline const char *boolean(bool b) { return b ? "true" : "false"; }

static esp_err_t json(httpd_req_t *req, const char *body) {
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_set_hdr(req, "Connection", "close");
  return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t statusHandler(httpd_req_t *req) {
  const CameraClient::State s = CameraClient::snapshot();
  const bool live = CameraClient::live(s);
  char modes[80] = "[", body[2816];
  size_t used = 1;
  for (unsigned i = 1; i <= unsigned(s.maximum); ++i) {
    const int n = snprintf(modes + used, sizeof(modes) - used, "%s\"%s\"",
        i > 1 ? "," : "", AuvCameraProtocol::modeName(AuvCameraProtocol::Mode(i)));
    if (n <= 0 || size_t(n) >= sizeof(modes) - used) return ESP_FAIL;
    used += size_t(n);
  }
  modes[used++] = ']'; modes[used] = 0;
  const String address = ethernetReady ? ETH.localIP().toString() : String("0.0.0.0");
  const uint32_t fps = fps10.load();
  const int length = snprintf(body, sizeof(body),
      "{\"version\":\"%s\",\"bench_only\":false,\"actuators_enabled\":%s,"
      "\"camera_spi_enabled\":%s,\"camera_link_ok\":%s,\"camera_ok\":%s,"
      "\"camera_server_ok\":%s,\"camera_initialized\":%s,"
      "\"camera_mode\":\"%s\",\"camera_requested_mode\":\"%s\","
      "\"camera_quality\":%u,\"camera_requested_quality\":%u,"
      "\"camera_max_mode\":\"%s\",\"camera_supported_modes\":%s,"
      "\"camera_sensor_pid\":%u,\"camera_psram\":%s,\"camera_lamp_on\":%s,"
      "\"camera_configuration_valid\":%s,\"camera_configuration_failed\":%s,"
      "\"camera_mode_failed\":%s,\"camera_transitioning\":%s,"
      "\"camera_requested_revision\":%lu,\"camera_processed_revision\":%lu,"
      "\"camera_applied_revision\":%lu,\"camera_config_epoch\":%lu,"
      "\"camera_frame_buffers\":%u,\"camera_allocation_fallback\":%s,"
      "\"camera_scheduling_failed\":false,\"camera_streaming\":%s,"
      "\"camera_frames\":%lu,\"camera_fps\":%lu.%lu,\"camera_last_frame_ms\":%lu,"
      "\"camera_errors\":%lu,\"camera_transport_errors\":%lu,"
      "\"ethernet_spi_mhz\":%u,\"camera_spi_hz\":%u,"
      "\"camera_pipelined\":%s,\"stream_tcp_nodelay\":%s,"
      "\"camera_prefetch\":%s,"
      "\"camera_frame_bytes\":%lu,\"camera_acquire_ms\":%lu,\"camera_transfer_ms\":%lu,"
      "\"camera_jpeg_eoi_trim\":true,\"camera_raw_frame_bytes\":%lu,"
      "\"camera_trimmed_frames\":%lu,\"camera_discarded_tail_bytes\":%lu,\"camera_jpeg_parse_errors\":%lu,"
      "\"camera_max_acquire_ms\":%lu,\"camera_max_transfer_ms\":%lu,\"camera_max_raw_frame_bytes\":%lu,"
      "\"camera_boot_id\":%lu,\"startup_profile_attempted\":%s,\"startup_profile_pending\":%s,"
      "\"startup_profile_confirmed\":%s,\"startup_profile_failed\":%s,"
      "\"uptime_ms\":%lu,\"free_heap_bytes\":%lu,"
      "\"hardware_boot_id\":%lu,\"reset_reason\":%lu,\"network_recovery_attempts\":%lu,"
      "\"ethernet_link\":%s,\"ip\":\"%s\",\"status_server_ok\":%s,"
      "\"bridge_ready\":%s,\"bridge_connected\":%s,\"bridge_errors\":%lu,"
      "\"wiring_confirmed\":%s}",
      IntegratedConfig::VERSION, boolean(IntegratedControl::enabled.load()), boolean(BenchConfig::CAMERA_WIRING_CONFIRMED),
      boolean(live), boolean(live && s.valid), boolean(streamReady.load()),
      boolean(live && s.initialized), AuvCameraProtocol::modeName(s.mode),
      AuvCameraProtocol::modeName(s.requestedMode), unsigned(s.quality), unsigned(s.requestedQuality),
      AuvCameraProtocol::modeName(s.maximum), modes, unsigned(s.sensorPid),
      boolean(s.psram), boolean(s.lamp), boolean(live && s.valid), boolean(s.failed),
      boolean(s.failed), boolean(s.pending), static_cast<unsigned long>(s.requestedRevision),
      static_cast<unsigned long>(s.processedRevision), static_cast<unsigned long>(s.appliedRevision),
      static_cast<unsigned long>(s.epoch), unsigned(s.buffers), boolean(s.allocationFallback),
      boolean(viewing.load()), static_cast<unsigned long>(sentFrames.load()),
      static_cast<unsigned long>(fps / 10), static_cast<unsigned long>(fps % 10),
      static_cast<unsigned long>(lastFrameAt.load()),
      static_cast<unsigned long>(s.cameraErrors + streamErrors.load()),
      static_cast<unsigned long>(s.transportErrors), unsigned(BenchConfig::ETH_SPI_MHZ),
      unsigned(BenchConfig::CAMERA_SPI_HZ), boolean(BenchConfig::PIPELINED_CAMERA),
      boolean(streamNoDelay.load()), boolean(BenchConfig::PREFETCH_CAMERA),
      static_cast<unsigned long>(lastFrameBytes.load()),
      static_cast<unsigned long>(frameAcquireMs.load()),
      static_cast<unsigned long>(frameTransferMs.load()),
      static_cast<unsigned long>(rawFrameBytes.load()),
      static_cast<unsigned long>(trimmedFrames.load()),
      static_cast<unsigned long>(discardedTailBytes.load()),
      static_cast<unsigned long>(jpegParseErrors.load()),
      static_cast<unsigned long>(maxAcquireMs.load()),
      static_cast<unsigned long>(maxTransferMs.load()),
      static_cast<unsigned long>(maxRawFrameBytes.load()),
      static_cast<unsigned long>(s.cameraBootId), boolean(s.startupProfileAttempted),
      boolean(s.startupProfilePending), boolean(s.startupProfileConfirmed), boolean(s.startupProfileFailed),
      static_cast<unsigned long>(millis()),
      static_cast<unsigned long>(ESP.getFreeHeap()),
      static_cast<unsigned long>(AuvRuntime::hardwareBootId),
      static_cast<unsigned long>(AuvRuntime::resetReason),
      static_cast<unsigned long>(AuvRuntime::recoveryAttempts.load()),
      boolean(ethernetReady.load() && ETH.linkUp()),
      address.c_str(), boolean(statusReady.load()),
      boolean(IntegratedControl::serverReady.load()), boolean(IntegratedControl::connected.load()),
      static_cast<unsigned long>(IntegratedControl::errors.load()),
      boolean(BenchConfig::CAMERA_WIRING_CONFIRMED));
  if (length <= 0 || size_t(length) >= sizeof(body)) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    return json(req, "{\"error\":\"status_overflow\"}");
  }
  return json(req, body);
}

static esp_err_t settingsHandler(httpd_req_t *req) {
  char query[80];
  AuvCameraProtocol::Request change;
  const size_t length = httpd_req_get_url_query_len(req);
  if (req->content_len != 0 || !length || length >= sizeof(query) ||
      httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
      !AuvCameraProtocol::parseQuery(query, change)) {
    httpd_resp_set_status(req, "400 Bad Request");
    return json(req, "{\"error\":\"query_only_mode_quality10to30_lamp0or1\"}");
  }
  if ((change.hasMode || change.hasQuality) &&
      IntegratedControl::active.load()) {
    httpd_resp_set_status(req, "409 Conflict");
    return json(req, "{\"error\":\"stop_outputs_before_image_reconfiguration\"}");
  }
  const CameraClient::RequestResult result = CameraClient::request(change);
  if (result != CameraClient::RequestResult::accepted) {
    httpd_resp_set_status(req, result == CameraClient::RequestResult::invalid ?
        "400 Bad Request" : "503 Service Unavailable");
    return json(req, "{\"error\":\"camera_unavailable_or_unsupported_setting\"}");
  }
  httpd_resp_set_status(req, "202 Accepted");
  return statusHandler(req);
}

// Bound each HTTP chunk, including partial socket writes. An unresponsive
// viewer cannot retain a frame indefinitely or block the status server.
static int boundedSend(httpd_handle_t, int fd, const char *bytes, size_t count, int flags) {
  for (;;) {
    if (millis() - sendStartedAt >= 500) return HTTPD_SOCK_ERR_TIMEOUT;
    const int sent = lwip_send(fd, bytes, count, flags | MSG_DONTWAIT);
    if (sent > 0) return sent;
    if (!sent || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
      return HTTPD_SOCK_ERR_FAIL;
    delay(1);
  }
}

static esp_err_t sendChunk(httpd_req_t *req, const char *data, size_t size) {
  sendStartedAt = millis();
  return httpd_resp_send_chunk(req, data, size);
}

static esp_err_t streamHandler(httpd_req_t *req) {
  const CameraClient::State initial = CameraClient::snapshot();
  if (!CameraClient::live(initial) || !initial.initialized || !initial.valid || viewing.exchange(true)) {
    httpd_resp_set_status(req, "503 Service Unavailable");
    return httpd_resp_send(req, "Camera unavailable or viewer already active", HTTPD_RESP_USE_STRLEN);
  }
  CameraClient::setViewing(true);
  fps10.store(0);
  streamNoDelay.store(false);
  const int socket = httpd_req_to_sockfd(req);
  esp_err_t result = ESP_OK;
  if (BenchConfig::STREAM_NODELAY) {
    // Avoid holding each small HTTP/MIME fragment behind unacknowledged TCP
    // data. This is independent of both SPI clocks and does not alter deadlines.
    const int enabled = 1;
    int actual = 0;
    socklen_t actualBytes = sizeof(actual);
    if (lwip_setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled)) != 0 ||
        lwip_getsockopt(socket, IPPROTO_TCP, TCP_NODELAY, &actual, &actualBytes) != 0 ||
        actualBytes != sizeof(actual) || actual != 1) {
      result = ESP_FAIL;
    } else {
      streamNoDelay.store(true);
    }
  }
  if (result == ESP_OK)
    result = httpd_sess_set_send_override(req->handle, socket, boundedSend);
  if (result == ESP_OK) result = httpd_resp_set_type(req,
      "multipart/x-mixed-replace; boundary=auv_camera_frame");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate");
  httpd_resp_set_hdr(req, "Connection", "close");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  // A boundary-delimited multipart stream does not need per-image Content-Length.
  // The peer's raw frame length may contain stale bytes after the first real EOI.
  // Finish each delimiter AND the following generic part headers immediately:
  // Chromium finalizes the preceding image on the next complete part headers.
  // Do not wait for next capture or allocate a JPEG-sized buffer. Raw lengths
  // and omitted-byte counts remain observable through /api/status instead.
  if (result == ESP_OK) {
    constexpr char firstBoundary[] = "--auv_camera_frame\r\nContent-Type: image/jpeg\r\n\r\n";
    result = sendChunk(req, firstBoundary, sizeof(firstBoundary) - 1);
  }
  uint32_t windowAt = millis(), windowFrames = 0;
  maxAcquireMs.store(0); maxTransferMs.store(0); maxRawFrameBytes.store(0);
  while (result == ESP_OK && ethernetReady && ETH.linkUp()) {
    CameraClient::maintain();  // Apply pending settings only between leases.
    CameraClient::Frame frame;
    const uint32_t acquireAt = millis();
    if (!CameraClient::getFrame(frame)) { result = ESP_FAIL; break; }
    const uint32_t acquiredMs = millis() - acquireAt;
    BenchFrame::Sequence sequence;
    JpegBoundary::Parser jpeg;
    if (!sequence.begin(frame.id, frame.total, BenchConfig::FRAME_MAX_BYTES, false) ||
        !jpeg.begin(frame.total, frame.width, frame.height)) {
      CameraClient::releaseFrame(frame.id);
      result = ESP_FAIL; break;
    }
    CameraClient::FrameReader reader;
    const uint32_t frameAt = millis();
    if (BenchConfig::PIPELINED_CAMERA && !reader.begin(frame)) {
      CameraClient::releaseFrame(frame.id);  // Best effort if ownership/prime failed.
      result = ESP_FAIL; break;
    }
    while (result == ESP_OK && !jpeg.done() && !sequence.complete()) {
      if (millis() - frameAt >= BenchConfig::FRAME_TIMEOUT_MS) { result = ESP_FAIL; break; }
      CameraClient::Chunk chunk;
      const bool received = BenchConfig::PIPELINED_CAMERA ?
          reader.next(chunk, jpegChunk, sizeof(jpegChunk)) :
          CameraClient::readChunk(frame.id, sequence.offset(), chunk, jpegChunk, sizeof(jpegChunk));
      if (!received ||
          !sequence.accept(chunk.id, chunk.total, chunk.offset, jpegChunk, chunk.size)) {
        result = ESP_FAIL; break;
      }
      const size_t useful = jpeg.feed(jpegChunk, chunk.size);
      if (jpeg.error() || !useful || useful > chunk.size) {
        jpegParseErrors.fetch_add(1); result = ESP_FAIL; break;
      }
      result = sendChunk(req, reinterpret_cast<const char *>(jpegChunk), useful);
      delay(1);
    }
    if (result == ESP_OK && !jpeg.finish()) {
      jpegParseErrors.fetch_add(1); result = ESP_FAIL;
    }
    // Success, timeout, malformed chunk and TCP disconnect all release a lease.
    const bool released = BenchConfig::PIPELINED_CAMERA ?
        reader.finish(BenchConfig::PREFETCH_CAMERA && result == ESP_OK && jpeg.done()) :
        CameraClient::releaseFrame(frame.id);
    if (!released) result = ESP_FAIL;
    if (result != ESP_OK) break;
    constexpr char nextBoundary[] = "\r\n--auv_camera_frame\r\nContent-Type: image/jpeg\r\n\r\n";
    result = sendChunk(req, nextBoundary, sizeof(nextBoundary) - 1);
    if (result != ESP_OK) break;
    const uint32_t now = millis();
    const uint32_t usefulBytes = uint32_t(jpeg.bytes());
    // One writer (the single stream handler); status reads atomics only.
    if (acquiredMs > maxAcquireMs.load()) maxAcquireMs.store(acquiredMs);
    if (now - frameAt > maxTransferMs.load()) maxTransferMs.store(now - frameAt);
    if (frame.total > maxRawFrameBytes.load()) maxRawFrameBytes.store(frame.total);
    lastFrameBytes.store(usefulBytes);
    rawFrameBytes.store(frame.total);
    if (usefulBytes < frame.total) {
      trimmedFrames.fetch_add(1);
      discardedTailBytes.fetch_add(frame.total - usefulBytes);
    }
    frameAcquireMs.store(acquiredMs);
    frameTransferMs.store(now - frameAt);
    lastFrameAt.store(now); sentFrames.fetch_add(1); ++windowFrames;
    if (now - windowAt >= 1000) {
      fps10.store(uint32_t(uint64_t(windowFrames) * 10000 / (now - windowAt)));
      windowAt = now; windowFrames = 0;
    }
    delay(1);
  }
  if (result != ESP_OK) streamErrors.fetch_add(1);
  fps10.store(0); streamNoDelay.store(false);
  viewing.store(false); CameraClient::setViewing(false);
  // Close an incomplete multipart response. Do not append HTML to JPEG bytes.
  return ESP_FAIL;
}

static bool startServer(httpd_handle_t &handle, bool stream) {
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = stream ? 81 : 80;
  config.ctrl_port = stream ? 32769 : 32768;
  config.core_id = stream ? 0 : 1;
  config.task_priority = 2;
  config.stack_size = 8192;
  config.max_open_sockets = 2;
  config.max_uri_handlers = stream ? 1 : 2;
  config.backlog_conn = 1;
  config.recv_wait_timeout = config.send_wait_timeout = 1;
  config.lru_purge_enable = true;
  if (httpd_start(&handle, &config) != ESP_OK) return false;
  httpd_uri_t route = {};
  route.uri = stream ? "/stream" : "/api/status";
  route.method = HTTP_GET;
  route.handler = stream ? streamHandler : statusHandler;
  esp_err_t result = httpd_register_uri_handler(handle, &route);
  if (!stream && result == ESP_OK) {
    route.uri = "/api/camera"; route.method = HTTP_POST; route.handler = settingsHandler;
    result = httpd_register_uri_handler(handle, &route);
  }
  if (result == ESP_OK) return true;
  httpd_stop(handle); handle = nullptr;
  return false;
}

// This worker never writes actuator GPIO, never clears the leak object, and
// never restarts the MCU. It runs only after the control task acknowledges that
// outputs and its sockets are stopped. All HTTP handlers are joined before
// deleting the Ethernet driver/netif; the SPI object itself has static lifetime.
static bool rebuildNetwork() {
  if (!AuvRuntime::networkStopRequested.load() || !AuvRuntime::networkQuiesced.load())
    return false;
  ethernetReady.store(false);
  IntegratedControl::linkUp.store(false);
  if (streamServer) {
    if (httpd_stop(streamServer) != ESP_OK) return false;
    streamServer = nullptr;
  }
  streamReady.store(false);
  if (statusServer) {
    if (httpd_stop(statusServer) != ESP_OK) return false;
    statusServer = nullptr;
  }
  statusReady.store(false);
  // ETH.end() can return early on a driver failure. Do not call begin() on a
  // partially dismantled driver: it otherwise reports "already started".
  ETH.end();
  if (ETH.handle() != nullptr || ETH.netif() != nullptr) return false;
  gpio_set_level(static_cast<gpio_num_t>(BenchConfig::ETH_CS), 1);
  pinMode(BenchConfig::ETH_CS, OUTPUT);
  digitalWrite(BenchConfig::ETH_CS, HIGH);
  if (!ethernetSpi.begin(BenchConfig::ETH_SCK, BenchConfig::ETH_MISO,
      BenchConfig::ETH_MOSI, BenchConfig::ETH_CS)) return false;
  // Same pinout and clocks as 1.8. begin resets W5500 using the existing RST
  // connection on GPIO22, then installs a fresh driver and network interface.
  if (!ETH.begin(ETH_PHY_W5500, 1, BenchConfig::ETH_CS, BenchConfig::ETH_IRQ,
      BenchConfig::ETH_RST, ethernetSpi, BenchConfig::ETH_SPI_MHZ)) return false;
  if (!ETH.config(IPAddress(192,168,50,2), IPAddress(0,0,0,0),
      IPAddress(255,255,255,0), IPAddress(0,0,0,0))) return false;
  statusReady.store(startServer(statusServer, false));
  streamReady.store(startServer(streamServer, true));
  const bool ok = statusReady.load() && streamReady.load();
  ethernetReady.store(ok);
  return ok;
}

static void networkWorker(void *) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    const bool ok = rebuildNetwork();
    AuvRuntime::networkWorkerOk.store(ok);
    AuvRuntime::networkWorkerDone.store(true);
  }
}

static void serviceNetwork() {
  using namespace AuvNetworkRecovery;
  // No access to ETH while the worker might destroy its driver/netif. During
  // a reset the worker alone owns Ethernet lifecycle and server handles.
  const bool watching = networkPolicy.phase() == Phase::watching;
  const bool driver = watching && ethernetReady.load();
  const bool link = driver && ETH.linkUp();
  IntegratedControl::linkUp.store(link);
  const bool services = statusReady.load() && streamReady.load() && IntegratedControl::serverReady.load();
  const bool healthy = link && services && IntegratedControl::connected.load();
  const Reason reason = !driver ? Reason::driver_unavailable : !link ? Reason::physical_link_lost :
    !services ? Reason::service_unavailable : Reason::control_link_lost;
  const uint32_t now = millis();
  const Action action = networkPolicy.step(now, healthy, AuvRuntime::networkQuiesced.load(),
    AuvRuntime::networkWorkerDone.load(), AuvRuntime::networkWorkerOk.load(), reason);
  if (action == Action::request_stop) {
    // Clear any acknowledgement from an earlier recovery before requesting a
    // new stop. The control task republishes it only with outputs detached.
    AuvRuntime::networkQuiesced.store(false);
    AuvRuntime::networkStopRequested.store(true);
    IntegratedControl::linkUp.store(false);
  } else if (action == Action::restart_network) {
    AuvRuntime::networkWorkerDone.store(false);
    AuvRuntime::networkWorkerOk.store(false);
    if (networkWorkerTask) xTaskNotifyGive(networkWorkerTask);
    // Failure to create a worker stays inhibited/stalled; never bypass safety.
  } else if (action == Action::release_stop) {
    AuvRuntime::networkStopRequested.store(false);
    // Control task reopens its listener. acceptClient recreates BOTH ESC PWM
    // channels at 1000 us and starts a NEW five-second gate/command epoch.
  }
  AuvRuntime::recoveryAttempts.store(networkPolicy.attempts());
  AuvRuntime::recoveryPhase.store(networkPolicy.phase());
  AuvRuntime::recoveryReason.store(networkPolicy.reason());
  AuvRuntime::recoveryLastOk.store(networkPolicy.lastOk());
  AuvRuntime::recoveryStalled.store(networkPolicy.stalled(now));
}
}

void setup() {
  Serial.begin(115200);
  AuvRuntime::hardwareBootId = esp_random();
  if (!AuvRuntime::hardwareBootId) AuvRuntime::hardwareBootId = 1;
  AuvRuntime::resetReason = static_cast<uint32_t>(esp_reset_reason());
  Serial.printf("\n%s: ordinary ESP32 integrated control; camera wiring flag=%u\n",
      IntegratedConfig::VERSION, unsigned(BenchConfig::CAMERA_WIRING_CONFIRMED));
  Serial.println(IntegratedConfig::OPERATING_MODE ?
    "Operating mode: fixed MPU/ADS, automatic tether startup at idle; no output until fresh held commands." :
    "All devices disabled at boot; explicit runtime commissioning via port7777.");
  IntegratedControl::safePins();
  Serial.printf("Ethernet SPI=%u MHz; camera SPI=%u Hz; camera firmware unchanged.\n",
      unsigned(BenchConfig::ETH_SPI_MHZ), unsigned(BenchConfig::CAMERA_SPI_HZ));
  // Start safety and sensors independently of successful Ethernet startup.
  // There is only one Control/leak object for the lifetime of this ESP32 boot.
  if (!IntegratedControl::begin()) Serial.println("Controller/sensor task startup failed; keep actuator power off.");
  CameraClient::begin();
  if (xTaskCreatePinnedToCore(Bench::networkWorker, "auv_network", 8192, nullptr, 2,
      &Bench::networkWorkerTask, 0) != pdPASS) {
    Bench::networkWorkerTask = nullptr;
    Serial.println("Network recovery worker unavailable; outputs remain stopped.");
  }
  Serial.println("192.168.50.2:80 /api/status and POST /api/camera; :81/stream. Control commissioning: port7777.");
}

void loop() {
  Bench::serviceNetwork();
  if (!AuvRuntime::networkStopRequested.load() && Bench::ethernetReady.load())
    CameraClient::idleTick(IntegratedControl::linkUp.load());
  static uint32_t last = 0;
  if (millis() - last >= 5000) {
    last = millis();
    const CameraClient::State s = CameraClient::snapshot();
    Serial.printf("eth=%u camera_spi=%u camera_reply=%u frames=%lu transport_errors=%lu heap=%lu network=%s attempts=%lu stalled=%u reset=%lu\n",
        unsigned(IntegratedControl::linkUp.load()),
        unsigned(BenchConfig::CAMERA_WIRING_CONFIRMED), unsigned(CameraClient::live(s)),
        static_cast<unsigned long>(Bench::sentFrames.load()),
        static_cast<unsigned long>(s.transportErrors), static_cast<unsigned long>(ESP.getFreeHeap()),
        AuvNetworkRecovery::phaseName(AuvRuntime::recoveryPhase.load()),
        static_cast<unsigned long>(AuvRuntime::recoveryAttempts.load()),
        unsigned(AuvRuntime::recoveryStalled.load()), static_cast<unsigned long>(AuvRuntime::resetReason));
  }
  delay(5);
}
