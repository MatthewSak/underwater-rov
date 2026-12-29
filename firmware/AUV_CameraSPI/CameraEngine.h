#pragma once
#include <Arduino.h>
#include <atomic>
#include "esp_camera.h"
#include "CameraProtocol.h"
// Adapted from the retained camera bridge. Capture-worker task owns init,
// frame capture/return and every sensor setter. No network server here.
namespace AuvCamera {
using Mode = AuvCameraProtocol::Mode;
struct Configuration {
  Mode active = Mode::unavailable, requested = Mode::unavailable, maximum = Mode::unavailable;
  uint8_t quality = 0, requestedQuality = 12, buffers = 0;
  uint16_t sensorPid = 0;
  uint32_t requestRevision = 0, processedRevision = 0, appliedRevision = 0, epoch = 0;
  bool valid = false, transitioning = false, failed = false, allocationFallback = false;
};
enum class RequestResult { accepted, invalid, unavailable, schedulingFailed };
namespace detail {
static Configuration configuration;
static portMUX_TYPE configurationMux = portMUX_INITIALIZER_UNLOCKED;
static std::atomic<bool> ready{false}, psram{false};
static std::atomic<uint32_t> errorCount{0};
// Owned only by the capture-worker task. Never infer rollback state
// from sensor.status: some drivers update that before failed register writes.
static Mode lastGoodMode = Mode::unavailable;
static uint8_t lastGoodQuality = 12;

inline const char *name(Mode mode) {
  return AuvCameraProtocol::modeName(mode);
}

inline Configuration snapshot() {
  portENTER_CRITICAL(&configurationMux);
  const Configuration result = configuration;
  portEXIT_CRITICAL(&configurationMux);
  return result;
}

inline framesize_t size(Mode mode) {
  switch (mode) {
    case Mode::uxga: return FRAMESIZE_UXGA;
    case Mode::sxga: return FRAMESIZE_SXGA;
    case Mode::xga: return FRAMESIZE_XGA;
    case Mode::svga: return FRAMESIZE_SVGA;
    case Mode::vga: return FRAMESIZE_VGA;
    default: return FRAMESIZE_QVGA;
  }
}

inline bool matches(camera_fb_t *frame, Mode mode) {
  uint16_t w = 0, h = 0;
  return frame && frame->format == PIXFORMAT_JPEG &&
      AuvCameraProtocol::jpegDimensions(frame->buf, frame->len, w, h) &&
      w == AuvCameraProtocol::width(mode) && h == AuvCameraProtocol::height(mode);
}

inline bool setBoth(sensor_t *sensor, Mode mode, uint8_t quality) {
  if (!sensor || !sensor->set_framesize || !sensor->set_quality) return false;
  const int sizeResult = sensor->set_framesize(sensor, size(mode));
  const int qualityResult = sensor->set_quality(sensor, quality);
  return sizeResult == 0 && qualityResult == 0;
}

// All callers own the capture-worker task. Every acquired
// frame is returned. Calls are bounded in count; the driver itself may wait up
// to four seconds for a missing frame, isolated from bridge/control tasks.
inline bool verifyAfterSettling(Mode mode, uint8_t buffers) {
  for (uint8_t n = 0; n < buffers + 1; ++n) {
    camera_fb_t *old = esp_camera_fb_get();
    if (!old) return false;
    esp_camera_fb_return(old);
    delay(1);
  }
  for (uint8_t n = 0; n < 2; ++n) {
    camera_fb_t *frame = esp_camera_fb_get();
    if (!frame) return false;
    const bool correct = matches(frame, mode);
    esp_camera_fb_return(frame);
    if (correct) return true;
    delay(1);
  }
  return false;
}

// Only the capture worker changes sensor registers, with no frame checked out.
// Publish active mode/quality only after valid JPEG dimensions are observed.
inline void applyPendingConfiguration() {
  const Configuration target = snapshot();
  if (target.requestRevision == target.processedRevision) return;
  const bool noChange = target.valid && target.requested == target.active &&
      target.requestedQuality == target.quality;
  if (noChange) {
    portENTER_CRITICAL(&configurationMux);
    configuration.processedRevision = target.requestRevision;
    configuration.appliedRevision = target.requestRevision;
    configuration.failed = false;
    portEXIT_CRITICAL(&configurationMux);
    return;
  }
  portENTER_CRITICAL(&configurationMux);
  configuration.transitioning = true;
  configuration.valid = false;
  ++configuration.epoch;
  portEXIT_CRITICAL(&configurationMux);
  sensor_t *sensor = esp_camera_sensor_get();
  const bool applied = setBoth(sensor, target.requested, target.requestedQuality) &&
      verifyAfterSettling(target.requested, target.buffers);
  bool restored = false;
  if (applied) {
    lastGoodMode = target.requested;
    lastGoodQuality = target.requestedQuality;
  } else {
    errorCount.fetch_add(1);
    restored = lastGoodMode != Mode::unavailable &&
        setBoth(sensor, lastGoodMode, lastGoodQuality) &&
        verifyAfterSettling(lastGoodMode, target.buffers);
  }
  portENTER_CRITICAL(&configurationMux);
  configuration.processedRevision = target.requestRevision;
  configuration.transitioning = false;
  configuration.failed = !applied;
  configuration.valid = applied || restored;
  configuration.active = configuration.valid ? lastGoodMode : Mode::unavailable;
  configuration.quality = configuration.valid ? lastGoodQuality : 0;
  if (applied) configuration.appliedRevision = target.requestRevision;
  portEXIT_CRITICAL(&configurationMux);
}

}  // namespace detail

inline bool begin() {
  if (detail::ready.load()) return true;
  const bool withPsram = psramFound();
  detail::psram.store(withPsram);
  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;
  config.pin_d0 = 5; config.pin_d1 = 18; config.pin_d2 = 19; config.pin_d3 = 21;
  config.pin_d4 = 36; config.pin_d5 = 39; config.pin_d6 = 34; config.pin_d7 = 35;
  config.pin_xclk = 0; config.pin_pclk = 22; config.pin_vsync = 25; config.pin_href = 23;
  config.pin_sccb_sda = 26; config.pin_sccb_scl = 27;
  config.pin_pwdn = 32; config.pin_reset = -1;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;
  config.jpeg_quality = 12;
  config.fb_count = withPsram ? 2 : 1;
  config.fb_location = withPsram ? CAMERA_FB_IN_PSRAM : CAMERA_FB_IN_DRAM;
  config.grab_mode = withPsram ? CAMERA_GRAB_LATEST : CAMERA_GRAB_WHEN_EMPTY;

  // Runtime setters do NOT enlarge buffers. Attempt the highest permitted
  // allocation first, then bounded progressively smaller fallbacks at startup.
  // No runtime reinitialization occurs while another task owns a frame lease.
  const Mode candidates[] = {Mode::uxga, Mode::sxga, Mode::xga,
      Mode::svga, Mode::vga, Mode::qvga};
  uint8_t failedAttempts = 0;
  for (Mode candidate : candidates) {
    if (!withPsram && candidate != Mode::qvga) continue;
    config.frame_size = detail::size(candidate);
    if (esp_camera_init(&config) != ESP_OK) {
      detail::errorCount.fetch_add(1);
      ++failedAttempts;
      // Probe/config failures normally clean up internally. Defensive deinit
      // also covers partially initialized state; INVALID_STATE is harmless.
      esp_camera_deinit();
      continue;
    }
    sensor_t *sensor = esp_camera_sensor_get();
    camera_sensor_info_t *info = sensor ? esp_camera_sensor_get_info(&sensor->id) : nullptr;
    Mode maximum = Mode::unavailable;
    if (sensor) {
      portENTER_CRITICAL(&detail::configurationMux);
      detail::configuration.sensorPid = sensor->id.PID;
      portEXIT_CRITICAL(&detail::configurationMux);
    }
    if (sensor && info && info->support_jpeg &&
        sensor->status.framesize >= 0 && sensor->status.framesize < FRAMESIZE_INVALID) {
      // Camera init can clamp the requested allocation to the sensor's ceiling.
      const resolution_info_t &allocated = resolution[sensor->status.framesize];
      const resolution_info_t &sensorMaximum = resolution[info->max_size];
      for (uint8_t n = 1; n <= static_cast<uint8_t>(candidate); ++n) {
        const Mode option = static_cast<Mode>(n);
        if (AuvCameraProtocol::width(option) <= allocated.width &&
            AuvCameraProtocol::height(option) <= allocated.height &&
            AuvCameraProtocol::width(option) <= sensorMaximum.width &&
            AuvCameraProtocol::height(option) <= sensorMaximum.height) maximum = option;
      }
    }
    const Mode initial = maximum >= Mode::vga ? Mode::vga : Mode::qvga;
    if (maximum == Mode::unavailable ||
        !detail::setBoth(sensor, initial, 12) ||
        !detail::verifyAfterSettling(initial, static_cast<uint8_t>(config.fb_count))) {
      detail::errorCount.fetch_add(1);
      ++failedAttempts;
      esp_camera_deinit();
      continue;
    }
    detail::lastGoodMode = initial;
    detail::lastGoodQuality = 12;
    portENTER_CRITICAL(&detail::configurationMux);
    Configuration &state = detail::configuration;
    state.active = state.requested = initial;
    state.maximum = maximum;
    state.quality = state.requestedQuality = 12;
    state.buffers = static_cast<uint8_t>(config.fb_count);
    state.sensorPid = sensor->id.PID;
    state.valid = true;
    state.epoch = 1;
    state.allocationFallback = failedAttempts != 0;
    portEXIT_CRITICAL(&detail::configurationMux);
    detail::ready.store(true);
    return true;
  }
  return false;
}


// Mailbox only. Sensor APIs are exclusively owned by the capture worker.
inline RequestResult requestConfiguration(const AuvCameraProtocol::Request &request) {
  if (!detail::ready.load()) return RequestResult::unavailable;
  if (!request.hasMode && !request.hasQuality) return RequestResult::invalid;
  portENTER_CRITICAL(&detail::configurationMux);
  Configuration &state = detail::configuration;
  const Mode mode = request.hasMode ? request.mode : state.requested;
  const uint8_t quality = request.hasQuality ? request.quality : state.requestedQuality;
  const bool valid = mode != Mode::unavailable && mode <= state.maximum && quality >= 10 && quality <= 30;
  if (valid) {
    state.requested = mode; state.requestedQuality = quality;
    ++state.requestRevision;
    if (!state.requestRevision) ++state.requestRevision;
  }
  portEXIT_CRITICAL(&detail::configurationMux);
  return valid ? RequestResult::accepted : RequestResult::invalid;
}
inline Configuration configuration() { return detail::snapshot(); }
inline bool initialised() { return detail::ready.load(); }
inline bool hasPsram() { return detail::psram.load(); }
inline uint32_t errors() { return detail::errorCount.load(); }
}  // namespace AuvCamera
