#pragma once

#ifndef AUV_COMMS_CAMERA_WIRING_CONFIRMED
#define AUV_COMMS_CAMERA_WIRING_CONFIRMED 0
#endif

#ifndef AUV_COMMS_ETH_SPI_MHZ
#define AUV_COMMS_ETH_SPI_MHZ 10
#endif

#ifndef AUV_COMMS_PIPELINED_CAMERA
#define AUV_COMMS_PIPELINED_CAMERA 1
#endif

#ifndef AUV_COMMS_STREAM_NODELAY
#define AUV_COMMS_STREAM_NODELAY 1
#endif

#ifndef AUV_COMMS_CAMERA_SPI_HZ
#define AUV_COMMS_CAMERA_SPI_HZ 4000000
#endif

#ifndef AUV_COMMS_PREFETCH_CAMERA
#define AUV_COMMS_PREFETCH_CAMERA 1
#endif

namespace BenchConfig {
constexpr char VERSION[] = "AUV-COMMS-BENCH-1.5";
// W5500 uses the already approved ordinary ESP32 bench wiring. Camera SPI
// remains entirely uninitialized until its separate wiring flag is enabled.
constexpr bool CAMERA_WIRING_CONFIRMED = AUV_COMMS_CAMERA_WIRING_CONFIRMED != 0;
constexpr int ETH_SCK = 18, ETH_MISO = 19, ETH_MOSI = 23;
constexpr int ETH_CS = 21, ETH_RST = 22, ETH_IRQ = -1;
// First throughput tuning step: increase the Ethernet bus only. Retain the
// existing camera SPI clock, framing, handshakes and CRC/session checks.
// Build with AUV_COMMS_ETH_SPI_MHZ=1 for a same-source slow-clock fallback.
constexpr unsigned ETH_SPI_MHZ = AUV_COMMS_ETH_SPI_MHZ;
static_assert(ETH_SPI_MHZ >= 1 && ETH_SPI_MHZ <= 20,
    "Bench Ethernet SPI clock must be between 1 and 20 MHz");
constexpr int CAMERA_SCK = 14, CAMERA_MISO = 34, CAMERA_MOSI = 13;
constexpr int CAMERA_CS = 4, CAMERA_READY = 35;
// Default stays at the proven 4 MHz. A separately tested 5-MHz build can use
// a faster, evenly divided clock without approaching the GPIO-matrix ceiling.
constexpr unsigned CAMERA_SPI_HZ = AUV_COMMS_CAMERA_SPI_HZ;
static_assert(CAMERA_SPI_HZ == 4000000 || CAMERA_SPI_HZ == 5000000,
    "Only the 4-MHz fallback and explicit 5-MHz camera profiles are allowed");
constexpr unsigned CAMERA_TIMEOUT_MS = 6000;
constexpr unsigned FRAME_TIMEOUT_MS = 10000;
constexpr unsigned FRAME_MAX_BYTES = 384 * 1024;
constexpr bool PIPELINED_CAMERA = AUV_COMMS_PIPELINED_CAMERA != 0;
constexpr bool PREFETCH_CAMERA = PIPELINED_CAMERA && AUV_COMMS_PREFETCH_CAMERA != 0;
constexpr bool STREAM_NODELAY = AUV_COMMS_STREAM_NODELAY != 0;
// A mode/quality-only boot preference. Lamp control is never restored ON.
// Mode 3 is SVGA 800x600 in the existing camera wire protocol.
constexpr bool STARTUP_CAMERA_PROFILE = true;
constexpr unsigned STARTUP_CAMERA_MODE = 3;
constexpr unsigned STARTUP_CAMERA_QUALITY = 20;
}
