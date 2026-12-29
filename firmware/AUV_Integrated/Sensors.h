#pragma once
#include <Arduino.h>
#include <Wire.h>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "SensorModel.h"

namespace IntegratedSensors {
static std::atomic<bool> taskReady{false};
namespace detail {
#if defined(ARDUINO_ARCH_ESP32)
static TwoWire mpuWire(1);
#else
static TwoWire mpuWire;
#endif
static portMUX_TYPE stateMux = portMUX_INITIALIZER_UNLOCKED;
static Config desired;
static Snapshot published;
static uint32_t requestedRevision = 0, appliedRevision = 0;
static bool taskCreated = false;

inline bool readMpu(uint8_t address, uint8_t reg, uint8_t *bytes, size_t length) {
  mpuWire.beginTransmission(address); mpuWire.write(reg);
  if (mpuWire.endTransmission(false) != 0 ||
      mpuWire.requestFrom(address, length, true) != length) return false;
  for (size_t i = 0; i < length; ++i) {
    const int value = mpuWire.read();
    if (value < 0) return false;
    bytes[i] = static_cast<uint8_t>(value);
  }
  return true;
}
inline bool writeMpu(uint8_t address, uint8_t reg, uint8_t value) {
  mpuWire.beginTransmission(address); mpuWire.write(reg); mpuWire.write(value);
  return mpuWire.endTransmission(true) == 0;
}
inline bool initialiseMpu(uint8_t &address, uint8_t &identity) {
  for (uint8_t candidate : {uint8_t(0x68), uint8_t(0x69)}) {
    uint8_t id = 0;
    if (!readMpu(candidate, 0x75, &id, 1) || (id != 0x68 && id != 0x70)) continue;
    // Expose 0x70 as a compatible legacy variant, not a proven MPU6050 identity.
    address = candidate; identity = id;
    return writeMpu(address, 0x6B, 0x01) && writeMpu(address, 0x6C, 0x00) &&
        writeMpu(address, 0x1B, 0x00) && writeMpu(address, 0x1C, 0x00) &&
        writeMpu(address, 0x1A, 0x03) && writeMpu(address, 0x19, 0x09);
  }
  return false;
}
inline int16_t signedWord(const uint8_t *p) {
  const uint16_t value = uint16_t(p[0]) << 8 | uint16_t(p[1]);
  return int16_t(value & 0x8000u ? int32_t(value) - 65536 : value);
}

// One low-priority task owns this worker and ALL Wire calls. No sensor mutex
// is ever held during I/O, pulseIn, formatting or a task wait. step() is also
// exercised against fake GPIO/I2C/time in the host tests.
class Worker {
 public:
  void step() {
    Config incoming;
    uint32_t revision;
    portENTER_CRITICAL(&stateMux);
    incoming = desired; revision = requestedRevision;
    portEXIT_CRITICAL(&stateMux);
    if (!configured_ || revision != revision_) apply(incoming, revision);
    uint32_t now = millis();
    if (config_.ads && !adsWireReady_ && now - adsWireRetryAt_ >= 1000) {
      adsWireRetryAt_ = now; adsWireAttempted_ = true;
      adsWireReady_ = Wire.begin(ADS_SDA, ADS_SCL, 100000);
      if (adsWireReady_) {
        Wire.setTimeOut(5);
        setupAnalog();
      }
    }
    if (config_.mpu && !mpuWireReady_ && now - mpuWireRetryAt_ >= 1000) {
      mpuWireRetryAt_ = now; mpuWireAttempted_ = true;
      mpuWireReady_ = mpuWire.begin(MPU_SDA, MPU_SCL, 100000);
      if (mpuWireReady_) {
        mpuWire.setTimeOut(5);
        mpuRetryAt_ = now - 3000;
      }
    }
    if (adsWireReady_ && config_.ads) analog_.tick(now);
    if (mpuWireReady_ && config_.mpu) {
      if (!mpuInitialised_ && now - mpuRetryAt_ >= 3000) {
        mpuRetryAt_ = now;
        mpuInitialised_ = initialiseMpu(state_.mpuAddress, state_.mpuId);
        mpuReadAt_ = now - 50;
      }
      if (mpuInitialised_ && millis() - mpuReadAt_ >= 50) {
        mpuReadAt_ = millis();
        uint8_t bytes[14];
        if (readMpu(state_.mpuAddress, 0x3B, bytes, sizeof(bytes))) {
          for (unsigned i = 0; i < 3; ++i) {
            state_.accel[i] = signedWord(bytes + 2 * i) / 16384.0f;
            state_.gyro[i] = signedWord(bytes + 8 + 2 * i) / 131.0f;
          }
          state_.mpuAt = millis(); state_.mpuSample = state_.mpuOk = true;
        } else {
          state_.mpuOk = false; mpuInitialised_ = false;
          mpuRetryAt_ = millis();
        }
      }
    }
    now = millis();
    now = millis();
    if (config_.ads && adsWireReady_) state_.analog = analog_.snapshot(now);
    state_.i2cReady = (config_.ads || config_.mpu) &&
                      (!config_.ads || adsWireReady_) &&
                      (!config_.mpu || mpuWireReady_);
    state_.published = true; state_.publishedAt = now; state_.revision = revision_;
    portENTER_CRITICAL(&stateMux);
    // A HTTP configuration can change during I/O. Never publish the old sample
    // over its immediate invalidation; apply the new revision on the next pass.
    if (revision_ == requestedRevision) { published = state_; appliedRevision = revision_; }
    portEXIT_CRITICAL(&stateMux);
  }

