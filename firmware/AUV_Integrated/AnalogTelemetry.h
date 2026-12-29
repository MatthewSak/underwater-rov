#pragma once

#include <Wire.h>
#include "TelemetryMath.h"

// ADS1115 protocol: TI SBAS444E, sections 7.3.3, 7.4.2.1 and 8.1.3.
// https://www.ti.com/lit/ds/symlink/ads1115.pdf
// ADS1115 at 3.3 V; A0 = battery, A1 = pressure, optional A2 = leak pull-up.
// Neither a battery nor a 4-20 mA loop may connect directly to an analog pin.
namespace AuvAnalog {

struct ChannelSample {
  bool hasSample = false;
  int16_t rawCode = 0;
  float adcVolts = NAN;
  bool adcValid = false;
  uint32_t sampledAtMs = 0;
  uint32_t ageMs = UINT32_MAX;
  bool valid = false;
  Fault fault = Fault::NotReady;
};

struct BatterySample : ChannelSample {
  float packVolts = NAN;
  float filteredVolts = NAN;
  float dividerRatio = 5.0f;
  float gain = 1.0f;
};

struct DepthSample : ChannelSample {
  float metres = NAN;
  bool calibrationConfigured = false;
  bool disconnectDetectable = false;
  bool atSignalFloor = false;
};

struct Snapshot {
  // Means successful transactions at the configured address, NOT chip identity.
  // ADS1115 has no identity register; the physical module must be verified.
  bool adcOnline = false;
  uint8_t address = 0x48;
  bool addressAuto = false, addressSelected = false;
  uint8_t addressScanMask = 0;  // Bit 0..3 = last scan ACK at 0x48..0x4B.
  uint32_t addressScans = 0;
  Fault lastBusFault = Fault::NotReady;
  uint32_t errors = 0;
  BatterySample battery;
  DepthSample depth;
  ChannelSample leak;
};

class AnalogTelemetry {
 public:
  // Caller initializes the shared Wire bus/pins. Call all I2C clients from one
  // task, or externally serialize them. Fixed-address mode never scans.
  // Return value validates settings only, not presence/identity of an ADS1115.
  bool begin(TwoWire &wire, uint8_t address = 0x48) {
    wire_ = &wire;
    address_ = address;
    addressAuto_ = scanAttempted_ = false;
    addressSelected_ = true;
    addressScanMask_ = 0; addressScans_ = 0;
    pending_ = started_ = communicated_ = filterReady_ = false;
    channel_ = 0;
    errors_ = 0;
    raw_[0] = RawSample{};
    raw_[1] = RawSample{};
    raw_[2] = RawSample{};
    leakEnabled_ = false;
    if (address < 0x48 || address > 0x4B) {
      wire_ = nullptr;
      addressSelected_ = false;
      lastBusFault_ = Fault::InvalidAddress;
      raw_[0].fault = raw_[1].fault = raw_[2].fault = lastBusFault_;
      return false;
    }
    lastBusFault_ = Fault::NotReady;
#if defined(ARDUINO_ARCH_ESP32)
    // Wire transactions are synchronous but bounded. This is a shared-bus
    // setting; 5 ms per transaction also applies to MPU/other Wire clients.
    wire_->setTimeOut(5);
#endif
    return true;
  }

  // Dedicated ADS bus only: address-only probes, no general-call/reset and no
  // writes until exactly one address responds. ACK is not proof of chip type;
  // the existing conversion/config readback checks still apply afterward.
  bool beginAuto(TwoWire &wire) {
    if (!begin(wire)) return false;
    addressAuto_ = true;
    addressSelected_ = false;
    address_ = 0;  // No guessed address in telemetry before discovery.
    return true;
  }

  bool configureBattery(float dividerRatio = 5.0f, float gain = 1.0f) {
    batteryCalibration_.dividerRatio = dividerRatio;
    batteryCalibration_.gain = gain;
    filterReady_ = false;  // Never blend measurements from different scales.
    return validBatteryCalibration(batteryCalibration_);
  }

  // Physical interface endpoints and delivered probe range must be supplied.
  // Prefer <3.3 V maximum for headroom; the ADC rail itself is flagged.
  bool configureDepth(float vAt4mA, float vAt20mA, float rangeMetres) {
    depthCalibration_.enabled = true;
    depthCalibration_.vAt4mA = vAt4mA;
    depthCalibration_.vAt20mA = vAt20mA;
    depthCalibration_.rangeMetres = rangeMetres;
    return validDepthCalibration(depthCalibration_);
  }

  void disableDepth() { depthCalibration_.enabled = false; }
  // Set immediately after begin(), before acquisition starts.
  void enableLeak(bool enabled) { leakEnabled_ = enabled; }

