#pragma once
#include <AuvCameraLink.h>
#include <stdint.h>

// Ordinary-controller RAM policy only. This does not control the lamp, persist
// settings, retry configuration, or invoke transport/camera APIs. Its caller
// supplies only fresh, correlated camera STATUS responses and serializes access.
namespace CameraStartupProfile {
namespace P = AuvCameraLink;
constexpr uint32_t OBSERVE_TIMEOUT_MS = 30000;
struct Status {
  uint32_t bootId = 0;
  bool initialized = false, valid = false, transitioning = false, failed = false;
  P::Mode active = P::Mode::unavailable, requested = P::Mode::unavailable;
  P::Mode maximum = P::Mode::unavailable;
  uint8_t quality = 0, requestedQuality = 0;
  uint32_t requestedRevision = 0, processedRevision = 0, appliedRevision = 0;
};
class Policy {
 public:
  // Returns true only for an observed change from one nonzero camera boot ID
  // to another. A network/host session reconnect alone is not a camera reboot.
  bool status(const Status &s, uint32_t now) {
    if (!s.bootId) return false;
    const bool reboot = bootId_ && bootId_ != s.bootId;
    if (bootId_ != s.bootId) {
      bootId_ = s.bootId;
      attempted_ = pending_ = confirmed_ = failed_ = suppressed_ = false;
      baseline_ = expected_ = 0;
    }
    latest_ = s; latestAt_ = now;
    observe(now);
    return reboot;
  }

  // Claim at most one image-only command per camera boot. A no-op/already
  // matching profile or unsupported target is also a completed startup decision.
  bool take(bool enabled, P::Mode mode, uint8_t quality, uint32_t now) {
    observe(now);
    if (!enabled || attempted_ || suppressed_ || !bootId_ ||
        now - latestAt_ > P::LINK_TIMEOUT_MS || !latest_.initialized || latest_.transitioning)
      return false;
    attempted_ = true;
    targetMode_ = mode; targetQuality_ = quality;
    if (!P::validMode(mode) || mode > latest_.maximum || quality < 10 || quality > 30) {
      failed_ = true; return false;  // Leave the existing working profile intact.
    }
    if (latest_.valid && latest_.active == mode && latest_.quality == quality &&
        latest_.requestedRevision == latest_.processedRevision &&
        latest_.processedRevision == latest_.appliedRevision) {
      confirmed_ = true; return false;
    }
    baseline_ = latest_.requestedRevision;
    expected_ = 0; attemptAt_ = now; pending_ = true;
    return true;
  }

  // A later explicit image request wins even if the auto RPC is in flight.
  // The normal user mailbox will apply it after that bounded RPC completes.
  void userImageRequest() {
    suppressed_ = true; pending_ = false; failed_ = false;
  }

  // A lost acknowledgement is not retransmitted. Observe subsequent STATUS
  // revisions instead. A positive ACK does not prove the sensor applied it.
  void acknowledgement(bool received, P::Result result, uint32_t revision) {
    if (!pending_ || suppressed_) return;
    if (!received) return;
    if (result != P::Result::ok || !newer(revision, baseline_)) {
      pending_ = false; failed_ = true; return;
    }
    expected_ = revision;
  }

  uint32_t bootId() const { return bootId_; }
  bool attempted() const { return attempted_; }
  bool pending() const { return pending_; }
  bool confirmed() const { return confirmed_; }
  bool failed() const { return failed_; }

 private:
  static bool newer(uint32_t a, uint32_t b) { return int32_t(a - b) > 0; }
  void observe(uint32_t now) {
    if (!pending_ || suppressed_) return;
    if (now - attemptAt_ >= OBSERVE_TIMEOUT_MS) {
      pending_ = false; failed_ = true; return;
    }
    if (!expected_ && newer(latest_.requestedRevision, baseline_) &&
        latest_.requested == targetMode_ && latest_.requestedQuality == targetQuality_)
      expected_ = latest_.requestedRevision;
    if (expected_ && latest_.requestedRevision == expected_ &&
        latest_.processedRevision == expected_) {
      if (latest_.failed) {
        pending_ = false; failed_ = true; return;
      }
      if (!latest_.transitioning && latest_.valid && latest_.appliedRevision == expected_ &&
          latest_.active == targetMode_ && latest_.quality == targetQuality_) {
        pending_ = false; confirmed_ = true; return;
      }
    }
    if (expected_ && newer(latest_.requestedRevision, expected_)) {
      pending_ = false; failed_ = true;
    }
  }
  Status latest_;
  uint32_t bootId_ = 0, latestAt_ = 0, attemptAt_ = 0, baseline_ = 0, expected_ = 0;
  P::Mode targetMode_ = P::Mode::unavailable;
  uint8_t targetQuality_ = 0;
  bool attempted_ = false, pending_ = false, confirmed_ = false, failed_ = false, suppressed_ = false;
};
}  // namespace CameraStartupProfile
