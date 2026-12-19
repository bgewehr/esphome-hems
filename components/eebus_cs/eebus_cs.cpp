/*
 * Copyright 2025 bgewehr
 * Licensed under the Apache License, Version 2.0
 */

#include "eebus_cs.h"

#include <cmath>
#include <cstring>

#include "esphome/core/log.h"

#include <nvs_flash.h>
#include <nvs.h>
#include <mbedtls/entropy.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/x509_crt.h>
#include <mbedtls/pk.h>

extern "C" {
#include "src/service/service/eebus_service.h"
#include "src/service/api/eebus_service_config.h"
#include "src/service/api/service_reader_interface.h"
#include "src/ship/tls_certificate/tls_certificate.h"
#include "src/spine/entity/entity_local.h"
#include "src/spine/events/events.h"
#include "src/spine/device/device_local.h"
#include "src/spine/model/entity_types.h"
#include "src/use_case/actor/cs/lpc/cs_lpc.h"
}

#include "port/esp32/eebus_tls.h"

static void lpc_spine_event_handler(const EventPayload* payload, void* ctx) {
  auto* self = static_cast<esphome::eebus_cs::EebusCsComponent*>(ctx);
  if (!payload) return;
  const char* ski = payload->ski ? payload->ski : "?";
  if (payload->event_type != kEventTypeUseCaseChange) return;
  const UseCaseFilterType* f = payload->use_case_filter;
  if (!f) return;
  // Copy to locals immediately — same stack-reuse hazard as in EG spine handler.
  const int actor      = (int)f->actor;
  const int uc_name_id = (int)f->use_case_name_id;
  if (payload->change_type != kElementChangeAdd) return;
  /* Only track use cases from the paired remote EG — reject when no EG is
   * paired yet (empty) or when the event comes from a different device */
  const std::string& paired = self->paired_remote_ski();
  if (paired.empty() || paired != ski) return;
  self->on_remote_use_case(actor, uc_name_id, nullptr, nullptr);
}

