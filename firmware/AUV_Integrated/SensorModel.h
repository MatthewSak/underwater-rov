#pragma once
#include <math.h>
#include <stdint.h>
#include "AnalogTelemetry.h"
#include "JsonWriter.h"

// Value-only sensor configuration/state helpers, also exercised by host tests.
// Physical I/O is owned exclusively by the worker in Sensors.h.
namespace IntegratedSensors {
constexpr int ADS_SDA = 16, ADS_SCL = 17;
constexpr int MPU_SDA = 32, MPU_SCL = 33;
constexpr uint8_t ADS_ADDRESS = 0x48;
constexpr uint32_t MPU_STALE_MS = 1000, SONAR_STALE_MS = 2000;

struct Config {
  bool mpu = false, sonar = false, ads = false;
  bool leak = false;
  bool batteryCalibrated = false, depthCalibrated = false;
  float batteryRatio = 5.0f, batteryGain = 1.0f;
  float depthV4 = NAN, depthV20 = NAN, depthRange = NAN;
};

inline bool validConfig(const Config &c) {
  // GPIO32/33 now belong to the MPU6050's independent I2C bus. The removed
  // ultrasonic sensor cannot be re-enabled without a deliberate pin remap.
  if (c.sonar || (c.leak && !c.ads)) return false;
  AuvAnalog::BatteryCalibration battery;
  battery.dividerRatio = c.batteryRatio; battery.gain = c.batteryGain;
  if (!AuvAnalog::validBatteryCalibration(battery) ||
      !isfinite(3.3f * c.batteryRatio * c.batteryGain)) return false;
  if (isinf(c.depthV4) || isinf(c.depthV20) || isinf(c.depthRange)) return false;
  if (!c.depthCalibrated) return true;
  AuvAnalog::DepthCalibration depth;
  depth.enabled = true; depth.vAt4mA = c.depthV4;
  depth.vAt20mA = c.depthV20; depth.rangeMetres = c.depthRange;
  return AuvAnalog::validDepthCalibration(depth);
}

struct Snapshot {
  bool published = false, i2cReady = false, mpuOk = false, mpuSample = false;
  bool sonarOk = false, sonarSample = false;
  uint32_t publishedAt = 0, revision = 0, mpuAt = 0, sonarAt = 0;
  uint8_t mpuId = 0, mpuAddress = 0;
  float accel[3] = {NAN, NAN, NAN}, gyro[3] = {NAN, NAN, NAN};
  uint16_t sonarMm = 0;
  uint32_t sonarEchoUs = 0, sonarErrors = 0;
  AuvAnalog::Snapshot analog;
};

inline uint32_t snapshotAge(uint32_t now, uint32_t sampledAt) {
  const uint32_t age = now - sampledAt;
  // The control task can capture `now` immediately before the sensor task
  // publishes a newer snapshot. Treat that tiny apparent future timestamp as
  // current, rather than as a nearly UINT32_MAX-old stale sample. Real millis()
  // wrap still produces the correct small positive age.
  return static_cast<int32_t>(age) < 0 ? 0u : age;
}

inline void refreshChannel(AuvAnalog::ChannelSample &s, uint32_t now) {
  if (!s.hasSample) return;
  s.ageMs = snapshotAge(now, s.sampledAtMs);
  if (s.ageMs > AuvAnalog::STALE_AFTER_MS) {
    s.valid = s.adcValid = false;
    s.fault = AuvAnalog::Fault::Stale;
  }
}

inline Snapshot visibleSnapshot(Snapshot s, const Config &c, uint32_t revision,
                                uint32_t now) {
  // Configuration changes may arrive during a bounded sensor transaction.
  // Never label a result acquired under the old scale or enable state as new.
  if (s.revision != revision) s = Snapshot{};
  if (!s.published || snapshotAge(now, s.publishedAt) > AuvAnalog::STALE_AFTER_MS) {
    s.mpuOk = s.sonarOk = s.analog.adcOnline = false;
    if (s.published) s.analog.lastBusFault = AuvAnalog::Fault::Stale;
  }
  s.mpuOk = c.mpu && s.mpuOk && s.mpuSample && snapshotAge(now, s.mpuAt) <= MPU_STALE_MS;
  s.sonarOk = c.sonar && s.sonarOk && s.sonarSample && snapshotAge(now, s.sonarAt) <= SONAR_STALE_MS;
  if (!c.mpu) { s.mpuId = s.mpuAddress = 0; s.mpuSample = false; }
  if (!c.sonar) { s.sonarEchoUs = 0; s.sonarSample = false; }
  if (!c.ads) {
    s.analog = AuvAnalog::Snapshot{};
    s.analog.lastBusFault = s.analog.battery.fault = s.analog.depth.fault = s.analog.leak.fault = AuvAnalog::Fault::Disabled;
  } else {
    refreshChannel(s.analog.battery, now); refreshChannel(s.analog.depth, now);
    refreshChannel(s.analog.leak, now);
    if (!c.leak) { s.analog.leak = AuvAnalog::ChannelSample{}; s.analog.leak.fault = AuvAnalog::Fault::Disabled; }
    if (!c.batteryCalibrated) {
      s.analog.battery.valid = false;
      s.analog.battery.packVolts = s.analog.battery.filteredVolts = NAN;
      if (s.analog.battery.adcValid) s.analog.battery.fault = AuvAnalog::Fault::Disabled;
    }
    if (!c.depthCalibrated) {
      s.analog.depth.valid = false; s.analog.depth.metres = NAN;
      s.analog.depth.calibrationConfigured = s.analog.depth.disconnectDetectable = false;
      if (s.analog.depth.adcValid) s.analog.depth.fault = AuvAnalog::Fault::Disabled;
    }
  }
  return s;
}

inline const char *boolean(bool value) { return value ? "true" : "false"; }
inline void ageJson(JsonWriter &j, bool sampled, uint32_t age) {
  if (sampled) j.add("%lu", static_cast<unsigned long>(age)); else j.add("null");
}
inline void rawJson(JsonWriter &j, const AuvAnalog::ChannelSample &s) {
  // Diagnostic voltage is deliberately visible even for stale/out-of-range
  // samples. The age/fault/valid fields must be consulted before using it.
  j.add(",\"adc_volts\":"); j.number(s.hasSample, s.adcVolts);
  j.add(",\"raw_code\":");
  if (s.hasSample) j.add("%d", int(s.rawCode)); else j.add("null");
  j.add(",\"age_ms\":"); ageJson(j, s.hasSample, s.ageMs);
  j.add(",\"fault\":\"%s\"", AuvAnalog::faultName(s.fault));
}
inline void appendSnapshotJson(JsonWriter &j, const Config &c, Snapshot s,
    uint32_t requested, uint32_t applied, bool ready, uint32_t now) {
  s = visibleSnapshot(s, c, requested, now);
  j.add("{\"task_ready\":%s,\"config_pending\":%s,\"requested_revision\":%lu,\"applied_revision\":%lu,\"i2c_ready\":%s,\"config\":{\"mpu\":%s,\"sonar\":%s,\"ads\":%s,\"battery_calibrated\":%s,\"battery_ratio\":",
      boolean(ready), boolean(requested != applied), static_cast<unsigned long>(requested),
      static_cast<unsigned long>(applied), boolean(s.i2cReady), boolean(c.mpu),
      boolean(c.sonar), boolean(c.ads), boolean(c.batteryCalibrated));
  j.number(true, c.batteryRatio); j.add(",\"battery_gain\":"); j.number(true, c.batteryGain);
  j.add(",\"depth_calibrated\":%s,\"depth_v4\":", boolean(c.depthCalibrated));
  j.number(true, c.depthV4); j.add(",\"depth_v20\":"); j.number(true, c.depthV20);
  j.add(",\"depth_range\":"); j.number(true, c.depthRange);
  j.add("},\"mpu\":{\"ok\":%s,\"id\":%u,\"address\":%u,\"age_ms\":",
      boolean(s.mpuOk), unsigned(s.mpuId), unsigned(s.mpuAddress));
  ageJson(j, s.mpuSample, snapshotAge(now, s.mpuAt)); j.add(",\"accel_g\":[");
  for (unsigned i = 0; i < 3; ++i) { if (i) j.add(","); j.number(s.mpuOk, s.accel[i]); }
  j.add("],\"gyro_dps\":[");
  for (unsigned i = 0; i < 3; ++i) { if (i) j.add(","); j.number(s.mpuOk, s.gyro[i]); }
  j.add("],\"orientation_valid\":false},\"sonar\":{\"ok\":%s,\"mm\":", boolean(s.sonarOk));
  if (s.sonarOk) j.add("%u", unsigned(s.sonarMm)); else j.add("null");
  j.add(",\"echo_us\":%lu,\"age_ms\":", static_cast<unsigned long>(s.sonarEchoUs));
  ageJson(j, s.sonarSample, snapshotAge(now, s.sonarAt));
  j.add(",\"errors\":%lu,\"medium\":\"air_bench_unvalidated_underwater\"},\"ads\":{\"online\":%s,\"address\":%u,\"address_auto\":%s,\"address_selected\":%s,\"address_scan_mask\":%u,\"address_scans\":%lu,\"errors\":%lu,\"fault\":\"%s\",\"battery\":{\"valid\":%s,\"volts\":",
      static_cast<unsigned long>(s.sonarErrors), boolean(s.analog.adcOnline), unsigned(s.analog.address),
      boolean(s.analog.addressAuto), boolean(s.analog.addressSelected), unsigned(s.analog.addressScanMask),
      static_cast<unsigned long>(s.analog.addressScans),
      static_cast<unsigned long>(s.analog.errors), AuvAnalog::faultName(s.analog.lastBusFault),
      boolean(s.analog.battery.valid));
  j.number(s.analog.battery.valid, s.analog.battery.packVolts);
  j.add(",\"filtered_volts\":"); j.number(s.analog.battery.valid, s.analog.battery.filteredVolts);
  rawJson(j, s.analog.battery);
  j.add("},\"depth\":{\"valid\":%s,\"metres\":", boolean(s.analog.depth.valid));
  j.number(s.analog.depth.valid, s.analog.depth.metres); rawJson(j, s.analog.depth);
  j.add(",\"disconnect_detectable\":%s},\"leak\":{\"enabled\":%s,\"valid\":%s",
      boolean(s.analog.depth.disconnectDetectable), boolean(c.leak), boolean(s.analog.leak.valid));
  rawJson(j, s.analog.leak); j.add("}}}");
}
}  // namespace IntegratedSensors
