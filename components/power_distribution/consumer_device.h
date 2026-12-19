#pragma once

#include <cstring>
#include <functional>
#include "priority_allocator.h"

namespace esphome {
namespace power_distribution {

struct ConsumerDevice {
  const char *name{nullptr};
  std::function<Consumer(uint32_t)> read;
  std::function<void(float)> apply;
  std::function<void()> clear;
  const char *feedback{"Rueckmeldung"};
};

struct ConsumerAdapter {
  const char *name;
  Consumer input;
  std::function<void(float)> apply;
  const char *feedback{"Rueckmeldung"};
};

template<size_t Count> class ConsumerDevices {
 public:
  bool add(ConsumerDevice *device) {
    if (!device || !device->name || !device->name[0] || !device->read ||
        !device->apply || !device->clear) {
      invalid_ = true;
      return false;
    }
    for (auto *registered : devices_) {
      if (registered == device) return true;
      if (registered && std::strcmp(registered->name, device->name) == 0) {
        invalid_ = true;
        return false;
      }
    }
    for (auto &registered : devices_) {
      if (registered) continue;
      registered = device;
      return true;
    }
    invalid_ = true;
    return false;
  }

  bool complete() const {
    if (invalid_) return false;
    for (auto *device : devices_) if (!device) return false;
    return true;
  }

  std::array<ConsumerAdapter, Count> snapshot(uint32_t now) const {
    std::array<ConsumerAdapter, Count> result{};
    for (size_t index = 0; index < Count; ++index) {
      auto *device = devices_[index];
      if (device) {
        result[index] = {device->name, device->read(now), device->apply, device->feedback};
      } else {
        Consumer missing;
        missing.enabled = false;
        result[index] = {"nicht registriert", missing, {}, "Rueckmeldung"};
      }
    }
    if (!complete() && Count > 0) result[0].input.priority = NAN;
    return result;
  }

  void clear() const {
    for (auto *device : devices_) if (device) device->clear();
  }

 private:
  std::array<ConsumerDevice *, Count> devices_{};
  bool invalid_{false};
};

}
}