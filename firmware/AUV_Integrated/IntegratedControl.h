#pragma once
#include "IntegratedConfig.h"
#include "IntegratedProtocol.h"
#include "LeakProtection.h"
#include "JsonWriter.h"
#include "RuntimeStatus.h"
#if defined(AUV_CONTROL_HOST_TEST)
#include "tests/control_platform.h"
#else
#include <Arduino.h>
#include <atomic>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/sockets.h>
#include <lwip/tcp.h>
#include <fcntl.h>
#include <errno.h>
#include "driver/gpio.h"
#include "PersistentCalibration.h"
#include "Sensors.h"
#endif

namespace IntegratedControl {
namespace C = IntegratedConfig;
static std::atomic<bool> taskReady{false}, watchdogReady{false}, serverReady{false};
static std::atomic<bool> connected{false}, linkUp{false}, enabled{false}, active{false};
static std::atomic<uint32_t> passes{0}, errors{0};
inline const char *boolean(bool b) { return b ? "true" : "false"; }

inline void safePins() {
  if (!C::COMMISSIONING_ALLOWED) return;
  // Output latches LOW before switching directions. No ESC pulse train at boot.
  for (int pin : {C::ESC_LEFT, C::ESC_RIGHT, C::PUMP_FILL, C::PUMP_EMPTY}) {
    gpio_set_level(static_cast<gpio_num_t>(pin), 0); pinMode(pin, OUTPUT);
    digitalWrite(pin, LOW);
  }
}

class Control {
 public:
  void begin() {
    const esp_task_wdt_config_t config = {C::WATCHDOG_MS, 0, true};
    esp_err_t r = esp_task_wdt_init(&config);
    if (r == ESP_ERR_INVALID_STATE) r = esp_task_wdt_reconfigure(&config);
    wdtOk_ = r == ESP_OK && esp_task_wdt_add(nullptr) == ESP_OK;
    watchdogReady.store(wdtOk_);
    policy_.begin(esp_random(), millis());
    calibrationPersistent_ = calibrationStore_.load(calibration_);
    if (!calibrationPersistent_) {
      calibration_ = IntegratedPersistence::commissionedDefaults();
      calibrationPersistent_ = calibrationStore_.save(calibration_);
    }
    safePins();
    // The listener is created/retried by tick only after network startup and
    // outside an acknowledged network reset. The control/leak task starts even
    // if Ethernet initialization fails.
    listenerRetryAt_ = millis() - 1000;
    serverReady.store(false);
    taskReady.store(true);
    event_ = !wdtOk_ ? "watchdog_unavailable" :
      !C::COMMISSIONING_ALLOWED ? "commissioning_locked" : "all_devices_disabled";
    if (C::OPERATING_MODE && C::COMMISSIONING_ALLOWED && wdtOk_) {
      const auto fixed = IntegratedProtocol::operatingConfiguration(false);
      operatingSensorsConfigured_ = IntegratedSensors::configure(sensorConfig(fixed, calibration_));
      policy_.configure(fixed, millis()); ++revision_;
      event_ = operatingSensorsConfigured_ ? "operating_waiting_for_tether" : "sensor_configuration_rejected";
    }
    challengeAt_ = stateAt_ = millis() - C::TELEMETRY_MS;
  }

  void tick() {
    uint32_t now = millis();
    updateLeak(now);
    if (policy_.gate().tick(now)) { ++timeouts_; event_ = "command_timeout"; }
    writeOutputs(now);
    if (AuvRuntime::networkStopRequested.load()) {
      if (!networkSuspended_) {
        disconnect("network_recovery_stopped");
        if (listener_ >= 0) lwip_close(listener_);
        listener_ = -1; serverReady.store(false); networkSuspended_ = true;
      }
      // Publish only after this sole output-owning task has detached outputs,
      // invalidated command authority, and closed its network sockets.
      AuvRuntime::networkQuiesced.store(true);
    } else {
      if (networkSuspended_) {
        networkSuspended_ = false; listenerRetryAt_ = now - 1000;
      }
      AuvRuntime::networkQuiesced.store(false);
      if (listener_ < 0 && linkUp.load() && uint32_t(now - listenerRetryAt_) >= 1000)
        openListener(now);
      if (!linkUp.load() && socket_ >= 0) disconnect("ethernet_link_lost");
      if (socket_ < 0 && listener_ >= 0 && linkUp.load()) acceptClient();
      if (socket_ >= 0) receive();
    }
    now = millis();
    updateLeak(now);
    if (policy_.gate().tick(now)) { ++timeouts_; event_ = "command_timeout"; }
    writeOutputs(now);
    if (uint32_t(now - challengeAt_) >= C::TELEMETRY_MS) {
      challengeAt_ = now; policy_.gate().issueChallenge(now);
    }
    if (socket_ >= 0) {
      transmit();
      if (uint32_t(now - stateAt_) >= C::TELEMETRY_MS) {
        stateAt_ = now;
        if (txUsed_ == txLength_) queueState(now); else ++skipped_;
      }
    }
    if (wdtOk_ && esp_task_wdt_reset() != ESP_OK) {
      stop("watchdog_failure"); detachOutputs(); esp_restart();
    }
    passes.fetch_add(1);
  }