  void tick(uint32_t now) {
    if (!wire_) return;
    if (addressAuto_ && !addressSelected_) {
      if (scanAttempted_ && elapsedMs(now, scannedAt_) < 1000) return;
      if (!discoverAddress(now)) return;
    }
    if (!pending_) {
      const uint32_t waitMs = lastBusFault_ == Fault::None ||
                              lastBusFault_ == Fault::NotReady ? 50 : 500;
      if (started_ && elapsedMs(now, startedAt_) < waitMs) return;
      startConversion(now);
      return;
    }
    // 128 SPS ~7.8 ms nominal. Poll OS rather than assuming completion at 8 ms.
    if (elapsedMs(now, startedAt_) < 8 || elapsedMs(now, polledAt_) < 1) return;
    polledAt_ = now;
    uint16_t config = 0;
    if (!readRegister(1, config)) { fail(Fault::Bus); return; }
    if ((config & 0x7FFFu) != (expectedConfig_ & 0x7FFFu)) {
      fail(Fault::ConfigMismatch); return;
    }
    if (!(config & 0x8000u)) {
      if (elapsedMs(now, startedAt_) >= 30) fail(Fault::ConversionTimeout);
      return;
    }
    // A late caller (e.g. sonar pulseIn) must not turn a completed conversion
    // into a timeout. Nevertheless, do not publish an arbitrarily old result.
    if (!sampleFresh(now, startedAt_)) { fail(Fault::Stale); return; }
    uint16_t result = 0;
    if (!readRegister(0, result)) { fail(Fault::Bus); return; }
    // Avoid implementation-defined unsigned-to-signed conversion on host tests.
    const int32_t signedResult = result & 0x8000u ? int32_t(result) - 65536 : result;
    // Timestamp the conversion START conservatively, not this potentially late
    // read. The actual acquisition occurred within the following ~8-9 ms.
    acceptSample(int16_t(signedResult), startedAt_);
    communicated_ = true;
    lastCommunicationAt_ = now;
    lastBusFault_ = Fault::None;
    pending_ = false;
    channel_ = uint8_t((channel_ + 1u) % (leakEnabled_ ? 3u : 2u));
  }

  Snapshot snapshot(uint32_t now) const {
    Snapshot s;
    s.address = address_;
    s.addressAuto = addressAuto_; s.addressSelected = addressSelected_;
    s.addressScanMask = addressScanMask_; s.addressScans = addressScans_;
    s.errors = errors_;
    s.lastBusFault = lastBusFault_;
    s.adcOnline = communicated_ && lastBusFault_ == Fault::None &&
                  sampleFresh(now, lastCommunicationAt_);
    static_cast<ChannelSample &>(s.battery) = channelSnapshot(raw_[0], now);
    s.battery.dividerRatio = batteryCalibration_.dividerRatio;
    s.battery.gain = batteryCalibration_.gain;
    if (s.battery.adcValid) {
      const Conversion c = batteryFromCode(raw_[0].code, batteryCalibration_);
      s.battery.fault = c.fault;
      s.battery.valid = c.valid && filterReady_;
      if (c.valid) {
        s.battery.packVolts = c.value;
        if (filterReady_) s.battery.filteredVolts = filteredBattery_;
        else s.battery.fault = Fault::NotReady;
      }
    }
    static_cast<ChannelSample &>(s.depth) = channelSnapshot(raw_[1], now);
    s.depth.calibrationConfigured = validDepthCalibration(depthCalibration_);
    s.depth.disconnectDetectable = depthDisconnectDetectable(depthCalibration_);
    if (s.depth.adcValid) {
      const Conversion c = depthFromCode(raw_[1].code, depthCalibration_);
      s.depth.valid = c.valid;
      s.depth.fault = c.fault;
      s.depth.metres = c.value;
      s.depth.atSignalFloor = s.depth.calibrationConfigured &&
        s.depth.adcVolts <= depthCalibration_.vAt4mA + depthToleranceVolts(depthCalibration_);
    }
    if (leakEnabled_) {
      s.leak = channelSnapshot(raw_[2], now, true);
      s.leak.valid = s.leak.adcValid;
    } else s.leak.fault = Fault::Disabled;
    return s;
  }

 private:
  bool discoverAddress(uint32_t now) {
    scanAttempted_ = true; scannedAt_ = now; ++addressScans_;
    addressScanMask_ = 0;
    uint8_t selected = 0, count = 0;
    bool busError = false;
    for (uint8_t candidate = 0x48; candidate <= 0x4B; ++candidate) {
      wire_->beginTransmission(candidate);
      const uint8_t result = wire_->endTransmission(true);
      if (result == 0) {
        addressScanMask_ |= uint8_t(1u << (candidate - 0x48));
        selected = candidate; ++count;
      } else if (result != 2) busError = true;  // 2 = address NACK.
    }
    if (busError || count != 1) {
      fail(busError ? Fault::Bus : count ? Fault::AddressAmbiguous : Fault::AddressNotFound);
      return false;
    }
    address_ = selected; addressSelected_ = true;
    pending_ = started_ = communicated_ = filterReady_ = false;
    channel_ = 0; raw_[0] = RawSample{}; raw_[1] = RawSample{}; raw_[2] = RawSample{};
    lastBusFault_ = Fault::NotReady;
    return true;
  }

