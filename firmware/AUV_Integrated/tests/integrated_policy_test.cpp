#include "IntegratedProtocol.h"
#include "LeakProtection.h"
#include <cstdlib>
#include <iostream>
#include <string>

namespace P = IntegratedProtocol;
static unsigned checks = 0, failures = 0;
static void check(bool ok, const char *label) {
  ++checks;
  if (!ok) { ++failures; std::cerr << "FAIL: " << label << '\n'; }
}
static P::Message parse(const std::string &json) { return P::parse(json.c_str(), json.size()); }
static std::string replace(std::string text, const std::string &from, const std::string &to) {
  const size_t at = text.find(from);
  if (at == std::string::npos) std::abort();
  text.replace(at, from.size(), to); return text;
}
static AuvLink::Command stamped(AuvLink::SafetyGate &gate, uint32_t now, uint32_t seq = 1) {
  AuvLink::Command command;
  command.bootId = gate.bootId(); command.challengeId = gate.issueChallenge(now); command.sequence = seq;
  return command;
}

static void parserTests() {
  const std::string configure = "{\"type\":\"configure\",\"boot_id\":42,\"challenge_id\":7,\"seq\":1,"
    "\"mpu\":true,\"sonar\":false,\"ads\":true,\"left\":false,\"right\":true,\"pump\":false}";
  const std::string calibration = "{\"type\":\"calibrate\",\"boot_id\":42,\"challenge_id\":7,\"seq\":1,"
    "\"battery_verified\":true,\"battery_ratio\":5,\"battery_gain\":1,\"depth_verified\":true,"
    "\"depth_v4\":0.2,\"depth_v20\":0.3,\"depth_range_m\":4,\"depth_provisional\":false}";
  const std::string command = "{\"type\":\"command\",\"boot_id\":42,\"challenge_id\":7,\"seq\":1,"
    "\"left_us\":1000,\"right_us\":1800,\"pump\":1}";
  check(parse(configure).kind == P::Kind::Configure, "configure exact schema");
  check(parse(calibration).kind == P::Kind::Calibrate, "calibration decimal span boundary");
  check(parse(command).kind == P::Kind::Command, "command exact schema");
  check(parse(command).pumpDirection == 1 && parse(command).command.pump,
        "fill direction projects to active safety gate");
  check(parse(replace(command, "\"pump\":1", "\"pump\":-1")).pumpDirection == -1,
        "empty direction accepted");
  check(parse(replace(command, "\"pump\":1", "\"pump\":0")).pumpDirection == 0,
        "pump stop direction accepted");
  for (const auto &value : {"true", "false", "null", "\"1\"", "1.5", "-2", "2"})
    check(parse(replace(command, "\"pump\":1", std::string("\"pump\":") + value)).kind == P::Kind::Invalid,
          "pump direction is exact signed enum");
  check(parse("{\"type\":\"stop\"}").kind == P::Kind::Stop, "unconditional stop");
  check(parse("{\"type\":\"disarm\"}").kind == P::Kind::Disarm, "unconditional disarm");
  check(parse(configure).configuration.mpu && !parse(configure).configuration.left &&
        parse(configure).configuration.right, "configuration values preserve individual devices");
  for (const auto &base : {configure, calibration, command}) {
    check(parse(base.substr(0, base.size() - 1)).kind == P::Kind::Invalid, "truncated object");
    check(parse(base + "{}").kind == P::Kind::Invalid, "trailing object");
    check(parse(base.substr(0, base.size() - 1) + ",\"seq\":2}").kind == P::Kind::Invalid, "duplicate stamp");
    check(parse(base.substr(0, base.size() - 1) + ",\"extra\":0}").kind == P::Kind::Invalid, "unknown field");
    for (const auto &value : {"true", "false", "null", "\"1\"", "[]", "{}", "1.5", "-1", "4294967296", "1e999", "NaN", "Infinity"})
      check(parse(replace(base, "\"seq\":1", std::string("\"seq\":") + value)).kind == P::Kind::Invalid,
            "bad numeric authority field");
  }
  for (const auto &value : {"0", "1", "null", "\"true\"", "[]", "{}"}) {
    check(parse(replace(configure, "\"mpu\":true", std::string("\"mpu\":") + value)).kind == P::Kind::Invalid,
          "configuration booleans have no coercion");
    check(parse(replace(calibration, "\"depth_verified\":true", std::string("\"depth_verified\":") + value)).kind == P::Kind::Invalid,
          "calibration booleans have no coercion");
  }
  for (const auto &value : {"true", "false", "null", "\"5\"", "0.9", "20.1", "1e999", "-1e999"})
    check(parse(replace(calibration, "\"battery_ratio\":5", std::string("\"battery_ratio\":") + value)).kind == P::Kind::Invalid,
          "calibration ratio bounded finite number");
  check(parse(replace(calibration, "\"depth_v20\":0.3", "\"depth_v20\":0.299")).kind == P::Kind::Invalid,
        "verified short span rejected");
  check(parse(replace(replace(calibration, "\"depth_v20\":0.3", "\"depth_v20\":0.1"),
        "\"depth_verified\":true", "\"depth_verified\":false")).kind == P::Kind::Calibrate,
        "inactive finite calibration can be edited without declaring verification");
  const std::string provisional = replace(replace(calibration, "\"depth_verified\":true", "\"depth_verified\":false"),
    "\"depth_provisional\":false", "\"depth_provisional\":true");
  check(parse(provisional).kind == P::Kind::Calibrate && parse(provisional).calibration.depthProvisional,
        "provisional calibration is preserved explicitly");
  check(parse(replace(provisional, "\"depth_v20\":0.3", "\"depth_v20\":0.299")).kind == P::Kind::Invalid,
        "provisional short span rejected");
  check(parse(replace(calibration, "\"depth_provisional\":false", "\"depth_provisional\":true")).kind == P::Kind::Invalid,
        "depth cannot be verified and provisional simultaneously");
  check(parse(replace(configure, "configure", "config\\u0075re")).kind == P::Kind::Invalid,
        "escaped discriminator rejected");
  check(parse(std::string(P::MAX_MESSAGE_BYTES + 1, ' ')).kind == P::Kind::Invalid, "message bound");
  check(parse("{\"type\":\"stop\",\"seq\":1}").kind == P::Kind::Invalid, "stop exact schema");
  check(parse("{\"type\":\"disarm\",\"seq\":1}").kind == P::Kind::Invalid, "disarm exact schema");
}

