#pragma once
#include <stddef.h>
#include <stdint.h>
#include <vector>

// Minimal scripted bus fake, not a hardware driver or timing simulation.
class TwoWire {
 public:
  TwoWire() = default;
  explicit TwoWire(uint8_t) {}
  bool beginOk = true, nack = false, ready = true, badConfig = false, shortRead = false;
  bool mpuPresent = false;
  uint8_t mpuIdentity = 0x68, address = 0, pointer = 0;
  uint8_t adsMask = 1, probeError = 0;
  unsigned probes = 0;
  std::vector<uint8_t> probedAddresses;
  uint16_t config = 0, codes[3] = {20160, 9600, 26400};
  unsigned requests = 0, starts = 0, timeoutMs = 0, begins = 0, ends = 0;
  int sda = -1, scl = -1;
  bool begin(int data, int clock, unsigned) { ++begins; sda = data; scl = clock; return beginOk; }
  void end() { ++ends; }
  void setTimeOut(uint16_t timeout) { timeoutMs = timeout; }
  void beginTransmission(uint8_t addr) { address = addr; tx.clear(); }
  size_t write(uint8_t byte) { tx.push_back(byte); return 1; }
  uint8_t endTransmission(bool) {
    if (tx.empty()) { ++probes; probedAddresses.push_back(address); if (probeError) return probeError; }
    if (nack || ((address == 0x68 || address == 0x69) && !mpuPresent)) return 2;
    if (address >= 0x48 && address <= 0x4B && !(adsMask & (1u << (address - 0x48)))) return 2;
    if (!tx.empty()) pointer = tx[0];
    if (address >= 0x48 && address <= 0x4B && tx.size() == 3 && pointer == 1) {
      config = uint16_t(tx[1]) << 8 | tx[2]; ++starts;
    }
    return 0;
  }
  size_t requestFrom(uint8_t addr, size_t length, bool) {
    ++requests; address = addr; rx.clear(); rxAt = 0;
    if (nack) return 0;
    if (address >= 0x48 && address <= 0x4B && !(adsMask & (1u << (address - 0x48)))) return 0;
    if (address == 0x68 || address == 0x69) {
      if (!mpuPresent) return 0;
      rx.assign(length, 0);
      if (pointer == 0x75 && length) rx[0] = mpuIdentity;
      if (shortRead && !rx.empty()) rx.pop_back();
      return rx.size();
    }
    uint16_t value;
    if (pointer == 1) {
      value = ready ? config | 0x8000u : config & 0x7FFFu;
      if (badConfig) value ^= 0x0200u;
    } else { const unsigned mux = (config >> 12) & 7; value = codes[mux >= 4 && mux <= 6 ? mux - 4 : 0]; }
    rx.push_back(uint8_t(value >> 8));
    if (!shortRead) rx.push_back(uint8_t(value));
    return rx.size();
  }
  int read() { return rxAt < rx.size() ? rx[rxAt++] : -1; }
 private:
  std::vector<uint8_t> tx, rx;
  size_t rxAt = 0;
};
static TwoWire Wire;
