#pragma once

#ifndef ESPHOME_HEMS_SOLAR_POLICY_H
#define ESPHOME_HEMS_SOLAR_POLICY_H

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace esphome {
namespace power_distribution {

struct GridLimit {
  bool active{false};
  float watts{NAN};
};

inline GridLimit grid_limit(bool eebus_active, float eebus_w, bool di1_active, bool simulation_active,
                            float local_limit_w = 4200.0f) {
  if (eebus_active) {
    if (!std::isfinite(eebus_w) || eebus_w < 0.0f || eebus_w > 100000.0f)
      return {true, NAN};
    return {true, eebus_w};
  }
  const bool local_active = di1_active || simulation_active;
  if (!local_active) return {};
  if (!std::isfinite(local_limit_w) || local_limit_w < 0.0f || local_limit_w > 100000.0f)
    return {true, NAN};
  return {true, local_limit_w};
}

struct SolarSample {
  float watts{NAN};
  uint32_t updated_ms{0};

  bool valid(uint32_t now, float maximum = 100000.0f) const {
    return updated_ms != 0 && now - updated_ms <= 10000 &&
           std::isfinite(watts) && watts >= 0.0f && watts <= maximum;
  }
};

inline SolarSample metered_sample(SolarSample reported, SolarSample meter, uint32_t now,
                                 float maximum_w, uint32_t maximum_age_ms) {
  if (!meter.valid(now, maximum_w) || now - meter.updated_ms > maximum_age_ms) return {};
  if (reported.valid(now)) meter.watts = std::max(meter.watts, reported.watts);
  return meter;
}

struct SolarOptions {
  bool battery_first{false};
  bool solar_only{false};
  bool low_solar_grid{false};
};

class DynamicBudget {
 public:
  void observe(float total_w, float budget_w, float load_w, float issued_w, float reserve_w) {
    if (!std::isfinite(total_w) || total_w < 0.0f || !std::isfinite(budget_w) || budget_w < 0.0f ||
        !std::isfinite(load_w) || load_w < 0.0f || !std::isfinite(reserve_w) || reserve_w < 0.0f ||
        total_w > budget_w || (issued_w >= 0.0f && load_w > issued_w + LOAD_TOLERANCE_W))
      fault_ = true;
  }

  bool fault() const { return fault_; }

  float step(float static_w, float available_w, float minimum_w, float maximum_w,
             bool ready, uint32_t now, float quantum_w = 1.0f) {
    if (fault_) return 0.0f;
    if (!std::isfinite(static_w) || !std::isfinite(available_w) ||
        !std::isfinite(minimum_w) || !std::isfinite(maximum_w) ||
        static_w < 0.0f || minimum_w < 0.0f || maximum_w < minimum_w ||
        !std::isfinite(quantum_w) || quantum_w <= 0.0f) {
      reset();
      return 0.0f;
    }
    const float baseline = std::min(static_w, maximum_w);
    minimum_w = std::ceil(minimum_w / quantum_w) * quantum_w;
    const float target = std::min(std::max(baseline, available_w), maximum_w);
    if (!ready || (stepped_ && now - last_step_ms_ > 2000)) {
      reset();
      output_w_ = baseline;
      return baseline;
    }
    const uint32_t elapsed = stepped_ ? now - last_step_ms_ : 0;
    stepped_ = true;
    last_step_ms_ = now;
    if (target <= baseline || target < minimum_w) {
      qualifying_ = false;
      output_w_ = baseline;
      return baseline;
    }
    if (!qualifying_) {
      qualifying_ = true;
      since_ms_ = now;
      output_w_ = baseline;
    }
    if (now - since_ms_ < 10000) return output_w_ = baseline;
    output_w_ = std::max(baseline, std::min(output_w_, target));
    if (output_w_ < minimum_w) output_w_ = minimum_w;
    else output_w_ = std::min(target, output_w_ + 200.0f * elapsed / 1000.0f);
    return std::floor(output_w_ / quantum_w) * quantum_w;
  }

  void reset() {
    fault_ = false;
    stepped_ = false;
    qualifying_ = false;
    output_w_ = 0.0f;
  }

 private:
  static constexpr float LOAD_TOLERANCE_W = 100.0f;
  bool fault_{false};
  bool stepped_{false};
  bool qualifying_{false};
  uint32_t since_ms_{0};
  uint32_t last_step_ms_{0};
  float output_w_{0.0f};
};

inline float reclaimable_power(float cap_w, const SolarSample &measured, bool confirmed,
                               float reserve_w, uint32_t now) {
  if (!confirmed || !measured.valid(now) || !std::isfinite(cap_w) || cap_w <= 0.0f ||
      !std::isfinite(reserve_w) || reserve_w < 0.0f || measured.watts > cap_w)
    return 0.0f;
  return std::max(0.0f, cap_w - measured.watts - reserve_w);
}

struct SolarForecast {
  float remaining_kwh{NAN};
  uint32_t valid_until_epoch{0};

  bool low(uint32_t now_epoch) const {
    return now_epoch != 0 && valid_until_epoch > now_epoch &&
           valid_until_epoch - now_epoch <= 7200 &&
           std::isfinite(remaining_kwh) && remaining_kwh >= 0.0f && remaining_kwh < 0.5f;
  }
};

struct SolarInputs {
  SolarSample pv_generation;
  SolarSample pv_ac;
  SolarSample non_ev_load_ac;
  SolarSample battery_charge_ac;
  SolarSample charge_capacity_ac;
  SolarForecast forecast;
  uint32_t now_epoch{0};
};

enum class SolarReason { UNRESTRICTED, INVALID_DATA, WAITING_PV, PV_SUPPORT, LOW_SOLAR };

inline const char *solar_reason_text(SolarReason reason) {
  switch (reason) {
    case SolarReason::UNRESTRICTED: return "Unrestricted";
    case SolarReason::INVALID_DATA: return "Invalid data";
    case SolarReason::WAITING_PV: return "PV pause";
    case SolarReason::PV_SUPPORT: return "PV support";
    case SolarReason::LOW_SOLAR: return "Low solar grid permission";
  }
  return "Invalid data";
}

struct SolarDecision {
  bool valid{false};
  bool ev_permitted{false};
  float battery_target_ac_w{0.0f};
  float ev_support_ac_w{0.0f};
  float budget_charge_reservation_ac_w{NAN};
  SolarReason reason{SolarReason::INVALID_DATA};
};

inline bool solar_blocked_load_active(const SolarSample &load, bool battery_allowed, uint32_t now) {
  return !battery_allowed && load.valid(now) && load.watts > 30.0f;
}

inline float solar_outwrte(float target_dc_w, float reference_w) {
  if (!std::isfinite(target_dc_w) || target_dc_w < 0.0f ||
      !std::isfinite(reference_w) || reference_w <= 0.0f || reference_w > 100000.0f)
    return NAN;
  return -100.0f * std::min(target_dc_w / reference_w, 1.0f);
}

inline float storage_ev_limit(float requested, bool battery_allowed, bool writer_fault,
                              uint32_t verified_ms, uint32_t now) {
  if (!battery_allowed && (writer_fault || verified_ms == 0 || now - verified_ms > 10000))
    return 0.0f;
  return requested;
}

class StorageWriterRetry {
 public:
  void failed(uint32_t now) {
    failed_ms_ = now;
    delay_ms_ = delay_ms_ == 0 ? 30000 : std::min(delay_ms_ * 2, uint32_t{300000});
  }

  bool ready(uint32_t now) const {
    return delay_ms_ != 0 && now - failed_ms_ >= delay_ms_;
  }

  void verified() { delay_ms_ = 0; }

 private:
  uint32_t failed_ms_{0};
  uint32_t delay_ms_{0};
};

inline bool storage_target_valid(float requested_pct, bool priority_enabled,
                                 uint32_t updated_ms, uint32_t now, float latest_pct) {
  return requested_pct >= 0.0f ||
         (priority_enabled && updated_ms != 0 && now - updated_ms <= 10000 &&
          std::isfinite(latest_pct) && latest_pct <= 0.0f);
}

inline bool solar_options_match(uint8_t current, uint8_t evaluated, bool low_grid_permission) {
  return ((current ^ evaluated) & 3) == 0 &&
         (!low_grid_permission || (current & evaluated & 4) != 0);
}

inline float solar_ev_limit(float requested, bool solar_only, bool permitted,
                            uint32_t updated_ms, uint32_t now) {
  if (solar_only && (!permitted || updated_ms == 0 || now - updated_ms > 10000))
    return 0.0f;
  return requested;
}

inline float solar_charge_limit(float requested, bool solar_only, bool limited, float minimum_w,
                                bool low_solar_permission = false) {
  if (!solar_only || !limited || low_solar_permission) return requested;
  if (!std::isfinite(minimum_w) || minimum_w <= 0.0f) return 0.0f;
  return std::min(requested, minimum_w);
}

struct EvPolicy {
  SolarOptions options;
  bool solar_limit{false};
  bool permitted{false};
  bool low_grid_permission{false};
  uint8_t evaluated_options{0};
  uint32_t updated_ms{0};
  bool battery_allowed{true};
  bool storage_fault{false};
  uint32_t storage_verified_ms{0};

  float limit(float requested, float minimum_w, uint32_t now, float quantum_w) const {
    if (!std::isfinite(requested) || requested < 0.0f || !std::isfinite(minimum_w) ||
        minimum_w <= 0.0f || !std::isfinite(quantum_w) || quantum_w <= 0.0f)
      return 0.0f;
    const uint8_t current_options = (options.battery_first ? 1 : 0) |
        (options.solar_only ? 2 : 0) | (options.low_solar_grid ? 4 : 0);
    const bool matched = solar_options_match(current_options, evaluated_options, low_grid_permission);
    const float permitted_request = solar_ev_limit(requested, options.solar_only,
        permitted && matched, updated_ms, now);
    const float solar_request = solar_charge_limit(permitted_request, options.solar_only, solar_limit,
        std::ceil(minimum_w / quantum_w) * quantum_w, low_grid_permission && matched);
    return storage_ev_limit(solar_request, battery_allowed, storage_fault, storage_verified_ms, now);
  }
};

inline float solar_grid_budget(float limit, float pv_ac, float house_ac,
                               float battery_discharge_ac, float charge_reservation_ac) {
  if (!std::isfinite(limit) || limit < 0.0f || !std::isfinite(pv_ac) || pv_ac < 0.0f ||
      !std::isfinite(house_ac) || house_ac < 0.0f ||
      !std::isfinite(battery_discharge_ac) || battery_discharge_ac < 0.0f ||
      !std::isfinite(charge_reservation_ac) || charge_reservation_ac < 0.0f)
    return 0.0f;
  const float generation = pv_ac + battery_discharge_ac;
  const float grid_charge = std::max(0.0f, charge_reservation_ac - generation);
  const float surplus = std::max(0.0f, generation - charge_reservation_ac - house_ac);
  return std::max(0.0f, limit - grid_charge + 0.8f * surplus);
}

class SolarPolicy {
 public:
  SolarDecision step(const SolarInputs &inputs, const SolarOptions &options, uint32_t now) {
    if ((stepped_ && now - last_step_ > 10000) || !same_options_(options))
      reset_();
    stepped_ = true;
    last_step_ = now;
    options_ = options;

    SolarDecision result;
    result.ev_permitted = !options.solar_only;
    result.reason = options.solar_only ? SolarReason::INVALID_DATA : SolarReason::UNRESTRICTED;
    if (!inputs.pv_generation.valid(now, 25000.0f) || !inputs.pv_ac.valid(now, 25000.0f) ||
        !inputs.non_ev_load_ac.valid(now) ||
        !inputs.battery_charge_ac.valid(now, 25000.0f)) {
      reset_();
      return result;
    }

    result.valid = true;
    const float available = std::max(0.0f, inputs.pv_ac.watts - inputs.non_ev_load_ac.watts);
    if (options.battery_first) {
      result.battery_target_ac_w = inputs.charge_capacity_ac.valid(now, 25000.0f)
                                       ? std::min(available, inputs.charge_capacity_ac.watts)
                                       : available;
    }
    result.budget_charge_reservation_ac_w = std::max(inputs.battery_charge_ac.watts,
                                                    result.battery_target_ac_w);
    const float priority_reservation = options.battery_first
                                          ? result.budget_charge_reservation_ac_w : 0.0f;
    result.ev_support_ac_w = std::max(0.0f, available - priority_reservation);

    if (!options.solar_only) {
      reset_();
      return result;
    }

    constexpr float support_threshold_w = 500.0f;
    const bool pv_support = result.ev_support_ac_w > support_threshold_w;
    const bool low_support = result.ev_support_ac_w < support_threshold_w;
    if (!pv_allowed_) {
      if (pv_timer_.held(pv_support, now, 60000)) {
        pv_allowed_ = true;
        pv_timer_.reset();
      }
    } else if (pv_timer_.held(low_support, now, 120000)) {
      pv_allowed_ = false;
      pv_timer_.reset();
    }

    const bool low_solar = options.low_solar_grid && inputs.forecast.low(inputs.now_epoch);
    result.ev_permitted = pv_allowed_ || low_solar;
    result.reason = low_solar ? SolarReason::LOW_SOLAR
                  : pv_allowed_ ? SolarReason::PV_SUPPORT : SolarReason::WAITING_PV;
    return result;
  }

 private:
  struct HoldTimer {
    bool active{false};
    uint32_t since{0};

    bool held(bool condition, uint32_t now, uint32_t duration) {
      if (!condition) {
        reset();
        return false;
      }
      if (!active) {
        active = true;
        since = now;
      }
      return now - since >= duration;
    }

    void reset() { active = false; }
  };

  bool same_options_(const SolarOptions &options) const {
    return options.battery_first == options_.battery_first &&
           options.solar_only == options_.solar_only;
  }

  void reset_() {
    pv_allowed_ = false;
    pv_timer_.reset();
  }

  SolarOptions options_;
  HoldTimer pv_timer_;
  bool pv_allowed_{false};
  bool stepped_{false};
  uint32_t last_step_{0};
};

}
}

#endif