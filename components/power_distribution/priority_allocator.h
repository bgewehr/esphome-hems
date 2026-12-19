#pragma once

#include <array>
#include "solar_policy.h"

namespace esphome {
namespace power_distribution {

struct Consumer {
  float priority{1.0f};
  float minimum_w{0.0f};
  float maximum_w{0.0f};
  float quantum_w{1.0f};
  SolarSample measured;
  float confirmed_w{NAN};
  float issued_w{-1.0f};
  bool enabled{true};
  bool settled{false};
  bool fresh{false};
};

template<size_t Count> class PriorityAllocator {
 public:
  std::array<float, Count> step(float budget_w, const std::array<Consumer, Count> &consumers,
                               bool dynamic, float reserve_w, uint32_t now) {
    std::array<float, Count> shares{};
    std::array<size_t, Count> order{};
    std::array<bool, Count> can_run{};
    bool ready = true;
    ready_ = false;
    priority_conflict_ = false;
    for (size_t index = 0; index < Count; ++index) {
      for (size_t previous = 0; previous < index; ++previous) {
        if (consumers[index].priority != consumers[previous].priority) continue;
        priority_conflict_ = true;
        for (auto &allowance : allowances_) allowance.reset();
        return shares;
      }
    }
    bool measured_all = true;
    float total_w = 0.0f;
    if (!std::isfinite(budget_w) || budget_w < 0.0f || !std::isfinite(reserve_w) || reserve_w < 0.0f)
      return shares;
    for (size_t index = 0; index < Count; ++index) {
      order[index] = index;
      const auto &consumer = consumers[index];
      if (!std::isfinite(consumer.priority) || !std::isfinite(consumer.minimum_w) ||
          !std::isfinite(consumer.maximum_w) || !std::isfinite(consumer.quantum_w) ||
          consumer.minimum_w < 0.0f || consumer.maximum_w < 0.0f || consumer.quantum_w <= 0.0f)
        return shares;
      if (!consumer.enabled) {
        if (consumer.issued_w >= 0.0f) return shares;
        continue;
      }
      const bool fresh = consumer.fresh && consumer.measured.valid(now);
      measured_all = measured_all && fresh;
      if (fresh) total_w += consumer.measured.watts;
      ready = ready && fresh && consumer.settled && std::isfinite(consumer.confirmed_w) &&
          consumer.confirmed_w >= 0.0f && consumer.issued_w >= 0.0f &&
          consumer.confirmed_w <= consumer.issued_w;
    }
    for (size_t index = 1; index < Count; ++index)
      for (size_t previous = index; previous > 0 &&
           consumers[order[previous]].priority < consumers[order[previous - 1]].priority; --previous)
        std::swap(order[previous], order[previous - 1]);
    float remaining = budget_w;
    for (const size_t index : order) {
      const auto &consumer = consumers[index];
      if (!consumer.enabled) continue;
      const float minimum = std::ceil(consumer.minimum_w / consumer.quantum_w) * consumer.quantum_w;
      const float maximum = std::floor(consumer.maximum_w / consumer.quantum_w) * consumer.quantum_w;
      can_run[index] = minimum <= maximum && minimum <= remaining;
      if (can_run[index]) {
        shares[index] = minimum;
        remaining -= minimum;
      }
    }
    for (const size_t index : order) {
      if (!can_run[index]) continue;
      const auto &consumer = consumers[index];
      const float maximum = std::floor(consumer.maximum_w / consumer.quantum_w) * consumer.quantum_w;
      const float extra = std::floor(std::min(maximum - shares[index], remaining) /
                                     consumer.quantum_w) * consumer.quantum_w;
      shares[index] += extra;
      remaining -= extra;
    }
    if (!dynamic) {
      reset();
      defer_increases_(shares, consumers);
      return shares;
    }
    if (measured_all) {
      for (size_t index = 0; index < Count; ++index) {
        const auto &consumer = consumers[index];
        if (!consumer.enabled) continue;
        allowances_[index].observe(total_w, budget_w, consumer.measured.watts,
                                   consumer.issued_w, reserve_w);
        fault_ = fault_ || allowances_[index].fault();
      }
    }
    if (fault_) return {};
    ready_ = ready;
    for (const size_t receiver : order) {
      const auto &consumer = consumers[receiver];
      if (!consumer.enabled) continue;
      float committed = 0.0f;
      for (size_t donor = 0; donor < Count; ++donor) {
        if (donor == receiver || !consumers[donor].enabled) continue;
        const auto &other = consumers[donor];
        float charged = shares[donor];
        if (other.priority < consumer.priority && ready) {
          const bool confirmed = other.settled && std::isfinite(other.confirmed_w) &&
              other.confirmed_w <= shares[donor];
          charged -= reclaimable_power(shares[donor], other.measured, confirmed, reserve_w, now);
        }
        committed += charged;
      }
      const float available = std::max(0.0f, budget_w - committed);
      shares[receiver] = allowances_[receiver].step(shares[receiver], available,
          consumer.minimum_w, consumer.maximum_w, ready, now, consumer.quantum_w);
    }
    defer_increases_(shares, consumers);
    return shares;
  }

  bool fault() const { return fault_; }
  bool ready() const { return ready_; }
  bool priority_conflict() const { return priority_conflict_; }
  void reset() {
    fault_ = false;
    ready_ = false;
    priority_conflict_ = false;
    for (auto &allowance : allowances_) allowance.reset();
  }

 private:
  void defer_increases_(std::array<float, Count> &shares, const std::array<Consumer, Count> &consumers) {
    bool reductions_pending = false;
    for (size_t index = 0; index < Count; ++index) {
      const auto &consumer = consumers[index];
      if (consumer.enabled && consumer.issued_w >= 0.0f &&
          ((!consumer.settled && consumer.issued_w >= shares[index]) ||
           consumer.confirmed_w > shares[index]))
        reductions_pending = true;
    }
    if (!reductions_pending) return;
    for (size_t index = 0; index < Count; ++index)
      shares[index] = std::min(shares[index], std::max(0.0f, consumers[index].issued_w));
  }

  std::array<DynamicBudget, Count> allowances_{};
  bool fault_{false};
  bool ready_{false};
  bool priority_conflict_{false};
};

}
}