static void authorityTests() {
  using R = AuvLink::AcceptResult;
  AuvLink::SafetyGate gate;
  gate.begin(42, 100);
  const auto early = stamped(gate, 100);
  check(gate.apply(early, 100) == R::Startup, "ordinary commands still obey startup gate");
  auto commissioning = stamped(gate, 101);
  check(gate.authorizeConfiguration(commissioning, 101) == R::Accepted, "early commissioning bypasses only startup");
  check(!gate.active() && !gate.tick(2000), "commissioning creates no output lease");
  check(gate.lastSequence() == 1 && gate.challengeId() == 0, "commissioning consumes sequence and challenges");
  check(gate.authorizeConfiguration(commissioning, 102) == R::StaleChallenge, "same nonce cannot commission twice");
  commissioning.challengeId = gate.issueChallenge(103);
  check(gate.authorizeConfiguration(commissioning, 103) == R::Replay, "same sequence cannot commission with fresh nonce");
  commissioning = stamped(gate, 104, 2);
  check(gate.authorizeConfiguration(commissioning, 104) == R::Accepted, "new explicit authority accepted");

  for (unsigned bad = 0; bad < 6; ++bad) {
    gate.begin(42, 0);
    auto run = stamped(gate, 6000);
    run.leftUs = 1300; run.pump = true;
    check(gate.apply(run, 6000) == R::Accepted && gate.active(), "running lease precondition");
    auto next = stamped(gate, 6001, 2);
    if (bad == 0) next.leftUs = 1001;
    if (bad == 1) next.rightUs = 1001;
    if (bad == 2) next.pump = true;
    if (bad == 3) next.bootId = 43;
    if (bad == 4) next.challengeId = 0;
    if (bad == 5) next.sequence = 0;
    check(gate.authorizeConfiguration(next, 6001) != R::Accepted, "invalid commissioning authority rejected");
    check(!gate.active() && gate.challengeId() == 0 && !gate.tick(7000), "every rejection stops and invalidates lease");
    run.sequence = 3;
    check(gate.apply(run, 6002) != R::Accepted, "old active nonce remains unusable after authority failure");
  }
  for (const uint32_t age : {399U, 400U, 401U}) {
    gate.begin(1, 0);
    commissioning = stamped(gate, 1);
    check((gate.authorizeConfiguration(commissioning, 1 + age) == R::Accepted) == (age <= 400),
          "commissioning challenge maximum age boundary");
  }
  gate.begin(3, UINT32_MAX - 100);
  commissioning = stamped(gate, UINT32_MAX - 10);
  check(gate.authorizeConfiguration(commissioning, 9) == R::Accepted, "authority clock wrap safe");
}

