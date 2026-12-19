#pragma once

#include <cmath>

namespace esphome {
namespace eebus_eg {

inline bool lpc_limit_matches(float requested_w, float observed_w, bool active, bool requested_active) {
  if (!std::isfinite(requested_w) || requested_w < 0.0f) return false;
  if (!requested_active) return !active;
  return active && std::isfinite(observed_w) && std::abs(observed_w - std::trunc(requested_w)) < 0.5f;
}

inline bool lpc_limit_matches(float requested_w, float observed_w, bool active) {
  return lpc_limit_matches(requested_w, observed_w, active, requested_w > 0.0f);
}

}
}