namespace esphome {
namespace eebus_cs {

static const char* NVS_NS       = "eebus";
static const char* NVS_KEY_CERT = "cert_der";
static const char* NVS_KEY_KEY  = "key_der";
static const char* NVS_KEY_TSKI = "trusted_ski";

/* CS role: heartbeat timeout for the local EMS entity.
 * The CLS-Steuerbox sends heartbeats to us; kHeartbeatTimeoutSeconds
 * configures how long our HeartbeatManager waits before considering
 * the connection stale. 60 s matches the openeebus reference examples. */
static const uint32_t kHeartbeatTimeoutSeconds = 60;

/* Pairing window: how long the explicit pairing mode stays open */
static const uint32_t kPairingWindowMs = 300000;  /* 5 minutes */

/* Electrical connection ID for the CS LPC use case.
 * Use 0 to match the openeebus reference (hpsrv.c kHpsrvElectricalConnectionId). */
static const uint32_t kElectricalConnectionId = 0;

/* =========================================================================
 * ServiceReader C vtable
 * ====================================================================== */

struct LpcServiceReader {
  ServiceReaderObject  obj;    /* must be first */
  EebusCsComponent*   self;
};

extern "C" {

static void LpcSR_Destruct(ServiceReaderObject*) {}

static void LpcSR_OnRemoteSkiConnected(
    ServiceReaderObject* o, EebusServiceObject* /*svc*/, const char* ski)
{
  reinterpret_cast<LpcServiceReader*>(o)->self->on_remote_ski_connected(ski);
}

static void LpcSR_OnRemoteSkiDisconnected(
    ServiceReaderObject* o, EebusServiceObject* /*svc*/, const char* ski)
{
  reinterpret_cast<LpcServiceReader*>(o)->self->on_remote_ski_disconnected(ski);
}

static void LpcSR_OnRemoteServicesUpdate(
    ServiceReaderObject*, EebusServiceObject*, const Vector*) {}

static void LpcSR_OnShipIdUpdate(
    ServiceReaderObject* o, const char* ski, const char* ship_id)
{
  reinterpret_cast<LpcServiceReader*>(o)->self->on_ship_id_update(ski, ship_id);
}

static void LpcSR_OnShipStateUpdate(
    ServiceReaderObject* o, const char* ski, SmeState state)
{
  reinterpret_cast<LpcServiceReader*>(o)->self->on_ship_state_update(ski, state);
}

static bool LpcSR_IsWaitingForTrustAllowed(
    const ServiceReaderObject* o, const char* ski)
{
  return reinterpret_cast<const LpcServiceReader*>(o)->self->is_waiting_for_trust_allowed(ski);
}

static void LpcSR_OnShipPairingAccepted(
    ServiceReaderObject*, const char*, const char*, const char*) {}

static void LpcSR_OnShipPairingEnabled(ServiceReaderObject*, bool) {}

static void LpcSR_OnPeerConnected(ServiceReaderObject*, const ShipPeerIdentity*) {}

static const ServiceReaderInterface kServiceReaderMethods = {
  .destruct                     = LpcSR_Destruct,
  .on_remote_ski_connected      = LpcSR_OnRemoteSkiConnected,
  .on_remote_ski_disconnected   = LpcSR_OnRemoteSkiDisconnected,
  .on_remote_services_update    = LpcSR_OnRemoteServicesUpdate,
  .on_ship_id_update            = LpcSR_OnShipIdUpdate,
  .on_ship_state_update         = LpcSR_OnShipStateUpdate,
  .is_waiting_for_trust_allowed = LpcSR_IsWaitingForTrustAllowed,
  .on_ship_pairing_accepted     = LpcSR_OnShipPairingAccepted,
  .on_ship_pairing_enabled      = LpcSR_OnShipPairingEnabled,
  .on_peer_connected            = LpcSR_OnPeerConnected,
};

}  // extern "C"

/* =========================================================================
 * setup()
 * ====================================================================== */

void EebusCsComponent::setup() {
  if (!ensure_eebus_tls_rng()) {
    ESP_LOGE(TAG, "Failed to initialize SHIP TLS RNG");
    mark_failed();
    return;
  }

  uint8_t* cert = nullptr; size_t cert_len = 0;
  uint8_t* key  = nullptr; size_t key_len  = 0;

  if (!load_cert_nvs_(&cert, &cert_len, &key, &key_len)) {
    ESP_LOGI(TAG, "Generating self-signed certificate...");
    if (!load_or_generate_cert_() ||
        !load_cert_nvs_(&cert, &cert_len, &key, &key_len)) {
      ESP_LOGE(TAG, "Certificate setup failed");
      mark_failed(); return;
    }
  }

  /* If no remote_ski in YAML, try NVS (from previous pairing) */
  if (remote_ski_.empty()) {
    remote_ski_ = load_trusted_ski_();
    if (!remote_ski_.empty())
      ESP_LOGI(TAG, "Loaded trusted SKI from NVS: %s", remote_ski_.c_str());
  }

  if (!start_eebus_service_(cert, cert_len, key, key_len)) {
    ESP_LOGE(TAG, "Failed to start openeebus service");
    free(cert); free(key);
    mark_failed(); return;
  }

  free(cert); free(key);
  if (!remote_ski_.empty()) {
    EEBUS_SERVICE_START(service_);
    service_started_ = true;
  }
  update_pairing_state_("Inaktiv");
  initial_use_cases_publish_at_ms_ = millis() + 30000;
  ESP_LOGI(TAG, "EEBus LPC CS ready — local SKI: %s", local_ski_.c_str());
}

/* =========================================================================
 * loop()
 * ====================================================================== */

void EebusCsComponent::loop() {
  if (!service_) return;

  uint32_t now = millis();

  if (initial_use_cases_publish_at_ms_ != 0 &&
      (int32_t)(now - initial_use_cases_publish_at_ms_) >= 0) {
    initial_use_cases_publish_at_ms_ = 0;
    publish_use_cases_();
  }

  lpc_state_.tick(now);
  apply_lpc_state_();

  /* Pairing window timeout */
  if (pairing_mode_active_ && (int32_t)(now - pairing_deadline_ms_) >= 0) {
    ESP_LOGW(TAG, "CS pairing window expired");
    pairing_mode_active_ = false;
    pairing_deadline_ms_ = 0;
    if (service_) EEBUS_SERVICE_SET_PAIRING_POSSIBLE(service_, false);
    if (!pending_remote_ski_.empty()) reject_pairing();
    update_pairing_state_("Pairing-Fenster abgelaufen");
  }
}

/* =========================================================================
 * dump_config()
 * ====================================================================== */

void EebusCsComponent::dump_config() {
  ESP_LOGCONFIG(TAG, "EEBus LPC Component (CS role, §14a EnWG):");
  ESP_LOGCONFIG(TAG, "  SHIP Port:     %d",   ship_port_);
  ESP_LOGCONFIG(TAG, "  Local SKI:     %s",   local_ski_.c_str());
  ESP_LOGCONFIG(TAG, "  Remote SKI:    %s",   remote_ski_.empty() ? "(keine)" : remote_ski_.c_str());
  ESP_LOGCONFIG(TAG, "  Paired:        %s",   is_paired() ? "yes" : "no");
  ESP_LOGCONFIG(TAG, "  Failsafe:      %.0f W", failsafe_limit_w_);
  ESP_LOGCONFIG(TAG, "  Device:        %s / %s / %s",
                device_brand_.c_str(), device_type_.c_str(), device_model_.c_str());
}

/* =========================================================================
 * SHIP ServiceReader callbacks
 * ====================================================================== */

void EebusCsComponent::on_remote_ski_connected(const char* ski) {
  ESP_LOGI(TAG, "CS remote SKI connected: %s", ski);
  pending_remote_ski_ = ski;

  if (!remote_ski_.empty() && remote_ski_ == ski) {
    /* Known stored SKI — register for persistent auto-connect */
    ESP_LOGI(TAG, "CS known SKI — auto-trusting");
    EEBUS_SERVICE_REGISTER_REMOTE_SKI(service_, ski, true);
    pending_remote_ski_.clear();
    update_pairing_state_((heartbeat_lost_ ? "Verbunden (Failsafe): " : "Verbunden: ") + std::string(ski));
  } else if (paired_remote_ski_ == ski) {
    /* SHIP DataExchange already completed via is_waiting_for_trust_allowed.
     * on_ship_state_update(kSmeStateApproved) set paired_remote_ski_ and
     * cleared pairing_mode_active_ before this callback fires — so we can no
     * longer rely on pairing_mode_active_ to detect a just-paired session.
     * Persist the SKI and register it for future auto-connect. */
    ESP_LOGI(TAG, "CS SHIP-approved SKI — persisting: %s", ski);
    remote_ski_ = ski;
    save_trusted_ski_(remote_ski_);
    EEBUS_SERVICE_REGISTER_REMOTE_SKI(service_, ski, true);
    pending_remote_ski_.clear();
    update_pairing_state_((heartbeat_lost_ ? "Verbunden (Failsafe): " : "Verbunden: ") + std::string(ski));
  } else if (pairing_mode_active_ && (int32_t)(millis() - pairing_deadline_ms_) < 0) {
    /* Unknown SKI, explicit pairing window still open — let the user approve */
    ESP_LOGW(TAG, "CS unknown SKI wants to pair: %s", ski);
    update_pairing_state_("Pairing-Anfrage: " + std::string(ski));
    for (auto* t : pairing_request_triggers_) t->trigger(std::string(ski));
  } else {
    ESP_LOGW(TAG, "CS untrusted SKI %s — pairing not active, rejecting", ski);
    EEBUS_SERVICE_CANCEL_PAIRING_WITH_SKI(service_, ski);
    pending_remote_ski_.clear();
    update_pairing_state_("Abgelehnt: " + std::string(ski));
  }
}

void EebusCsComponent::on_remote_ski_disconnected(const char* ski) {
  ESP_LOGI(TAG, "CS remote SKI disconnected: %s", ski);
  connected_ = false;
  if (paired_remote_ski_ == ski)  paired_remote_ski_.clear();
  if (pending_remote_ski_ == ski) pending_remote_ski_.clear();
  remote_uc_seen_ = {};
  publish_use_cases_();
  /* pairing_mode_active_ stays — allow reconnect within the window */

  lpc_state_.tick(millis());
  apply_lpc_state_();
  update_pairing_state_(heartbeat_lost_ ? "Failsafe - Steuerbox getrennt" : "Steuerbox getrennt");
}

void EebusCsComponent::on_ship_state_update(const char* ski, SmeState state) {
  ESP_LOGD(TAG, "CS SHIP state ski=%s state=%d", ski, (int)state);
  if (state == kSmeStateApproved || state == kDataExchange) {
    if (!ski || strcmp(ski, "unknown") == 0 || strlen(ski) < 40) {
      ESP_LOGE(TAG, "DataExchange mit ungültiger SKI '%s' — Pairing ignoriert. "
               "Prüfe CONFIG_MBEDTLS_SSL_KEEP_PEER_CERTIFICATE=y in sdkconfig.",
               ski ? ski : "null");
      return;
    }
    if (paired_remote_ski_ != ski) {
      paired_remote_ski_ = ski;
      pairing_mode_active_ = false;
      pairing_deadline_ms_ = 0;
      if (service_) EEBUS_SERVICE_SET_PAIRING_POSSIBLE(service_, false);
      update_pairing_state_("Gepairt & verbunden: " + std::string(ski));
    }
    pending_remote_ski_.clear();  // always clear on DataExchange, even on reconnect
    connected_ = true;
    publish_use_cases_();
    lpc_state_.begin(millis());
    apply_lpc_state_();
  } else if (state == kSmeHelloStateAbort || state == kSmeHelloStateRejected ||
             state == kSmeStateError) {
    if (pending_remote_ski_ == ski) pending_remote_ski_.clear();
    /* pairing_mode_active_ stays — allow retry within the window */
    update_pairing_state_("Handshake fehlgeschlagen");
  }
}

void EebusCsComponent::on_ship_id_update(const char* ski, const char* ship_id) {
  ESP_LOGI(TAG, "CS SHIP ID: ski=%s id=%s", ski, ship_id ? ship_id : "");
}

bool EebusCsComponent::is_waiting_for_trust_allowed(const char* /*ski*/) {
  return pairing_mode_active_ && (int32_t)(millis() - pairing_deadline_ms_) < 0;
}

/* =========================================================================
 * Pairing control
 * ====================================================================== */

void EebusCsComponent::enter_pairing_mode() {
  ESP_LOGW(TAG, "CS pairing mode activated (window: %u s)", kPairingWindowMs / 1000);
  pairing_mode_active_ = true;
  pairing_deadline_ms_ = millis() + kPairingWindowMs;
  if (!service_started_ && service_) {
    service_started_ = true;
    EEBUS_SERVICE_START(service_);
    ESP_LOGI(TAG, "CS service started on pairing mode activation");
  }
  if (service_) EEBUS_SERVICE_SET_PAIRING_POSSIBLE(service_, true);
  update_pairing_state_("Pairing-Modus aktiv — warte auf CS-Verbindung...");
}

void EebusCsComponent::accept_pairing() {
  if (pending_remote_ski_.empty()) {
    ESP_LOGW(TAG, "accept_pairing() — no pending SKI"); return;
  }
  const std::string ski = pending_remote_ski_;
  EEBUS_SERVICE_REGISTER_REMOTE_SKI(service_, ski.c_str(), true);
  pairing_mode_active_ = false;
  pairing_deadline_ms_ = 0;
  if (service_) EEBUS_SERVICE_SET_PAIRING_POSSIBLE(service_, false);
  save_trusted_ski_(ski);
  remote_ski_ = ski;
  update_pairing_state_("Pairing akzeptiert: " + ski);
  ESP_LOGI(TAG, "CS pairing accepted: %s", ski.c_str());
}

void EebusCsComponent::reject_pairing() {
  if (!pending_remote_ski_.empty()) {
    EEBUS_SERVICE_CANCEL_PAIRING_WITH_SKI(service_, pending_remote_ski_.c_str());
    pending_remote_ski_.clear();
  }
  pairing_mode_active_ = false;
  pairing_deadline_ms_ = 0;
  if (service_) EEBUS_SERVICE_SET_PAIRING_POSSIBLE(service_, false);
  update_pairing_state_("Pairing abgelehnt");
}

void EebusCsComponent::forget_pairing(const std::string& ski) {
  if (service_) {
    EEBUS_SERVICE_UNREGISTER_REMOTE_SKI(service_, ski.c_str());
    EEBUS_SERVICE_CANCEL_PAIRING_WITH_SKI(service_, ski.c_str());
  }
  if (paired_remote_ski_ == ski)  paired_remote_ski_.clear();
  if (pending_remote_ski_ == ski) pending_remote_ski_.clear();
  if (remote_ski_ == ski)         remote_ski_.clear();
  connected_ = false;
  remote_uc_seen_ = {};
  publish_use_cases_();
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
    nvs_erase_key(h, NVS_KEY_TSKI); nvs_commit(h); nvs_close(h);
  }
  /* No Steuerbox relationship → clear any active failsafe or limit immediately. */
  lpc_state_.reset();
  lpc_state_.set_failsafe(failsafe_limit_w_);
  apply_lpc_state_();
  update_pairing_state_("Inaktiv");
}

/* =========================================================================
 * LPC listener callbacks
 * ====================================================================== */

static bool lpc_duration_ms(const DurationType* duration, uint32_t& milliseconds) {
  milliseconds = 0;
  if (!duration) return true;
  if (duration->years != 0 || duration->months != 0 || !EebusDurationIsValid(duration)) return false;
  const int64_t total = EebusDurationToSeconds(duration) * 1000 + duration->milliseconds;
  if (total < 0 || total > UINT32_MAX) return false;
  milliseconds = static_cast<uint32_t>(total);
  return true;
}

void EebusCsComponent::on_write_approval(const char* ski, MsgCounterType counter,
    const ScaledValue* value, const DurationType* duration, bool configuration) {
  lpc_state_.tick(millis());
  uint32_t duration_ms;
  const float watts = value ? static_cast<float>(value->value) * powf(10.0f, value->scale) : 0.0f;
  const bool allowed = ski && paired_remote_ski_ == ski && std::isfinite(watts) && watts >= 0 &&
      lpc_duration_ms(duration, duration_ms) &&
      (configuration ? lpc_state_.accepts_configuration() : lpc_state_.accepts_limit(millis())) &&
      (!configuration || !duration || LpcState::valid_failsafe_duration(duration_ms));
  if (allowed) {
    CsLpApproveWrite(cs_lpc_, ski, counter);
  } else {
    const ErrorType error = { .error_number = kErrorNumberTypeCommandRejected,
                             .description = "LPC state, heartbeat or value validation failed" };
    CsLpDenyWrite(cs_lpc_, ski, counter, &error);
  }
  apply_lpc_state_();
}

void EebusCsComponent::on_power_limit_receive(float limit_w, bool is_active, const DurationType* duration) {
  ESP_LOGI(TAG, "CS LPC: %.0f W active=%s", limit_w, is_active ? "yes" : "no");
  uint32_t duration_ms;
  if (!lpc_duration_ms(duration, duration_ms) ||
      !lpc_state_.limit(limit_w, is_active, millis(), duration_ms, duration != nullptr)) {
    ESP_LOGW(TAG, "CS LPC limit rejected by heartbeat/state validation");
  }
  apply_lpc_state_();
}

void EebusCsComponent::apply_lpc_state_() {
  const bool active = lpc_state_.active();
  const float watts = lpc_state_.watts();
  heartbeat_lost_ = lpc_state_.state() == LpcState::State::FAILSAFE;
  if (active == limit_active_ && watts == current_limit_w_) return;
  limit_active_ = active;
  current_limit_w_ = watts;
  if (heartbeat_lost_) update_pairing_state_("Failsafe aktiv");
  if (active) {
    for (auto* trigger : limit_active_triggers_) trigger->trigger(watts);
  } else {
    for (auto* trigger : limit_cleared_triggers_) trigger->trigger();
  }
}

void EebusCsComponent::on_failsafe_limit_receive(float limit_w) {
  ESP_LOGW(TAG, "CS failsafe limit from EG: %.0f W", limit_w);
  failsafe_limit_w_ = limit_w;
  lpc_state_.set_failsafe(limit_w);
  apply_lpc_state_();
}

void EebusCsComponent::on_heartbeat_receive(uint64_t counter) {
  lpc_state_.heartbeat(millis());
  ESP_LOGV(TAG, "Heartbeat %" PRIu64, counter);
}

/* =========================================================================
 * NVS helpers
 * ====================================================================== */

void EebusCsComponent::save_trusted_ski_(const std::string& ski) {
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
  nvs_set_str(h, NVS_KEY_TSKI, ski.c_str());
  nvs_commit(h); nvs_close(h);
  ESP_LOGI(TAG, "Trusted SKI saved: %s", ski.c_str());
}

std::string EebusCsComponent::load_trusted_ski_() {
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return {};
  size_t len = 0;
  if (nvs_get_str(h, NVS_KEY_TSKI, nullptr, &len) != ESP_OK || len == 0) {
    nvs_close(h); return {};
  }
  std::string ski(len, '\0');
  nvs_get_str(h, NVS_KEY_TSKI, &ski[0], &len);
  nvs_close(h);
  if (!ski.empty() && ski.back() == '\0') ski.pop_back();
  return ski;
}

bool EebusCsComponent::store_cert_nvs_(
    const uint8_t* cert, size_t cl, const uint8_t* key, size_t kl)
{
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return false;
  bool ok = (nvs_set_blob(h, NVS_KEY_CERT, cert, cl) == ESP_OK) &&
            (nvs_set_blob(h, NVS_KEY_KEY,  key,  kl) == ESP_OK) &&
            (nvs_commit(h) == ESP_OK);
  nvs_close(h); return ok;
}

bool EebusCsComponent::load_cert_nvs_(
    uint8_t** cert, size_t* cl, uint8_t** key, size_t* kl)
{
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
  size_t clen = 0, klen = 0; bool ok = false;
  do {
    if (nvs_get_blob(h, NVS_KEY_CERT, nullptr, &clen) != ESP_OK || clen == 0) break;
    if (nvs_get_blob(h, NVS_KEY_KEY,  nullptr, &klen) != ESP_OK || klen == 0) break;
    *cert = (uint8_t*)malloc(clen); *key = (uint8_t*)malloc(klen);
    if (!*cert || !*key) { free(*cert); *cert = nullptr; free(*key); *key = nullptr; break; }
    if (nvs_get_blob(h, NVS_KEY_CERT, *cert, &clen) != ESP_OK) break;
    if (nvs_get_blob(h, NVS_KEY_KEY,  *key,  &klen) != ESP_OK) break;
    *cl = clen; *kl = klen; ok = true;
  } while (false);
  nvs_close(h);
  if (!ok) { free(*cert); free(*key); *cert = *key = nullptr; }
  return ok;
}

/* =========================================================================
 * Certificate generation
 * ====================================================================== */

bool EebusCsComponent::load_or_generate_cert_() {
  mbedtls_pk_context       pk;
  mbedtls_x509write_cert   crt;
  mbedtls_entropy_context  entropy;
  mbedtls_ctr_drbg_context drbg;

  mbedtls_pk_init(&pk);
  mbedtls_x509write_crt_init(&crt);
  mbedtls_entropy_init(&entropy);
  mbedtls_ctr_drbg_init(&drbg);

  bool ok = false;
  do {
    const char* pers = "eebus_hems_14a";
    if (mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy,
                               (const unsigned char*)pers, strlen(pers)) != 0) break;
    if (mbedtls_pk_setup(&pk, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)) != 0 ||
        mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(pk),
                            mbedtls_ctr_drbg_random, &drbg) != 0) break;

    uint8_t key_buf[2048]; memset(key_buf, 0, sizeof(key_buf));
    int key_len = mbedtls_pk_write_key_der(&pk, key_buf, sizeof(key_buf));
    if (key_len <= 0) break;
    uint8_t* key_p = key_buf + sizeof(key_buf) - key_len;

    std::string subj = "CN=" + device_model_ + ",O=" + device_brand_ + ",C=DE";
    mbedtls_x509write_crt_set_subject_key(&crt, &pk);
    mbedtls_x509write_crt_set_issuer_key(&crt, &pk);
    mbedtls_x509write_crt_set_subject_name(&crt, subj.c_str());
    mbedtls_x509write_crt_set_issuer_name(&crt, subj.c_str());
    mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
    // Use non-deprecated serial API (mbedTLS 3.x / ESP-IDF 5.x)
    uint8_t serial_bytes[] = {0x01};
    mbedtls_x509write_crt_set_serial_raw(&crt, serial_bytes, sizeof(serial_bytes));
    mbedtls_x509write_crt_set_validity(&crt, "20250101000000", "20350101000000");
    mbedtls_x509write_crt_set_subject_key_identifier(&crt);
    mbedtls_x509write_crt_set_authority_key_identifier(&crt);

    uint8_t cert_buf[4096];
    int cert_len = mbedtls_x509write_crt_der(&crt, cert_buf, sizeof(cert_buf),
                                              mbedtls_ctr_drbg_random, &drbg);
    if (cert_len <= 0) break;
    uint8_t* cert_p = cert_buf + sizeof(cert_buf) - cert_len;
    ok = store_cert_nvs_(cert_p, (size_t)cert_len, key_p, (size_t)key_len);
    if (ok) ESP_LOGI(TAG, "Certificate generated (%d B cert, %d B key)", cert_len, key_len);
  } while (false);

  mbedtls_pk_free(&pk);
  mbedtls_x509write_crt_free(&crt);
  mbedtls_entropy_free(&entropy);
  mbedtls_ctr_drbg_free(&drbg);
  return ok;
}