  struct RawSample {
    bool present = false;
    int16_t code = 0;
    uint32_t at = 0;
    Fault fault = Fault::NotReady;
  };

  static ChannelSample channelSnapshot(const RawSample &raw, uint32_t now, bool railNormal = false) {
    ChannelSample s;
    s.hasSample = raw.present;
    s.rawCode = raw.code;
    s.sampledAtMs = raw.at;
    s.fault = raw.fault;
    if (!raw.present) return s;
    s.adcVolts = codeToVolts(raw.code);  // Keep diagnostic raw value on faults.
    s.ageMs = elapsedMs(now, raw.at);
    if (s.fault == Fault::None && !sampleFresh(now, raw.at)) s.fault = Fault::Stale;
    if (s.fault == Fault::None) {
      // A dry 100k pull-up sits near VDD: that is expected for A2 only.
      // 50mV allowance is measurement tolerance, NOT permitted pin overvoltage.
      s.fault = railNormal ? (s.adcVolts < -0.002f || s.adcVolts > 3.35f
          ? Fault::InputOutOfRange : Fault::None) : adcInputFault(raw.code);
    }
    s.adcValid = s.fault == Fault::None;
    return s;
  }

  void startConversion(uint32_t now) {
    started_ = true;
    startedAt_ = polledAt_ = now;
    // OS=1, MUX=100/101/110, PGA=001, MODE=1, DR=100, comparator disabled.
    expectedConfig_ = uint16_t(0x8383u | (uint16_t(4u + channel_) << 12));
    if (!writeRegister(1, expectedConfig_)) { fail(Fault::Bus); return; }
    pending_ = true;
  }

  void acceptSample(int16_t code, uint32_t now) {
    RawSample &raw = raw_[channel_];
    const uint32_t previousAt = raw.at;
    const bool previousFresh = raw.present && sampleFresh(now, previousAt);
    raw.present = true;
    raw.code = code;
    raw.at = now;
    raw.fault = Fault::None;
    if (channel_ != 0) return;
    const Conversion c = batteryFromCode(code, batteryCalibration_);
    if (!c.valid) { filterReady_ = false; return; }
    filteredBattery_ = filterReady_ && previousFresh
      ? filteredValue(filteredBattery_, c.value, elapsedMs(now, previousAt)) : c.value;
    filterReady_ = true;
  }

  void fail(Fault fault) {
    ++errors_;
    lastBusFault_ = fault;
    raw_[0].fault = raw_[1].fault = raw_[2].fault = fault;
    filterReady_ = false;
    pending_ = false;
    if (addressAuto_) { addressSelected_ = false; address_ = 0; }
  }

  bool writeRegister(uint8_t reg, uint16_t value) {
    wire_->beginTransmission(address_);
    wire_->write(reg);
    wire_->write(uint8_t(value >> 8));
    wire_->write(uint8_t(value));
    return wire_->endTransmission(true) == 0;
  }

  bool readRegister(uint8_t reg, uint16_t &value) {
    wire_->beginTransmission(address_);
    wire_->write(reg);
    if (wire_->endTransmission(false) != 0) return false;
    if (wire_->requestFrom(address_, size_t(2), true) != 2) return false;
    const int hi = wire_->read(), lo = wire_->read();
    if (hi < 0 || lo < 0) return false;
    value = (uint16_t(hi) << 8) | uint16_t(lo);
    return true;
  }

  TwoWire *wire_ = nullptr;
  uint8_t address_ = 0x48, channel_ = 0;
  bool pending_ = false, started_ = false, communicated_ = false, filterReady_ = false;
  bool addressAuto_ = false, addressSelected_ = false, scanAttempted_ = false;
  uint8_t addressScanMask_ = 0;
  uint32_t scannedAt_ = 0, addressScans_ = 0;
  uint16_t expectedConfig_ = 0;
  uint32_t startedAt_ = 0, polledAt_ = 0, lastCommunicationAt_ = 0, errors_ = 0;
  float filteredBattery_ = NAN;
  Fault lastBusFault_ = Fault::NotReady;
  RawSample raw_[3];
  bool leakEnabled_ = false;
  BatteryCalibration batteryCalibration_;
  DepthCalibration depthCalibration_;
};

}  // namespace AuvAnalog
