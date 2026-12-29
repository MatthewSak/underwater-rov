#define AUV_CONTROL_HOST_TEST 1
#define AUV_INTEGRATED_RUNTIME_COMMISSIONING 1
#define AUV_INTEGRATED_OPERATING_MODE 1
#include "IntegratedControl.h"
#include <iostream>
namespace F=FakeControl;
static unsigned checks=0;
static void check(bool ok,const char *why) {
  ++checks; if (!ok) { std::cerr<<"FAIL: "<<why<<'\n'; std::exit(1); }
}
static void tick(IntegratedControl::Control &c,uint32_t t) {
  check(t>=F::now,"fake time never moves backwards");
  // Run the actual two-millisecond control cadence while advancing time;
  // jumping directly would manufacture a 500 ms socket-send timeout.
  while(t-F::now>2) { F::now+=2; c.tick(); }
  F::now=t; c.tick();
}
static std::string state(IntegratedControl::Control &c,uint32_t t) {
  // Drain all existing data, then collect complete real controller JSON frames.
  F::outgoing.clear();
  for(unsigned i=0;i<20;++i) tick(c,t+i*2);
  std::string latest;
  AuvLink::LineDecoder d;
  for(char ch:F::outgoing) if(d.feed(ch)==AuvLink::DecodeResult::Ready) latest.assign(d.payload(),d.length());
  check(!latest.empty(),"complete telemetry available");
  return latest;
}
static double number(const std::string &json,const char *key) {
  cJSON *r=cJSON_Parse(json.c_str()); check(r!=nullptr,"telemetry valid JSON");
  const cJSON *v=cJSON_GetObjectItemCaseSensitive(r,key);
  check(cJSON_IsNumber(v),"numeric telemetry field"); double n=v->valuedouble; cJSON_Delete(r); return n;
}
static void command(const std::string &s,unsigned seq=1) {
  F::queue("{\"type\":\"command\",\"boot_id\":"+std::to_string(uint32_t(number(s,"boot_id")))+
    ",\"challenge_id\":"+std::to_string(uint32_t(number(s,"challenge_id")))+
    ",\"seq\":"+std::to_string(seq)+",\"left_us\":1200,\"right_us\":1300,\"pump\":1}");
}
static bool idle() { return F::duty[25]==3277 && F::duty[26]==3277 && !F::levels[5] && !F::levels[27]; }
int main() {
  IntegratedControl::Control c;
  AuvRuntime::hardwareBootId=123; AuvRuntime::resetReason=1;
  c.begin(); tick(c,0);
  check(AuvRuntime::networkQuiesced && F::openFds.empty(),"network ACK only with closed sockets");
  check(!F::attached[25]&&!F::attached[26]&&!F::levels[5]&&!F::levels[27],"startup output pins safely detached");
  AuvRuntime::networkStopRequested=false; IntegratedControl::linkUp=true; F::acceptNext=true;
  tick(c,100); check(F::attached[25]&&F::attached[26]&&idle(),"both ESC channels recreated at idle");
  auto early=state(c,200); command(early); tick(c,242);
  check(idle(),"early command cannot bypass five-second ESC gate");
  auto before=state(c,6000); command(before); tick(c,6042);
  check(IntegratedControl::active && F::levels[5],"test-only command runs fake hardware");
  AuvRuntime::networkQuiesced=false; AuvRuntime::networkStopRequested=true;
  tick(c,6044);
  check(AuvRuntime::networkQuiesced && !IntegratedControl::active,"recovery ACK after active outputs stopped");
  check(!F::attached[25]&&!F::attached[26]&&F::openFds.empty()&&!F::levels[5]&&!F::levels[27],"recovery closes listener/client and detaches all outputs");
  const unsigned left=F::attaches[25],right=F::attaches[26];
  tick(c,20000); check(F::attaches[25]==left&&F::openFds.empty(),"pending driver cannot reacquire actuators");
  AuvRuntime::networkStopRequested=false; IntegratedControl::linkUp=true; F::acceptNext=true; tick(c,20002);
  check(F::attaches[25]==left+1&&F::attaches[26]==right+1&&idle(),"reconnect reinitializes BOTH motors, no old output replay");
  auto after=state(c,20110);
  check(number(after,"boot_id")!=number(before,"boot_id"),"fresh command epoch");
  check(number(after,"hardware_boot_id")==123,"network restart is not an MCU restart");
  command(after); tick(c,20152); check(idle(),"recovered ESC startup gate enforced");
  auto ready=state(c,25110); command(before); tick(c,25152); check(idle(),"pre-failure token cannot run motors after new gate");
  ready=state(c,25220); command(ready); tick(c,25262); check(IntegratedControl::active,"new explicit command after initialization allowed");
  F::leakVolts=1.0f; tick(c,25264); tick(c,25266);
  check(!IntegratedControl::active&&idle(),"wet probe stops fake outputs");
  AuvRuntime::networkStopRequested=true; tick(c,25268);
  F::leakVolts=3.2f; tick(c,30000);
  AuvRuntime::networkStopRequested=false; IntegratedControl::linkUp=true; F::acceptNext=true; tick(c,30002);
  auto latched=state(c,36110);
  check(latched.find("\"latched\":true")!=std::string::npos,"leak latch survives driver reset/reconnect/drying");
  command(latched); tick(c,36152); check(idle()&&!IntegratedControl::active,"reinitialized ESCs still cannot run through leak latch");
  check(F::nvsLoads==1&&F::nvsSaves==0,"network recovery neither reloads nor rewrites calibration");
  AuvRuntime::networkStopRequested=true; tick(c,37000);
  AuvRuntime::networkStopRequested=false; F::failSocket=1; tick(c,37002);
  check(!IntegratedControl::serverReady,"listener failure reported");
  tick(c,38002); check(IntegratedControl::serverReady,"listener creation retried without MCU reboot");
  F::largeTelemetry=true; F::acceptNext=true; tick(c,38004);
  AuvRuntime::hardwareBootId=UINT32_MAX; AuvRuntime::recoveryAttempts=UINT32_MAX;
  AuvRuntime::recoveryPhase=AuvNetworkRecovery::Phase::waiting_safe;
  AuvRuntime::recoveryReason=AuvNetworkRecovery::Reason::service_unavailable;
  auto large=state(c,38200);
  check(large.size()<AuvLink::MAX_PAYLOAD,"enlarged complete telemetry stays inside framing limit");
  std::cout<<"Conservative full control JSON: "<<large.size()<<" bytes\n";
  check(F::watchdogFeeds>50,"control watchdog remains serviced through recovery");
  std::cout<<checks<<" real control-task recovery checks passed (fake I/O)\n";
}
