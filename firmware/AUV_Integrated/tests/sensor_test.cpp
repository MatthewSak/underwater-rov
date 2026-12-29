#include <cassert>
#include <cfloat>
#include <cstring>
#include <iostream>
#include <string>
#include "../Sensors.h"
#include "../LeakProtection.h"
#include "../IntegratedConfig.h"
namespace S = IntegratedSensors;
static unsigned checks = 0;
#define CHECK(x) do { ++checks; if (!(x)) { std::cerr << "FAIL line " << __LINE__ << ": " #x "\n"; return false; } } while (false)

static bool configurationAndMath() {
  S::Config c;
  CHECK(S::validConfig(c)); CHECK(!c.mpu && !c.ads && !c.sonar);
  CHECK(!c.batteryCalibrated && !c.depthCalibrated && isnan(c.depthRange));
  const float bad[] = {NAN, INFINITY, -INFINITY, -1, 0};
  for (float value : bad) {
    auto b = c; b.batteryRatio = value; CHECK(!S::validConfig(b));
    b = c; b.batteryGain = value; CHECK(!S::validConfig(b));
  }
  auto b = c; b.batteryRatio = FLT_MAX; CHECK(!S::validConfig(b));
  c.depthCalibrated = true; CHECK(!S::validConfig(c));
  c.depthV4 = .4f; c.depthV20 = 2; c.depthRange = 5; CHECK(S::validConfig(c));
  for (float value : bad) { b = c; b.depthRange = value; CHECK(!S::validConfig(b)); }
  b = c; b.depthV4 = -.01f; CHECK(!S::validConfig(b));
  b = c; b.depthV20 = 3.31f; CHECK(!S::validConfig(b));
  b = c; b.depthV20 = b.depthV4; CHECK(!S::validConfig(b));
  b = c; b.depthV20 = .449f; CHECK(!S::validConfig(b));
  b = c; b.depthV4 = 0; b.depthV20 = 3.3f; CHECK(S::validConfig(b));
  AuvAnalog::DepthCalibration d;
  CHECK(isnan(d.rangeMetres)); CHECK(!AuvAnalog::validDepthCalibration(d));
  d.enabled = true; d.vAt4mA = .4f; d.vAt20mA = 2; d.rangeMetres = 5;
  CHECK(AuvAnalog::depthFromCode(3200, d).value == 0);
  CHECK(AuvAnalog::depthFromCode(16000, d).value == 5);
  CHECK(!AuvAnalog::depthFromCode(0, d).valid);
  CHECK(AuvAnalog::depthDisconnectDetectable(d));
  d.vAt4mA = 0; CHECK(!AuvAnalog::depthDisconnectDetectable(d));
  return true;
}