/* =========================================================================
 * start_eebus_service_() — correct pattern from openeebus examples/hems
 * ====================================================================== */

bool EebusCsComponent::start_eebus_service_(
    const uint8_t* cert_der, size_t cert_len,
    const uint8_t* key_der,  size_t key_len)
{
  /* Parse TLS certificate — service takes ownership */
  TlsCertificateObject* tls_cert = TlsCertificateParseX509KeyPair(
      (const char*)cert_der, cert_len, (const char*)key_der, key_len);
  if (!tls_cert) { ESP_LOGE(TAG, "TlsCertificateParse failed"); return false; }

  const char* ski = TLS_CERTIFICATE_GET_SKI(tls_cert);
  local_ski_ = ski ? ski : "";
  ESP_LOGI(TAG, "Local SKI: %s", local_ski_.c_str());

  /* Build service config via Create() — no stack init */
  EebusServiceConfig* cfg = EebusServiceConfigCreate(
      "DIY",                        /* vendor_code */
      device_brand_.c_str(),        /* device_brand */
      device_model_.c_str(),        /* device_model */
      "HEMS-CS-01",                 /* serial_number */
      "EnergyManagementSystem",     /* device_type */
      ship_port_);
  if (!cfg) { ESP_LOGE(TAG, "EebusServiceConfigCreate failed"); return false; }

  /* Set alternate identifier for mDNS discovery (matches openeebus HEMS example) */
  std::string alt_id = device_brand_ + "-" + device_model_ + "-HEMS-CS-01";
  EebusServiceConfigSetAlternateIdentifier(cfg, alt_id.c_str());

  EebusServiceConfigSetRegisterAutoAccept(cfg, false);  /* pairing requires explicit activation */

  /* ServiceReader vtable */
  SERVICE_READER_INTERFACE(&service_reader_.obj) = &kServiceReaderMethods;
  service_reader_.self = this;

  /* Create service — 4-argument signature */
  service_ = EebusServiceCreate(cfg, "auto", tls_cert,
                                 SERVICE_READER_OBJECT(&service_reader_.obj));
  EebusServiceConfigDelete(cfg);
  if (!service_) { ESP_LOGE(TAG, "EebusServiceCreate failed"); return false; }

  if (!remote_ski_.empty() && remote_ski_ != "unknown" && remote_ski_.length() >= 40) {
    EEBUS_SERVICE_REGISTER_REMOTE_SKI(service_, remote_ski_.c_str(), true);
    ESP_LOGI(TAG, "Registered remote LPC SKI: %s", remote_ski_.c_str());
  } else if (!remote_ski_.empty()) {
    ESP_LOGW(TAG, "Ignoring invalid remote SKI from config: '%s'", remote_ski_.c_str());
    remote_ski_.clear();
  }

  /* Create local entity — CS acts as EnergyManagementSystem entity.
   * kHeartbeatTimeoutSeconds activates the HeartbeatManager so openeebus
   * can respond to heartbeats from the CLS-Steuerbox (Scenario 3). */
  DeviceLocalObject* device_local = EEBUS_SERVICE_GET_LOCAL_DEVICE(service_);
  if (!device_local) { ESP_LOGE(TAG, "GetLocalDevice failed"); return false; }

  uint32_t entity_id = 1;
  local_entity_ = EntityLocalCreate(
      device_local,
      kEntityTypeTypeCEM,
      &entity_id, 1,
      kHeartbeatTimeoutSeconds);
  if (!local_entity_) { ESP_LOGE(TAG, "EntityLocalCreate failed"); return false; }

  /* Create CS LPC use case — needs entity + electrical connection ID */
  CS_LP_LISTENER_INTERFACE(&cs_lp_listener_) = &kLpcListenerMethods;
  cs_lp_listener_.self = this;

  cs_lpc_ = CsLpcUseCaseCreate(
      local_entity_,
      (ElectricalConnectionIdType)kElectricalConnectionId,
      CS_LP_LISTENER_OBJECT(&cs_lp_listener_));
  if (!cs_lpc_) { ESP_LOGE(TAG, "CsLpcUseCaseCreate failed"); return false; }

  cs_lpc_approver_.obj.interface_ = &kLpcApproverMethods;
  cs_lpc_approver_.self = this;
  CsLpSetWriteApprover(cs_lpc_, CS_LPC_APPROVER_OBJECT(&cs_lpc_approver_));
  const ScaledValue initial_failsafe = { .value = static_cast<int64_t>(failsafe_limit_w_), .scale = 0 };
  const DurationType initial_duration = { .hours = 2 };
  if (CsLpcSetFailsafeConsumptionActivePowerLimit(cs_lpc_, &initial_failsafe, true) != kEebusErrorOk ||
      CsLpcSetFailsafeDurationMinimum(cs_lpc_, &initial_duration, true) != kEebusErrorOk) {
    ESP_LOGE(TAG, "Failed to initialize LPC failsafe configuration");
    return false;
  }

  DEVICE_LOCAL_ADD_ENTITY(device_local, local_entity_);

  EVENTS_SUBSCRIBE(
      DEVICE_LOCAL_GET_EVENTS_MANAGER(device_local),
      kEventHandlerLevelApplication,
      lpc_spine_event_handler,
      this);

  lpc_state_.set_failsafe(failsafe_limit_w_);
  return true;
}

