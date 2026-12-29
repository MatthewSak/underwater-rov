#pragma once
// Host-only fakes. No real socket, serial, GPIO or file/NVS operation exists here.
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <deque>
#include <fcntl.h>
#include <set>
#include <string>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
using std::min;
namespace FakeControl {
static uint32_t now = 0, microsCalls = 0;
static std::array<bool, 40> attached{}, levels{};
static std::array<unsigned, 40> attaches{}, writes{};
static std::array<uint32_t, 40> duty{};
static int nextFd = 10, failSocket = 0;
static std::set<int> openFds;
static bool acceptNext = false, peerClosed = false;
static bool leakValid = true;
static float leakVolts = 3.2f;
static bool largeTelemetry = false;
static std::deque<char> incoming;
static std::string outgoing;
static unsigned nvsLoads = 0, nvsSaves = 0, watchdogFeeds = 0;
inline void queue(const std::string &json) {
  char frame[AuvLink::MAX_FRAME];
  const size_t n = AuvLink::encodeLine(json.c_str(), json.size(), frame, sizeof(frame));
  if (!n) std::abort();
  incoming.insert(incoming.end(), frame, frame+n);
}
}
constexpr int LOW = 0, HIGH = 1, OUTPUT = 1, ESP_OK = 0, ESP_ERR_INVALID_STATE = -2;
using gpio_num_t = int;
using esp_err_t = int;
struct esp_task_wdt_config_t { uint32_t timeout_ms; uint32_t idle_core_mask; bool trigger_panic; };
inline int esp_task_wdt_init(const esp_task_wdt_config_t *) { return ESP_OK; }
inline int esp_task_wdt_reconfigure(const esp_task_wdt_config_t *) { return ESP_OK; }
inline int esp_task_wdt_add(void *) { return ESP_OK; }
inline int esp_task_wdt_reset() { ++FakeControl::watchdogFeeds; return ESP_OK; }
inline void esp_restart() { std::abort(); }
inline uint32_t esp_random() { return 42; }
inline uint32_t millis() { return FakeControl::now; }
inline uint32_t micros() { return ++FakeControl::microsCalls; }
inline void gpio_set_level(int pin, int value) { FakeControl::levels.at(pin) = value; }
inline void pinMode(int, int) {}
inline void digitalWrite(int pin, int value) { FakeControl::levels.at(pin) = value; }
inline bool ledcAttachChannel(int pin, unsigned, unsigned, unsigned) {
  FakeControl::attached.at(pin) = true; ++FakeControl::attaches.at(pin); return true;
}
inline bool ledcWrite(int pin, uint32_t value) {
  if (!FakeControl::attached.at(pin)) return false;
  FakeControl::duty.at(pin) = value; ++FakeControl::writes.at(pin); return true;
}
inline void ledcDetach(int pin) { FakeControl::attached.at(pin) = false; }
inline uint32_t pdMS_TO_TICKS(uint32_t ms) { return ms; }
constexpr int pdPASS = 1;
inline void vTaskDelay(uint32_t) {}
inline int xTaskCreatePinnedToCore(void (*)(void *), const char *, unsigned, void *, unsigned, void *, int) { return pdPASS; }
inline int lwip_socket(int, int, int) {
  if (FakeControl::failSocket-- > 0) { errno = ENOMEM; return -1; }
  const int fd = FakeControl::nextFd++; FakeControl::openFds.insert(fd); return fd;
}
inline int lwip_close(int fd) { FakeControl::openFds.erase(fd); return 0; }
inline int lwip_setsockopt(int, int, int, const void *, unsigned) { return 0; }
inline int lwip_fcntl(int, int, int) { return 0; }
inline int lwip_bind(int, const sockaddr *, unsigned) { return 0; }
inline int lwip_listen(int, int) { return 0; }
inline int lwip_accept(int, void *, void *) {
  if (!FakeControl::acceptNext) { errno = EWOULDBLOCK; return -1; }
  FakeControl::acceptNext = false;
  const int fd = FakeControl::nextFd++; FakeControl::openFds.insert(fd); return fd;
}
inline int lwip_recv(int, char *byte, unsigned, int) {
  if (FakeControl::peerClosed) { FakeControl::peerClosed = false; return 0; }
  if (FakeControl::incoming.empty()) { errno = EWOULDBLOCK; return -1; }
  *byte = FakeControl::incoming.front(); FakeControl::incoming.pop_front(); return 1;
}
inline int lwip_send(int, const char *bytes, size_t count, int) {
  FakeControl::outgoing.append(bytes, count); return int(count);
}
namespace IntegratedPersistence {
inline IntegratedProtocol::Calibration commissionedDefaults() { return {}; }
class Store {
 public:
  bool load(IntegratedProtocol::Calibration &cal) {
    ++FakeControl::nvsLoads; cal = {};
    cal.batteryGain = 0.9940558672f;
    cal.depthV4 = 0.3550008237f; cal.depthV20 = 2.7768006325f;
    return true;
  }
  bool save(const IntegratedProtocol::Calibration &) { ++FakeControl::nvsSaves; return true; }
};
}
namespace IntegratedSensors {
struct Config {
  bool mpu=false, sonar=false, ads=false, leak=false, batteryCalibrated=false, depthCalibrated=false;
  float batteryRatio=5, batteryGain=1, depthV4=0, depthV20=3, depthRange=4;
};
struct Sample { bool valid, adcValid; float adcVolts; uint32_t sampledAtMs; };
inline bool begin() { return true; }
inline bool validConfig(const Config &) { return true; }
inline bool configure(const Config &) { return true; }
inline Sample leakSample(uint32_t now) { return {FakeControl::leakValid, FakeControl::leakValid, FakeControl::leakVolts, now}; }
inline void appendJson(JsonWriter &j, uint32_t) {
  // 1493 bytes, larger than the 1336-byte conservative real sensor test.
  if (FakeControl::largeTelemetry) j.add("{\"stress\":\"%s\"}", std::string(1480,'x').c_str());
  else j.add("{}");
}
}