static bool snapshotsAndJson() {
  S::Config c; c.mpu = c.sonar = c.ads = true;
  S::Snapshot s;
  s.revision = 7; s.published = true; s.publishedAt = 100;
  s.mpuSample = s.mpuOk = s.sonarSample = s.sonarOk = true;
  s.mpuAt = s.sonarAt = 100; s.mpuId = 0x68; s.mpuAddress = 0x68;
  s.analog.adcOnline = true;
  s.analog.battery.hasSample = s.analog.depth.hasSample = true;
  s.analog.battery.adcValid = s.analog.depth.adcValid = true;
  s.analog.battery.valid = s.analog.depth.valid = true;
  s.analog.battery.sampledAtMs = s.analog.depth.sampledAtMs = 100;
  s.analog.battery.adcVolts = 2.52f; s.analog.battery.packVolts = 12.6f;
  s.analog.battery.filteredVolts = 12.6f; s.analog.battery.rawCode = 20160;
  s.analog.depth.adcVolts = 1.2f; s.analog.depth.metres = 2.5f;
  s.analog.battery.fault = s.analog.depth.fault = AuvAnalog::Fault::None;
  auto v = S::visibleSnapshot(s, c, 7, 200);
  CHECK(v.mpuOk && v.sonarOk && v.analog.battery.adcValid);
  CHECK(!v.analog.battery.valid && isnan(v.analog.battery.packVolts));
  CHECK(!v.analog.depth.valid && isnan(v.analog.depth.metres));
  CHECK(v.analog.battery.rawCode == 20160);
  c.batteryCalibrated = c.depthCalibrated = true;
  c.depthV4 = .4f; c.depthV20 = 2; c.depthRange = 5;
  v = S::visibleSnapshot(s, c, 7, 200); CHECK(v.analog.battery.valid && v.analog.depth.valid);
  v = S::visibleSnapshot(s, c, 8, 200); CHECK(!v.mpuOk && !v.analog.battery.hasSample);
  v = S::visibleSnapshot(s, c, 7, 1101); CHECK(!v.mpuOk && !v.sonarOk && !v.analog.battery.valid);
  CHECK(v.analog.battery.fault == AuvAnalog::Fault::Stale);
  s.publishedAt = s.mpuAt = s.sonarAt = s.analog.battery.sampledAtMs = s.analog.depth.sampledAtMs = UINT32_MAX - 5;
  v = S::visibleSnapshot(s, c, 7, 10); CHECK(v.mpuOk && v.analog.battery.ageMs == 16);
  // A telemetry timestamp captured just before a concurrent sensor publish
  // must not make the new sample appear UINT32_MAX milliseconds old.
  s.publishedAt = s.mpuAt = s.sonarAt = s.analog.battery.sampledAtMs = s.analog.depth.sampledAtMs = 201;
  v = S::visibleSnapshot(s, c, 7, 200);
  CHECK(v.mpuOk && v.sonarOk && v.analog.battery.ageMs == 0);
  auto off = c; off.mpu = off.sonar = off.ads = false;
  v = S::visibleSnapshot(s, off, 7, 10);
  CHECK(!v.mpuOk && !v.sonarOk && !v.analog.adcOnline && !v.analog.battery.hasSample);
  CHECK(v.mpuId == 0 && v.analog.battery.fault == AuvAnalog::Fault::Disabled);
  char json[1600]; JsonWriter j(json, sizeof(json));
  S::appendSnapshotJson(j, c, s, 7, 7, true, 10);
  CHECK(j.ok()); CHECK(j.size() < 1400);
  CHECK(std::strstr(json, "\"orientation_valid\":false"));
  CHECK(std::strstr(json, "air_bench_unvalidated_underwater"));
  CHECK(!std::strstr(json, "nan") && !std::strstr(json, "inf"));
  std::cout << "Typical populated sensor JSON: " << j.size() << " bytes\n";
  char tiny[8]; JsonWriter shortJson(tiny, sizeof(tiny));
  S::appendSnapshotJson(shortJson, c, s, 7, 7, true, 10); CHECK(!shortJson.ok());
  JsonWriter zeroCapacity(tiny, 0); zeroCapacity.add("x"); CHECK(!zeroCapacity.ok());
  JsonWriter nullBuffer(nullptr, 12); nullBuffer.add("x"); CHECK(!nullBuffer.ok());
  // Deliberately conservative serialization stress; far beyond actual MPU/ADC
  // ranges, while exercising all bounded numeric/counter representations.
  s.publishedAt = s.mpuAt = s.sonarAt = 0;
  s.analog.battery.sampledAtMs = s.analog.depth.sampledAtMs = 0;
  s.sonarErrors = s.sonarEchoUs = s.analog.errors = UINT32_MAX;
  for (unsigned i = 0; i < 3; ++i) { s.accel[i] = -2; s.gyro[i] = -250; }
  s.analog.battery.packVolts = s.analog.battery.filteredVolts = FLT_MAX / 2;
  s.analog.depth.metres = FLT_MAX;
  c.sonar = false;
  c.batteryRatio = FLT_MAX / 4; c.batteryGain = 1; c.depthRange = FLT_MAX;
  CHECK(S::validConfig(c)); s.revision = UINT32_MAX;
  char maximum[1600]; JsonWriter maxJson(maximum, sizeof(maximum));
  S::appendSnapshotJson(maxJson, c, s, UINT32_MAX, UINT32_MAX, true, 999);
  CHECK(maxJson.ok() && maxJson.size() < 1400);
  std::cout << "Conservative populated sensor JSON: " << maxJson.size() << " bytes\n";
  return true;
}

