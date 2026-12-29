#pragma once

#include <Preferences.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include "IntegratedProtocol.h"

namespace IntegratedPersistence {

constexpr uint32_t MAGIC = 0x41555643u;  // "AUVC"
constexpr uint16_t SCHEMA = 1;
constexpr uint8_t BATTERY_VERIFIED = 1u << 0;
constexpr uint8_t DEPTH_VERIFIED = 1u << 1;
constexpr uint8_t DEPTH_PROVISIONAL = 1u << 2;

struct Record {
  uint32_t magic = MAGIC;
  uint16_t schema = SCHEMA;
  uint8_t flags = 0;
  uint8_t reserved = 0;
  float batteryRatio = 5.0f;
  float batteryGain = 1.0f;
  float depthV4 = 0.0f;
  float depthV20 = 1.0f;
  float depthRange = 5.0f;
  uint32_t checksum = 0;
};

inline uint32_t checksum(const Record &record) {
  const auto *bytes = reinterpret_cast<const uint8_t *>(&record);
  uint32_t value = 2166136261u;
  for (size_t i = 0; i < offsetof(Record, checksum); ++i) {
    value ^= bytes[i];
    value *= 16777619u;
  }
  return value;
}

inline bool valid(const IntegratedProtocol::Calibration &c) {
  if (!isfinite(c.batteryRatio) || c.batteryRatio < 1.0f || c.batteryRatio > 20.0f ||
      !isfinite(c.batteryGain) || c.batteryGain < 0.5f || c.batteryGain > 2.0f ||
      !isfinite(c.depthV4) || c.depthV4 < 0.0f || c.depthV4 > 3.3f ||
      !isfinite(c.depthV20) || c.depthV20 < 0.0f || c.depthV20 > 3.3f ||
      !isfinite(c.depthRange) || c.depthRange < 0.1f || c.depthRange > 100.0f ||
      (c.depthVerified && c.depthProvisional)) return false;
  return !(c.depthVerified || c.depthProvisional) || c.depthV20 - c.depthV4 >= 0.1f;
}

inline Record encode(const IntegratedProtocol::Calibration &c) {
  Record record;
  if (c.batteryVerified) record.flags |= BATTERY_VERIFIED;
  if (c.depthVerified) record.flags |= DEPTH_VERIFIED;
  if (c.depthProvisional) record.flags |= DEPTH_PROVISIONAL;
  record.batteryRatio = c.batteryRatio;
  record.batteryGain = c.batteryGain;
  record.depthV4 = c.depthV4;
  record.depthV20 = c.depthV20;
  record.depthRange = c.depthRange;
  record.checksum = checksum(record);
  return record;
}

inline bool decode(const Record &record, IntegratedProtocol::Calibration &c) {
  constexpr uint8_t knownFlags = BATTERY_VERIFIED | DEPTH_VERIFIED | DEPTH_PROVISIONAL;
  if (record.magic != MAGIC || record.schema != SCHEMA || record.reserved != 0 ||
      (record.flags & ~knownFlags) || record.checksum != checksum(record)) return false;
  IntegratedProtocol::Calibration decoded;
  decoded.batteryVerified = record.flags & BATTERY_VERIFIED;
  decoded.depthVerified = record.flags & DEPTH_VERIFIED;
  decoded.depthProvisional = record.flags & DEPTH_PROVISIONAL;
  decoded.batteryRatio = record.batteryRatio;
  decoded.batteryGain = record.batteryGain;
  decoded.depthV4 = record.depthV4;
  decoded.depthV20 = record.depthV20;
  decoded.depthRange = record.depthRange;
  if (!valid(decoded)) return false;
  c = decoded;
  return true;
}

inline IntegratedProtocol::Calibration commissionedDefaults() {
  IntegratedProtocol::Calibration c;
  c.batteryVerified = true;
  c.depthVerified = false;
  c.depthProvisional = true;
  c.batteryRatio = 5.0f;
  c.batteryGain = 1.10834f;
  c.depthV4 = 0.14384f;
  c.depthV20 = 2.56564f;
  c.depthRange = 4.0f;
  return c;
}

class Store {
 public:
  bool load(IntegratedProtocol::Calibration &calibration) {
    Preferences preferences;
    if (!preferences.begin("auvcal", true)) return false;
    Record record;
    const bool exact = preferences.getBytesLength("record") == sizeof(record) &&
        preferences.getBytes("record", &record, sizeof(record)) == sizeof(record);
    preferences.end();
    return exact && decode(record, calibration);
  }

  bool save(const IntegratedProtocol::Calibration &calibration) {
    if (!valid(calibration)) return false;
    const Record record = encode(calibration);
    Preferences preferences;
    if (!preferences.begin("auvcal", false)) return false;
    const bool written = preferences.putBytes("record", &record, sizeof(record)) == sizeof(record);
    preferences.end();
    return written;
  }
};

}  // namespace IntegratedPersistence
