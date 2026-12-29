#pragma once
#include <stdint.h>
#include <stddef.h>
#include <vector>
constexpr int INPUT = 1, OUTPUT = 2, LOW = 0, HIGH = 1;
namespace FakeSensor {
static uint32_t now = 0, echo = 10000;
static unsigned pulseCalls = 0, taskCreates = 0;
static void (*duringPulse)() = nullptr;
struct Pin { int pin, value; };
static std::vector<Pin> modes, writes;
}
inline uint32_t millis() { return FakeSensor::now; }
inline void pinMode(int pin, int value) { FakeSensor::modes.push_back({pin, value}); }
inline void digitalWrite(int pin, int value) { FakeSensor::writes.push_back({pin, value}); }
inline void delayMicroseconds(uint32_t value) { FakeSensor::now += value / 1000; }
inline uint32_t pulseIn(int, int, uint32_t timeout) {
  ++FakeSensor::pulseCalls;
  if (FakeSensor::duringPulse) {
    const auto action = FakeSensor::duringPulse;
    FakeSensor::duringPulse = nullptr; action();
  }
  FakeSensor::now += (FakeSensor::echo ? FakeSensor::echo : timeout) / 1000;
  return FakeSensor::echo;
}