static bool runtimeEnableDisable() {
  S::Config c;
  CHECK(!S::configure(c)); CHECK(S::begin()); CHECK(S::begin());
  CHECK(FakeSensor::taskCreates == 1 && Wire.begins == 0 && FakeSensor::modes.empty());
  S::detail::Worker worker;
  worker.step(); CHECK(Wire.begins == 0 && FakeSensor::modes.empty() && FakeSensor::pulseCalls == 0);
  c.ads = true; CHECK(S::configure(c)); CHECK(Wire.begins == 0);
  worker.step(); CHECK(Wire.begins == 1 && Wire.sda == 16 && Wire.scl == 17 && Wire.timeoutMs == 5);
  FakeSensor::now += 10; worker.step();
  CHECK(S::detail::published.analog.battery.hasSample);
  CHECK(!S::detail::published.analog.battery.valid);
  CHECK(S::detail::published.analog.battery.adcValid);
  c.batteryCalibrated = true; CHECK(S::configure(c));
  CHECK(!S::detail::published.analog.battery.hasSample);
  worker.step(); FakeSensor::now += 10; worker.step();
  CHECK(S::detail::published.analog.battery.valid);
  CHECK(fabs(S::detail::published.analog.battery.packVolts - 12.6f) < .001f);
  c.depthCalibrated = true; c.depthV4 = .4f; c.depthV20 = 2; c.depthRange = 5;
  CHECK(S::configure(c)); worker.step(); FakeSensor::now += 10; worker.step();
  FakeSensor::now += 50; worker.step(); FakeSensor::now += 10; worker.step();
  CHECK(S::detail::published.analog.depth.valid);
  CHECK(fabs(S::detail::published.analog.depth.metres - 2.5f) < .001f);
  auto invalid = c; invalid.depthRange = NAN;
  const uint32_t revision = S::detail::requestedRevision;
  CHECK(!S::configure(invalid)); CHECK(S::detail::requestedRevision == revision);
  CHECK(S::configuration().depthRange == 5);
  c.mpu = true; S::detail::mpuWire.mpuPresent = true;
  S::detail::mpuWire.mpuIdentity = 0x70;
  CHECK(S::configure(c)); worker.step();
  CHECK(S::detail::published.mpuOk && S::detail::published.mpuId == 0x70);
  CHECK(Wire.begins == 1 && S::detail::mpuWire.begins == 1);
  CHECK(S::detail::mpuWire.sda == 32 && S::detail::mpuWire.scl == 33);
  c.ads = false; CHECK(S::configure(c)); worker.step(); CHECK(Wire.ends == 1);
  c.mpu = false; CHECK(S::configure(c)); worker.step();
  CHECK(S::detail::mpuWire.ends == 1);
  const unsigned pulses = FakeSensor::pulseCalls, requests = Wire.requests;
  FakeSensor::now += 10000; worker.step();
  CHECK(FakeSensor::pulseCalls == pulses && Wire.requests == requests);
  auto sonar = c; sonar.sonar = true; CHECK(!S::configure(sonar));
  c.ads = true; Wire.nack = true; CHECK(S::configure(c)); worker.step();
  CHECK(!S::detail::published.analog.adcOnline);
  const unsigned starts = Wire.starts;
  FakeSensor::now += 100; worker.step(); CHECK(Wire.starts == starts);
  Wire.nack = false; FakeSensor::now += 1000; worker.step();
  FakeSensor::now += 10; worker.step(); CHECK(S::detail::published.analog.adcOnline);
  c.ads = false; CHECK(S::configure(c)); worker.step();
  S::detail::mpuWire.beginOk = false; c.mpu = true; CHECK(S::configure(c)); worker.step();
  const unsigned attempts = S::detail::mpuWire.begins; FakeSensor::now += 999; worker.step();
  CHECK(S::detail::mpuWire.begins == attempts); FakeSensor::now += 1; worker.step();
  CHECK(S::detail::mpuWire.begins == attempts + 1);
  S::detail::mpuWire.beginOk = true; FakeSensor::now += 1000; worker.step();
  CHECK(S::detail::published.mpuOk);
  c.mpu = false; CHECK(S::configure(c)); worker.step();
  CHECK(!S::detail::published.i2cReady);
  return true;
}
static bool addressDiscovery() {
  using AuvAnalog::AnalogTelemetry;
  using AuvAnalog::Fault;
  // All four strap selections; no physical bus access in these tests.
  for (uint8_t bit = 0; bit < 4; ++bit) {
    TwoWire bus; bus.adsMask = uint8_t(1u << bit);
    AnalogTelemetry adc; CHECK(adc.beginAuto(bus));
    CHECK(adc.configureBattery(5, 1.10834f));
    CHECK(adc.configureDepth(.14384f, 2.56564f, 4));
    CHECK(!adc.snapshot(0).addressSelected && adc.snapshot(0).address == 0);
    adc.tick(0);
    CHECK(bus.probes == 4 && bus.starts == 1);
    CHECK(bus.probedAddresses == std::vector<uint8_t>({0x48, 0x49, 0x4A, 0x4B}));
    auto s = adc.snapshot(0);
    CHECK(s.addressAuto && s.addressSelected && s.address == 0x48 + bit);
    CHECK(s.addressScanMask == (1u << bit) && s.addressScans == 1);
    CHECK(!s.adcOnline);  // ACK alone does not mean successful ADC conversion.
    adc.tick(10); adc.tick(50); adc.tick(60);
    s = adc.snapshot(60);
    CHECK(s.adcOnline && s.battery.valid && s.depth.valid);
    CHECK(fabs(s.battery.packVolts - 12.6f * 1.10834f) < .001f);
    CHECK(fabs(s.depth.metres - (1.2f - .14384f) / (2.56564f - .14384f) * 4) < .001f);
    adc.tick(1100); adc.tick(1110);
    CHECK(bus.probes == 4);  // No recurring scan while communicating normally.
    bus.nack = true; adc.tick(1150);
    s = adc.snapshot(1150);
    CHECK(!s.addressSelected && !s.adcOnline && !s.battery.valid && !s.depth.valid);
    // Recovery can detect a changed address, but drops all previous samples.
    bus.nack = false; bus.adsMask = uint8_t(1u << ((bit + 1) % 4));
    adc.tick(1151);
    CHECK(!adc.snapshot(1151).battery.hasSample && !adc.snapshot(1151).depth.hasSample);
    adc.tick(1161);
    CHECK(adc.snapshot(1161).adcOnline);
    CHECK(adc.snapshot(1161).address == 0x48 + ((bit + 1) % 4));
  }
  // No response and every ambiguous combination: no conversion writes at all.
  for (uint8_t mask = 0; mask < 16; ++mask) {
    if (mask && !(mask & (mask - 1))) continue;
    TwoWire bus; bus.adsMask = mask; AnalogTelemetry adc; CHECK(adc.beginAuto(bus));
    const uint32_t at = UINT32_MAX - 100;
    adc.tick(at);
    CHECK(bus.probes == 4 && bus.starts == 0);
    auto s = adc.snapshot(at);
    CHECK(!s.addressSelected && !s.adcOnline && s.address == 0 && s.addressScanMask == mask);
    CHECK(s.lastBusFault == (mask ? Fault::AddressAmbiguous : Fault::AddressNotFound));
    adc.tick(at + 999); CHECK(bus.probes == 4);
    adc.tick(at + 1000); CHECK(bus.probes == 8 && bus.starts == 0);
    bus.adsMask = 4; adc.tick(at + 2000); adc.tick(at + 2010);
    CHECK(adc.snapshot(at + 2010).adcOnline && adc.snapshot(at + 2010).address == 0x4A);
  }
  TwoWire bus; bus.probeError = 5; AnalogTelemetry adc; CHECK(adc.beginAuto(bus));
  adc.tick(0); CHECK(adc.snapshot(0).lastBusFault == Fault::Bus && bus.starts == 0);
  bus.probeError = 0; bus.badConfig = true;
  adc.tick(1000); adc.tick(1010);
  CHECK(adc.snapshot(1010).lastBusFault == Fault::ConfigMismatch && !adc.snapshot(1010).adcOnline);
  bus.badConfig = false; bus.shortRead = true;
  adc.tick(2000); adc.tick(2010); CHECK(adc.snapshot(2010).lastBusFault == Fault::Bus);
  // Legacy explicit address path remains deterministic and never scans.
  bus.shortRead = false; const auto probes = bus.probes;
  CHECK(adc.begin(bus, 0x48)); adc.tick(0); adc.tick(10);
  CHECK(bus.probes == probes && adc.snapshot(10).adcOnline && !adc.snapshot(10).addressAuto);
  CHECK(!adc.begin(bus, 0x47) && !adc.snapshot(0).addressSelected);
  return true;
}
static bool leakInterlock() {
  CHECK(IntegratedConfig::PUMP_FILL == 5 && IntegratedConfig::PUMP_EMPTY == 27);
  AuvLeak::Interlock leak;
  CHECK(!leak.ready() && !leak.latched());
  for (uint32_t t=0;t<=2000;t+=100) {
    leak.update(true,3.3f,t,t); CHECK(leak.ready() == (t==2000));
  }
  leak.update(true,3.3f,2000,2501); CHECK(!leak.ready() && !leak.latched());
  for (uint32_t t=2600;t<=4600;t+=100) leak.update(true,3.3f,t,t);
  CHECK(leak.ready());
  leak.update(true,2.7f,4700,4700); CHECK(!leak.ready() && !leak.latched());
  leak.update(true,2.f,4800,4800); CHECK(!leak.ready() && !leak.latched());
  for (uint32_t t=4800;t<4900;t++) leak.update(true,2.f,4800,t);
  CHECK(!leak.latched());
  leak.update(true,2.f,4900,4900); CHECK(leak.latched() && !leak.ready());
  for (uint32_t t=5000;t<=7500;t+=100) leak.update(true,3.3f,t,t);
  CHECK(leak.latched() && !leak.ready());
  leak.update(false,NAN,0,7600); CHECK(leak.latched());
  CHECK(std::strcmp(leak.state(),"leak_latched")==0);
  AuvLeak::Interlock wrap;
  for (uint32_t i=0;i<=2000;i+=100) {const uint32_t t=UINT32_MAX-1000+i;wrap.update(true,3.25f,t,t);}
  CHECK(wrap.ready());
  for (float bad : {NAN,INFINITY,-.01f,3.5f}) {
    AuvLeak::Interlock invalid; invalid.update(true,bad,100,100); CHECK(!invalid.ready() && !invalid.latched());
    CHECK(std::strcmp(invalid.state(),"unavailable")==0);
  }
  AuvLeak::Interlock zero;
  zero.update(true,0,10,10);zero.update(true,0,20,20);CHECK(zero.latched());
  AuvLeak::Interlock stale;
  stale.update(true,3.3f,0,0);stale.update(true,3.3f,0,2000);CHECK(!stale.ready());
  return true;
}

