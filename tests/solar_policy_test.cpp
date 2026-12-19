#include "components/power_distribution/solar_policy.h"
#include "components/power_distribution/priority_allocator.h"
#include "components/power_distribution/consumer_device.h"
#include "components/modbus_server/xemex_control.h"
#include "components/modbustcp/sunspec.h"

#include <cstdlib>
#include <iostream>

namespace {
using namespace esphome::power_distribution;

void require(bool condition, const char *message) {
  if (condition) return;
  std::cerr << "FAILED: " << message << '\n';
  std::exit(EXIT_FAILURE);
}

void grid_limits() {
        for (const bool eebus : {false, true}) {
                for (const bool di1 : {false, true}) {
                        for (const bool simulation : {false, true}) {
                                for (const float watts : {0.0f, 3000.0f, 4200.0f, 8000.0f}) {
                                        const auto result = grid_limit(eebus, watts, di1, simulation);
                                        require(result.active == (eebus || di1 || simulation), "any remaining signal keeps the grid limit active");
                                        if (!result.active) {
                                                require(std::isnan(result.watts), "no signal means no grid ceiling");
                                                continue;
                                        }
                                        const float expected = eebus ? watts : 4200.0f;
                                        require(result.watts == expected, "active EEBus ceiling overrides all local signals");
                                }
                        }
                }
        }
        for (const float invalid : {NAN, INFINITY, -1.0f, 100001.0f}) {
                require(std::isnan(grid_limit(true, invalid, true, true).watts), "invalid active EEBus ceiling stays fail closed");
                require(grid_limit(false, invalid, true, false).watts == 4200, "inactive EEBus value cannot affect DI1");
                require(std::isnan(grid_limit(false, 0, true, false, invalid).watts), "invalid active local budget fails closed");
                require(grid_limit(true, 8000, true, true, invalid).watts == 8000, "active EEBus ignores invalid local budget");
        }
        for (const bool di1 : {false, true}) {
                for (const bool simulation : {false, true}) {
                        for (const float local : {0.0f, 4200.0f, 7560.0f, 10500.0f}) {
                                for (const float remote : {0.0f, 3000.0f, 12000.0f}) {
                                        require(grid_limit(true, remote, di1, simulation, local).watts == remote,
                                                "every active EEBus limit takes priority, higher or lower");
                                }
                                const auto fallback = grid_limit(false, NAN, di1, simulation, local);
                                require(fallback.active == (di1 || simulation), "local fallback needs an active local signal");
                                require(di1 || simulation ? fallback.watts == local : std::isnan(fallback.watts),
                                        "DI1 and simulation use the configured shared budget after EEBus clears");
                        }
                }
        }
}

SolarInputs readings(uint32_t now, float pv = 6000, float loads = 1000,
                     float charge = 0, float capacity = NAN) {
        return {{pv, now}, {pv, now}, {loads, now}, {charge, now}, {capacity, now}, {}, 0};
}

SolarDecision advance(SolarPolicy &policy, SolarOptions options, uint32_t start,
                      uint32_t duration, float pv, float loads = 1000,
                      float charge = 0, float capacity = NAN) {
  SolarDecision result;
  for (uint32_t elapsed = 0; elapsed <= duration; elapsed += 1000)
    result = policy.step(readings(start + elapsed, pv, loads, charge, capacity),
                         options, start + elapsed);
  return result;
}

void device_contract() {
        ConsumerDevices<4> devices;
        std::array<ConsumerDevice, 4> ports;
        std::array<float, 4> applied{{-1, -1, -1, -1}};
        std::array<bool, 4> cleared{};
        const std::array<const char *, 4> names{{"load-a", "load-b", "load-c", "load-d"}};
        for (size_t index = 0; index < ports.size(); ++index) {
                ports[index] = {names[index], [index](uint32_t now) {
                        return Consumer{float(index + 1), 0, 2000, 1, {float(index * 100), now},
                                                                                        0, 0, true, true, true};
                }, [&, index](float watts) { applied[index] = watts; },
                         [&, index]() { cleared[index] = true; }};
                require(devices.add(&ports[index]), "every device registers the same contract");
        }
        require(devices.complete(), "all required device ports are registered");
        require(devices.add(&ports[0]), "registering the same port again is idempotent");
        const auto snapshot = devices.snapshot(1234);
        PriorityAllocator<4> allocator;
        std::array<Consumer, 4> inputs;
        for (size_t index = 0; index < snapshot.size(); ++index) {
                inputs[index] = snapshot[index].input;
                require(inputs[index].measured.updated_ms == 1234 && inputs[index].priority == index + 1,
                                                "the common read path preserves device measurements and priorities");
        }
        const auto shares = allocator.step(3500, inputs, false, 1000, 1234);
        for (size_t index = 0; index < snapshot.size(); ++index) snapshot[index].apply(shares[index]);
        require(applied[0] == 2000 && applied[1] == 1500 && applied[2] == 0 && applied[3] == 0,
                                        "the common control path dispatches generic priority shares");
        devices.clear();
        for (const bool value : cleared) require(value, "clearing a limit uses every device's common clear path");

        ConsumerDevices<4> incomplete;
        require(incomplete.add(&ports[0]) && !incomplete.complete(), "missing ports are not silently ignored");
        const auto missing = incomplete.snapshot(1234);
        for (size_t index = 0; index < inputs.size(); ++index) inputs[index] = missing[index].input;
        const auto blocked = allocator.step(3500, inputs, false, 1000, 1234);
        for (const float watts : blocked) require(watts == 0, "an incomplete device contract fails closed");
        ConsumerDevice extra{"load-extra", ports[0].read, ports[0].apply, ports[0].clear};
        require(!devices.add(&extra) && !devices.complete(), "registration overflow invalidates the registry");
        ConsumerDevices<4> duplicate;
        require(duplicate.add(&ports[0]), "first unique device identity is accepted");
        extra.name = ports[0].name;
        require(!duplicate.add(&extra), "distinct devices cannot share the same identity");
}

void unique_priorities() {
  PriorityAllocator<4> allocator;
  std::array<Consumer, 4> consumers{{
      {1, 4200, 4200, 1, {400, 1000}, 4200, 4200, true, true, true},
      {2, 4200, 11500, 100, {6, 1000}, 0, 0, true, true, true},
      {3, 0, 4200, 1, {}, NAN, -1, false, false, false},
      {4, 0, 4200, 1, {}, NAN, -1, false, false, false},
  }};
  std::array<float, 4> shares{};
  for (uint32_t now = 1000; now <= 22000; now += 1000) {
    for (auto &consumer : consumers) consumer.measured.updated_ms = now;
    shares = allocator.step(7560, consumers, true, 1000, now);
    for (size_t index = 0; index < consumers.size(); ++index) {
      if (!consumers[index].enabled) continue;
      consumers[index].issued_w = shares[index];
      consumers[index].confirmed_w = shares[index];
    }
  }
  require(shares[1] == 6100 && !allocator.priority_conflict(),
          "unique priorities permit ordinary dynamic allocation");
  consumers[1].priority = consumers[0].priority;
  for (const bool dynamic : {true, false}) {
    shares = allocator.step(7560, consumers, dynamic, 1000, 23000);
    require(shares == std::array<float, 4>{} && allocator.priority_conflict() && !allocator.ready(),
            "duplicate priorities block all shares in both control modes");
  }
  consumers[1].priority = 2;
  for (auto &consumer : consumers) consumer.measured.updated_ms = 24000;
  shares = allocator.step(7560, consumers, true, 1000, 24000);
  require(!allocator.priority_conflict() && shares[1] == 0,
          "correcting a priority conflict restarts borrowing qualification");
  consumers[3].priority = consumers[2].priority;
  require(allocator.step(7560, consumers, false, 1000, 25000) == std::array<float, 4>{} &&
              allocator.priority_conflict(),
          "disconnected devices also require distinct priorities");
  consumers[3].priority = 4;
  consumers[0].measured.watts = 8000;
  allocator.step(7560, consumers, true, 1000, 25000);
  require(allocator.fault(), "overload remains a separate sticky fault");
  consumers[1].priority = 1;
  allocator.step(7560, consumers, true, 1000, 26000);
  require(allocator.fault() && allocator.priority_conflict(),
          "a priority conflict cannot clear an existing overload lock");
}

void dynamic_reserve_changes() {
        PriorityAllocator<4> allocator;
        std::array<Consumer, 4> consumers{{
                        {1, 4200, 4200, 1, {24, 1000}, 4200, 4200, true, true, true},
                        {2, 4200, 6700, 100, {6, 1000}, 0, 0, true, true, true},
                        {3, 0, 4200, 1, {}, NAN, -1, false, false, false},
                        {4, 0, 4200, 1, {}, NAN, -1, false, false, false},
        }};
        auto recalculate = [&](float reserve, uint32_t now) {
                for (auto &consumer : consumers) consumer.measured.updated_ms = now;
                const auto shares = allocator.step(7560, consumers, true, reserve, now);
                for (size_t index = 0; index < consumers.size(); ++index) {
                        if (!consumers[index].enabled) continue;
                        consumers[index].issued_w = shares[index];
                        consumers[index].confirmed_w = shares[index];
                }
                return shares;
        };
        std::array<float, 4> shares{};
        for (uint32_t now = 1000; now <= 26000; now += 1000)
                shares = recalculate(0, now);
        require(shares[1] == 6700, "dynamic borrowing reaches the configured consumer ceiling");
        shares = recalculate(0, 27000);
        require(shares[1] == 6700, "zero reserve preserves an already capped allocation");
        shares = recalculate(500, 28000);
        require(shares[1] == 6700, "reserve changes below spare headroom do not change a capped allocation");
        shares = recalculate(1000, 29000);
        require(shares[0] == 4200 && shares[1] == 6500,
                                        "increasing reserve recalculates and immediately reduces borrowed power");
        shares = recalculate(4000, 30000);
        require(shares[0] == 4200 && shares[1] == 0,
                                        "reserve that leaves less than the receiver minimum revokes its allocation");
}

void metered_allocation() {
  const auto combined = metered_sample({900, 1000}, {400, 1000}, 1000, 30000, 5000);
  require(combined.watts == 900 && combined.updated_ms == 1000,
          "fresh reported power conservatively supplements the circuit meter");
  require(metered_sample({100, 1000}, {400, 1000}, 1000, 30000, 5000).watts == 400,
          "reported power cannot undercut the circuit meter");
  require(!metered_sample({900, 7000}, {400, 1000}, 7000, 30000, 5000).valid(7000),
          "fresh reports cannot hide a stale required circuit meter");
  for (const float invalid : {NAN, INFINITY, -1.0f, 30001.0f})
    require(!metered_sample({900, 1000}, {invalid, 1000}, 1000, 30000, 5000).valid(1000),
            "invalid circuit readings remain fail closed");

  PriorityAllocator<4> allocator;
  std::array<Consumer, 4> consumers{{
      {1, 4200, 4200, 1, {}, 4200, 4200, true, true, true},
      {2, 4200, 11500, 100, {}, 0, 0, true, true, true},
          {3, 0, 4200, 1, {}, NAN, -1, false, false, false},
          {4, 0, 4200, 1, {}, NAN, -1, false, false, false},
  }};
  std::array<float, 4> shares{};
  for (uint32_t now = 1000; now <= 22000; now += 1000) {
    const uint32_t meter_updated = 1000 + ((now - 1000) / 2000) * 2000;
    consumers[0].measured = metered_sample({378, 1000}, {400, meter_updated}, now, 30000, 5000);
    consumers[0].fresh = consumers[0].measured.valid(now);
    consumers[1].measured = {6, now};
    shares = allocator.step(7560, consumers, true, 1000, now);
    for (size_t index = 0; index < consumers.size(); ++index) {
                        if (!consumers[index].enabled) continue;
      consumers[index].issued_w = shares[index];
      consumers[index].confirmed_w = shares[index];
    }
  }
  require(allocator.ready() && shares[1] == 6100,
          "two-second circuit sampling qualifies borrowing despite absent new MPC reports");
  consumers[0].measured = metered_sample({378, 28000}, {400, 21000}, 28000, 30000, 5000);
  consumers[0].fresh = consumers[0].measured.valid(28000);
  consumers[1].measured = {6, 28000};
  shares = allocator.step(7560, consumers, true, 1000, 28000);
  require(!allocator.ready() && shares[1] == 0,
          "loss of the required circuit meter still revokes borrowed power");
}

void allocation() {
        PriorityAllocator<4> allocator;
        std::array<Consumer, 4> consumers{{
                        {1, 4200, 4200, 1, {600, 1000}, 4200, 4200, true, true, true},
                        {2, 4200, 11000, 100, {0, 1000}, 0, 0, true, true, true},
                        {3, 0, 1000, 1, {0, 1000}, NAN, -1, false, false, false},
                        {4, 0, 1000, 1, {0, 1000}, NAN, -1, false, false, false},
        }};
        auto shares = allocator.step(7560, consumers, false, 1000, 1000);
        require(shares[0] == 4200 && shares[1] == 0, "generic static allocator preserves atomic priority floors");
        for (uint32_t now = 1000; now <= 22000; now += 1000) {
                for (auto &consumer : consumers) consumer.measured.updated_ms = now;
                shares = allocator.step(7560, consumers, true, 1000, now);
                for (size_t index = 0; index < consumers.size(); ++index) {
                        if (!consumers[index].enabled) continue;
                        consumers[index].confirmed_w = shares[index];
                        consumers[index].issued_w = shares[index];
                }
        }
        require(shares[0] == 4200 && shares[1] == 5900, "generic lower priority can borrow unused higher priority consumption");
        std::swap(consumers[0], consumers[1]);
        allocator.reset();
        for (uint32_t now = 23000; now <= 45000; now += 1000) {
                for (auto &consumer : consumers) consumer.measured.updated_ms = now;
                shares = allocator.step(7560, consumers, true, 1000, now);
                for (size_t index = 0; index < consumers.size(); ++index) {
                        if (!consumers[index].enabled) continue;
                        consumers[index].confirmed_w = shares[index];
                        consumers[index].issued_w = shares[index];
                }
        }
        require(shares[0] == 5900 && shares[1] == 4200, "consumer registration order and device identity do not determine priority");
        consumers[1].fresh = false;
        shares = allocator.step(7560, consumers, true, 1000, 46000);
        require(shares[0] == 0, "generic stale donor cancels borrowed power");
        allocator.reset();
        for (size_t index = 0; index < consumers.size(); ++index) {
                consumers[index] = Consumer{static_cast<float>(index + 1), index < 3 ? 1000.0f : 600.0f,
                                index < 3 ? 1000.0f : 8000.0f, 50, {index < 3 ? 100.0f : 0.0f, 1000},
                                index < 3 ? 1000.0f : 0.0f, index < 3 ? 1000.0f : 0.0f, true, true, true};
        }
        for (uint32_t now = 1000; now <= 25000; now += 1000) {
                for (auto &consumer : consumers) consumer.measured.updated_ms = now;
                shares = allocator.step(3500, consumers, true, 100, now);
                for (size_t index = 0; index < consumers.size(); ++index) {
                        consumers[index].confirmed_w = shares[index];
                        consumers[index].issued_w = shares[index];
                }
        }
        require(shares[3] == 2900 && shares[0] == 1000 && shares[1] == 1000 && shares[2] == 1000,
                                        "a fourth generic consumer borrows headroom from all three higher priorities");
        consumers[0].enabled = false;
        shares = allocator.step(3500, consumers, true, 100, 26000);
        require(shares == std::array<float, 4>{}, "a previously controlled consumer cannot disappear from budget accounting");
        PriorityAllocator<2> transition;
        std::array<Consumer, 2> pair{{
                        {1, 0, 6000, 1, {1000, 1000}, 1000, 1000, true, true, true},
                        {2, 0, 6000, 1, {5000, 1000}, 5000, 5000, true, true, true},
        }};
        auto transitional = transition.step(6000, pair, false, 1000, 1000);
        require(transitional[0] == 1000 && transitional[1] == 0,
                                        "generic redistribution sends reductions before permitting another increase");
        pair[1].issued_w = 0;
        pair[1].settled = false;
        transitional = transition.step(6000, pair, false, 1000, 2000);
        require(transitional[0] == 1000, "issuing a reduction does not confirm its application");
        pair[1].confirmed_w = 0;
        pair[1].settled = true;
        transitional = transition.step(6000, pair, false, 1000, 3000);
        require(transitional[0] == 6000, "confirmed reduction releases budget to higher priority");
  require(reclaimable_power(4200, {600, 1000}, true, 1000, 1000) == 2600,
          "unused confirmed power is reclaimable only after reserve");
  require(reclaimable_power(4200, {600, 1000}, false, 1000, 1000) == 0,
          "a requested or rejected cap cannot release power");
  require(reclaimable_power(4200, {600, 1000}, true, 1000, 11001) == 0,
          "stale consumption releases no power");
  require(reclaimable_power(4200, {4300, 1000}, true, 1000, 1000) == 0,
          "a consumer exceeding its cap releases no power");
  DynamicBudget dynamic;
        for (const float reserve : {0.0f, 500.0f, 5000.0f}) {
                dynamic.reset();
                dynamic.observe(30, 7560, 6, 0, reserve);
                require(!dynamic.fault(), "standby consumption does not trip a zero allocation at any borrowing reserve");
                dynamic.observe(100, 7560, 100, 0, reserve);
                require(!dynamic.fault(), "the fixed per-consumer measurement tolerance includes its boundary");
                dynamic.observe(101, 7560, 101, 0, reserve);
                require(dynamic.fault(), "borrowing reserve cannot mask a consumer exceeding the fixed tolerance");
                dynamic.reset();
                dynamic.observe(7561, 7560, 6, 0, reserve);
                require(dynamic.fault(), "per-consumer tolerance never relaxes the common-budget overload check");
        }
        dynamic.reset();
  for (uint32_t now = 1000; now < 11000; now += 1000)
    require(dynamic.step(0, 5960, 4200, 11000, true, now) == 0,
            "borrowed power needs ten seconds of continuous headroom");
  require(dynamic.step(0, 5960, 4200, 11000, true, 11000) == 4200,
          "charging starts at its minimum after qualification");
  require(dynamic.step(0, 5960, 4200, 11000, true, 12000) == 4400,
          "borrowed power can exceed 4200 and increases slowly");
  require(dynamic.step(0, 4300, 4200, 11000, true, 13000) == 4300,
          "falling headroom is applied without delayed down-ramp");
  require(dynamic.step(0, 4100, 4200, 11000, true, 14000) == 0,
          "insufficient headroom stops charging instead of raising allocation");
  require(dynamic.step(0, 5960, 4200, 11000, false, 15000) == 0,
          "loss of confirmation immediately cancels borrowing");
  dynamic.reset();
  for (uint32_t now = 1000; now <= 12000; now += 1000)
    require(dynamic.step(4200, 7000, 4200, 4200, true, now) == 4200,
            "operator ceiling is never raised by dynamic allocation");
  require(dynamic.step(0, 7000, 4200, 11000, true, 15001) == 0,
          "a missed control deadline cancels borrowing");
  require(dynamic.step(0, NAN, 4200, 11000, true, 16000) == 0,
          "invalid headroom fails closed");
  dynamic.reset();
  const float common = 7560;
  const float donor_cap = 4200;
  const float donor_power = 600;
  const float reserve = 1000;
  const float available = common - donor_cap +
      reclaimable_power(donor_cap, {donor_power, 1000}, true, reserve, 1000);
  for (uint32_t now = 1000; now <= 21000; now += 1000) {
    const float allocated = dynamic.step(0, available, 4200, 11000, true, now);
    require(allocated + donor_power + reserve <= common,
            "borrowed EV allocation plus measured donor and reserve stays within common budget");
  }
        require(dynamic.step(0, available, 4200, 11000, true, 22000) == 5960,
          "unused priority-one power is available beyond 4200 W");
  require(dynamic.step(0, common - donor_cap, 4200, 11000, false, 23000) == 0,
          "a stale donor falls back to cap reservation, not its old consumption");
  dynamic.observe(7600, common, 7000, 5960, reserve);
  require(dynamic.fault() && dynamic.step(4200, 7000, 4200, 11000, true, 24000) == 0,
          "observed common-budget overload stops EV even with a static entitlement");
  dynamic.observe(600, common, 0, 0, reserve);
  require(dynamic.fault(), "overload cannot automatically re-enable borrowed power");
  dynamic.reset();
  require(!dynamic.fault(), "explicit reset releases the overload latch");
  dynamic.observe(7000, common, 6101, 5000, reserve);
  require(dynamic.fault(), "EV failing to follow its issued cap trips protection");
  dynamic.reset();
  constexpr uint32_t wrap_start = UINT32_MAX - 4999;
  for (uint32_t elapsed = 0; elapsed < 10000; elapsed += 1000)
    require(dynamic.step(0, 5960, 4200, 11000, true, wrap_start + elapsed) == 0,
            "qualification remains continuous across millis wrap");
  require(dynamic.step(0, 5960, 4200, 11000, true, wrap_start + 10000) == 4200,
          "qualification completes across millis wrap");
        dynamic.reset();
        for (uint32_t now = 1000; now <= 11000; now += 1000)
                require(dynamic.step(0, 4170, 4158, 11000, true, now, 100) == 0,
                                                "100-W quantization cannot round the charging minimum above available headroom");
  using esphome::modbustcp::sunspec_scale_factor;
  using esphome::modbustcp::sunspec_scaled_value;
  int scale = esphome::modbustcp::SUNSPEC_SCALE_UNKNOWN;
  require(std::isnan(sunspec_scaled_value(197, scale, false, 0, 100)),
          "no SOC publication before a valid scale factor");
  scale = sunspec_scale_factor(-1);
  require(std::abs(sunspec_scaled_value(197, scale, false, 0, 100) - 19.7f) < 0.001f,
          "SOC uses the confirmed cached scale factor");
  require(sunspec_scaled_value(1000, scale, false, 0, 100) == 100.0f &&
              sunspec_scaled_value(0, scale, false, 0, 100) == 0.0f,
          "SOC accepts both physical boundaries");
  require(std::isnan(sunspec_scaled_value(1001, scale, false, 0, 100)) &&
              std::isnan(sunspec_scaled_value(197, 0, false, 0, 100)),
          "SOC never publishes values above 100 percent");
  for (float invalid : {NAN, INFINITY, -32768.0f, 11.0f, -11.0f, -0.5f}) {
    scale = sunspec_scale_factor(invalid);
    require(std::isnan(sunspec_scaled_value(197, scale, false)),
            "invalid scale factor invalidates the cache");
  }
  scale = sunspec_scale_factor(-1);
  require(sunspec_scaled_value(-1234, scale, true) == -123.4f,
          "signed power resumes after a valid scale factor");
  require(std::isnan(sunspec_scaled_value(-32768, scale, true)) &&
              std::isnan(sunspec_scaled_value(65535, scale, false)) &&
              std::isnan(sunspec_scaled_value(NAN, scale, false)),
          "SunSpec unavailable raw values are rejected");
  require(std::abs(sunspec_scaled_value(12345, -5, true) - 0.12345f) < 0.00001f,
          "EV current accepts its observed minus-five scale");
        require(SolarForecast{0.49f, 8200}.low(1000), "low remaining forecast qualifies immediately");
        require(!SolarForecast{0.5f, 8200}.low(1000), "half a kWh is not below the forecast threshold");
        require(!SolarForecast{7.056f, 8200}.low(1000), "dark morning with useful forecast is not low solar");
        require(!SolarForecast{0, 1000}.low(1000), "expired or midnight-invalidated forecast cannot permit charging");
        require(!SolarForecast{0, 8201}.low(1000), "forecast validity cannot exceed two hours");
        require(!SolarForecast{0, 8200}.low(0), "forecast permission requires a valid clock");
        require(!SolarForecast{NAN, 8200}.low(1000) && !SolarForecast{-1, 8200}.low(1000),
                                        "missing and negative forecasts cannot permit charging");
  StorageWriterRetry retry;
  require(!retry.ready(100000), "no retry without a storage fault");
  uint32_t failed_at = 1000;
  for (uint32_t delay : {30000u, 60000u, 120000u, 240000u, 300000u, 300000u}) {
    retry.failed(failed_at);
    require(!retry.ready(failed_at + delay - 1), "storage retry respects backoff");
    require(retry.ready(failed_at + delay), "storage retry eventually resumes without reboot");
    require(storage_ev_limit(11500, false, true, failed_at + delay, failed_at + delay) == 0,
            "retry eligibility does not release the EV fault gate");
    failed_at += delay + 10000;
  }
  retry.verified();
  require(!retry.ready(failed_at), "verified recovery ends retry mode");
  retry.failed(failed_at);
  require(!retry.ready(failed_at + 29999) && retry.ready(failed_at + 30000),
          "successful readback resets backoff for a future independent fault");
  retry.verified();
  retry.failed(UINT32_MAX - 9999);
  require(!retry.ready(19999) && retry.ready(20000), "retry delay survives millis wraparound");
        require(!solar_blocked_load_active({0, 1000}, false, 1000), "idle forbidden EV needs no forced battery charge");
        require(!solar_blocked_load_active({6, 1000}, false, 1000), "wallbox standby needs no forced battery charge");
        require(!solar_blocked_load_active({30, 1000}, false, 1000), "30 W boundary does not enforce charging");
        require(solar_blocked_load_active({31, 1000}, false, 1000), "active forbidden consumer needs enforcement");
        require(!solar_blocked_load_active({6000, 1000}, true, 1000), "battery-permitted consumer needs no enforcement");
        require(!solar_blocked_load_active({6000, 1000}, false, 11001), "stale load cannot request forced charging");
        require(!solar_blocked_load_active({6000, 0}, false, 1000), "missing load cannot request forced charging");
        require(!solar_blocked_load_active({NAN, 1000}, false, 1000), "invalid load cannot request forced charging");
        require(!solar_blocked_load_active({-100, 1000}, false, 1000), "negative load cannot request forced charging");
        constexpr float minimum = esphome::modbus_server::XEMEX_MIN_CHARGE_POWER;
        require(solar_charge_limit(11000, true, true, minimum) == minimum, "solar limit selects stable wallbox minimum");
        require(solar_charge_limit(11500, true, true, minimum, true) == 11500, "qualified low-solar grid mode bypasses solar cap");
        require(solar_charge_limit(4200, true, true, minimum, true) == 4200, "grid mode preserves paragraph 14a limit");
        require(solar_charge_limit(0, true, true, minimum, true) == 0, "grid mode preserves stop and stale permission gate");
        require(std::isnan(solar_charge_limit(NAN, true, true, minimum, true)), "grid mode preserves invalid request");
        require(solar_charge_limit(11000, true, false, minimum) == 11000, "disabled solar limit preserves requested power");
        require(solar_charge_limit(11000, false, true, minimum) == 11000, "solar limit requires solar-only mode");
        require(solar_charge_limit(6000, false, false, minimum) == 6000, "both options off preserve user request");
        require(solar_charge_limit(4200, true, true, minimum) == minimum, "solar cap can lower the grid ceiling to 6 A");
        require(solar_charge_limit(4000, true, true, minimum) == 4000, "solar limit never raises grid or user limit");
        require(solar_charge_limit(0, true, true, minimum) == 0, "solar limit preserves manual and PV stop");
        require(std::isnan(solar_charge_limit(NAN, true, true, minimum)), "invalid request remains invalid");
        require(solar_charge_limit(11000, true, true, NAN) == 0, "unknown minimum fails closed");
        require(storage_target_valid(-7, true, 1000, 2000, -6), "PV decrease does not cancel in-flight charge verification");
        require(storage_target_valid(-7, true, 1000, 2000, -8), "PV increase preserves in-flight verification");
        require(!storage_target_valid(-7, false, 1000, 2000, -6), "priority disabled cancels charge transaction");
        require(!storage_target_valid(-7, true, 1000, 11001, -6), "stale policy cancels charge transaction");
        require(!storage_target_valid(-7, true, 1000, 2000, NAN), "invalid policy cancels charge transaction");
        require(storage_ev_limit(6000, false, true, 1000, 1000) == 0, "storage fault blocks forbidden battery EV supply");
        require(storage_ev_limit(6000, false, false, 0, 1000) == 0, "startup requires verified storage protection");
        require(storage_ev_limit(6000, false, false, 1000, 11001) == 0, "expired verification blocks EV");
        require(storage_ev_limit(6000, false, false, 1000, 10000) == 6000, "verified storage preserves user request");
        require(storage_ev_limit(6000, true, true, 0, 1000) == 6000, "explicit battery permission remains valid");
        require(storage_ev_limit(0, false, false, 1000, 1000) == 0, "storage recovery cannot override user stop");
        require(solar_ev_limit(11000, true, false, 1000, 1000) == 0, "PV pause gates EV request");
        require(solar_ev_limit(0, true, true, 1000, 1000) == 0, "PV cannot override user stop");
        require(solar_ev_limit(4200, true, true, 1000, 1000) == 4200, "PV preserves grid limit");
        require(solar_ev_limit(11000, true, true, 1000, 11001) == 0, "stale permission stops EV");
        require(solar_ev_limit(11000, false, false, 0, 1000) == 11000, "disabled policy preserves request");
        require(solar_grid_budget(4200, 6000, 1000, 0, 4000) == 5000, "charge reserved once before solar credit");
        require(solar_grid_budget(4200, 0, 1000, 0, 1000) == 3200, "grid charging consumes grid budget");
        require(solar_grid_budget(4200, 0, 1000, 0, 5000) == 0, "grid budget cannot go negative");
        require(solar_grid_budget(4200, 6000, 1000, 0, NAN) == 0, "unknown reservation fails closed");
  for (unsigned mask = 0; mask < 8; ++mask) {
    SolarPolicy policy;
    SolarOptions options{bool(mask & 1), bool(mask & 2), bool(mask & 4)};
    const auto result = advance(policy, options, 1000, 60000, 6000, 1000, 0);
    require(result.valid, "all option combinations have valid allocation");
    require(result.battery_target_ac_w == (options.battery_first ? 5000 : 0),
            "battery reservation depends only on battery priority");
    require(result.ev_permitted == (!options.solar_only || !options.battery_first),
            "PV-only and priority compose without blocking unrestricted EV");
  }
  SolarPolicy policy;
  auto result = policy.step(readings(1000, 6000, 1000, 2000, 2000), {true, true, false}, 1000);
  require(result.ev_support_ac_w == 3000, "verified capacity releases unusable reservation");
  result = policy.step(readings(2000, 6000, 1000, 0, 0), {true, true, false}, 2000);
  require(result.ev_support_ac_w == 5000, "verified full battery releases PV");
  result = policy.step(readings(3000, 6000, 1000, 4000, 2000), {true, true, false}, 3000);
  require(result.ev_support_ac_w == 1000, "actual charging above request remains accounted");
  result = policy.step(readings(4000, 6000, 1000, 5000), {false, true, false}, 4000);
  require(result.ev_support_ac_w == 5000, "natural charging does not deadlock EV start");
  require(result.budget_charge_reservation_ac_w == 5000, "actual charging still reduces budget");
  result = policy.step(readings(5000, 0, 1000), {true, false, false}, 5000);
  require(result.battery_target_ac_w == 0 && result.ev_permitted,
          "night ends forced charge without stopping unrestricted EV");
  require(solar_outwrte(2500, 10000) == -25, "negative OutWRte scales by reference");
  require(solar_outwrte(12000, 10000) == -100, "reference caps requested percentage");
  require(std::isnan(solar_outwrte(100, 0)) && std::isnan(solar_outwrte(NAN, 10000)),
          "invalid reference or target cannot create a command");
}

void ev_policy_composition() {
  using namespace esphome::power_distribution;
  constexpr float minimum = esphome::modbus_server::XEMEX_MIN_CHARGE_POWER;
  EvPolicy policy;
  require(policy.limit(11500, minimum, 1000, 100) == 11500, "unrestricted EV has no hidden ceiling");
  policy.options.solar_only = true;
  policy.evaluated_options = 2;
  policy.updated_ms = 1000;
  require(policy.limit(11500, minimum, 1000, 100) == 0, "PV pause reaches the device ceiling");
  policy.permitted = true;
  policy.solar_limit = true;
  require(policy.limit(11500, minimum, 1000, 100) == 4200, "solar ceiling fits allocator quantum");
  require(policy.limit(4000, minimum, 1000, 100) == 4000, "solar mode never raises a lower request");
  require(policy.limit(0, minimum, 1000, 100) == 0, "policy preserves a temporary manual stop");
  policy.options.low_solar_grid = true;
  require(policy.limit(11500, minimum, 1000, 100) == 4200,
          "unused forecast option does not revoke a qualified PV permission");
  policy.low_grid_permission = true;
  require(policy.limit(11500, minimum, 1000, 100) == 0,
          "new grid option cannot reuse an unevaluated forecast permission");
  policy.evaluated_options = 6;
  require(policy.limit(11500, minimum, 1000, 100) == 11500, "qualified low-solar permission lifts only solar cap");
  require(policy.limit(6000, minimum, 1000, 100) == 6000, "forecast permission cannot bypass allocation");
  policy.battery_allowed = false;
  require(policy.limit(11500, minimum, 1000, 100) == 0, "unverified storage blocks device and actuator");
  policy.storage_verified_ms = 1000;
  require(policy.limit(6000, minimum, 1000, 100) == 6000, "verified storage preserves allocation");
  policy.storage_fault = true;
  require(policy.limit(6000, minimum, 1000, 100) == 0, "storage fault revokes the device ceiling");
  policy.storage_fault = false;
  require(policy.limit(6000, minimum, 11001, 100) == 0, "expired permissions revoke the ceiling");
  policy.options.solar_only = false;
  require(policy.limit(6000, minimum, 11001, 100) == 0, "storage expiry protects unrestricted charging too");
  policy.battery_allowed = true;
  require(policy.limit(6000, minimum, 11001, 100) == 6000, "explicit battery permission bypasses storage gate only");
  require(policy.limit(NAN, minimum, 1000, 100) == 0, "invalid request fails closed");
  require(policy.limit(6000, minimum, 1000, 0) == 0, "invalid quantum fails closed");
  policy.options = {true, true, false};
  policy.evaluated_options = 2;
  require(policy.limit(6000, minimum, 1000, 100) == 0, "changed battery priority requires policy reevaluation");
}

void timing() {
  SolarPolicy policy;
        const SolarOptions options{false, true, false};
  require(!advance(policy, options, 1000, 59000, 1600).ev_permitted, "start requires 60 seconds");
  require(policy.step(readings(61000, 1600), options, 61000).ev_permitted,
          "500 W support is not the EV minimum charging power");
  require(advance(policy, options, 62000, 119000, 1499).ev_permitted,
          "support below 500 W retains charging for less than 120 seconds");
  require(!policy.step(readings(182000, 1499), options, 182000).ev_permitted,
          "support below 500 W pauses after 120 seconds");
  SolarPolicy forecast_policy;
  auto forecast_inputs = readings(1000, 0);
  forecast_inputs.forecast = {7.056f, 8200};
  forecast_inputs.now_epoch = 1000;
  require(!forecast_policy.step(forecast_inputs, {true, true, true}, 1000).ev_permitted,
          "dark morning with useful remaining forecast does not release grid charging");
  forecast_inputs = readings(2000, 0);
  forecast_inputs.forecast = {0.49f, 8200};
  forecast_inputs.now_epoch = 1001;
  auto result = forecast_policy.step(forecast_inputs, {true, true, true}, 2000);
  require(result.ev_permitted && result.reason == SolarReason::LOW_SOLAR,
          "low remaining forecast permits grid charging immediately with battery priority");
  require(solar_charge_limit(11500, true, true, esphome::modbus_server::XEMEX_MIN_CHARGE_POWER,
                            result.reason == SolarReason::LOW_SOLAR) == 11500,
          "forecast grid permission bypasses only the solar cap");
  forecast_inputs.now_epoch = 8200;
  require(!forecast_policy.step(forecast_inputs, {true, true, true}, 3000).ev_permitted,
          "forecast expiry revokes grid permission without waiting");
  forecast_inputs.now_epoch = 1002;
  forecast_inputs.forecast.remaining_kwh = 2.0f;
  require(!forecast_policy.step(forecast_inputs, {true, true, true}, 4000).ev_permitted,
          "improved forecast revokes the low-solar exception");
  SolarPolicy boundary;
  require(!advance(boundary, options, 1000, 601000, 1500).ev_permitted,
          "exactly 500 W qualifies neither PV start nor low solar");
  require(advance(boundary, options, 603000, 60000, 1501).ev_permitted,
          "501 W qualifies PV support");
  require(advance(boundary, options, 664000, 601000, 1500).reason == SolarReason::PV_SUPPORT,
          "exactly 500 W preserves existing PV permission");
  SolarPolicy no_grid;
  require(!advance(no_grid, {false, true, false}, 1000, 700000, 1499).ev_permitted,
          "low support cannot enable a disabled grid exception");

        SolarPolicy converted;
        for (uint32_t now = 1000; now <= 602000; now += 1000) {
                auto inputs = readings(now, 0);
                inputs.pv_generation.watts = 6000;
                require(!converted.step(inputs, {false, true, true}, now).ev_permitted,
                        "low residual AC support alone never qualifies forecast grid charging");
        }
}

void faults_and_precedence() {
  for (uint8_t evaluated = 0; evaluated < 8; ++evaluated) {
    require(solar_options_match(evaluated ^ 4, evaluated, false),
            "CSMB preserves PV permission while only grid fallback changes");
    require(!solar_options_match(evaluated ^ 1, evaluated, false),
            "battery priority changes require a new policy decision");
    require(!solar_options_match(evaluated ^ 2, evaluated, false),
            "solar-only changes require a new policy decision");
    require(!solar_options_match(evaluated ^ 4, evaluated, true),
            "changed grid switch cannot reuse an old grid-only permission");
    require(solar_options_match(evaluated, evaluated, true) == bool(evaluated & 4),
            "grid-only permission requires an enabled grid switch");
  }
  SolarPolicy switching;
  require(advance(switching, {false, true, false}, 1000, 60000, 6000).ev_permitted,
          "solar charging is established before toggling the grid exception");
  auto switched = switching.step(readings(62000), {false, true, true}, 62000);
  require(switched.ev_permitted && switched.reason == SolarReason::PV_SUPPORT,
          "enabling grid fallback must not interrupt established solar charging");
  switched = switching.step(readings(63000), {false, true, false}, 63000);
  require(switched.ev_permitted && switched.reason == SolarReason::PV_SUPPORT,
          "disabling grid fallback must not interrupt established solar charging");
  SolarPolicy waiting;
  auto forecast = readings(1000, 0);
  forecast.forecast = {0.1f, 8200};
  forecast.now_epoch = 1000;
  require(!waiting.step(forecast, {false, true, false}, 1000).ev_permitted,
          "disabled grid exception cannot qualify itself");
  require(waiting.step(forecast, {false, true, true}, 2000).ev_permitted,
          "enabling grid fallback immediately uses a valid low forecast");
  require(!waiting.step(forecast, {false, true, false}, 3000).ev_permitted,
          "disabling grid fallback immediately revokes grid-only charging");
  SolarPolicy policy;
  const SolarOptions options{false, true, false};
  require(advance(policy, options, 1000, 60000, 6000).ev_permitted, "initial PV permission");
  require(!policy.step(readings(72000), options, 72000).ev_permitted,
          "execution gaps cannot retain permission");
  auto bad = readings(73000);
  bad.pv_ac.updated_ms = 1;
  require(!policy.step(bad, options, 73000).ev_permitted, "stale readings revoke permission");
  bad = readings(73500);
  bad.pv_generation.watts = NAN;
  require(!policy.step(bad, {false, true, true}, 73500).valid,
          "missing generation cannot qualify the low-solar exception");
  bad = readings(74000);
  bad.non_ev_load_ac.watts = NAN;
  require(!policy.step(bad, options, 74000).valid, "invalid loads revoke allocation");
  require(policy.step(bad, {}, 75000).ev_permitted, "disabled feature adds no stop on bad data");
  require(!policy.step(readings(76000), options, 76000).ev_permitted,
          "enabling PV-only requires fresh qualification");
  SolarPolicy rollover;
  require(advance(rollover, options, UINT32_MAX - 30500, 60000, 6000).ev_permitted,
          "timers work across millis rollover");
  auto old_capacity = readings(100000, 6000, 1000, 0, 0);
  old_capacity.charge_capacity_ac.updated_ms = 1;
  require(policy.step(old_capacity, {true, true, false}, 100000).ev_support_ac_w == 0,
          "stale full indication cannot release priority reservation");

  using namespace esphome::modbus_server;
  require(xemex_limit(0, 11500, false, -1, false) == 0,
          "policy permission cannot override user stop");
  require(xemex_limit(11500, 11500, true, 4200, false) == 4200,
          "policy permission preserves the paragraph 14a budget ceiling");
  XemexChargeGuard guard;
  const XemexReading current{{9, 9, 9}, {1000, 1000, 1000}, 6000, 1000};
  require(guard.step(0, current, 1000) == 0 && guard.stop_count() == 0,
          "policy pause is an intentional stop");
  guard.latched = true;
  require(guard.step(11500, current, 1000) == 0, "permission does not reset protection latch");
}
}

int main() {
        grid_limits();
        device_contract();
  unique_priorities();
        metered_allocation();
        dynamic_reserve_changes();
  allocation();
        ev_policy_composition();
  timing();
  faults_and_precedence();
  std::cout << "solar policy tests passed\n";
}