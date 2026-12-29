#pragma once
#include <AuvLink.h>
#include <cJSON.h>
#include <math.h>
#include <string.h>

namespace IntegratedProtocol {
constexpr size_t MAX_MESSAGE_BYTES = 768;
enum class Kind { Invalid, Stop, Disarm, Command, Configure, Calibrate };
struct Configuration {
  bool mpu = false, sonar = false, ads = false;
  bool left = false, right = false, pump = false;
  bool actuators() const { return left || right || pump; }
};
// Fixed installed hardware. Sensor-only at boot/disconnect; outputs are
// available after a new connection's automatic idle interval, never replayed.
inline Configuration operatingConfiguration(bool connected) {
  Configuration c;
  c.mpu = c.ads = true;
  c.left = c.right = c.pump = connected;
  return c;
}
struct Calibration {
  bool batteryVerified = false, depthVerified = false, depthProvisional = false;
  float batteryRatio = 5, batteryGain = 1;
  // Finite inactive UI defaults, NOT a verified range or conversion.
  float depthV4 = 0, depthV20 = 1, depthRange = 5;
};
struct Message {
  Kind kind = Kind::Invalid;
  AuvLink::Command command;
  // +1 fills the ballast, -1 empties it, 0 stops it. The shared safety gate
  // only needs the active/inactive projection; direction stays in this policy.
  int8_t pumpDirection = 0;
  Configuration configuration;
  Calibration calibration;
};
inline bool integer(const cJSON *p, uint32_t maximum, uint32_t &v) {
  if (!cJSON_IsNumber(p) || !isfinite(p->valuedouble) || p->valuedouble < 0 ||
      p->valuedouble > maximum || floor(p->valuedouble) != p->valuedouble) return false;
  v = uint32_t(p->valuedouble); return true;
}
inline bool number(const cJSON *p, double lo, double hi, float &v) {
  if (!cJSON_IsNumber(p) || !isfinite(p->valuedouble) ||
      p->valuedouble < lo || p->valuedouble > hi) return false;
  v = float(p->valuedouble); return isfinite(v);
}
inline bool boolean(const cJSON *p, bool &v) {
  if (!cJSON_IsBool(p)) return false;
  v = cJSON_IsTrue(p); return true;
}
inline bool pumpDirection(const cJSON *p, int8_t &v) {
  if (!cJSON_IsNumber(p) || !isfinite(p->valuedouble) ||
      floor(p->valuedouble) != p->valuedouble || p->valuedouble < -1 || p->valuedouble > 1)
    return false;
  v = int8_t(p->valuedouble); return true;
}
inline Message parse(const char *json, size_t size) {
  Message out;
  if (!json || !size || size > MAX_MESSAGE_BYTES || json[size] != 0) return out;
  bool quoted = false;
  unsigned depth = 0;
  for (size_t i = 0; i < size; ++i) {
    const unsigned char c = json[i];
    if (c < 32 || c > 126 || c == '\\') return out;
    if (c == '"') quoted = !quoted;
    if (quoted) continue;
    if (c == '[' || c == ']') return out;
    if (c == '{' && ++depth != 1) return out;
    if (c == '}' && (!depth || --depth != 0)) return out;
  }
  if (quoted || depth) return out;
  cJSON *root = cJSON_ParseWithLengthOpts(json, size + 1, nullptr, true);
  if (!root || !cJSON_IsObject(root)) { cJSON_Delete(root); return out; }
  const char *keys[] = {"type","boot_id","challenge_id","seq","left_us","right_us","pump",
    "mpu","sonar","ads","left","right","battery_verified","battery_ratio","battery_gain",
    "depth_verified","depth_v4","depth_v20","depth_range_m","depth_provisional"};
  const cJSON *items[20] = {};
  uint32_t mask = 0;
  bool valid = true;
  for (const cJSON *p = root->child; p; p = p->next) {
    unsigned idx = 20;
    for (unsigned i = 0; i < 20; ++i) if (p->string && !strcmp(p->string, keys[i])) { idx = i; break; }
    if (idx == 20 || (mask & (1u << idx))) { valid = false; break; }
    mask |= 1u << idx; items[idx] = p;
  }
  if (valid && cJSON_IsString(items[0]) && items[0]->valuestring) {
    const char *type = items[0]->valuestring;
    if (mask == 1 && !strcmp(type, "stop")) out.kind = Kind::Stop;
    else if (mask == 1 && !strcmp(type, "disarm")) out.kind = Kind::Disarm;
    else if (integer(items[1], UINT32_MAX, out.command.bootId) &&
             integer(items[2], UINT32_MAX, out.command.challengeId) &&
             integer(items[3], UINT32_MAX, out.command.sequence)) {
      if (!strcmp(type, "command") && mask == 0x7fu) {
        uint32_t left = 0, right = 0;
        if (integer(items[4], 1800, left) && left >= 1000 &&
            integer(items[5], 1800, right) && right >= 1000 && pumpDirection(items[6], out.pumpDirection)) {
          out.command.leftUs = uint16_t(left); out.command.rightUs = uint16_t(right);
          out.command.pump = out.pumpDirection != 0;
          out.kind = Kind::Command;
        }
      } else if (!strcmp(type, "configure") && mask == (0xfu | (0x3fu << 6))) {
        auto &c = out.configuration;
        if (boolean(items[6], c.pump) && boolean(items[7], c.mpu) && boolean(items[8], c.sonar) &&
            boolean(items[9], c.ads) && boolean(items[10], c.left) && boolean(items[11], c.right))
          out.kind = Kind::Configure;
      } else if (!strcmp(type, "calibrate") && mask == (0xfu | (0xffu << 12))) {
        auto &c = out.calibration;
        if (boolean(items[12], c.batteryVerified) && number(items[13], 1, 20, c.batteryRatio) &&
            number(items[14], .5, 2, c.batteryGain) && boolean(items[15], c.depthVerified) &&
            number(items[16], 0, 3.3, c.depthV4) && number(items[17], 0, 3.3, c.depthV20) &&
            number(items[18], .1, 100, c.depthRange) && boolean(items[19], c.depthProvisional) &&
            !(c.depthVerified && c.depthProvisional) &&
            (!(c.depthVerified || c.depthProvisional) ||
             double(items[17]->valuedouble - items[16]->valuedouble) >= .1 - 1e-9))
          out.kind = Kind::Calibrate;
      }
    }
  }
  cJSON_Delete(root); return out;
}

// Hardware-independent command authority. All calls belong to the control task.
class Policy {
 public:
  void begin(uint32_t seed, uint32_t now) { epoch_ = seed ? seed : 1; config_ = {}; gate_.begin(epoch_, now); }
  void rotate(uint32_t now) { pumpDirection_ = 0; if (++epoch_ == 0) ++epoch_; gate_.begin(epoch_, now); }
  bool authority(const Message &m, uint32_t now) {
    AuvLink::Command zero = m.command;
    zero.leftUs = zero.rightUs = 1000; zero.pump = false;
    pumpDirection_ = 0;
    return gate_.authorizeConfiguration(zero, now) == AuvLink::AcceptResult::Accepted;
  }
  bool command(const Message &m, uint32_t now) {
    if (m.command.pump != (m.pumpDirection != 0) || !config_.actuators() ||
        (!config_.left && m.command.leftUs != 1000) ||
        (!config_.right && m.command.rightUs != 1000) || (!config_.pump && m.pumpDirection != 0)) {
      pumpDirection_ = 0; gate_.stop(); return false;
    }
    const bool accepted = gate_.apply(m.command, now) == AuvLink::AcceptResult::Accepted;
    pumpDirection_ = accepted ? m.pumpDirection : 0;
    return accepted;
  }
  void configure(const Configuration &c, uint32_t now) { config_ = c; rotate(now); }
  void disarm(uint32_t now) { config_.left = config_.right = config_.pump = false; rotate(now); }
  Configuration configuration() const { return config_; }
  AuvLink::SafetyGate &gate() { return gate_; }
  int8_t pumpDirection() const { return gate_.pump() ? pumpDirection_ : 0; }
 private:
  uint32_t epoch_ = 1;
  int8_t pumpDirection_ = 0;
  Configuration config_;
  AuvLink::SafetyGate gate_;
};
}
