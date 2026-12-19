#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace esphome {
namespace modbus_server {

constexpr uint32_t XEMEX_METER_TTL_MS = 5000;
constexpr float XEMEX_FAILSAFE_CURRENT = 80.0f;
// 3-phasige Mindestleistung: 6 A x 693 W/A (3 x 231 V). Darunter 1-phasig.
constexpr float XEMEX_MIN_CHARGE_POWER = 6.0f * 693.0f;
// 1-phasige Grenzen: 6..16 A auf L1 (231 V). Unter 1386 W ist nur AUS moeglich.
constexpr float XEMEX_MIN_CHARGE_POWER_1P = 6.0f * 231.0f;
constexpr float XEMEX_MAX_CHARGE_POWER_1P = 16.0f * 231.0f;
// Addon, das einer Phase jeden Headroom nimmt (50 A Limit - 47.4 < 6 A Minimum).
constexpr float XEMEX_PINNED_ADDON = 47.4f;
// Proportionalverstaerkung der CSMB-Daempfung. Historie: 0,5 schwang bei der
// alten 60-s-Auswertung der Wallbox; 0,2 war dafuer stabil. Seit
// smart.external.limit.update.interval = 15 s (2026-12-05) ist 0,35 zulaessig.
constexpr float XEMEX_CONTROL_GAIN = 0.35f;
// Mindesthaltezeit vor einer Rueckschaltung 1 -> 3 Phasen (Schuetzschonung).
constexpr uint32_t XEMEX_PHASE_HOLD_MS = 120000;

enum class XemexPhaseMode : uint8_t { STOP, SINGLE, TRIPLE };

inline bool xemex_fresh(uint32_t now, uint32_t updated) {
  return updated != 0 && now - updated <= XEMEX_METER_TTL_MS;
}

inline XemexPhaseMode xemex_phase_mode(float watts) {
  if (!std::isfinite(watts) || watts < XEMEX_MIN_CHARGE_POWER_1P)
    return XemexPhaseMode::STOP;
  return watts < XEMEX_MIN_CHARGE_POWER ? XemexPhaseMode::SINGLE : XemexPhaseMode::TRIPLE;
}

inline std::array<float, 3> xemex_addons(float watts, float feedforward = 2.40f) {
  switch (xemex_phase_mode(watts)) {
    case XemexPhaseMode::SINGLE:
      // L1 bekommt das Budget fuer die Zielleistung, L2/L3 werden gesperrt,
      // damit der Wallbox-Scheduler auf 1-phasiges Laden wechselt.
      return {50.0f - watts / 231.0f - 2.6f - feedforward, XEMEX_PINNED_ADDON, XEMEX_PINNED_ADDON};
    case XemexPhaseMode::TRIPLE: {
      if (watts >= 11400.0f)
        return {1.0f, 1.0f, 1.0f};
      const float addon = 50.0f - watts / 693.0f - 2.6f - feedforward;
      return {addon, addon, addon};
    }
    default:
      return {XEMEX_PINNED_ADDON, XEMEX_PINNED_ADDON, XEMEX_PINNED_ADDON};
  }
}

inline float xemex_limit(float user, float requested, bool budget_active, float budget, bool grid_input_active,
                         bool simulation_active = false) {
  if (!std::isfinite(user) || !std::isfinite(requested) || user < 0 || user > 11500 ||
      requested < 0 || requested > 11500)
    return NAN;
  const bool limited = budget_active || grid_input_active || simulation_active;
  if (limited && (!std::isfinite(budget) || budget < 0))
    return 0.0f;
  return limited ? std::min({user, requested, budget}) : std::min(user, requested);
}

struct XemexReading {
  std::array<float, 3> current{};
  std::array<uint32_t, 3> updated{};
  float power{0.0f};
  uint32_t power_updated{0};

