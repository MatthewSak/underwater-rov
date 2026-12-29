#include "NetworkRecovery.h"
#include <cstdlib>
#include <iostream>
using namespace AuvNetworkRecovery;
static unsigned checks = 0;
static void check(bool ok, const char *why) {
  ++checks; if (!ok) { std::cerr << "FAIL: " << why << '\n'; std::exit(1); }
}
static Action step(Policy &p, uint32_t t, bool healthy=false, bool safe=false, bool done=false, bool ok=false) {
  return p.step(t, healthy, safe, done, ok, Reason::physical_link_lost);
}
int main() {
  Policy p;
  check(step(p, 0)==Action::request_stop && p.inhibited(), "startup is inhibited");
  check(step(p, 1000)==Action::none && p.stalled(1000), "missing safety ACK never starts worker");
  check(step(p, 1001, false, true)==Action::restart_network, "acknowledged safe outputs start worker");
  check(p.attempts()==1 && p.reason()==Reason::startup, "count and startup reason");
  check(step(p, 12000)==Action::none && p.stalled(12000), "stalled driver is not reset or duplicated");
  check(step(p, 12001, false, true, true, true)==Action::release_stop, "late successful completion can recover");
  for (uint32_t t=12002; t<72000; t+=1000)
    check(step(p,t,true)==Action::none && !p.inhibited(), "healthy link never restarted");
  check(step(p,72000)==Action::none, "outage grace begins");
  check(step(p,86999)==Action::none, "outage shorter than 15 s not reset");
  check(step(p,87000)==Action::request_stop, "sustained outage requests safe stop");
  check(step(p,87001,false,true)==Action::restart_network && p.attempts()==2, "next reset waits for ACK");
  check(step(p,88000,false,true,true,false)==Action::none && p.inhibited(), "failure keeps outputs inhibited");
  check(step(p,117999,true)==Action::none && p.inhibited(), "physical link alone cannot clear failed job");
  check(step(p,118000)==Action::request_stop, "failed startup/recovery retries after 30 s");
  check(step(p,118001,false,true)==Action::restart_network, "retry safe ACK");
  check(step(p,118100,false,true,true,true)==Action::release_stop, "retry success");
  check(step(p,118101)==Action::none, "offline dashboard does not immediately loop reset");
  check(step(p,133101)==Action::none, "minimum completion cooldown respected");
  check(step(p,148100)==Action::request_stop, "offline retry at bounded rate");
  Policy q;
  const uint32_t nearWrap=0xffff0000u;
  step(q,nearWrap); step(q,nearWrap+1,false,true); step(q,nearWrap+2,false,true,true,true);
  check(step(q,0xfffffff0u,true)==Action::none, "healthy across timer wrap");
  check(step(q,0xfffffff1u)==Action::none, "wrap outage starts");
  check(step(q,uint32_t(0xfffffff1u+14999u))==Action::none, "wrap grace intact");
  check(step(q,uint32_t(0xfffffff1u+15000u))==Action::request_stop, "wrap outage expires correctly");
  std::cout << checks << " network recovery checks passed\n";
}
