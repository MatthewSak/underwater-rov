#pragma once
#include <stddef.h>
#include <stdint.h>
#ifndef AUV_INTEGRATED_RUNTIME_COMMISSIONING
#define AUV_INTEGRATED_RUNTIME_COMMISSIONING 0
#endif
#ifndef AUV_INTEGRATED_OPERATING_MODE
#define AUV_INTEGRATED_OPERATING_MODE 0
#endif
namespace IntegratedConfig {
#if AUV_INTEGRATED_OPERATING_MODE
constexpr char VERSION[] = "AUV-OPERATING-1.9";
#else
constexpr char VERSION[] = "AUV-INTEGRATED-1.6";
#endif
constexpr bool OPERATING_MODE = AUV_INTEGRATED_OPERATING_MODE != 0;
constexpr bool LEAK_PROTECTION = OPERATING_MODE;
// This permits explicit, volatile per-device commissioning, not automatic arming.
constexpr bool COMMISSIONING_ALLOWED = AUV_INTEGRATED_RUNTIME_COMMISSIONING != 0;
static_assert(!OPERATING_MODE || COMMISSIONING_ALLOWED, "Operating build requires confirmed hardware flag");
constexpr int ESC_LEFT = 25, ESC_RIGHT = 26;
// Full-speed BTS7960 direction inputs. Both LOW is STOP. GPIO5 must have an
// external pull-down so the newly-added direction remains OFF during reset.
// 1.8: invert physical direction, retain +1=fill / -1=empty protocol semantics.
constexpr int PUMP_FILL = 5, PUMP_EMPTY = 27;
constexpr int ADS_SDA = 16, ADS_SCL = 17;
constexpr int MPU_SDA = 32, MPU_SCL = 33;
constexpr unsigned ESC_STOP_US = 1000, ESC_MAX_US = 1800, ESC_HZ = 50, ESC_BITS = 16;
constexpr uint32_t WATCHDOG_MS = 1000;
constexpr size_t RX_BUDGET_BYTES = 256;
constexpr uint32_t RX_BUDGET_US = 1500, TELEMETRY_MS = 100;
constexpr uint16_t CONTROL_PORT = 7777;
}