static bool leakAcquisition() {
  TwoWire bus; AuvAnalog::AnalogTelemetry adc; CHECK(adc.beginAuto(bus));
  adc.enableLeak(true); CHECK(adc.configureBattery(5,.99405587f));
  CHECK(adc.configureDepth(.35500082f,2.7768006f,4));
  for (uint32_t t=0;t<=100;t+=50) {
    adc.tick(t); CHECK(((bus.config>>12)&7)==4+t/50); adc.tick(t+10);
  }
  auto s=adc.snapshot(110);
  CHECK(s.battery.valid && s.depth.valid && s.leak.valid && s.leak.adcValid);
  CHECK(s.battery.rawCode==20160 && s.depth.rawCode==9600 && s.leak.rawCode==26400);
  CHECK(fabs(s.leak.adcVolts-3.3f)<.001f);
  CHECK(fabs(s.battery.packVolts-12.6f*.99405587f)<.001f);
  CHECK(fabs(s.depth.metres-(1.2f-.35500082f)/(2.7768006f-.35500082f)*4)<.001f);
  CHECK(!adc.snapshot(1200).leak.valid);
  bus.nack=true;adc.tick(150);s=adc.snapshot(150);
  CHECK(!s.adcOnline && !s.leak.valid && !s.battery.valid && !s.depth.valid);
  bus.nack=false;bus.adsMask=2;adc.tick(1000);s=adc.snapshot(1000);
  CHECK(!s.leak.hasSample && !s.battery.hasSample && !s.depth.hasSample);
  adc.tick(1010);CHECK(adc.snapshot(1010).address==0x49);
  S::Config c;c.ads=c.leak=true;CHECK(S::validConfig(c));
  S::Snapshot pub;pub.published=true;pub.publishedAt=110;pub.revision=8;
  pub.analog.adcOnline=true;pub.analog.leak=adc.snapshot(110).leak;
  pub.analog.leak.hasSample=pub.analog.leak.valid=pub.analog.leak.adcValid=true;
  pub.analog.leak.sampledAtMs=100;pub.analog.leak.adcVolts=3.3f;
  CHECK(S::visibleSnapshot(pub,c,8,110).analog.leak.valid);
  CHECK(!S::visibleSnapshot(pub,c,9,110).analog.leak.valid);
  CHECK(!S::visibleSnapshot(pub,c,8,1200).analog.leak.valid);
  c.leak=false;CHECK(!S::visibleSnapshot(pub,c,8,110).analog.leak.hasSample);
  c.leak=true;c.ads=false;CHECK(!S::validConfig(c));
  c.ads=true;
  S::detail::desired=c;S::detail::published=pub;S::detail::requestedRevision=8;
  S::taskReady.store(true); // Host task stub intentionally never launches the worker.
  CHECK(S::leakSample(110).valid);
  S::detail::published.analog.adcOnline=false;CHECK(!S::leakSample(110).valid);
  S::detail::published=pub;S::detail::requestedRevision=9;CHECK(!S::leakSample(110).valid);
  return true;
}
int main() {
  if (!configurationAndMath() || !snapshotsAndJson() || !runtimeEnableDisable() || !addressDiscovery() || !leakInterlock() || !leakAcquisition()) return 1;
  std::cout << "Integrated sensors: " << checks << " checks passed\n";
}