static void policyTests() {
  P::Policy policy;
  policy.begin(42, 0);
  auto config = policy.configuration();
  check(!config.actuators() && !config.mpu && !config.sonar && !config.ads, "all devices disabled by default");
  P::Message request;
  request.kind = P::Kind::Configure;
  request.command = stamped(policy.gate(), 1);
  check(policy.authority(request, 1), "policy commissioning accepted immediately");
  config.mpu = config.ads = config.left = config.pump = true;
  policy.configure(config, 1);
  check(policy.gate().bootId() == 43 && !policy.gate().active(), "configure rotates epoch and idles");
  check(!policy.authority(request, 2), "old epoch authority rejected");
  P::Message run;
  run.kind = P::Kind::Command; run.command = stamped(policy.gate(), 2);
  run.command.leftUs = 1200; run.command.pump = true; run.pumpDirection = 1;
  check(!policy.command(run, 2) && !policy.gate().active(), "newly enabled outputs wait startup interval");
  run.command = stamped(policy.gate(), 5001);
  run.command.leftUs = 1200; run.command.pump = true; run.pumpDirection = -1;
  check(policy.command(run, 5001) && policy.gate().active() && policy.pumpDirection() == -1,
        "commissioned channels run in selected direction with fresh authority");
  run.command = stamped(policy.gate(), 5002, 2); run.command.rightUs = 1200;
  check(!policy.command(run, 5002) && !policy.gate().active(), "disabled right channel cannot run");
  const uint32_t oldEpoch = policy.gate().bootId();
  policy.disarm(5003);
  config = policy.configuration();
  check(config.mpu && config.ads && !config.actuators(), "disarm retains sensors but disables every actuator");
  check(policy.gate().bootId() != oldEpoch && !policy.gate().active(), "disarm rotates authority epoch and stops");
  check(!policy.command(run, 5004), "disarmed controller rejects held command");

  policy.begin(UINT32_MAX, 0);
  policy.disarm(1);
  check(policy.gate().bootId() == 1, "epoch rotation skips zero");
  policy.begin(0, 0);
  check(policy.gate().bootId() != 0, "zero boot entropy gets nonzero epoch");

  AuvLink::SafetyGate lease;
  lease.begin(8, 0);
  auto delayed = stamped(lease, 6000);
  delayed.leftUs = 1500;
  check(lease.apply(delayed, 6400) == AuvLink::AcceptResult::Accepted, "last valid challenge age accepted");
  check(!lease.tick(6749) && lease.active(), "lease is active immediately before original-token deadline");
  check(lease.tick(6750) && !lease.active(), "lease ends at original-token deadline, not receive time");
}