 private:
  void setupAnalog() {
    analog_ = AuvAnalog::AnalogTelemetry{};
    if (!config_.ads) return;
    analog_.beginAuto(Wire);
    analog_.enableLeak(config_.leak);
    // The raw conversion still runs without calibration; scaled battery values
    // cannot silently use the assumed divider ratio before verification.
    analog_.configureBattery(config_.batteryCalibrated ? config_.batteryRatio : NAN,
        config_.batteryCalibrated ? config_.batteryGain : NAN);
    if (config_.depthCalibrated)
      analog_.configureDepth(config_.depthV4, config_.depthV20, config_.depthRange);
    else analog_.disableDepth();
  }
  void apply(const Config &next, uint32_t revision) {
    if (!next.ads && adsWireAttempted_) {
      Wire.end(); pinMode(ADS_SDA, INPUT); pinMode(ADS_SCL, INPUT);
      adsWireReady_ = adsWireAttempted_ = false;
    }
    if (!next.mpu && mpuWireAttempted_) {
      mpuWire.end(); pinMode(MPU_SDA, INPUT); pinMode(MPU_SCL, INPUT);
      mpuWireReady_ = mpuWireAttempted_ = false;
    }
    config_ = next; revision_ = revision; configured_ = true;
    state_ = Snapshot{};
    mpuInitialised_ = false;
    const uint32_t now = millis();
    adsWireRetryAt_ = mpuWireRetryAt_ = now - 1000;
    mpuRetryAt_ = now - 3000;
    mpuReadAt_ = now - 50; sonarReadAt_ = now - 600;
    if (adsWireReady_) setupAnalog(); else analog_ = AuvAnalog::AnalogTelemetry{};
  }
  Config config_;
  Snapshot state_;
  AuvAnalog::AnalogTelemetry analog_;
  uint32_t revision_ = 0, adsWireRetryAt_ = 0, mpuWireRetryAt_ = 0;
  uint32_t mpuRetryAt_ = 0, mpuReadAt_ = 0, sonarReadAt_ = 0;
  bool configured_ = false, adsWireReady_ = false, adsWireAttempted_ = false;
  bool mpuWireReady_ = false, mpuWireAttempted_ = false, mpuInitialised_ = false;
};

inline void workerTask(void *) {
  Worker worker;
  taskReady.store(true);
  for (;;) { worker.step(); vTaskDelay(pdMS_TO_TICKS(2)); }
}
}  // namespace detail

inline bool begin() {
  // Call once from setup. Creating this task alone performs no peripheral I/O.
  if (detail::taskCreated) return true;
  detail::taskCreated = xTaskCreatePinnedToCore(detail::workerTask, "auv_sensors",
      6144, nullptr, 1, nullptr, 0) == pdPASS;
  return detail::taskCreated;
}
inline bool configure(const Config &config) {
  // Caller must first enforce stopped/disarmed control and its commissioning
  // gate. This sensor-only layer does not authorize an actuator state change.
  if (!detail::taskCreated || !validConfig(config)) return false;
  portENTER_CRITICAL(&detail::stateMux);
  detail::desired = config;
  ++detail::requestedRevision;
  if (!detail::requestedRevision) ++detail::requestedRevision;
  detail::published = Snapshot{};
  portEXIT_CRITICAL(&detail::stateMux);
  return true;
}
inline Config configuration() {
  portENTER_CRITICAL(&detail::stateMux);
  const Config result = detail::desired;
  portEXIT_CRITICAL(&detail::stateMux);
  return result;
}
inline AuvAnalog::ChannelSample leakSample(uint32_t now) {
  Config config; Snapshot snapshot; uint32_t revision;
  portENTER_CRITICAL(&detail::stateMux);
  config = detail::desired; snapshot = detail::published; revision = detail::requestedRevision;
  portEXIT_CRITICAL(&detail::stateMux);
  snapshot = visibleSnapshot(snapshot, config, revision, now);
  auto leak = snapshot.analog.leak;
  if (!taskReady.load() || !config.leak || !snapshot.analog.adcOnline)
    leak.valid = leak.adcValid = false;
  return leak;
}
inline void appendJson(JsonWriter &j, uint32_t now) {
  Config config; Snapshot snapshot; uint32_t requested, applied;
  portENTER_CRITICAL(&detail::stateMux);
  config = detail::desired; snapshot = detail::published;
  requested = detail::requestedRevision; applied = detail::appliedRevision;
  portEXIT_CRITICAL(&detail::stateMux);
  appendSnapshotJson(j, config, snapshot, requested, applied, taskReady.load(), now);
}
}  // namespace IntegratedSensors
