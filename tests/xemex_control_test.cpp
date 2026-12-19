#include "components/modbus_server/xemex_control.h"

#include <cstdlib>
#include <iostream>
#include <limits>

namespace {

using namespace esphome::modbus_server;

void require(bool condition, const char *message) {
  if (condition)
    return;
  std::cerr << "FAILED: " << message << '\n';
  std::exit(EXIT_FAILURE);
}

void test_calibrated_control() {
  XemexReading reading{{15.89f, 15.38f, 15.40f}, {100, 100, 100}, 10530.0f, 100};
  const auto report = xemex_report(6000, reading, 100);
  require(std::abs(report[0] - 49.0912f) < 0.001f, "6 kW uses the calibrated proportional controller");
  require(report[1] < report[0], "independent phase currents are preserved");
  require(xemex_report(6000, reading, 101) == report, "setpoint and sensor updates use the same calculation");
  require(std::abs(xemex_report(4200, reading, 100)[0] - 50.0003f) < 0.001f, "manual 4.2 kW request uses the experimental low-current path");
  require(std::abs(xemex_report(11500, reading, 100)[0] - 16.89f) < 0.001f, "unlimited mode is unchanged");
  require(xemex_addons(1385)[0] == 47.4f && xemex_addons(1386)[0] < 39.1f, "6 A single phase is the minimum charging setpoint");
  require(xemex_addons(4157)[1] == 47.4f && std::abs(xemex_addons(4158)[1] - 39.0f) < 0.001f, "three-phase operation resumes at 4158 W");
  reading.current.fill(0);
  reading.power = 6;
  require(std::abs(xemex_report(6000, reading, 100)[0] - 36.342f) < 0.001f, "restart feedforward is unchanged");
  require(xemex_report(0, reading, 100)[0] == 47.4f, "idle stop remains asserted");
}

void test_watchdog() {
  XemexReading reading;
  require(xemex_report(11500, reading, 1)[0] == 80, "boot is fail closed");
  reading = {{9, 9, 9}, {100, 100, 100}, 6000, 100};
  require(reading.fresh(5100), "TTL boundary is inclusive");
  require(xemex_report(6000, reading, 5101)[0] == 80, "stale readings revoke all headroom");
  reading.updated[1] = 0;
  require(xemex_report(6000, reading, 100)[0] == 80, "one missing phase stops all phases");
  reading.updated[1] = 100;
  reading.power_updated = 0;
  require(xemex_report(6000, reading, 100)[0] == 80, "power must also be fresh");
  reading.power_updated = 100;
  reading.current[2] = std::numeric_limits<float>::quiet_NaN();
  require(xemex_report(6000, reading, 100)[0] == 80, "NaN cannot grant charging headroom");
  reading.current[2] = 33;
  require(xemex_report(6000, reading, 100)[0] == 80, "implausible current fails closed");
  reading.current[2] = 9;
  require(xemex_report(std::numeric_limits<float>::quiet_NaN(), reading, 100)[0] == 80,
          "invalid limit fails closed");
  require(xemex_fresh(100, UINT32_MAX - 100), "millis rollover preserves recent samples");
}

void test_power_trim() {
  XemexReading reading{{7.5f, 7.5f, 7.5f}, {100, 100, 100}, 4999.0f, 100};
  const auto below = xemex_report(4200, reading, 100);
  reading.power = 5001;
  require(xemex_report(4200, reading, 100) == below, "crossing 5 kW cannot switch controller gain");
  require(xemex_report(4200, reading, 100, NAN)[0] == 80, "invalid trim fails closed");
  require(xemex_report(4200, reading, 100, -2.1f)[0] == 80, "out of range trim fails closed");
  XemexPowerTrim trim;
  auto sample = [&trim](uint32_t now, float power, float target = 4200.0f) {
    const XemexReading fresh{{7.5f, 7.5f, 7.5f}, {now, now, now}, power, now};
    return trim.step(target, fresh, now);
  };
  for (uint32_t now = 100; now < 60100; now += 1000)
    require(sample(now, 5200) == 2.40f, "initial settling time does not integrate a transient");
  require(std::abs(sample(60100, 5200) - 1.90f) < 0.001f, "overshoot reduces feedforward by at most half an amp");
  for (uint32_t now = 61100; now <= 90100; now += 1000)
    sample(now, 4100);
  require(std::abs(sample(91100, 4100) - 1.90f) < 0.001f, "power just below the ceiling holds calibration");
  for (uint32_t now = 92100; now <= 121100; now += 1000)
    sample(now, 3500);
  require(std::abs(sample(122100, 3500) - 2.15f) < 0.001f, "underpower increases feedforward slowly");
  require(sample(123100, 5000, 6000) == 2.40f, "changed setpoint resets trim and observation window");
  for (uint32_t now = 124100; now <= 2000100; now += 1000)
    require(sample(now, 10000, 6000) >= -2.0f, "trim cannot wind up below its lower bound");
  require(sample(2010100, 5200) == 2.40f, "execution gap resets stale calibration");
  const XemexReading missing;
  require(trim.step(4200, missing, 2011100) == 2.40f, "missing feedback clears adaptation");
}

void test_limit_precedence() {
  require(xemex_limit(6000, 11500, false, -1, false) == 6000, "user ceiling cannot be bypassed");
  require(xemex_limit(11500, 11000, true, 6000, false) == 6000, "budget ceiling cannot be bypassed");
  require(xemex_limit(11500, 11000, true, -1, false) == 0, "missing active budget fails closed");
  require(xemex_limit(11500, 11000, true, 6000, true) == 6000, "EV uses the shared allocation including credited generation");
  require(xemex_limit(11500, 11000, false, 4200, true) == 4200, "DI1 uses the shared budget without EEBus");
  require(xemex_limit(11500, 11000, false, -1, true) == 0, "DI1 cannot bypass a missing allocation");
  require(xemex_limit(0, 11000, false, -1, true) == 0, "grid cap cannot start a user-stopped vehicle");
  require(xemex_limit(4000, 11000, true, 6000, true) == 4000, "grid cap preserves a lower user ceiling");
  require(xemex_limit(11500, 11000, true, 3000, true) == 3000, "grid cap preserves a lower shared budget");
  require(xemex_limit(11500, 11000, true, -1, true) == 0, "missing budget fails closed under grid control");
  require(xemex_limit(11500, 11000, true, 4200, false) == 4200, "EEBus 4.2 kW budget allows minimum-current charging");
  require(xemex_limit(4200, 11000, true, 6000, false) == 4200, "active budget preserves a lower user setpoint");
  require(xemex_limit(11500, 11000, true, 5543, false) == 5543, "budget below the old 8 A floor remains usable");
  require(xemex_limit(11500, 11000, true, 5544, false) == 5544, "8 A budget remains available");
  require(xemex_limit(11500, 4200, false, -1, false) == 4200, "manual low-current testing remains available without grid control");
  require(xemex_limit(6000, 6000, false, -1, false) == 6000, "cleared budget restores user request");
  require(std::isnan(xemex_limit(NAN, 6000, false, -1, false)), "invalid user limit is not hidden by min");
  require(std::isnan(xemex_limit(NAN, 6000, false, -1, true)), "grid cap does not hide an invalid user limit");
}

void test_grid_signals() {
  for (const bool di1 : {false, true}) {
    for (const bool simulation : {false, true}) {
      const float expected = di1 || simulation ? 4200.0f : 11500.0f;
      const float budget = di1 || simulation ? 4200.0f : -1.0f;
      const float requested = xemex_limit(11500, 11500, false, budget, di1, simulation);
      require(requested == expected, "DI1 and simulation each enforce the same cap, including overlap");
      XemexChargeGuard guard;
      const XemexReading fresh{{5.7f, 5.7f, 5.7f}, {100, 100, 100}, 4000, 100};
      require(guard.step(requested, fresh, 100) == expected, "grid request survives the charge guard");
      require(xemex_report(requested, fresh, 100) == xemex_report(expected, fresh, 100),
              "grid request reaches the CSMB controller");
      require(xemex_limit(0, 11500, false, -1, di1, simulation) == 0,
              "neither grid signal can undo a user stop");
      require(xemex_limit(11500, 11500, true, 3000, di1, simulation) == 3000,
              "neither grid signal can override a smaller budget");
      require(guard.step(1300, fresh, 101) == 0, "budget below 6 A single phase remains stopped");
      guard.latched = true;
      require(guard.step(requested, fresh, 102) == 0, "grid signals cannot clear an abort latch");
      const XemexReading missing;
      require(std::isnan(guard.step(requested, missing, 103)), "grid signals cannot bypass missing feedback");
    }
  }
}

float tick(XemexChargeGuard &guard, uint32_t now, float current, float requested = 6000) {
  const XemexReading reading{{current, current, current}, {now, now, now}, current * 693, now};
  return guard.step(requested, reading, now);
}

float observe(XemexChargeGuard &guard, uint32_t start, uint32_t duration, float current, float requested = 6000) {
  for (uint32_t elapsed = 0; elapsed < duration; elapsed += 1000)
    tick(guard, start + elapsed, current, requested);
  return tick(guard, start + duration, current, requested);
}

void test_guard_execution_gap() {
  XemexChargeGuard guard;
  for (uint32_t now = 1000; now <= 9000; now += 1000)
    tick(guard, now, 9);
  tick(guard, 10000, 0);
  require(tick(guard, 31000, 0) == 6000, "execution gap cannot confirm continuous loss of current");
  require(guard.stop_count() == 0, "unobserved interval does not count as an abort");
  observe(guard, 32000, 20000, 0);
  require(guard.stop_count() == 0, "charging must be confirmed again after an execution gap");

  guard = XemexChargeGuard{};
  tick(guard, 1000, 9);
  tick(guard, 10000, 9);
  require(std::string(guard.status) == "Start angefordert", "execution gap cannot confirm continuous charging");
  observe(guard, 11000, 20000, 0);
  require(guard.stop_count() == 0, "isolated high readings cannot arm abort detection");
}

void test_charge_guard() {
  XemexChargeGuard guard;
  require(tick(guard, 100, 0) == 6000, "idle vehicle may receive initial request");
  observe(guard, 100, 180000, 0);
  require(!guard.latched && guard.stop_count() == 0, "vehicle that never charged is not counted as an abort");
  require(std::string(guard.status) == "Start ohne Stromfluss", "unsuccessful start is visible");
  observe(guard, 181000, 8000, 9);
  require(observe(guard, 190000, 19999, 0) == 6000, "short DLB pauses do not revoke request");
  require(tick(guard, 210000, 0) == 0, "confirmed abort requests stop");
  require(guard.stop_count() == 1, "one continuous pause counts once");
  require(tick(guard, 239999, 0) == 0, "retry waits 30 seconds");
  require(tick(guard, 240000, 0) == 6000, "retry restores request after cooldown");

  guard = XemexChargeGuard{};
  uint32_t now = UINT32_MAX - 100000;
  for (unsigned attempt = 0; attempt < 5; ++attempt) {
    observe(guard, now, 8000, 9);
    require(observe(guard, now + 9000, 20000, 0) == 0, "each confirmed abort stops");
    now += 59000;
  }
  require(guard.latched && guard.stop_count() == 5, "five aborts within five minutes latch across rollover");
  require(tick(guard, now, 0) == 0, "latched guard cannot resume automatically");
  XemexReading stopped{{0, 0, 0}, {now, now, now}, 6, now};
  require(!guard.reset(6000, stopped, now), "reset requires explicit user stop");
  require(!guard.reset(0, stopped, now + 5001), "reset requires fresh feedback");
  stopped.current[2] = 1;
  require(!guard.reset(0, stopped, now), "reset requires all phases below 1 A");
  stopped.current[2] = 0;
  require(guard.reset(0, stopped, now) && !guard.latched, "safe manual reset clears latch");
  require(tick(guard, now, 0, 0) == 0, "reset does not start charging");
}

void test_six_amp_charge_guard() {
  XemexChargeGuard guard;
  require(observe(guard, 100, 8000, 5.7f, 4200) == 4200, "manual 6 A charging remains allowed outside grid control");
  require(std::string(guard.status) == "Laedt", "measured Enyaq current below 6 A confirms charging");
  require(observe(guard, 9100, 20000, 0, 4200) == 0, "abort detection also protects 6 A charging");
  require(guard.stop_count() == 1, "6 A charge interruption counts once");
  require(tick(guard, 59100, 0, 4200) == 4200, "6 A request resumes after cooldown");
  require(tick(guard, 60100, 5.7f, 3000) == 3000, "single-phase budget passes the guard");
  require(tick(guard, 61100, 5.7f, 1300) == 0, "budget below the single-phase minimum still requests a stop");
}

void test_single_phase_control() {
  XemexReading reading{{10.0f, 0.2f, 0.2f}, {100, 100, 100}, 2300.0f, 100};
  const auto report = xemex_report(2310, reading, 100);
  require(std::abs(report[0] - 46.56f) < 0.001f, "single-phase L1 uses the calibrated proportional controller");
  require(std::abs(report[1] - 47.6f) < 0.001f && std::abs(report[2] - 47.6f) < 0.001f,
          "single phase pins L2 and L3 without damping");
  reading.power = 6.0f;
  const auto restart = xemex_report(2310, reading, 100);
  require(std::abs(restart[0] - 45.0f) < 0.001f, "single-phase restart feedforward is undamped");
  require(std::abs(restart[1] - 47.6f) < 0.001f, "pinned phases stay pinned during restart");
  reading.power = 2300.0f;
  const auto stopped = xemex_report(1385, reading, 100);
  require(std::abs(stopped[0] - 57.4f) < 0.001f && std::abs(stopped[1] - 47.6f) < 0.001f,
          "below the single-phase minimum all phases are pinned");
  require(xemex_phase_mode(1385) == XemexPhaseMode::STOP && xemex_phase_mode(1386) == XemexPhaseMode::SINGLE &&
          xemex_phase_mode(4157) == XemexPhaseMode::SINGLE && xemex_phase_mode(4158) == XemexPhaseMode::TRIPLE,
          "phase mode boundaries are 1386 W and 4158 W");
}

void test_single_phase_trim() {
  XemexPowerTrim trim;
  auto sample = [&trim](uint32_t now, float power, float target = 2310.0f) {
    const XemexReading fresh{{10.0f, 0.2f, 0.2f}, {now, now, now}, power, now};
    return trim.step(target, fresh, now);
  };
  for (uint32_t now = 100; now < 60100; now += 1000)
    require(sample(now, 2350) == 2.40f, "single-phase settling time does not integrate a transient");
  require(std::abs(sample(60100, 2350) - 2.097f) < 0.01f, "single-phase trim converts 231 W per ampere");
}

void test_phase_selector() {
  XemexPhaseSelector selector;
  require(selector.mode() == XemexPhaseMode::STOP, "selector boots stopped");
  require(selector.step(3000, 1000) == 3000 && selector.mode() == XemexPhaseMode::SINGLE && !selector.held(),
          "start may begin single phase immediately");
  require(selector.step(6000, 11000) == XEMEX_MAX_CHARGE_POWER_1P && selector.mode() == XemexPhaseMode::SINGLE &&
          selector.held(), "switching up to three phases waits and caps at 16 A single phase");
  require(selector.step(6000, 120999) == XEMEX_MAX_CHARGE_POWER_1P && selector.held(),
          "hold time is measured from the last mode change");
  require(selector.step(6000, 121000) == 6000 && selector.mode() == XemexPhaseMode::TRIPLE && !selector.held(),
          "after the hold time three-phase operation resumes");
  require(selector.step(3000, 125000) == 3000 && selector.mode() == XemexPhaseMode::SINGLE,
          "switching down is immediate to honour budget and grid limits");
  require(selector.step(0, 126000) == 0 && selector.mode() == XemexPhaseMode::STOP, "stop requests act immediately");
  require(selector.step(6000, 127000) == 6000 && selector.mode() == XemexPhaseMode::TRIPLE,
          "a fresh start selects the requested phase count directly");
  require(std::isnan(selector.step(std::numeric_limits<float>::quiet_NaN(), 128000)) &&
          selector.mode() == XemexPhaseMode::STOP, "invalid setpoints stop immediately");
}

void test_guard_stop_and_stale() {
  XemexChargeGuard guard;
  observe(guard, 100, 8000, 9);
  tick(guard, 9000, 0, 0);
  tick(guard, 40000, 0, 0);
  require(guard.stop_count() == 0, "intentional stop is not an abort");
  observe(guard, 41000, 90000, 9, 0);
  require(std::string(guard.status) == "Stopp nicht bestaetigt", "failed physical stop is visible");
  const XemexReading missing;
  require(std::isnan(guard.step(6000, missing, 140000)), "stale guard output selects 80 A failsafe");
  tick(guard, 141000, 0);
  tick(guard, 170000, 0);
  require(guard.stop_count() == 0, "missing data cannot confirm an abort");
}

}

int main() {
  test_calibrated_control();
  test_watchdog();
  test_power_trim();
  test_limit_precedence();
  test_grid_signals();
  test_guard_execution_gap();
  test_charge_guard();
  test_six_amp_charge_guard();
  test_single_phase_control();
  test_single_phase_trim();
  test_phase_selector();
  test_guard_stop_and_stale();
  std::cout << "Xemex control tests passed\n";
}