  bool fresh(uint32_t now) const {
    if (!xemex_fresh(now, power_updated) || !std::isfinite(power) || std::abs(power) > 30000.0f)
      return false;
    for (size_t phase = 0; phase < current.size(); ++phase) {
      if (!xemex_fresh(now, updated[phase]) || !std::isfinite(current[phase]) ||
          current[phase] < 0.0f || current[phase] > 32.0f)
        return false;
    }
    return true;
  }
};

inline std::array<float, 3> xemex_report(float watts, const XemexReading &reading, uint32_t now,
                                       float feedforward = 2.40f) {
  std::array<float, 3> report{};
  if (!reading.fresh(now) || !std::isfinite(watts) || watts < 0.0f || watts > 11500.0f ||
      !std::isfinite(feedforward) || feedforward < -2.0f || feedforward > 4.0f) {
    report.fill(XEMEX_FAILSAFE_CURRENT);
    return report;
  }
  const XemexPhaseMode mode = xemex_phase_mode(watts);
  const auto addons = xemex_addons(watts, feedforward);
  const bool damped = mode != XemexPhaseMode::STOP && watts < 11400.0f && std::abs(reading.power) >= 500.0f;
  for (size_t phase = 0; phase < report.size(); ++phase) {
    const float direct = reading.current[phase] + addons[phase];
    // Gesperrte Phasen (1-phasiger Betrieb) werden hart gemeldet, nicht gedaempft.
    const bool pinned = mode == XemexPhaseMode::SINGLE && phase > 0;
    report[phase] = damped && !pinned ? 47.4f + (direct - 47.4f) * XEMEX_CONTROL_GAIN : direct;
  }
  return report;
}

// Haelt eine Rueckschaltung von 1 auf 3 Phasen fuer XEMEX_PHASE_HOLD_MS zurueck
// (Schuetzschonung, Fahrzeugvertraeglichkeit). Abwaerts (3 -> 1) und Stopps
// wirken sofort, damit Budget- und Netzvorgaben nie ueberschritten werden.
class XemexPhaseSelector {
 public:
  float step(float watts, uint32_t now) {
    const XemexPhaseMode wanted = xemex_phase_mode(watts);
    held_ = false;
    if (wanted != mode_) {
      if (wanted == XemexPhaseMode::TRIPLE && mode_ == XemexPhaseMode::SINGLE &&
          now - changed_at_ < XEMEX_PHASE_HOLD_MS) {
        held_ = true;
        return XEMEX_MAX_CHARGE_POWER_1P;
      }
      mode_ = wanted;
      changed_at_ = now;
    }
    return watts;
  }

  XemexPhaseMode mode() const { return mode_; }
  bool held() const { return held_; }

 private:
  XemexPhaseMode mode_{XemexPhaseMode::STOP};
  bool held_{false};
  uint32_t changed_at_{0};
};

class XemexPowerTrim {
 public:
  float step(float watts, const XemexReading &reading, uint32_t now) {
    if (!reading.fresh(now) || !std::isfinite(watts) || watts < 0.0f || watts > 11500.0f) {
      *this = XemexPowerTrim{};
      return feedforward_;
    }
    if (!active_ || watts != target_ || now - last_step_ > XEMEX_METER_TTL_MS) {
      *this = XemexPowerTrim{};
      active_ = true;
      target_ = watts;
      adjusted_at_ = now;
    }
    last_step_ = now;
    if (watts < XEMEX_MIN_CHARGE_POWER_1P || watts >= 11400.0f || reading.power < 500.0f) {
      adjusted_at_ = now;
      sum_ = 0.0f;
      count_ = 0;
      return feedforward_;
    }
    const uint32_t interval = adjusted_ ? 30000 : 60000;
    if (now - adjusted_at_ < interval - 15000)
      return feedforward_;
    if (reading.power_updated != sampled_at_) {
      sampled_at_ = reading.power_updated;
      sum_ += reading.power;
      ++count_;
    }
    if (now - adjusted_at_ < interval || count_ < 5)
      return feedforward_;
    const float average = sum_ / count_;
    if (average > watts || average < watts - 200.0f) {
      const float watts_per_amp = xemex_phase_mode(watts) == XemexPhaseMode::SINGLE ? 231.0f : 693.0f;
      const float correction = std::clamp((watts - 100.0f - average) / watts_per_amp * 0.5f, -0.5f, 0.25f);
      feedforward_ = std::clamp(feedforward_ + correction, -2.0f, 4.0f);
    }
    adjusted_ = true;
    adjusted_at_ = now;
    sum_ = 0.0f;
    count_ = 0;
    return feedforward_;
  }

