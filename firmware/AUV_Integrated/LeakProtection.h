#pragma once
#include <stdint.h>
#include <math.h>

namespace AuvLeak {
constexpr float WET_MAX_V = 2.5f, DRY_MIN_V = 2.9f;
constexpr uint32_t FRESH_MS = 500, DRY_CONFIRM_MS = 2000;

// No I/O, NVS writes or client-dependent state. Owned by the control task.
// The first non-dry reading inhibits outputs; two distinct wet samples latch.
// Latch is deliberately cleared only by controller restart, never STOP/reconnect.
class Interlock {
 public:
  void update(bool valid, float volts, uint32_t sampledAt, uint32_t now) {
    const int32_t delta = static_cast<int32_t>(now - sampledAt);
    valid = valid && isfinite(volts) && volts >= -0.002f && volts <= 3.35f &&
        (delta >= 0 ? uint32_t(delta) <= FRESH_MS : delta >= -2);
    ready_ = false;
    if (!valid) {
      dryTracking_ = false; wetCount_ = 0; state_ = "unavailable";
    } else if (volts >= DRY_MIN_V) {
      wetCount_ = 0;
      if (!dryTracking_) { dryTracking_ = true; drySince_ = now; }
      ready_ = uint32_t(now - drySince_) >= DRY_CONFIRM_MS;
      state_ = ready_ ? "dry" : "checking_dry";
    } else {
      dryTracking_ = false;
      if (volts <= WET_MAX_V) {
        if (!seen_ || sampledAt != lastSample_) {
          if (wetCount_ < 2) ++wetCount_;
          if (wetCount_ >= 2) latched_ = true;
        }
        state_ = "wet";
      } else { wetCount_ = 0; state_ = "indeterminate"; }
    }
    if (valid) { seen_ = true; lastSample_ = sampledAt; }
    if (latched_) { ready_ = false; state_ = "leak_latched"; }
  }
  bool ready() const { return ready_; }
  bool latched() const { return latched_; }
  const char *state() const { return state_; }
 private:
  bool ready_ = false, latched_ = false, dryTracking_ = false, seen_ = false;
  uint8_t wetCount_ = 0;
  uint32_t drySince_ = 0, lastSample_ = 0;
  const char *state_ = "unavailable";
};
}
