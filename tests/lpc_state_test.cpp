#include "components/eebus_cs/lpc_state.h"
#include "components/eebus_eg/lpc_limit.h"

#include <cstdlib>
#include <iostream>
#include <limits>

using esphome::eebus_cs::LpcState;

static void require(bool condition, const char *message) {
  if (condition) return;
  std::cerr << "FAILED: " << message << '\n';
  std::exit(EXIT_FAILURE);
}

int main() {
  using esphome::eebus_eg::lpc_limit_matches;
  require(lpc_limit_matches(0, 0, true, true), "explicit active zero limit can be confirmed");
  require(!lpc_limit_matches(0, 99999, false, true), "clear cannot confirm an active zero allocation");
  require(!lpc_limit_matches(0, 1, true, true), "one watt cannot confirm zero allocation");
  require(lpc_limit_matches(0, 99999, false), "inactive readback confirms clear regardless of placeholder power");
  require(lpc_limit_matches(0, NAN, false), "inactive state does not depend on a power value");
  require(!lpc_limit_matches(0, 4200, true), "active limit cannot acknowledge a clear");
  require(lpc_limit_matches(4200, 4200, true), "matching active readback confirms requested limit");
  require(lpc_limit_matches(3360, 3360, true), "an EMS share below 4200 W can be confirmed unchanged");
  require(!lpc_limit_matches(3360, 4200, true), "a raised device limit cannot confirm a smaller allocated share");
  require(lpc_limit_matches(4200.9f, 4200, true), "confirmation matches the integer watts sent on the wire");
  require(!lpc_limit_matches(4200, 6000, true), "old active limit cannot cancel the current retry");
  require(!lpc_limit_matches(4200, 4200, false), "inactive state cannot acknowledge an active request");
  require(!lpc_limit_matches(4200, NAN, true), "invalid active readback cannot acknowledge a write");
  require(!lpc_limit_matches(-1, 0, false), "no pending write cannot be confirmed");
  require(!lpc_limit_matches(NAN, 4200, true), "invalid pending value cannot be confirmed");
  require(!LpcState::valid_failsafe_duration(7199999), "failsafe duration below 2 hours rejected");
  require(LpcState::valid_failsafe_duration(7200000), "2 hour failsafe duration accepted");
  require(LpcState::valid_failsafe_duration(86400000), "24 hour failsafe duration accepted");
  require(!LpcState::valid_failsafe_duration(86400001), "failsafe duration above 24 hours rejected");
  LpcState state;
  state.begin(100);
  require(state.active() && state.watts() == 4200, "init applies failsafe");
  require(!state.limit(6000, true, 101), "initial limit requires heartbeat");
  state.heartbeat(200);
  require(!state.accepts_configuration(), "heartbeat alone cannot enable configuration");
  require(state.limit(0, true, 201) && state.active() && state.watts() == 0,
          "zero is an active limit");
  require(state.limit(6000, true, 300), "normal limit accepted");
  state.tick(60200);
  require(state.watts() == 6000, "60 seconds without heartbeat retains limit");
  state.begin(90000);
  require(state.watts() == 6000, "reconnect does not reset state or timers");
  require(state.limit(5000, true, 119000), "limit writes do not count as heartbeat");
  state.tick(120200);
  require(state.state() == LpcState::State::FAILSAFE && state.watts() == 4200,
          "120 seconds without heartbeat applies failsafe");
  require(!state.limit(0, false, 120201), "stale heartbeat cannot release failsafe");
  state.heartbeat(120300);
  state.begin(120301);
  require(state.active() && state.watts() == 4200, "heartbeat alone retains failsafe");
  require(state.limit(0, false, 120301) && !state.active(), "explicit release after heartbeat");
  state.heartbeat(130000);
  require(state.limit(2000, true, 130001, 1000, true), "timed limit accepted");
  state.tick(131000);
  require(state.active(), "limit remains until duration expires");
  state.tick(131001);
  require(!state.active(), "duration expiry releases controlled limit");
  state.tick(250000);
  require(state.active(), "unlimited controlled still enters failsafe");
  state.heartbeat(250100);
  require(!state.limit(-1, true, 250101), "negative limit rejected");
  require(!state.limit(std::numeric_limits<float>::quiet_NaN(), true, 250101), "NaN rejected");
  require(!state.limit(1, true, 310101), "init/failsafe acceptance window is 60 seconds");
  require(state.limit(1, true, 310100), "60 second recovery boundary accepted");
  state.reset();
  state.begin(0xfffffff0u);
  state.heartbeat(0xfffffff0u);
  require(state.limit(1000, true, 0xfffffff1u), "limit accepted near clock wrap");
  state.tick(119984u);
  require(state.state() == LpcState::State::FAILSAFE, "heartbeat timeout survives clock wrap");
  std::cout << "PASS: LPC state transitions\n";
}