int main() {
  parserTests(); authorityTests(); policyTests();
  {
    // Compose the actual interlock and command policy without any physical I/O.
    P::Policy p; p.begin(55,0); p.configure(P::operatingConfiguration(true),0);
    AuvLeak::Interlock leak;
    for (uint32_t t=3000;t<=5000;t+=100) leak.update(true,3.3f,t,t);
    P::Message run;run.kind=P::Kind::Command;run.command=stamped(p.gate(),5000);
    run.command.leftUs=run.command.rightUs=1160;run.command.pump=true;run.pumpDirection=1;
    check(leak.ready() && p.command(run,5000),"dry interlock permits normal policy");
    leak.update(true,1,5100,5100);
    if (!leak.ready()) p.gate().stop();
    check(!p.gate().active() && p.pumpDirection()==0 && p.gate().leftUs()==1000 && p.gate().rightUs()==1000,
          "first wet sample stops both propulsion channels and pump");
    check(!p.command(run,5100),"pre-leak command token invalidated");
    leak.update(true,1,5200,5200);check(leak.latched(),"second distinct wet sample latches");
    p.gate().stop();p.disarm(5300);p.configure(P::operatingConfiguration(true),5400);
    for(uint32_t t=5500;t<=8000;t+=100)leak.update(true,3.3f,t,t);
    check(leak.latched() && !leak.ready() && !p.gate().active(),"stop/reconnect/drying cannot clear latch or replay outputs");
    AuvLeak::Interlock recovered;
    for(uint32_t t=9000;t<=11000;t+=100)recovered.update(true,3.3f,t,t);
    run.command=stamped(p.gate(),11000,2);run.command.pump=true;run.pumpDirection=-1;
    check(recovered.ready() && p.command(run,11000),"new verified dry session accepts explicit empty command");
    recovered.update(false,NAN,11000,11010);if(!recovered.ready())p.gate().stop();
    check(!p.gate().active() && p.pumpDirection()==0,"ADC unavailable stops active pump");
    for(uint32_t t=11100;t<=13100;t+=100)recovered.update(true,3.3f,t,t);
    check(recovered.ready() && !p.gate().active() && !p.command(run,13100),"sensor recovery cannot replay old command");
  }
  {
    P::Policy p;
    p.begin(99, 0);
    auto fixed = P::operatingConfiguration(false);
    check(fixed.mpu && fixed.ads && !fixed.sonar && !fixed.actuators(), "operating boot has sensors but no output enables");
    p.configure(fixed, 0);
    const auto before = p.gate().bootId();
    p.configure(P::operatingConfiguration(true), 100);
    check(p.configuration().left && p.configuration().right && p.configuration().pump && !p.configuration().sonar,
          "operating connection selects exact installed hardware without sonar");
    check(p.gate().bootId() != before && !p.gate().active(), "operating connection rotates authority at idle");
    P::Message run;
    run.kind = P::Kind::Command;
    run.command = stamped(p.gate(), 5099);
    run.command.leftUs = 1160;
    check(!p.command(run, 5099) && !p.gate().active(), "operating automatic startup interval enforced");
    run.command = stamped(p.gate(), 5100);
    run.command.leftUs = 1160;
    run.command.pump = true; run.pumpDirection = -1;
    check(p.command(run, 5100) && p.pumpDirection() == -1, "operating accepts fresh manual drive and empty commands");
    check(p.gate().tick(5850) && !p.gate().active() && p.pumpDirection() == 0, "operating command loss expires motor and pump");
    p.disarm(5900);
    check(!p.configuration().actuators() && !p.gate().active(), "operating disconnect removes outputs");
    p.configure(P::operatingConfiguration(true), 6000);
    check(!p.gate().active() && !p.gate().ready(6000), "operating reconnect never restores throttle or pump");
    check(!p.command(run, 12000) && !p.gate().active(), "pre-reconnect command never replays");
  }
  std::cout << checks << " integrated protocol/policy checks; " << failures << " failures\n";
  return failures ? 1 : 0;
}
