#pragma once
#include <stdint.h>

namespace AuvNetworkRecovery {
constexpr uint32_t OUTAGE_MS = 15000, RETRY_MS = 30000;
constexpr uint32_t SAFE_WAIT_MS = 1000, WORKER_WAIT_MS = 10000;
enum class Phase : uint8_t { initial, watching, waiting_safe, restarting, cooldown };
enum class Action : uint8_t { none, request_stop, restart_network, release_stop };
enum class Reason : uint8_t { startup, driver_unavailable, physical_link_lost, control_link_lost, service_unavailable };
inline const char *reasonName(Reason r) {
  switch (r) {
    case Reason::startup: return "startup";
    case Reason::driver_unavailable: return "driver_unavailable";
    case Reason::physical_link_lost: return "physical_link_lost";
    case Reason::control_link_lost: return "control_link_lost";
    case Reason::service_unavailable: return "service_unavailable";
  }
  return "unknown";
}

// Pure supervisor: no sockets, GPIO, reboot, NVS or leak-interlock access.
// An unresponsive worker is NEVER killed/replaced while it could own a driver
// mutex; outputs remain inhibited and a late completion is still observed.
class Policy {
 public:
  Action step(uint32_t now, bool healthy, bool safeAck, bool workerDone,
              bool workerOk, Reason reason) {
    switch (phase_) {
      case Phase::initial:
        return request(now, Reason::startup);
      case Phase::watching:
        if (healthy) { bad_ = false; return Action::none; }
        if (!bad_) { bad_ = true; badAt_ = now; }
        if (uint32_t(now - badAt_) >= OUTAGE_MS &&
            (!attempts_ || uint32_t(now - completedAt_) >= RETRY_MS))
          return request(now, reason);
        return Action::none;
      case Phase::waiting_safe:
        if (!safeAck) return Action::none;
        phase_ = Phase::restarting; phaseAt_ = now; ++attempts_;
        return Action::restart_network;
      case Phase::restarting:
        if (!workerDone) return Action::none;
        lastOk_ = workerOk; completedAt_ = now; phaseAt_ = now;
        phase_ = workerOk ? Phase::watching : Phase::cooldown;
        bad_ = false;
        return workerOk ? Action::release_stop : Action::none;
      case Phase::cooldown:
        if (uint32_t(now - phaseAt_) >= RETRY_MS) return request(now, reason);
        return Action::none;
    }
    return Action::none;
  }
  bool inhibited() const { return phase_ != Phase::watching; }
  bool stalled(uint32_t now) const {
    return (phase_ == Phase::waiting_safe && uint32_t(now - phaseAt_) >= SAFE_WAIT_MS) ||
      (phase_ == Phase::restarting && uint32_t(now - phaseAt_) >= WORKER_WAIT_MS);
  }
  Phase phase() const { return phase_; }
  Reason reason() const { return reason_; }
  uint32_t attempts() const { return attempts_; }
  bool lastOk() const { return lastOk_; }
 private:
  Action request(uint32_t now, Reason reason) {
    phase_ = Phase::waiting_safe; phaseAt_ = now; reason_ = reason;
    return Action::request_stop;
  }
  Phase phase_ = Phase::initial;
  Reason reason_ = Reason::startup;
  uint32_t phaseAt_ = 0, badAt_ = 0, completedAt_ = 0, attempts_ = 0;
  bool bad_ = false, lastOk_ = false;
};
inline const char *phaseName(Phase phase) {
  switch (phase) {
    case Phase::initial: return "initial";
    case Phase::watching: return "watching";
    case Phase::waiting_safe: return "waiting_for_safe_outputs";
    case Phase::restarting: return "restarting_ethernet";
    case Phase::cooldown: return "retry_cooldown";
  }
  return "unknown";
}
}
