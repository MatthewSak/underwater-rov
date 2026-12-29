#pragma once

#include <math.h>
#include <stdint.h>

// Hardware-independent conversions. No charge percentage or motor cut-off policy.
namespace AuvAnalog {

constexpr float ADC_LSB_VOLTS = 0.000125f;  // ADS1115 PGA +/-4.096 V
constexpr float ADC_SUPPLY_VOLTS = 3.3f;
constexpr uint32_t STALE_AFTER_MS = 1000;

enum class Fault : uint8_t {
  None, NotReady, Disabled, InvalidAddress, InvalidCalibration,
  Bus, ConfigMismatch, ConversionTimeout, Stale,
  InputOutOfRange, InputSaturated, DisconnectedOrUnderRange, SignalOverRange,
  AddressNotFound, AddressAmbiguous
};

inline const char *faultName(Fault fault) {
  switch (fault) {
    case Fault::None: return "none";
    case Fault::NotReady: return "not_ready";
    case Fault::Disabled: return "not_configured";
    case Fault::InvalidAddress: return "invalid_address";
    case Fault::InvalidCalibration: return "invalid_calibration";
    case Fault::Bus: return "i2c_error";
    case Fault::ConfigMismatch: return "adc_config_mismatch";
    case Fault::ConversionTimeout: return "conversion_timeout";
    case Fault::Stale: return "stale";
    case Fault::InputOutOfRange: return "adc_input_out_of_range";
    case Fault::InputSaturated: return "adc_at_upper_limit";
    case Fault::DisconnectedOrUnderRange: return "disconnected_or_under_range";
    case Fault::SignalOverRange: return "signal_over_range";
    case Fault::AddressNotFound: return "adc_address_not_found";
    case Fault::AddressAmbiguous: return "adc_address_ambiguous";
  }
  return "unknown";
}

inline float codeToVolts(int16_t code) { return float(code) * ADC_LSB_VOLTS; }
inline uint32_t elapsedMs(uint32_t now, uint32_t then) { return now - then; }
inline bool sampleFresh(uint32_t now, uint32_t then) {
  return elapsedMs(now, then) <= STALE_AFTER_MS;
}

inline Fault adcInputFault(int16_t code) {
  const float volts = codeToVolts(code);
  // A few negative counts around GND are possible from offset/noise in SE mode.
  if (volts < -0.002f) return Fault::InputOutOfRange;
  // At a 3.3 V supply the usable range ends BEFORE the +/-4.096 V PGA limit.
  // The last four counts at the nominal rail are conservatively not trusted.
  // This software check is NOT overvoltage protection for the ADC pin.
  if (volts >= ADC_SUPPLY_VOLTS - 4.0f * ADC_LSB_VOLTS)
    return Fault::InputSaturated;
  return Fault::None;
}

struct BatteryCalibration {
  float dividerRatio = 5.0f;  // Assumed module ratio: verify with a multimeter.
  float gain = 1.0f;          // measured pack voltage / indicated pack voltage
};

inline bool validBatteryCalibration(const BatteryCalibration &c) {
  return isfinite(c.dividerRatio) && c.dividerRatio >= 1.0f &&
         isfinite(c.gain) && c.gain > 0.0f &&
         isfinite(c.dividerRatio * c.gain);
}

struct Conversion {
  float value = NAN;
  bool valid = false;
  Fault fault = Fault::NotReady;
};

inline Conversion batteryFromCode(int16_t code, const BatteryCalibration &c) {
  Conversion r;
  if (!validBatteryCalibration(c)) { r.fault = Fault::InvalidCalibration; return r; }
  r.fault = adcInputFault(code);
  if (r.fault != Fault::None) return r;
  // Near-zero is not a plausible connected 3S pack; cannot identify every open wire.
  if (codeToVolts(code) < 0.05f) { r.fault = Fault::DisconnectedOrUnderRange; return r; }
  r.value = codeToVolts(code) * c.dividerRatio * c.gain;
  r.valid = isfinite(r.value);
  if (!r.valid) r.fault = Fault::InvalidCalibration;
  return r;
}

struct DepthCalibration {
  bool enabled = false;  // Unknown current-to-voltage interface: NEVER infer it.
  float vAt4mA = NAN;
  float vAt20mA = NAN;
  float rangeMetres = NAN;  // No assumed probe range in integrated firmware.
};

inline bool validDepthCalibration(const DepthCalibration &c) {
  return c.enabled && isfinite(c.vAt4mA) && isfinite(c.vAt20mA) &&
         isfinite(c.rangeMetres) && c.rangeMetres > 0.0f &&
         c.vAt4mA >= 0.0f && c.vAt20mA <= ADC_SUPPLY_VOLTS &&
         c.vAt20mA - c.vAt4mA >= 0.05f;
}

inline float depthToleranceVolts(const DepthCalibration &c) {
  // A 1% span guard is a software noise/calibration margin, not probe accuracy.
  return (c.vAt20mA - c.vAt4mA) * 0.01f;
}

inline bool depthDisconnectDetectable(const DepthCalibration &c) {
  // A 100-ohm shunt retains the 4 mA live-zero (0.4 V).
  // A conditioner mapping 4 mA to 0 V erases that diagnostic information.
  return validDepthCalibration(c) && c.vAt4mA > depthToleranceVolts(c) + 0.002f;
}

inline Conversion depthFromCode(int16_t code, const DepthCalibration &c) {
  Conversion r;
  if (!c.enabled) { r.fault = Fault::Disabled; return r; }
  if (!validDepthCalibration(c)) { r.fault = Fault::InvalidCalibration; return r; }
  r.fault = adcInputFault(code);
  if (r.fault != Fault::None) return r;
  const float v = codeToVolts(code);
  const float tolerance = depthToleranceVolts(c);
  if (v < c.vAt4mA - tolerance) {
    r.fault = Fault::DisconnectedOrUnderRange; return r;
  }
  if (v > c.vAt20mA + tolerance) { r.fault = Fault::SignalOverRange; return r; }
  float fraction = (v - c.vAt4mA) / (c.vAt20mA - c.vAt4mA);
  // Only clamp the small accepted tolerance at endpoints, never gross faults.
  if (fraction < 0.0f) fraction = 0.0f;
  if (fraction > 1.0f) fraction = 1.0f;
  r.value = fraction * c.rangeMetres;
  r.valid = true;
  return r;
}

inline float filteredValue(float previous, float next, uint32_t dtMs) {
  // First-order display smoothing, tau=400 ms; raw pack voltage remains exposed.
  const float alpha = float(dtMs) / (400.0f + float(dtMs));
  return previous + alpha * (next - previous);
}

}  // namespace AuvAnalog