 private:
  void openListener(uint32_t now) {
    listenerRetryAt_ = now;
    listener_ = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener_ >= 0) {
      const int reuse = 1;
      sockaddr_in address = {};
      address.sin_family = AF_INET; address.sin_port = htons(C::CONTROL_PORT);
      address.sin_addr.s_addr = htonl(INADDR_ANY);
      if (lwip_setsockopt(listener_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0 ||
          lwip_fcntl(listener_, F_SETFL, O_NONBLOCK) < 0 ||
          lwip_bind(listener_, reinterpret_cast<sockaddr *>(&address), sizeof(address)) < 0 ||
          lwip_listen(listener_, 1) < 0) { lwip_close(listener_); listener_ = -1; }
    }
    serverReady.store(listener_ >= 0 && wdtOk_);
    if (listener_ < 0) { ++errors; event_ = "listener_retry_failed"; }
  }
  bool leakReady() const { return !C::LEAK_PROTECTION || leak_.ready(); }
  void updateLeak(uint32_t now) {
    if (!C::LEAK_PROTECTION) return;
    const bool wasReady = leak_.ready();
    const auto sample = IntegratedSensors::leakSample(now);
    leak_.update(sample.valid && sample.adcValid, sample.adcVolts, sample.sampledAtMs, now);
    if (!leak_.ready() && (wasReady || policy_.gate().active())) {
      // Invalidate the old lease and tokens, not just mask the physical outputs.
      // Drying/reconnection can never replay a pre-fault command.
      stop(leak_.latched() ? "leak_latched" : "leak_interlock");
    }
  }
  static uint32_t duty(uint16_t us) {
    return uint32_t((uint64_t(us) * ((1u << C::ESC_BITS) - 1u) + 10000u) / 20000u);
  }
  void detachOutputs() {
    if (leftAttached_) ledcDetach(C::ESC_LEFT);
    if (rightAttached_) ledcDetach(C::ESC_RIGHT);
    leftAttached_ = rightAttached_ = false;
    safePins();
    writtenLeft_ = writtenRight_ = 1000; writtenPumpDirection_ = 0;
    enabled.store(false); active.store(false);
  }
  bool attachOutputs() {
    detachOutputs();
    const auto c = policy_.configuration();
    if (!C::COMMISSIONING_ALLOWED || !wdtOk_) return !c.actuators();
    if (c.left) {
      leftAttached_ = ledcAttachChannel(C::ESC_LEFT, C::ESC_HZ, C::ESC_BITS, 0);
      if (leftAttached_ && !ledcWrite(C::ESC_LEFT, duty(1000))) { detachOutputs(); return false; }
    }
    if (c.right) {
      rightAttached_ = ledcAttachChannel(C::ESC_RIGHT, C::ESC_HZ, C::ESC_BITS, 1);
      if (rightAttached_ && !ledcWrite(C::ESC_RIGHT, duty(1000))) { detachOutputs(); return false; }
    }
    if ((c.left && !leftAttached_) || (c.right && !rightAttached_)) { detachOutputs(); return false; }
    enabled.store(c.actuators()); return true;
  }
  void writeOutputs(uint32_t now) {
    const auto c = policy_.configuration();
    const bool allowed = C::COMMISSIONING_ALLOWED && wdtOk_ && socket_ >= 0 &&
      !AuvRuntime::networkStopRequested.load() && linkUp.load() && policy_.gate().ready(now) && leakReady();
    const uint16_t left = allowed && c.left ? policy_.gate().leftUs() : 1000;
    const uint16_t right = allowed && c.right ? policy_.gate().rightUs() : 1000;
    const int8_t pumpDirection = allowed && c.pump ? policy_.pumpDirection() : 0;
    bool ok = true;
    if (leftAttached_ && left != writtenLeft_) ok = ledcWrite(C::ESC_LEFT, duty(left)) && ok;
    if (rightAttached_ && right != writtenRight_) ok = ledcWrite(C::ESC_RIGHT, duty(right)) && ok;
    if (C::COMMISSIONING_ALLOWED && pumpDirection != writtenPumpDirection_) {
      // Break before make: never drive both BTS7960 half-bridges at once.
      digitalWrite(C::PUMP_FILL, LOW);
      digitalWrite(C::PUMP_EMPTY, LOW);
      if (pumpDirection > 0) digitalWrite(C::PUMP_FILL, HIGH);
      else if (pumpDirection < 0) digitalWrite(C::PUMP_EMPTY, HIGH);
    }
    writtenLeft_ = left; writtenRight_ = right; writtenPumpDirection_ = pumpDirection;
    active.store((leftAttached_ && left != 1000) || (rightAttached_ && right != 1000) || pumpDirection != 0);
    if (!ok) {
      policy_.disarm(now); detachOutputs(); ++revision_; event_ = "pwm_write_failed"; ++errors;
    }
  }
  void stop(const char *reason) { policy_.gate().stop(); event_ = reason; writeOutputs(millis()); }
  void disarm(const char *reason) {
    policy_.disarm(millis()); detachOutputs(); ++revision_; event_ = reason;
    // Finish an already-partially-sent framed state on a surviving socket.
    // Its old epoch cannot authorize outputs. A closed/new socket starts clean.
    if (socket_ < 0 || txUsed_ == 0 || txUsed_ == txLength_) txUsed_ = txLength_ = 0;
  }
  void disconnect(const char *reason) {
    if (socket_ >= 0) lwip_close(socket_);
    socket_ = -1; connected.store(false); decoder_.reset();
    disarm(reason);
  }
  void acceptClient() {
    const int fd = lwip_accept(listener_, nullptr, nullptr);
    if (fd < 0) return;
    const int one = 1;
    if (lwip_fcntl(fd, F_SETFL, O_NONBLOCK) < 0 ||
        lwip_setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) < 0) {
      lwip_close(fd); ++errors; return;
    }
    // A new client cannot inherit commissioned actuators or old challenge tokens.
    disarm("client_connected_disarmed"); socket_ = fd; connected.store(true);
    if (C::OPERATING_MODE && C::COMMISSIONING_ALLOWED && wdtOk_ && operatingSensorsConfigured_) {
      policy_.configure(IntegratedProtocol::operatingConfiguration(true), millis()); ++revision_;
      if (!attachOutputs()) { disarm("output_initialization_failed"); ++errors; }
      else event_ = "operating_startup_idle";
    }
    decoder_.reset(); stateAt_ = challengeAt_ = millis() - C::TELEMETRY_MS;
  }
  IntegratedSensors::Config sensorConfig(const IntegratedProtocol::Configuration &c,
                                        const IntegratedProtocol::Calibration &a) {
    IntegratedSensors::Config s;
    s.mpu = c.mpu; s.sonar = c.sonar; s.ads = c.ads;
    s.leak = C::LEAK_PROTECTION && c.ads;
    s.batteryCalibrated = a.batteryVerified; s.batteryRatio = a.batteryRatio; s.batteryGain = a.batteryGain;
    const bool depthEnabled = a.depthVerified || a.depthProvisional;
    s.depthCalibrated = depthEnabled;
    s.depthV4 = depthEnabled ? a.depthV4 : NAN;
    s.depthV20 = depthEnabled ? a.depthV20 : NAN;
    s.depthRange = depthEnabled ? a.depthRange : NAN;
    return s;
  }
  void handle(const IntegratedProtocol::Message &m) {
    using K = IntegratedProtocol::Kind;
    if (m.kind == K::Stop) { stop("user_stop"); return; }
    if (m.kind == K::Disarm) { disarm("user_disarm"); return; }
    if (m.kind == K::Invalid) { stop("invalid_command"); ++errors; return; }
    if (!C::COMMISSIONING_ALLOWED || !wdtOk_) { stop("commissioning_locked"); return; }
    if (m.kind == K::Command) {
      updateLeak(millis());
      if (!leakReady()) { stop("leak_interlock_command_rejected"); return; }
      event_ = policy_.command(m, millis()) ? "accepted" : "rejected_command";
      writeOutputs(millis()); return;
    }
    // Operating builds use fixed installed hardware and read-only calibration.
    // Old bench tabs cannot silently reconfigure hardware or overwrite NVS.
    if (C::OPERATING_MODE) { stop("operating_configuration_locked"); return; }
    // Authority validation also commands safe idle before touching configuration.
    if (!policy_.authority(m, millis())) { stop("rejected_configuration_token"); return; }
    writeOutputs(millis());
    const auto next = m.kind == K::Configure ? m.configuration : policy_.configuration();
    const auto calibration = m.kind == K::Calibrate ? m.calibration : calibration_;
    const auto sensors = sensorConfig(next, calibration);
    if (!IntegratedSensors::validConfig(sensors)) {
      disarm("sensor_configuration_rejected"); return;
    }
    if (m.kind == K::Calibrate && !calibrationStore_.save(calibration)) {
      disarm("calibration_persist_failed"); return;
    }
    if (!IntegratedSensors::configure(sensors)) {
      disarm("sensor_configuration_rejected"); return;
    }
    calibration_ = calibration;
    if (m.kind == K::Calibrate) calibrationPersistent_ = true;
    policy_.configure(next, millis()); ++revision_;
    if (!attachOutputs()) { disarm("output_initialization_failed"); ++errors; }
    else event_ = m.kind == K::Configure ? "configured_startup_gate" : "calibrated_startup_gate";
    // Discard unsent old-epoch state; never splice a new frame after a partial old one.
    if (txUsed_ != 0 && txUsed_ != txLength_) {
      // Keep finishing that old framed state, then publish the new epoch. Its
      // old tokens are already invalid and cannot run outputs.
    } else txUsed_ = txLength_ = 0;
    stateAt_ = challengeAt_ = millis() - C::TELEMETRY_MS;
  }
  void receive() {
    const uint32_t started = micros();
    size_t count = 0;
    while (count < C::RX_BUDGET_BYTES && uint32_t(micros() - started) < C::RX_BUDGET_US) {
      char byte;
      const int n = lwip_recv(socket_, &byte, 1, MSG_DONTWAIT);
      if (n == 0) { disconnect("client_disconnected"); break; }
      if (n < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
          ++errors; disconnect("socket_receive_error");
        }
        break;
      }
      ++count;
      const auto result = decoder_.feed(byte);
      if (result == AuvLink::DecodeResult::Error) { stop("invalid_frame"); ++errors; break; }
      if (result == AuvLink::DecodeResult::Ready) {
        handle(IntegratedProtocol::parse(decoder_.payload(), decoder_.length())); break;
      }
    }
  }
  void transmit() {
    if (txUsed_ >= txLength_ || socket_ < 0) return;
    if (uint32_t(millis() - txStartedAt_) >= 500) { ++errors; disconnect("telemetry_send_timeout"); return; }
    const size_t count = min(size_t(512), txLength_ - txUsed_);
    const int n = lwip_send(socket_, tx_ + txUsed_, count, MSG_DONTWAIT);
    if (n > 0) txUsed_ += size_t(n);
    else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
      ++errors; disconnect("socket_send_error");
    }
  }
  void queueState(uint32_t now) {
    auto &g = policy_.gate();
    const auto c = policy_.configuration();
    const bool controlReady = C::COMMISSIONING_ALLOWED && wdtOk_ && g.ready(now) && leakReady();
    JsonWriter j(json_, sizeof(json_));
    j.add("{\"type\":\"state\",\"version\":\"%s\",\"boot_id\":%lu,\"challenge_id\":%lu,\"last_seq\":%lu,\"uptime_ms\":%lu,",
      C::VERSION, (unsigned long)g.bootId(), (unsigned long)g.challengeId(),
      (unsigned long)g.lastSequence(), (unsigned long)now);
    j.add("\"wiring_confirmed\":%s,\"actuators_enabled\":%s,\"control_ready\":%s,\"escs_armed\":%s,",
      boolean(C::COMMISSIONING_ALLOWED), boolean(enabled.load()), boolean(controlReady),
      boolean(controlReady && (c.left || c.right) && (!c.left || leftAttached_) && (!c.right || rightAttached_)));
    j.add("\"operating_mode\":%s,", boolean(C::OPERATING_MODE));
    j.add("\"hardware_boot_id\":%lu,\"reset_reason\":%lu,\"network_recovery\":{\"attempts\":%lu,\"phase\":\"%s\",\"reason\":\"%s\",\"last_ok\":%s,\"stalled\":%s},",
      (unsigned long)AuvRuntime::hardwareBootId, (unsigned long)AuvRuntime::resetReason,
      (unsigned long)AuvRuntime::recoveryAttempts.load(),
      AuvNetworkRecovery::phaseName(AuvRuntime::recoveryPhase.load()),
      AuvNetworkRecovery::reasonName(AuvRuntime::recoveryReason.load()),
      boolean(AuvRuntime::recoveryLastOk.load()), boolean(AuvRuntime::recoveryStalled.load()));
    j.add("\"leak_protection\":{\"enabled\":%s,\"ready\":%s,\"latched\":%s,\"state\":\"%s\"},",
      boolean(C::LEAK_PROTECTION), boolean(leakReady()), boolean(leak_.latched()),
      C::LEAK_PROTECTION ? leak_.state() : "disabled");
    j.add("\"left_pwm_active\":%s,\"right_pwm_active\":%s,\"left_us\":%u,\"right_us\":%u,\"pump_on\":%s,\"pump_direction\":%d,",
      boolean(leftAttached_), boolean(rightAttached_), unsigned(writtenLeft_), unsigned(writtenRight_),
      boolean(writtenPumpDirection_ != 0), int(writtenPumpDirection_));
    j.add("\"configuration_revision\":%lu,\"configuration\":{\"mpu\":%s,\"sonar\":%s,\"ads\":%s,\"left\":%s,\"right\":%s,\"pump\":%s},",
      (unsigned long)revision_, boolean(c.mpu), boolean(c.sonar), boolean(c.ads), boolean(c.left), boolean(c.right), boolean(c.pump));
    j.add("\"calibration\":{\"persistent\":%s,\"battery_verified\":%s,\"battery_ratio\":%.5f,\"battery_gain\":%.5f,\"depth_verified\":%s,\"depth_provisional\":%s,\"depth_v4\":%.5f,\"depth_v20\":%.5f,\"depth_range_m\":%.5f},",
      boolean(calibrationPersistent_),
      boolean(calibration_.batteryVerified), double(calibration_.batteryRatio), double(calibration_.batteryGain),
      boolean(calibration_.depthVerified), boolean(calibration_.depthProvisional),
      double(calibration_.depthV4), double(calibration_.depthV20), double(calibration_.depthRange));
    j.add("\"event\":\"%s\",\"watchdog_ok\":%s,\"command_timeouts\":%lu,\"telemetry_skipped\":%lu,\"control_passes\":%lu,\"control_errors\":%lu,\"sensors\":",
      event_, boolean(wdtOk_), (unsigned long)timeouts_, (unsigned long)skipped_,
      (unsigned long)passes.load(), (unsigned long)errors.load());
    IntegratedSensors::appendJson(j, now); j.add("}");
    if (!j.ok()) { ++skipped_; stop("telemetry_overflow"); return; }
    txLength_ = AuvLink::encodeLine(json_, j.size(), tx_, sizeof(tx_));
    txUsed_ = 0; txStartedAt_ = millis();
  }
  IntegratedProtocol::Policy policy_;
  AuvLeak::Interlock leak_;
  IntegratedProtocol::Calibration calibration_;
  IntegratedPersistence::Store calibrationStore_;
  AuvLink::LineDecoder decoder_;
  int listener_ = -1, socket_ = -1;
  bool wdtOk_ = false, leftAttached_ = false, rightAttached_ = false;
  int8_t writtenPumpDirection_ = 0;
  bool calibrationPersistent_ = false;
  bool operatingSensorsConfigured_ = false;
  bool networkSuspended_ = false;
  uint32_t listenerRetryAt_ = 0;
  uint16_t writtenLeft_ = 1000, writtenRight_ = 1000;
  uint32_t challengeAt_ = 0, stateAt_ = 0, txStartedAt_ = 0, revision_ = 0, timeouts_ = 0, skipped_ = 0;
  const char *event_ = "booting";
  char json_[AuvLink::MAX_PAYLOAD + 1] = {}, tx_[AuvLink::MAX_FRAME] = {};
  size_t txUsed_ = 0, txLength_ = 0;
};
inline void task(void *) {
  static Control control;
  control.begin();
  for (;;) { control.tick(); vTaskDelay(pdMS_TO_TICKS(2)); }
}
inline bool begin() {
  safePins();
  if (!IntegratedSensors::begin()) return false;
  return xTaskCreatePinnedToCore(task, "auv_control", 8192, nullptr, 4, nullptr, 1) == pdPASS;
}
}