void EebusCsComponent::on_remote_use_case(int actor, int uc_name_id, const char* /*uc_str*/, const char* /*actor_str*/) {
  const char* a;
  switch (actor) {
    case  4: a = "Comp"; break;
    case  5: a = "CS";   break;
    case  9: a = "EG";   break;
    case 18: a = "MU";   break;
    case 19: a = "MA";   break;
    default: a = "?";    break;
  }
  const char* uc;
  switch (uc_name_id) {
    case 14: uc = "LPC";     break;
    case 15: uc = "LPP";     break;
    case 25: uc = "MPC";     break;
    case 30: uc = "OSSHPCF"; break;
    default: uc = "?";       break;
  }
  char buf[24];
  snprintf(buf, sizeof(buf), " | %s/%s", a, uc);
  if (remote_uc_seen_.find(buf) == std::string::npos) {
    remote_uc_seen_ += buf;
    ESP_LOGI(TAG, "CS use case announced by remote EG: %s", buf + 3);  // skip " | "
    publish_use_cases_();
  }
}

void EebusCsComponent::publish_use_cases_() {
  ESP_LOGD(TAG, "CS use cases: active=%s supported=%s",
           active_use_cases().c_str(), supported_use_cases().c_str());
  if (active_use_cases_text_sensor_)
    active_use_cases_text_sensor_->publish_state(active_use_cases());
  if (supported_use_cases_text_sensor_)
    supported_use_cases_text_sensor_->publish_state(supported_use_cases());
}

void EebusCsComponent::update_pairing_state_(const std::string& state) {
  pairing_state_str_ = state;
  ESP_LOGI(TAG, "CS pairing state: %s", state.c_str());
}

}  // namespace eebus_cs
}  // namespace esphome
