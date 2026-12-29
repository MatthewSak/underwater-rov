#pragma once
#include <atomic>
#include "NetworkRecovery.h"

namespace AuvRuntime {
// Written once in setup before creating tasks; unlike the control epoch, this
// ID changes only when this ESP32 application actually starts again.
static uint32_t hardwareBootId = 0, resetReason = 0;
static std::atomic<bool> networkStopRequested{true}, networkQuiesced{false};
static std::atomic<bool> networkWorkerDone{false}, networkWorkerOk{false};
static std::atomic<bool> recoveryStalled{false}, recoveryLastOk{false};
static std::atomic<uint32_t> recoveryAttempts{0};
static std::atomic<AuvNetworkRecovery::Phase> recoveryPhase{AuvNetworkRecovery::Phase::initial};
static std::atomic<AuvNetworkRecovery::Reason> recoveryReason{AuvNetworkRecovery::Reason::startup};
}
