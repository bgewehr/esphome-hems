#pragma once

#include "src/ship/websocket/native/tls/mbedtls/tls_rng_mbedtls.h"

inline bool ensure_eebus_tls_rng() {
  if (TlsMbedtlsRngGet() != nullptr) return true;
  auto *rng = TlsRngMbedtlsCreate(nullptr);
  if (rng == nullptr) return false;
  if (TlsMbedtlsRngInit(rng) == 0) return true;
  TlsRngMbedtlsDelete(rng);
  return false;
}