 private:
  float feedforward_{2.40f};
  float target_{0.0f};
  float sum_{0.0f};
  uint32_t last_step_{0};
  uint32_t adjusted_at_{0};
  uint32_t sampled_at_{0};
  uint32_t count_{0};
  bool active_{false};
  bool adjusted_{false};
};

class XemexChargeGuard {
 public:
  bool latched{false};
  const char *status{"Messwerte fehlen"};

  float step(float requested, const XemexReading &reading, uint32_t now) {
    if (has_step_ && now - last_step_ > XEMEX_METER_TTL_MS) {
      reset_observation_();
      stopping_ = false;
    }
    has_step_ = true;
    last_step_ = now;
    size_t retained = 0;
    for (size_t index = 0; index < stop_count_; ++index) {
      if (now - stops_[index] < 300000)
        stops_[retained++] = stops_[index];
    }
    stop_count_ = retained;
    if (!reading.fresh(now) || !std::isfinite(requested) || requested < 0 || requested > 11500) {
      reset_observation_();
      status = "Messwerte oder Sollwert ungueltig";
      return NAN;
    }
    const float peak = *std::max_element(reading.current.begin(), reading.current.end());
    if (latched) {
      status = "Gesperrt: wiederholte Ladeabbrueche";
      return 0;
    }
    if (requested < XEMEX_MIN_CHARGE_POWER_1P) {
      reset_observation_();
      if (peak < 1.0f) {
        stopping_ = false;
        status = "Stillstand bestaetigt";
      } else {
        if (!stopping_) {
          stopping_ = true;
          stopping_at_ = now;
        }
        status = now - stopping_at_ >= 90000 ? "Stopp nicht bestaetigt" : "Stopp angefordert";
      }
      return 0;
    }
    stopping_ = false;
    if (retrying_ && now - retry_at_ < 30000) {
      status = "Wiederanlaufwartezeit";
      return 0;
    }
    retrying_ = false;
    if (!starting_) {
      starting_ = true;
      start_at_ = now;
    }
    if (peak >= 5.0f) {
      if (!high_) {
        high_ = true;
        high_at_ = now;
      }
      if (now - high_at_ >= 8000)
        seen_charging_ = true;
    } else {
      high_ = false;
    }
    if (peak >= 1.0f || !seen_charging_) {
      low_ = false;
    } else {
      if (!low_) {
        low_ = true;
        low_at_ = now;
      }
      if (now - low_at_ >= 20000) {
        stops_[stop_count_++] = now;
        latched = stop_count_ == stops_.size();
        reset_observation_();
        retrying_ = true;
        retry_at_ = now;
        status = latched ? "Gesperrt: wiederholte Ladeabbrueche" : "Wiederanlaufwartezeit";
        return 0;
      }
    }
    status = seen_charging_ ? (peak < 1 ? "Strompause beobachtet" : "Laedt")
                           : (now - start_at_ >= 180000 ? "Start ohne Stromfluss" : "Start angefordert");
    return requested;
  }

  bool reset(float user_limit, const XemexReading &reading, uint32_t now) {
    if (user_limit != 0.0f || !reading.fresh(now) ||
        *std::max_element(reading.current.begin(), reading.current.end()) >= 1.0f)
      return false;
    *this = XemexChargeGuard{};
    return true;
  }

  size_t stop_count() const { return stop_count_; }

 private:
  void reset_observation_() {
    seen_charging_ = false;
    high_ = false;
    low_ = false;
    starting_ = false;
  }

  std::array<uint32_t, 5> stops_{};
  size_t stop_count_{0};
  bool seen_charging_{false}, high_{false}, low_{false}, starting_{false};
  bool stopping_{false}, retrying_{false};
  bool has_step_{false};
  uint32_t last_step_{0};
  uint32_t high_at_{0}, low_at_{0}, start_at_{0}, stopping_at_{0}, retry_at_{0};
};

}
}