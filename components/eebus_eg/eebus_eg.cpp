/*
 * Copyright 2025 bgewehr (bg-hems branch)
 * Licensed under the Apache License, Version 2.0
 */

#include "eebus_eg.h"
#include "semp_decoder.h"
#include "semp_diagnostics.h"

#include <cmath>
#include <cstdarg>
#include <cstring>
#include <ctime>
#include <vector>

#include <mbedtls/sha1.h>
#include <mbedtls/oid.h>
#include <esp_task_wdt.h>

#include "esphome/core/log.h"

#include <nvs_flash.h>
#include <nvs.h>
#include <mbedtls/entropy.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/x509_crt.h>
#include <mbedtls/pk.h>

extern "C" {
#include "mdns.h"
#include "src/service/service/eebus_service.h"
#include "src/service/api/eebus_service_config.h"
#include "src/service/api/service_reader_interface.h"
#include "src/common/eebus_device_info.h"
#include "src/common/vector.h"
#include "src/ship/api/mdns_entry.h"
#include "src/ship/tls_certificate/tls_certificate.h"
#include "src/spine/api/device_local_interface.h"
#include "src/spine/device/device_local.h"
#include "src/spine/api/device_remote_interface.h"
#include "src/spine/api/entity_remote_interface.h"
#include "src/spine/api/message.h"
#include "src/spine/entity/entity_local.h"
#include "src/spine/model/entity_types.h"
#include "src/spine/model/model.h"
#include "src/spine/model/node_management_types.h"
#include "src/spine/events/events.h"
#include "src/use_case/actor/eg/lpc/eg_lpc.h"
#include "src/use_case/actor/ma/mpc/ma_mpc.h"
#include "src/use_case/model/load_limit_types.h"
#include "src/use_case/specialization/feature_info_client.h"
}

#include "port/esp32/eebus_tls.h"

/* ── SPINE event handler for initial exchange logging ───────────────────── */

static const char* spine_actor_name(int a) {
  switch (a) {
    case 0:  return "Battery";
    case 1:  return "BatterySystem";
    case 2:  return "CEM";
    case 3:  return "ConfigurationAppliance";
    case 4:  return "Compressor";
    case 5:  return "ControllableSystem";
    case 6:  return "DHWCircuit";
    case 7:  return "EnergyBroker";
    case 8:  return "EnergyConsumer";
    case 9:  return "EnergyGuard";
    case 10: return "EVSE";
    case 11: return "EV";
    case 12: return "GridConnectionPoint";
    case 13: return "HeatPump";
    case 14: return "HeatingCircuit";
    case 15: return "HeatingZone";
    case 16: return "HVACRoom";
    case 17: return "Inverter";
    case 18: return "MonitoredUnit";
    case 19: return "MonitoringAppliance";
    case 20: return "OutdoorTemperatureSensor";
    case 21: return "PVString";
    case 22: return "PVSystem";
    case 23: return "SmartAppliance";
    case 24: return "VisualizationAppliance";
    default: return "?";
  }
}

static const char* spine_uc_name(int n) {
  switch (n) {
    case  0: return "configurationOfDhwSystemFunction";
    case  1: return "configurationOfDhwTemperature";
    case  4: return "configurationOfRoomHeatingSystemFunction";
    case  5: return "configurationOfRoomHeatingTemperature";
    case 12: return "flexibleLoad";
    case 13: return "flexibleStart";
    case 14: return "limitationOfPowerConsumption";
    case 15: return "limitationOfPowerProduction";
    case 16: return "incentiveTableBasedPowerConsumptionManagement";
    case 18: return "monitoringAndControlOfSmartGridReadyConditions";
    case 20: return "monitoringOfDhwSystemFunction";
    case 22: return "monitoringOfGridConnectionPoint";
    case 25: return "monitoringOfPowerConsumption";
    case 26: return "monitoringOfPvString";
    case 28: return "monitoringOfRoomHeatingSystemFunction";
    case 30: return "optimizationOfSelfConsumptionByHeatPumpCompressorFlexibility";
    default: return "?";
  }
}

static void spine_event_handler(const EventPayload* payload, void* ctx) {
  auto* self = static_cast<esphome::eebus_eg::EebusEgComponent*>(ctx);
  if (!payload || !self) return;
  const char* ski = payload->ski ? payload->ski : "?";

  /* Policy filter: only the paired device's events (or pairing candidates
   * while the pairing window is open). */
  {
    const std::string& paired = self->remote_ski();
    if (!paired.empty()) {
      if (paired != ski) return;  /* event from a device we are not paired with */
    } else if (!self->is_pairing_mode()) {
      return;  /* no paired device, pairing not active — ignore all events */
    }
  }

  switch (payload->event_type) {
    case kEventTypeUseCaseChange: {
      const UseCaseFilterType* f = payload->use_case_filter;
      if (!f) break;
      /* Capture into local ints immediately — PublishUseCaseSupportedEvent passes a
       * pointer to a stack-local UseCaseFilterType.  When addr->entity==NULL it loops
       * over all entities and calls EventPublish for each; the stack frame (and thus
       * the filter struct) is shared across those calls, so by the time a later
       * subscriber reads f->actor/uc_name_id the values may belong to a different
       * use case.  Copying to local ints makes us immune to that reuse. */
      const int actor_id = (int)f->actor;
      const int uc_id    = (int)f->use_case_name_id;
      const char* change = (payload->change_type == kElementChangeAdd)    ? "add"
                         : (payload->change_type == kElementChangeUpdate)  ? "update"
                         :                                                   "remove";
      const char* uc_str    = spine_uc_name(uc_id);
      const char* actor_str = spine_actor_name(actor_id);
      ESP_LOGW("eebus", "%s SPINE use-case %s from %s: actor=%d(%s) useCase=%d(%s)",
               self->instance_name(), change, ski, actor_id, actor_str, uc_id, uc_str);
      {
        const std::string& eg_ski = self->remote_ski();
        if (!eg_ski.empty() && eg_ski == ski) {
          bool rem = (payload->change_type == kElementChangeRemove);
          // Treat ADD and UPDATE both as "use case present" — WP may re-announce
          // via UPDATE rather than ADD after a reconnect.
          bool add = !rem;
          self->on_remote_use_case(actor_id, uc_id, uc_str, actor_str, add);
        }
      }
      break;
    }
    case kEventTypeEntityChange:
      if (payload->change_type == kElementChangeAdd)
        ESP_LOGI("eebus", "%s SPINE entity added from %s", self->instance_name(), ski);
      break;
    case kEventTypeDeviceChange:
      if (payload->change_type == kElementChangeAdd)
        ESP_LOGI("eebus", "%s SPINE device discovered: ski=%s", self->instance_name(), ski);
      break;
    case kEventTypeDataChange: {
      struct { FunctionType fn; const char* name; } static const kSemp[] = {
        { kFunctionTypeSmartEnergyManagementPsData,                        "SempData" },
        { kFunctionTypeSmartEnergyManagementPsConfigurationRequestCall,    "SempCfgReq" },
        { kFunctionTypeSmartEnergyManagementPsPriceData,                   "SempPriceData" },
        { kFunctionTypeSmartEnergyManagementPsPriceCalculationRequestCall, "SempPriceCalcReq" },
      };
      for (const auto& e : kSemp) {
        if (payload->function_type == e.fn) {
            const char* feature_type = payload->feature == nullptr ? nullptr :
              ModelFeatureTypeToString(FEATURE_GET_TYPE(FEATURE_OBJECT(payload->feature)));
            ESP_LOGI("eebus_eg", "%s OSSHPCF msg: %s feature_type=%s cmd=%s data=%s",
                 self->instance_name(), e.name, feature_type ? feature_type : "unknown",
                   esphome::eebus_eg::semp_command_name(payload->cmd_classifier),
                   payload->function_data ? "present" : "null");
          if (e.fn == kFunctionTypeSmartEnergyManagementPsData) {
            const auto *data = static_cast<const SmartEnergyManagementPsDataType *>(payload->function_data);
            const auto decoded = esphome::eebus_eg::decode_semp_data(data);
            for (const auto &line : decoded.lines)
              if (self->should_log_semp_line(line, false))
                ESP_LOGI("eebus_eg", "%s OSSHPCF data: %s", self->instance_name(), line.c_str());
            const auto* merged = payload->feature == nullptr ? nullptr :
                static_cast<const SmartEnergyManagementPsDataType*>(
                    FEATURE_REMOTE_GET_DATA(payload->feature, e.fn));
            const auto snapshot = esphome::eebus_eg::decode_semp_data(merged);
            const bool log_merged = decoded.truncated || snapshot.truncated || decoded.lines != snapshot.lines;
            for (const auto &line : snapshot.lines) {
              const bool changed = self->should_log_semp_line(line, true);
              if (log_merged && changed)
                ESP_LOGI("eebus_eg", "%s OSSHPCF merged: %s", self->instance_name(), line.c_str());
            }
          }
          break;
        }
      }
      ESP_LOGV("eebus_eg", "%s SPINE data change from %s: fn=%d",
               self->instance_name(), ski, (int)payload->function_type);
      break;
    }
    default: break;
  }
}

/* Bridge: lets openeebus C files emit logs through ESPHome's log pipeline
 * (visible in the web frontend) instead of the raw ESP-IDF serial logger. */
extern "C" void eebus_log_d(const char* tag, int line, const char* fmt, ...) {
  va_list args;
  va_start(args, fmt);
  esphome::esp_log_vprintf_(ESPHOME_LOG_LEVEL_DEBUG, tag, line, fmt, args);
  va_end(args);
}

extern "C" void eebus_log_w(const char* tag, int line, const char* fmt, ...) {
  va_list args;
  va_start(args, fmt);
  esphome::esp_log_vprintf_(ESPHOME_LOG_LEVEL_WARN, tag, line, fmt, args);
  va_end(args);
}

namespace esphome {
namespace eebus_eg {

/* NVS key names (constant across all instances) */
static const char* NVS_KEY_CERT  = "cert_der";
static const char* NVS_KEY_KEY   = "key_der";
static const char* NVS_KEY_SKI   = "remote_ski";
/* Per-boot: SHA-1 of the cert DER loaded by the FIRST EG instance.
 * The second instance compares its cert against this to detect a shared/duplicate cert. */
static uint8_t s_first_cert_sha1[20] = {};
static bool    s_first_cert_sha1_set  = false;
/* Outbound heartbeat timeout declared to the remote CS device in the DeviceDiagnosis heartbeat
 * data (SPINE spec standard for HEMS). heartbeat_manager sends every
 * timeout*3/4 = 45 s, well within the 60 s window. */
static const uint32_t kHeartbeatTimeoutSeconds = 60;

/* Inbound alarm: how long without a heartbeat from the remote CS device before we warn.
 * EEBus heartbeats are sent every ~40 s; 3× that gives a safe margin. */
static const uint32_t kInboundHeartbeatAlarmMs = 120000u;

/* Pairing window: how long the explicit pairing mode stays open */
static const uint32_t kPairingWindowMs = 300000;  /* 5 minutes */

/* =========================================================================
 * ServiceReader C vtable — bridges SHIP pairing events to C++ component
 * ====================================================================== */

struct EgServiceReader {
  ServiceReaderObject obj;   /* must be first */
  EebusEgComponent*  self;
};

extern "C" {

static void SR_Destruct(ServiceReaderObject*) {}

static void SR_OnRemoteSkiConnected(
    ServiceReaderObject* o, EebusServiceObject* /*svc*/, const char* ski)
{
  auto* r = reinterpret_cast<EgServiceReader*>(o);
  ESP_LOGW("eebus_eg", "%s remote SKI connected: %s", r->self->instance_name(), ski);
  r->self->pairing_state_ = "Verbinde: " + std::string(ski);
}

static void SR_OnRemoteSkiDisconnected(
    ServiceReaderObject* o, EebusServiceObject* /*svc*/, const char* ski)
{
  auto* r = reinterpret_cast<EgServiceReader*>(o);
  ESP_LOGW("eebus_eg", "%s remote SKI disconnected: %s", r->self->instance_name(), ski);
  r->self->on_entity_disconnect(nullptr);
}

static void SR_OnRemoteServicesUpdate(
    ServiceReaderObject* o, EebusServiceObject* svc, const Vector* entries)
{
  (void)svc;
  /* In EEBus, both the HEMS (EG role) and the remote CS device connect to each other
   * via "auto" SHIP role.  Connection initiation happens via the startup
   * EEBUS_SERVICE_REGISTER_REMOTE_SKI call (known SKI) or inbound from the remote device
   * via IsWaitingForTrustAllowed (pairing).  Do NOT call REGISTER_REMOTE_SKI
   * here — the reference openeebus/examples/hems/hems.c does nothing in this
   * callback and triggering an outbound attempt from every mDNS update causes
   * spurious connections in the wrong direction. */
  auto* r = reinterpret_cast<EgServiceReader*>(o);
  size_t n = VectorGetSize(entries);
  ESP_LOGD("eebus", "%s mDNS scan: %zu entr%s visible (periodic browser, ~15 s interval)",
           r->self->instance_name(), n, n == 1 ? "y" : "ies");
  for (size_t i = 0; i < n; i++) {
    const MdnsEntry* entry = (const MdnsEntry*)VectorGetElement(entries, i);
    const char* ski  = MdnsEntryGetSki(entry);
    const char* host = MdnsEntryGetHost(entry) ? MdnsEntryGetHost(entry) : "?";
    if (ski && ski[0] != '\0') {
      ESP_LOGD("eebus", "%s   mDNS[%zu]: ski=%s host=%s", r->self->instance_name(), i, ski, host);
    }
  }
  if (!r->self->pairing_mode_active_) return;
  if (!r->self->remote_ski_.empty()) return;  /* already paired */

  for (size_t i = 0; i < n; i++) {
    const MdnsEntry* entry = (const MdnsEntry*)VectorGetElement(entries, i);
    const char* ski = MdnsEntryGetSki(entry);
    if (!ski || ski[0] == '\0') continue;
    if (r->self->local_ski_ == ski) continue;
    const char* host = MdnsEntryGetHost(entry) ? MdnsEntryGetHost(entry) : "?";
    ESP_LOGI("eebus_eg", "%s mDNS: Gerät sichtbar ski=%s host=%s — warte auf eingehende Verbindung",
             r->self->instance_name(), ski, host);
    r->self->pairing_state_ = "Gerät sichtbar: " + std::string(ski) + " — warte auf Verbindung";
    break;
  }
}

static void SR_OnShipIdUpdate(
    ServiceReaderObject* o, const char* ski, const char* ship_id)
{
  auto* r = reinterpret_cast<EgServiceReader*>(o);
  ESP_LOGD("eebus_eg", "%s SHIP ID update ski=%s id=%s", r->self->instance_name(), ski, ship_id ? ship_id : "");
  if (ship_id && ship_id[0] != '\0' && ski && r->self->remote_ski_ == ski) {
    r->self->device_label_ = ship_id;
    ESP_LOGI("eebus_eg", "%s device name: %s", r->self->instance_name(), ship_id);
  }
}

static void SR_OnShipStateUpdate(
    ServiceReaderObject* o, const char* ski, SmeState state)
{
  auto* r = reinterpret_cast<EgServiceReader*>(o);
  ESP_LOGW("eebus_eg", "%s SHIP state ski=%s state=%d", r->self->instance_name(), ski, (int)state);
  if (state == kDataExchange) {
    /* Reject connections where TLS peer cert extraction failed.
     * Root cause: CONFIG_MBEDTLS_SSL_KEEP_PEER_CERTIFICATE not set in sdkconfig. */
    if (!ski || strcmp(ski, "unknown") == 0 || strlen(ski) < 40) {
      ESP_LOGE("eebus_eg", "%s DataExchange mit ungültiger SKI '%s' — Pairing ignoriert. "
               "Prüfe CONFIG_MBEDTLS_SSL_KEEP_PEER_CERTIFICATE=y in sdkconfig.",
               r->self->instance_name(), ski ? ski : "null");
      return;
    }
    /* Reconnect from a previously trusted remote can reach kDataExchange without
     * going through IsWaitingForTrustAllowed.  Only accept if this instance already
     * has this device paired, OR if pairing mode is currently active. */
    bool known   = !r->self->remote_ski_.empty() && r->self->remote_ski_ == ski;
    bool pairing = r->self->pairing_mode_active_ &&
                   (int32_t)(millis() - r->self->pairing_deadline_ms_) < 0;
    if (!known && !pairing) {
      r->self->reject_reconnect(ski);
      return;
    }
    r->self->remote_ski_ = ski;
    r->self->pairing_state_ = "Gepairt: " + std::string(ski);
    r->self->save_remote_ski_nvs_(ski);
    r->self->on_ship_data_exchange_(ski);
  }
}

static bool SR_IsWaitingForTrustAllowed(const ServiceReaderObject* o, const char* ski) {
  if (!ski || strcmp(ski, "unknown") == 0 || strlen(ski) < 20) return false;
  const auto* self = reinterpret_cast<const EgServiceReader*>(o)->self;
  if (!(self->pairing_mode_active_ && (int32_t)(millis() - self->pairing_deadline_ms_) < 0)) return false;
  /* Never auto-trust a device that is already paired with ANOTHER EG instance —
   * the WP gateway probes every EG port and would otherwise win the window. */
  if (esphome::eebus_eg::EebusEgComponent::ski_paired_elsewhere(self, ski)) {
    ESP_LOGW("eebus_eg", "%s: pairing candidate %s belongs to another instance — rejected",
             self->instance_name(), ski);
    return false;
  }
  return true;
}

static void SR_OnShipPairingAccepted(
    ServiceReaderObject*, const char*, const char*, const char*) {}

static void SR_OnShipPairingEnabled(ServiceReaderObject*, bool) {}

static void SR_OnPeerConnected(ServiceReaderObject*, const ShipPeerIdentity*) {}

static const ServiceReaderInterface kServiceReaderMethods = {
  .destruct                   = SR_Destruct,
  .on_remote_ski_connected    = SR_OnRemoteSkiConnected,
  .on_remote_ski_disconnected = SR_OnRemoteSkiDisconnected,
  .on_remote_services_update  = SR_OnRemoteServicesUpdate,
  .on_ship_id_update          = SR_OnShipIdUpdate,
  .on_ship_state_update       = SR_OnShipStateUpdate,
  .is_waiting_for_trust_allowed = SR_IsWaitingForTrustAllowed,
  .on_ship_pairing_accepted   = SR_OnShipPairingAccepted,
  .on_ship_pairing_enabled    = SR_OnShipPairingEnabled,
  .on_peer_connected          = SR_OnPeerConnected,
};

}  // extern "C"

/* =========================================================================
 * setup()
 * ====================================================================== */

std::vector<EebusEgComponent*> EebusEgComponent::instances_;

bool EebusEgComponent::ski_paired_elsewhere(const EebusEgComponent* self, const char* ski) {
  for (auto* inst : instances_) {
    if (inst == self || inst == nullptr) continue;
    if (!inst->remote_ski_.empty() && inst->remote_ski_ == ski) return true;
  }
  return false;
}

void EebusEgComponent::setup() {
  if (!ensure_eebus_tls_rng()) {
    ESP_LOGE(TAG, "Failed to initialize SHIP TLS RNG");
    mark_failed();
    return;
  }
  instances_.push_back(this);
  ESP_LOGI(TAG, "Setting up EEBus %s", instance_name_.c_str());

  /* Per-instance NVS namespace derived from SHIP port (e.g. "eg4713"). */
  {
    char ns_buf[16];
    snprintf(ns_buf, sizeof(ns_buf), "eg%u", (unsigned)ship_port_);
    nvs_ns_ = ns_buf;
  }

  /* Load paired remote CS device SKI from NVS if not set in YAML secrets */
  if (remote_ski_.empty()) {
    remote_ski_ = load_remote_ski_nvs_();
    if (!remote_ski_.empty()) {
      if (remote_ski_ == "unknown" || remote_ski_.length() < 20) {
        ESP_LOGW(TAG, "%s: clearing invalid SKI from NVS: '%s'", instance_name_.c_str(), remote_ski_.c_str());
        save_remote_ski_nvs_("");
        remote_ski_.clear();
      } else {
        ESP_LOGW(TAG, "%s: loaded paired remote SKI from NVS: %s", instance_name_.c_str(), remote_ski_.c_str());
      }
    }
  }

  uint8_t* cert = nullptr; size_t cl = 0;
  uint8_t* key  = nullptr; size_t kl = 0;

  if (!load_cert_nvs_(&cert, &cl, &key, &kl)) {
    /* No cert in NVS: generate a fresh one.
     * IMPORTANT: cert generation is kept in this branch so the heavy
     * mbedtls stack (key_buf[2048] + cert_buf[4096] + entropy/drbg contexts)
     * does NOT coexist with the sha1 duplicate-check locals below. */
    ESP_LOGI(TAG, "%s: no cert — generating...", instance_name_.c_str());
    if (!load_or_generate_cert_(&cert, &cl, &key, &kl)) {
      ESP_LOGE(TAG, "%s: cert generation failed", instance_name_.c_str());
      mark_failed(); return;
    }
  } else {
    /* Cert found in NVS.  Detect duplicate: two EG instances may have
     * inherited the same cert (both migrated from a shared legacy namespace).
     * Compare SHA-1 of raw DER bytes using a heap-allocated context so the
     * sha1 state does not inflate setup()'s stack frame. */
    uint8_t cert_sha1[20] = {};
    mbedtls_sha1_context* sha1 = (mbedtls_sha1_context*)malloc(sizeof(mbedtls_sha1_context));
    if (sha1) {
      mbedtls_sha1_init(sha1); mbedtls_sha1_starts(sha1);
      mbedtls_sha1_update(sha1, cert, cl);
      mbedtls_sha1_finish(sha1, cert_sha1); mbedtls_sha1_free(sha1);
      free(sha1);
    }
    if (s_first_cert_sha1_set && memcmp(cert_sha1, s_first_cert_sha1, 20) == 0) {
      ESP_LOGE(TAG, "%s duplicate certificate", instance_name_.c_str());
      free(cert); free(key);
      mark_failed(); return;
    } else if (!s_first_cert_sha1_set) {
      memcpy(s_first_cert_sha1, cert_sha1, 20);
      s_first_cert_sha1_set = true;
    }
  }

  if (!start_eebus_service_(cert, cl, key, kl)) {
    ESP_LOGE(TAG, "%s service start failed", instance_name_.c_str());
    free(cert); free(key);
    mark_failed(); return;
  }

  free(cert); free(key);
  startup_mdns_at_ms_ = millis() + 15000;
  ESP_LOGI(TAG, "EEBus %s ready — heartbeat interval: %u s", instance_name_.c_str(), kHeartbeatTimeoutSeconds);
}

/* =========================================================================
 * loop()
 * ====================================================================== */

void EebusEgComponent::loop() {
  if (!service_ || !eg_lpc_) return;

  /* Check if the remote CS device has sent us a heartbeat within 2× the declared timeout.
   * EgLpcIsHeartbeatWithinDuration is broken (passes NULL remote entity →
   * always returns false), so we track the last received heartbeat ourselves
   * via on_heartbeat_received_() / last_heartbeat_ms_.
   * Grace period: allow up to 2× timeout after connect before alarming —
   * the remote device's heartbeat timer runs continuously and the first beat can arrive
   * up to 1× timeout after our connection is established. */
  const uint32_t hb_timeout_ms = kInboundHeartbeatAlarmMs;
  const bool grace   = connected_ && ((millis() - connected_since_ms_) < hb_timeout_ms);
  const bool hb_ok   = (last_heartbeat_ms_ != 0) &&
                       ((millis() - last_heartbeat_ms_) < hb_timeout_ms);
  if (connected_ && !grace && !hb_ok) {
    if (!heartbeat_alarm_) {
      ESP_LOGW(TAG, "%s heartbeat overdue \xe2\x80\x94 connection may be stale", instance_name_.c_str());
      heartbeat_alarm_ = true;
    }
  } else {
    if (heartbeat_alarm_ && connected_) {
      ESP_LOGI(TAG, "%s heartbeat recovered", instance_name_.c_str());
    }
    heartbeat_alarm_ = false;
  }

  uint32_t now = millis();

  /* Heartbeat test: resume heartbeat and re-enable reconnect after test period */
  if (heartbeat_test_until_ms_ != 0 && (int32_t)(now - heartbeat_test_until_ms_) >= 0) {
    heartbeat_test_until_ms_ = 0;
    EgLpcStartHeartbeat(eg_lpc_);
    if (service_ && !remote_ski_.empty()) {
      EEBUS_SERVICE_REGISTER_REMOTE_SKI(service_, remote_ski_.c_str(), true);
      ESP_LOGI(TAG, "%s heartbeat test complete — reconnect re-enabled for %s", instance_name_.c_str(), remote_ski_.c_str());
    } else {
      ESP_LOGI(TAG, "%s heartbeat test complete — outbound heartbeat resumed", instance_name_.c_str());
    }
  }

  /* Pairing window timeout */
  if (pairing_mode_active_ && (int32_t)(now - pairing_deadline_ms_) >= 0) {
    ESP_LOGW(TAG, "%s: pairing window expired", instance_name_.c_str());
    pairing_mode_active_ = false;
    pairing_deadline_ms_ = 0;
    if (service_) EEBUS_SERVICE_SET_PAIRING_POSSIBLE(service_, false);
    set_mdns_register(false);
    pairing_advert_at_ms_ = 0;
    pairing_state_ = "Pairing-Fenster abgelaufen";
  }

  /* Boot: one-shot mDNS de-announce 15 s after boot (avoid stale register=true from prior run).
   * Only fires if service was started — inactive EGs (no remote_ski, no pairing) never register. */
  if (!startup_mdns_done_ && (int32_t)(now - startup_mdns_at_ms_) >= 0) {
    startup_mdns_done_ = true;
    if (!connected_ && service_started_) set_mdns_register(false);
  }

  /* Pairing: register=true every 5 s while pairing window is open */
  if (pairing_mode_active_ && pairing_advert_at_ms_ != 0 && (int32_t)(now - pairing_advert_at_ms_) >= 0) {
    set_mdns_register(true);
    pairing_advert_at_ms_ = now + 5000;
  }

  if (connected_ && have_remote_entity_ && failsafe_read_ready_.load() == 3) {
    failsafe_read_ready_ = 0;
    ScaledValue observed_power{};
    DurationType observed_duration{};
    const EebusError power_err = EgLpcGetFailsafeConsumptionActivePowerLimit(
        eg_lpc_, &remote_entity_addr_, &observed_power);
    const EebusError duration_err = EgLpcGetFailsafeDurationMinimum(
        eg_lpc_, &remote_entity_addr_, &observed_duration);
    if (power_err == kEebusErrorOk && duration_err == kEebusErrorOk) {
      const double observed_watts = static_cast<double>(observed_power.value) *
                                    pow(10.0, observed_power.scale);
      const int64_t observed_seconds = EebusDurationToSeconds(&observed_duration);
      failsafe_set_ = std::isfinite(observed_watts) &&
          std::abs(observed_watts - std::trunc(failsafe_limit_w_)) < 0.5 &&
          observed_seconds == failsafe_duration_s_;
      if (failsafe_set_) {
        ESP_LOGI(TAG, "%s failsafe verified: %.0f W / %lld s", instance_name(),
                 observed_watts, (long long)observed_seconds);
      } else {
        ESP_LOGW(TAG, "%s failsafe not applied: requested %.0f W / %u s, remote %.0f W / %lld s",
                 instance_name(), failsafe_limit_w_, failsafe_duration_s_,
                 observed_watts, (long long)observed_seconds);
      }
    }
  }

  if (connected_ && have_remote_entity_ && failsafe_precheck_pending_ &&
      (int32_t)(now - failsafe_retry_ms_) >= 0) {
    failsafe_precheck_pending_ = false;
    failsafe_read_requested_ = true;
    failsafe_retry_ms_ = now + 5000;
  }

  if (connected_ && have_remote_entity_ && failsafe_read_requested_.exchange(false)) {
    failsafe_read_ready_ = 0;
    const EebusError power_err = EgLpcReadFailsafeConsumptionActivePowerLimit(
        eg_lpc_, &remote_entity_addr_,
        [](const ReplyMessage* reply, const FeatureAddressType*, EebusError result, void* context) {
          if (reply && result == kEebusErrorOk)
            static_cast<EebusEgComponent*>(context)->failsafe_read_ready_.fetch_or(1);
        }, this);
    const EebusError duration_err = EgLpcReadFailsafeDurationMinimum(
        eg_lpc_, &remote_entity_addr_,
        [](const ReplyMessage* reply, const FeatureAddressType*, EebusError result, void* context) {
          if (reply && result == kEebusErrorOk)
            static_cast<EebusEgComponent*>(context)->failsafe_read_ready_.fetch_or(2);
        }, this);
    if (power_err != kEebusErrorOk || duration_err != kEebusErrorOk)
      ESP_LOGW(TAG, "%s failsafe verification read failed: power=%d duration=%d",
               instance_name(), (int)power_err, (int)duration_err);
  }

  /* DeviceConfiguration keys arrive asynchronously; retry until remote values are confirmed. */
  if (connected_ && have_remote_entity_ && !remote_ski_.empty() && !failsafe_set_ &&
      (int32_t)(now - failsafe_retry_ms_) >= 0) {
    failsafe_retry_ms_ = now + 5000;
    const auto result_callback = [](const ResultMessage* reply, const FeatureAddressType*,
                                    EebusError result, void* context) {
      auto* self = static_cast<EebusEgComponent*>(context);
      self->failsafe_read_requested_ = true;
      if (result != kEebusErrorOk || !reply || !reply->result_data || !reply->result_data->error_number) {
        ESP_LOGW(TAG, "%s failsafe write result unconfirmed: %d", self->instance_name(), (int)result);
        return;
      }
      const auto error_number = *reply->result_data->error_number;
      if (error_number != kErrorNumberTypeNoError)
        ESP_LOGE(TAG, "%s failsafe write rejected: SPINE error %u (%s)", self->instance_name(),
                 (unsigned)error_number,
                 reply->result_data->description ? reply->result_data->description : "no description");
    };
    ScaledValue fs_limit;
    fs_limit.value = (int64_t)failsafe_limit_w_;
    fs_limit.scale = 0;
    EebusError err_limit = EgLpcSetFailsafeConsumptionActivePowerLimit(
      eg_lpc_, &remote_entity_addr_, &fs_limit, result_callback, this);

    /* EebusDurationCompare() is field-by-field (not normalized) —
     * {.seconds=7200} compares as hours=0 < hours=2 and fails the 2h..24h range check.
     * Must decompose into hours/minutes/seconds. */
    EebusDuration fs_duration;
    memset(&fs_duration, 0, sizeof(fs_duration));
    fs_duration.hours   = (int32_t)(failsafe_duration_s_ / 3600u);
    fs_duration.minutes = (int32_t)((failsafe_duration_s_ % 3600u) / 60u);
    fs_duration.seconds = (int32_t)(failsafe_duration_s_ % 60u);
    EebusError err_dur = EgLpcSetFailsafeDurationMinimum(
      eg_lpc_, &remote_entity_addr_, &fs_duration, result_callback, this);

    if (err_limit == kEebusErrorOk && err_dur == kEebusErrorOk) {
      ESP_LOGD(TAG, "%s failsafe sent: %.0f W / %u s; awaiting remote verification",
               instance_name(), failsafe_limit_w_, failsafe_duration_s_);
    } else {
      ESP_LOGD(TAG, "%s failsafe not ready: limit_err=%d dur_err=%d — DeviceConfig keys pending, retry in 5s",
               instance_name_.c_str(), (int)err_limit, (int)err_dur);
      failsafe_retry_ms_ = now + 5000;
    }
  }

  /* 5 s after entity connect: log a consolidated use-case summary so it is
   * visible in the log even if the individual ADD messages scrolled past. */
  if (uc_dump_at_ms_ != 0 && (int32_t)(now - uc_dump_at_ms_) >= 0) {
    uc_dump_at_ms_ = 0;
    ESP_LOGW(TAG, "%s supported UCs: %s", instance_name_.c_str(),
             remote_uc_seen_.empty() ? "(none)" : remote_uc_seen_.c_str() + 3);
  }

  /* Subscribe to SEMP data once the OSSHPCF use case has been announced */
  if (connected_ && semp_cleanup_pending_.exchange(false) && !semp_gate_.available()) {
    clear_semp_registrations_();
  }
  if (connected_ && local_semp_feature_ && semp_gate_.available() &&
      semp_read_status_ != SempReadStatus::PENDING &&
      semp_subscription_.status != SempRegistrationStatus::PENDING &&
      semp_binding_.status != SempRegistrationStatus::PENDING) {
    const bool requested = semp_subscribe_pending_.exchange(false);
    const bool retry = semp_registration_retry_.due(semp_gate_.generation(), now, false,
        semp_subscription_.status == SempRegistrationStatus::CONFIRMED &&
        semp_binding_.status == SempRegistrationStatus::CONFIRMED);
    if (requested || retry) {
      if (retry && !requested)
        ESP_LOGW(TAG, "%s OSSHPCF automatic registration retry: attempt=%u/3", instance_name(),
                 (unsigned)semp_registration_retry_.attempts() + 1);
      subscribe_semp_();
    }
  }

  if (limit_readback_ready_.exchange(false) && connected_ && have_remote_entity_ && eg_lpc_) {
    LoadLimit observed{};
    if (EgLpcGetActiveConsumptionPowerLimit(eg_lpc_, &remote_entity_addr_, &observed) == kEebusErrorOk) {
      const float watts = static_cast<float>(observed.value.value) * powf(10.0f, observed.value.scale);
      on_power_limit_ack(watts, observed.is_active);
    }
  }

  /* Retry power limit if ACK not received within 10 s (SPINE subscription race at connect) */
  if (connected_ && have_remote_entity_ && pending_limit_w_ >= 0.0f &&
      (now - pending_limit_ms_) >= 10000u) {
    ESP_LOGW(TAG, "%s limit %.0f W unacknowledged — retrying", instance_name_.c_str(), pending_limit_w_);
    write_limit_(pending_limit_w_, pending_limit_active_);
  }

}

/* =========================================================================
 * dump_config()
 * ====================================================================== */

void EebusEgComponent::dump_config() {
  ESP_LOGCONFIG(TAG, "EEBus %s Component::", instance_name_.c_str());
  ESP_LOGCONFIG(TAG, "  SHIP Port:      %d",   ship_port_);
  ESP_LOGCONFIG(TAG, "  Remote SKI:      %s",   remote_ski_.empty() ? "(auto-discover)" : remote_ski_.c_str());
  ESP_LOGCONFIG(TAG, "  Connected:      %s",   connected_ ? "yes" : "no");
  ESP_LOGCONFIG(TAG, "  Heartbeat:      every %u s", kHeartbeatTimeoutSeconds);
  ESP_LOGCONFIG(TAG, "  Failsafe:       %.0f W / %u s", failsafe_limit_w_, failsafe_duration_s_);
  ESP_LOGCONFIG(TAG, "  SPINE local:    device=EnergyManagementSystem entity=CEM(id=1) heartbeat=%us", kHeartbeatTimeoutSeconds);
  ESP_LOGCONFIG(TAG, "  SPINE use-case: HEMS=EnergyGuard(9) <-> CS=ControllableSystem(5) / limitationOfPowerConsumption(14) [EG/LPC]");
  ESP_LOGCONFIG(TAG, "  SPINE use-case: HEMS=MonitoringAppliance(19) <-> CS=MonitoredUnit(18) / monitoringOfPowerConsumption(25) [MA/MPC]");
  ESP_LOGCONFIG(TAG, "  SPINE negotiated: %s", active_use_cases().c_str());
}

/* =========================================================================
 * Public API
 * ====================================================================== */

void EebusEgComponent::start_heartbeat_test() {
  if (!eg_lpc_) {
    ESP_LOGW(TAG, "Heartbeat test: service not running");
    return;
  }
  static const uint32_t kTestDurationMs = 120000u;
  ESP_LOGW(TAG, "Heartbeat test: stopping heartbeat and blocking %s reconnect for %u s",
           instance_name_.c_str(), kTestDurationMs / 1000u);
  EgLpcStopHeartbeat(eg_lpc_);
  heartbeat_test_until_ms_ = millis() + kTestDurationMs;
  /* Unregister clears remote_ski in ship_node so SkiMatches() fails for any
   * inbound attempt from the WP — it cannot reconnect until we re-register. */
  if (service_ && !remote_ski_.empty()) {
    EEBUS_SERVICE_UNREGISTER_REMOTE_SKI(service_, remote_ski_.c_str());
  }
}

void EebusEgComponent::set_limit(float watts) {
  write_limit_(watts, watts > 0.0f);
}

void EebusEgComponent::write_limit_(float watts, bool active) {
  if (!std::isfinite(watts) || watts < 0.0f) {
    ESP_LOGW(TAG, "Invalid LPC power limit rejected");
    return;
  }
  if (!connected_ || !have_remote_entity_ || !eg_lpc_) {
    ESP_LOGW(TAG, "set_limit(%.0f W) — %s not connected", watts, instance_name_.c_str());
    return;
  }

  if (watts > 0.0f && min_limit_w_ > 0.0f && watts < min_limit_w_) {
    ESP_LOGW(TAG, "%s: clamping %.0f W → %.0f W (device minimum)",
             instance_name_.c_str(), watts, min_limit_w_);
    watts = min_limit_w_;
  }

  ScaledValue nominal_max{};
  const EebusError nominal_err = EgLpcGetPowerConsumptionNominalMax(
      eg_lpc_, &remote_entity_addr_, &nominal_max);
  ScaledValue failsafe_limit{};
  const EebusError failsafe_err = EgLpcGetFailsafeConsumptionActivePowerLimit(
      eg_lpc_, &remote_entity_addr_, &failsafe_limit);
  ESP_LOGI(TAG, "%s LPC capabilities: nominal max=%lld scale=%d err=%d; failsafe=%lld scale=%d err=%d",
           instance_name(), (long long)nominal_max.value, (int)nominal_max.scale, (int)nominal_err,
           (long long)failsafe_limit.value, (int)failsafe_limit.scale, (int)failsafe_err);

  LoadLimit limit;
  memset(&limit, 0, sizeof(limit));
  LoadLimit observed_limit{};
  const bool observed_limit_known = EgLpcGetActiveConsumptionPowerLimit(
      eg_lpc_, &remote_entity_addr_, &observed_limit) == kEebusErrorOk;
  limit.delete_duration = active && (!observed_limit_known || !observed_limit.delete_duration);
  ESP_LOGD(TAG, "%s LPC write: cached limit=%s, delete duration=%s", instance_name(),
           observed_limit_known ? "known" : "unknown", limit.delete_duration ? "yes" : "no");

  if (!active) {
    limit.value.value = 99999; /* placeholder — value is ignored when is_active=false */
    limit.value.scale = 0;
    limit.is_active   = false;
    ESP_LOGI(TAG, "Clearing %s power limit", instance_name_.c_str());
  } else {
    limit.value.value = (int64_t)watts;
    limit.value.scale = 0;
    limit.is_active   = true;
    ESP_LOGI(TAG, "Setting %s power limit: %.0f W", instance_name_.c_str(), watts);
  }

  active_limit_confirmed_ = false;
  pending_limit_w_ = watts;
  pending_limit_active_ = active;
  pending_limit_ms_ = millis();
  limit_readback_ready_ = false;
  EebusError err = EgLpcSetActiveConsumptionPowerLimit(
      eg_lpc_, &remote_entity_addr_, &limit,
      [](const ResultMessage* reply, const FeatureAddressType*, EebusError result, void* context) {
        auto* self = static_cast<EebusEgComponent*>(context);
        if (result != kEebusErrorOk) {
          ESP_LOGW(TAG, "%s LPC write result failed: %d", self->instance_name(), (int)result);
          return;
        }
        if (!reply || !reply->result_data || !reply->result_data->error_number) {
          ESP_LOGW(TAG, "%s LPC write result missing error number", self->instance_name());
          return;
        }
        const auto error_number = *reply->result_data->error_number;
        if (error_number != kErrorNumberTypeNoError) {
          ESP_LOGE(TAG, "%s LPC write rejected: SPINE error %u (%s)", self->instance_name(),
                   (unsigned)error_number,
                   reply->result_data->description ? reply->result_data->description : "no description");
          return;
        }
        ESP_LOGD(TAG, "%s LPC write accepted; awaiting matching limit state", self->instance_name());
      }, this);
  if (err != kEebusErrorOk) {
    ESP_LOGE(TAG, "SetActiveConsumptionPowerLimit failed: %d", (int)err);
    pending_limit_ms_ = millis();  // push back retry so error path doesn't flood
    return;
  }

  const EebusError read_err = EgLpcReadActiveConsumptionPowerLimit(
      eg_lpc_, &remote_entity_addr_,
      [](const ReplyMessage* reply, const FeatureAddressType*, EebusError result, void* context) {
        if (reply && result == kEebusErrorOk)
          static_cast<EebusEgComponent*>(context)->limit_readback_ready_ = true;
      }, this);
  if (read_err != kEebusErrorOk)
    ESP_LOGW(TAG, "%s LPC verification read failed: %d", instance_name_.c_str(), (int)read_err);
}

/* =========================================================================
 * EgLpListenerInterface callbacks
 * ====================================================================== */

void EebusEgComponent::on_remote_use_case(int actor, int uc_name_id, const char* /*uc_str*/, const char* /*actor_str*/, bool add) {
  if (semp_gate_.update(actor, uc_name_id, add)) {
    semp_subscribe_pending_ = add;
    semp_cleanup_pending_ = !add;
    if (semp_read_status_ != SempReadStatus::PENDING)
      semp_read_status_ = add ? SempReadStatus::IDLE : SempReadStatus::UNAVAILABLE;
    ESP_LOGI(TAG, "%s OSSHPCF capability: available=%s; subscription and binding %s", instance_name(),
             add ? "true" : "false", add ? "setup queued" : "cleanup queued");
  }
  /* Official EEBus SPINE abbreviations (EEBus Initiative documentation) */
  const char* a;
  switch (actor) {
    case  4: a = "Comp"; break;  /* Compressor */
    case  5: a = "CS";   break;  /* ControllableSystem */
    case  9: a = "EG";   break;  /* EnergyGuard */
    case 18: a = "MU";   break;  /* MonitoredUnit */
    case 19: a = "MA";   break;  /* MonitoringAppliance */
    default: a = "?";    break;
  }
  const char* uc;
  switch (uc_name_id) {
    case 14: uc = "LPC";     break;  /* limitationOfPowerConsumption */
    case 15: uc = "LPP";     break;  /* limitationOfPowerProduction */
    case 25: uc = "MPC";     break;  /* monitoringOfPowerConsumption */
    case 30: uc = "OSSHPCF"; break;  /* optimizationOfSelfConsumptionByHPCF */
    default: uc = "?";       break;
  }
  char buf[24];
  snprintf(buf, sizeof(buf), " | %s/%s", a, uc);
  if (add) {
    if (remote_uc_seen_.find(buf) == std::string::npos) {
      remote_uc_seen_ += buf;
      ESP_LOGW(TAG, "%s use case added by remote: %s", instance_name_.c_str(), buf + 3);  /* skip " | " */
      publish_supported_use_cases_();
    }
  } else {
    auto pos = remote_uc_seen_.find(buf);
    if (pos != std::string::npos) {
      remote_uc_seen_.erase(pos, strlen(buf));
      ESP_LOGW(TAG, "%s use case removed by remote: %s", instance_name_.c_str(), buf + 3);  /* skip " | " */
      publish_supported_use_cases_();
    }
  }
}

void EebusEgComponent::publish_supported_use_cases_() {
  if (supported_use_cases_text_sensor_)
    supported_use_cases_text_sensor_->publish_state(supported_use_cases());
}

void EebusEgComponent::request_semp_read() {
  if (!connected_) {
    semp_read_status_ = SempReadStatus::DISCONNECTED;
    ESP_LOGW(TAG, "%s OSSHPCF read rejected: disconnected", instance_name());
    return;
  }
  const auto status = semp_read_status_.load();
  if (!semp_gate_.available()) {
    if (status != SempReadStatus::PENDING) semp_read_status_ = SempReadStatus::UNAVAILABLE;
    ESP_LOGW(TAG, "%s OSSHPCF read rejected: remote HPCF use case unavailable", instance_name());
    return;
  }
  if (status == SempReadStatus::QUEUED || status == SempReadStatus::PENDING) {
    ESP_LOGW(TAG, "%s OSSHPCF read already pending", instance_name());
    return;
  }
  semp_read_status_ = SempReadStatus::QUEUED;
  semp_subscribe_pending_ = true;
}

const char* EebusEgComponent::semp_read_status() const {
  if (connected_ && !semp_gate_.available()) return "HPCF nicht angeboten";
  switch (semp_read_status_.load()) {
    case SempReadStatus::IDLE: return "Noch nicht angefordert";
    case SempReadStatus::QUEUED: return "Read vorgemerkt";
    case SempReadStatus::PENDING: return "Warte auf Antwort";
    case SempReadStatus::RECEIVED: return "Antwort mit Alternativen";
    case SempReadStatus::EMPTY: return "Antwort ohne Alternativen";
    case SempReadStatus::TIMEOUT: return "Timeout: keine Read-Antwort";
    case SempReadStatus::FAILED: return "Read fehlgeschlagen (siehe Log)";
    case SempReadStatus::DISCONNECTED: return "Nicht verbunden";
    case SempReadStatus::UNAVAILABLE: return "HPCF nicht angeboten";
  }
  return "Unbekannt";
}

const char* EebusEgComponent::registration_status_name_(SempRegistrationStatus status) {
  switch (status) {
    case SempRegistrationStatus::UNKNOWN: return "Nicht verifiziert";
    case SempRegistrationStatus::PENDING: return "Pruefung ausstehend";
    case SempRegistrationStatus::CONFIRMED: return "In Geraetetabelle bestaetigt";
    case SempRegistrationStatus::ABSENT: return "Kein passender Tabelleneintrag";
    case SempRegistrationStatus::FAILED: return "Pruefung fehlgeschlagen";
    case SempRegistrationStatus::DISCONNECTED: return "Nicht verbunden";
  }
  return "Unbekannt";
}

const char* EebusEgComponent::semp_binding_status() const {
  if (!connected_) return "Nicht verbunden";
  if (!semp_gate_.available()) return "HPCF nicht angeboten";
  return registration_status_name_(semp_binding_.status.load());
}

void EebusEgComponent::verify_semp_registrations_(DeviceRemoteObject* remote, FeatureRemoteObject* server) {
  if (!semp_gate_.available()) return;
  auto* local_device = EEBUS_SERVICE_GET_LOCAL_DEVICE(service_);
  auto* local_node = FEATURE_LOCAL_OBJECT(DEVICE_LOCAL_GET_NODE_MANAGEMENT(local_device));
  auto* remote_node = FEATURE_REMOTE_OBJECT(DEVICE_REMOTE_GET_NODE_MANAGEMENT(remote));
  for (auto* check : {&semp_subscription_, &semp_binding_}) {
    const bool binding = check == &semp_binding_;
    if (check->status == SempRegistrationStatus::PENDING) continue;
    const char* kind = binding ? "binding" : "subscription";
    if (local_node == nullptr || remote_node == nullptr) {
      check->status = SempRegistrationStatus::FAILED;
      ESP_LOGW(TAG, "%s OSSHPCF %s verification failed: node management unavailable", instance_name(), kind);
      continue;
    }
    check->owner = this;
    check->remote = remote;
    check->server = server;
    check->generation = semp_gate_.generation();
    check->status = SempRegistrationStatus::PENDING;
    const EebusError request_err = FEATURE_LOCAL_READ_FROM_REMOTE(
        local_node, remote_node, check->function, nullptr, nullptr,
        [](const ReplyMessage* reply, const FeatureAddressType*, EebusError err, void* context) {
          auto* check = static_cast<SempRegistrationCheck*>(context);
          auto* self = check->owner;
          const bool binding = check->function == kFunctionTypeNodeManagementBindingData;
          const char* kind = binding ? "binding" : "subscription";
          if (!self->connected_) {
            check->status = SempRegistrationStatus::DISCONNECTED;
            return;
          }
          if (!self->semp_gate_.available() || check->generation != self->semp_gate_.generation()) {
            check->status = SempRegistrationStatus::UNKNOWN;
            if (self->semp_gate_.available()) self->semp_subscribe_pending_ = true;
            ESP_LOGW(TAG, "%s OSSHPCF %s verification discarded: capability changed", self->instance_name(), kind);
            return;
          }
          if (err != kEebusErrorOk || reply == nullptr || reply->function_data == nullptr ||
              reply->function_type != check->function || reply->device_remote != check->remote) {
            check->status = SempRegistrationStatus::FAILED;
            ESP_LOGW(TAG, "%s OSSHPCF %s verification failed: err=%d", self->instance_name(), kind, (int)err);
            return;
          }
          const auto* entities = DEVICE_REMOTE_GET_ENTITIES(reply->device_remote);
          FeatureRemoteObject* current_server = nullptr;
          for (size_t index = 0; entities && index < VectorGetSize(entities); ++index) {
            auto* entity = static_cast<EntityRemoteObject*>(VectorGetElement(entities, index));
            if (!entity) continue;
            auto* candidate = ENTITY_REMOTE_GET_FEATURE_WITH_TYPE_AND_ROLE(
                entity, kFeatureTypeTypeSmartEnergyManagementPs, kRoleTypeServer);
            if (candidate == check->server) current_server = candidate;
          }
          if (!current_server) {
            check->status = SempRegistrationStatus::UNKNOWN;
            ESP_LOGW(TAG, "%s OSSHPCF %s verification failed: SEMP server removed", self->instance_name(), kind);
            return;
          }
          const auto* client_address = FEATURE_GET_ADDRESS(FEATURE_OBJECT(self->local_semp_feature_));
          const auto* server_address = FEATURE_GET_ADDRESS(FEATURE_OBJECT(current_server));
          const auto* table_device = DEVICE_GET_ADDRESS(DEVICE_OBJECT(reply->device_remote));
          const auto verify_entries = [&](const auto* table, size_t count) {
            const bool present = semp_registration_present(table, count, client_address, server_address, table_device);
            check->status = present ? SempRegistrationStatus::CONFIRMED : SempRegistrationStatus::ABSENT;
            const char* feature_type = ModelFeatureTypeToString(FEATURE_GET_TYPE(FEATURE_OBJECT(current_server)));
            if (present) {
              for (size_t index = 0; table && index < count; ++index) {
                const auto* entry = table[index];
                if (!entry || !semp_address_equal(entry->client_address, client_address, table_device) ||
                    !semp_address_equal(entry->server_address, server_address, table_device)) continue;
                ESP_LOGI(TAG, "%s OSSHPCF %s verified: present=true entries=%zu msg_ref=%llu feature_type=%s client={%s} server={%s}",
                         self->instance_name(), kind, count, (unsigned long long)reply->msg_cnt_ref,
                         feature_type ? feature_type : "unknown",
                         semp_address_description(entry->client_address, table_device).c_str(),
                         semp_address_description(entry->server_address, table_device).c_str());
                break;
              }
            } else {
              ESP_LOGW(TAG, "%s OSSHPCF %s verified: present=false entries=%zu msg_ref=%llu array=%s feature_type=%s; expected client={%s} server={%s}",
                       self->instance_name(), kind, count, (unsigned long long)reply->msg_cnt_ref,
                       table ? "present" : "null", feature_type ? feature_type : "unknown",
                       semp_address_description(client_address).c_str(), semp_address_description(server_address).c_str());
            }
            for (size_t index = 0; table && index < count && index < 16; ++index) {
              const auto* entry = table[index];
              const auto* actual_client = entry ? entry->client_address : nullptr;
              const auto* actual_server = entry ? entry->server_address : nullptr;
              ESP_LOGD(TAG, "%s OSSHPCF %s entry[%zu] client: %s comparison=%s", self->instance_name(), kind, index,
                       semp_address_description(actual_client, table_device).c_str(),
                       semp_address_match_reason(actual_client, client_address, table_device));
              ESP_LOGD(TAG, "%s OSSHPCF %s entry[%zu] server: %s comparison=%s", self->instance_name(), kind, index,
                       semp_address_description(actual_server, table_device).c_str(),
                       semp_address_match_reason(actual_server, server_address, table_device));
            }
            if (count > 16)
              ESP_LOGD(TAG, "%s OSSHPCF %s table logging truncated: shown=16 total=%zu; matching checks all entries",
                       self->instance_name(), kind, count);
          };
          if (binding) {
            const auto* data = static_cast<const NodeManagementBindingDataType*>(reply->function_data);
            verify_entries(data->binding_entry, data->binding_entry_size);
          } else {
            const auto* data = static_cast<const NodeManagementSubscriptionDataType*>(reply->function_data);
            verify_entries(data->subscription_entry, data->subscription_entry_size);
          }
        }, check);
    if (request_err != kEebusErrorOk) {
      check->status = SempRegistrationStatus::FAILED;
      ESP_LOGW(TAG, "%s OSSHPCF %s verification failed: send_err=%d", instance_name(), kind, (int)request_err);
    }
  }
}

void EebusEgComponent::clear_semp_registrations_() {
  if (!service_ || !local_semp_feature_) return;
  auto* local_device = EEBUS_SERVICE_GET_LOCAL_DEVICE(service_);
  if (!local_device) return;
  auto* remote = DEVICE_LOCAL_GET_REMOTE_DEVICE_WITH_SKI(local_device, remote_ski_.c_str());
  if (!remote) return;
  const auto* entities = DEVICE_REMOTE_GET_ENTITIES(remote);
  for (size_t index = 0; entities && index < VectorGetSize(entities); ++index) {
    auto* entity = static_cast<EntityRemoteObject*>(VectorGetElement(entities, index));
    if (!entity) continue;
    FeatureInfoClient client;
    if (FeatureInfoClientConstruct(&client, kFeatureTypeTypeSmartEnergyManagementPs, local_entity_, entity) != kEebusErrorOk)
      continue;
    const EebusError unbind_err = HasBinding(&client) ? Unbind(&client) : kEebusErrorOk;
    const EebusError unsubscribe_err = HasSubscription(&client) ? Unsubscribe(&client) : kEebusErrorOk;
    ESP_LOGW(TAG, "%s OSSHPCF cleanup: unbind_send_err=%d unsubscribe_send_err=%d", instance_name(),
             (int)unbind_err, (int)unsubscribe_err);
  }
  for (auto* check : {&semp_subscription_, &semp_binding_}) {
    if (check->status != SempRegistrationStatus::PENDING) check->status = SempRegistrationStatus::UNKNOWN;
  }
}

void EebusEgComponent::subscribe_semp_() {
  if (!connected_ || !semp_gate_.available()) return;
  if (semp_read_status_ == SempReadStatus::PENDING) return;
  semp_registration_retry_.record_attempt(semp_gate_.generation(), millis());
  semp_read_status_ = SempReadStatus::FAILED;
  if (!local_semp_feature_ || !service_ || remote_ski_.empty()) {
    ESP_LOGW(TAG, "%s OSSHPCF read unavailable: client not ready", instance_name());
    return;
  }

  DeviceLocalObject* local_dev = EEBUS_SERVICE_GET_LOCAL_DEVICE(service_);
  if (!local_dev) {
    ESP_LOGW(TAG, "%s OSSHPCF read unavailable: local device missing", instance_name());
    return;
  }

  DeviceRemoteObject* remote_dev = DEVICE_LOCAL_GET_REMOTE_DEVICE_WITH_SKI(local_dev, remote_ski_.c_str());
  if (!remote_dev) {
    ESP_LOGW(TAG, "%s OSSHPCF subscribe: remote device not found (SKI=%s)", instance_name_.c_str(), remote_ski_.c_str());
    return;
  }

  const Vector* entities = DEVICE_REMOTE_GET_ENTITIES(remote_dev);
  size_t n = entities ? VectorGetSize(entities) : 0;
  for (size_t i = 0; i < n; i++) {
    auto* ent = static_cast<EntityRemoteObject*>(VectorGetElement(entities, i));
    if (!ent) continue;
    FeatureRemoteObject* semp = ENTITY_REMOTE_GET_FEATURE_WITH_TYPE_AND_ROLE(
        ent, kFeatureTypeTypeSmartEnergyManagementPs, kRoleTypeServer);
    if (!semp) continue;
    FeatureInfoClient client;
    EebusError construct_err = FeatureInfoClientConstruct(
        &client, kFeatureTypeTypeSmartEnergyManagementPs, local_entity_, ent);
    if (construct_err != kEebusErrorOk) {
      ESP_LOGW(TAG, "%s OSSHPCF: SEMP client setup failed err=%d", instance_name_.c_str(),
               (int) construct_err);
      continue;
    }

    EebusError subscribe_err = kEebusErrorOk;
    if (!HasSubscription(&client) || semp_subscription_.status == SempRegistrationStatus::ABSENT) {
      subscribe_err = Subscribe(&client);
      if (subscribe_err == kEebusErrorOk)
        ESP_LOGI(TAG, "%s OSSHPCF subscription request: result=sent err=0", instance_name());
      else
        ESP_LOGW(TAG, "%s OSSHPCF subscription request: result=failed err=%d", instance_name(), (int)subscribe_err);
    }
    EebusError binding_err = kEebusErrorOk;
    if (!HasBinding(&client) || semp_binding_.status == SempRegistrationStatus::ABSENT) {
      binding_err = Bind(&client);
      if (binding_err == kEebusErrorOk)
        ESP_LOGI(TAG, "%s OSSHPCF binding request: result=sent err=0", instance_name());
      else
        ESP_LOGW(TAG, "%s OSSHPCF binding request: result=failed err=%d", instance_name(), (int)binding_err);
    }
    verify_semp_registrations_(remote_dev, semp);
    semp_read_status_ = SempReadStatus::PENDING;
    semp_read_generation_ = semp_gate_.generation();
    EebusError read_err = FEATURE_LOCAL_READ_FROM_REMOTE(
      client.local_feature, client.remote_feature,
      kFunctionTypeSmartEnergyManagementPsData, nullptr, nullptr,
      [](const ReplyMessage* reply, const FeatureAddressType*, EebusError err, void* context) {
        auto* self = static_cast<EebusEgComponent*>(context);
        if (!self->connected_) return;
        if (!self->semp_gate_.available() || self->semp_read_generation_ != self->semp_gate_.generation()) {
          self->semp_read_status_ = self->semp_gate_.available() ? SempReadStatus::IDLE : SempReadStatus::UNAVAILABLE;
          if (self->semp_gate_.available()) self->semp_subscribe_pending_ = true;
          ESP_LOGW(TAG, "%s OSSHPCF read reply discarded: capability changed", self->instance_name());
          return;
        }
        if (err != kEebusErrorOk || reply == nullptr || reply->function_data == nullptr ||
            reply->function_type != kFunctionTypeSmartEnergyManagementPsData) {
          auto expected = SempReadStatus::PENDING;
          self->semp_read_status_.compare_exchange_strong(expected,
              err == kEebusErrorTime ? SempReadStatus::TIMEOUT : SempReadStatus::FAILED);
          ESP_LOGW(TAG, "%s OSSHPCF read %s: err=%d msg_ref=%llu", self->instance_name(),
                   err == kEebusErrorTime ? "timeout" : "failed", (int) err,
                   reply ? (unsigned long long) reply->msg_cnt_ref : 0ULL);
          return;
        }
        const auto* data = static_cast<const SmartEnergyManagementPsDataType*>(reply->function_data);
        auto expected = SempReadStatus::PENDING;
        self->semp_read_status_.compare_exchange_strong(expected,
            data->alternatives_size == 0 ? SempReadStatus::EMPTY : SempReadStatus::RECEIVED);
        ESP_LOGI(TAG, "%s OSSHPCF read reply: msg_ref=%llu function=smartEnergyManagementPsData alternatives=%u",
                 self->instance_name(), (unsigned long long) reply->msg_cnt_ref,
               (unsigned) data->alternatives_size);
      }, this);
    if (read_err != kEebusErrorOk)
      semp_read_status_ = SempReadStatus::FAILED;
    if (subscribe_err != kEebusErrorOk || binding_err != kEebusErrorOk || read_err != kEebusErrorOk)
      ESP_LOGW(TAG, "%s OSSHPCF setup: entity=%zu subscription_send_err=%d binding_send_err=%d read_err=%d",
               instance_name_.c_str(), i, (int)subscribe_err, (int)binding_err, (int)read_err);
    return;
  }
  ESP_LOGW(TAG, "%s OSSHPCF: no SEMP server feature found on remote device (%zu entities)", instance_name_.c_str(), n);
}

void EebusEgComponent::on_entity_connect(const EntityAddressType* addr) {
  if (remote_ski_.empty()) {
    /* SKI-first rule: a legitimate pairing always completes SHIP DataExchange
     * (which sets remote_ski_) before any SPINE entity appears. An entity
     * connect without a paired SKI is a foreign or premature session — never
     * adopt it as our device. */
    ESP_LOGD(TAG, "%s: entity connect without paired SKI ignored", instance_name_.c_str());
    return;
  }
  /* Entity connects arrive from every device whose SHIP session reaches the SPINE
   * layer — including foreign devices probing this port (the WP gateway connects to
   * all EG instances). Accept only entities belonging to the paired device; a foreign
   * entity would overwrite remote_entity_addr_ and all subsequent limit writes,
   * failsafe writes and MPC readings would go to / come from the wrong device. */
  if (!remote_ski_.empty() && service_ && addr && addr->device && addr->device[0] != '\0') {
    DeviceLocalObject* local_dev = EEBUS_SERVICE_GET_LOCAL_DEVICE(service_);
    DeviceRemoteObject* paired_dev = local_dev
        ? DEVICE_LOCAL_GET_REMOTE_DEVICE_WITH_SKI(local_dev, remote_ski_.c_str()) : nullptr;
    const char* paired_addr = paired_dev ? DEVICE_GET_ADDRESS(DEVICE_OBJECT(paired_dev)) : nullptr;
    if (paired_addr && paired_addr[0] != '\0' && strcmp(paired_addr, addr->device) != 0) {
      ESP_LOGW(TAG, "%s: entity connect from foreign device %s ignored (paired device: %s)",
               instance_name_.c_str(), addr->device, paired_addr);
      return;
    }
  }
  ESP_LOGI(TAG, "%s entity connected", instance_name_.c_str());
  connected_          = true;
  heartbeat_alarm_    = false;
  connected_since_ms_ = millis();
  have_remote_entity_ = true;
  if (addr) {
    remote_entity_addr_ = *addr;
    remote_spine_addr_  = addr->device ? addr->device : "";
  }
  pairing_state_      = "Verbunden";
  failsafe_set_ = false;
  failsafe_read_ready_ = 0;
  failsafe_read_requested_ = false;
  failsafe_precheck_pending_ = true;
  failsafe_retry_ms_ = connected_since_ms_ + 5000;
  uc_dump_at_ms_      = millis() + 5000;
  publish_supported_use_cases_();

  for (auto* t : connected_triggers_) t->trigger();
}

void EebusEgComponent::on_entity_disconnect(const EntityAddressType* /*addr*/) {
  if (!connected_ && !have_remote_entity_) return;  /* guard: SPINE and SHIP both fire disconnect */
  ESP_LOGW(TAG, "%s entity disconnected", instance_name_.c_str());
  connected_          = false;
  mpc_connected_      = false;
  last_heartbeat_ms_  = 0;
  have_remote_entity_ = false;
  active_limit_w_          = 0.0f;  /* WP applies its own failsafe while disconnected — we don't control it */
  active_limit_confirmed_  = false;
  current_power_updated_ms_ = 0;
  current_power_w_         = 0.0f;  /* stale reading no longer valid */
  pending_limit_w_         = -1.0f;
  limit_readback_ready_    = false;
  uc_dump_at_ms_           = 0;
  remote_uc_seen_          = {};
  publish_supported_use_cases_();
  remote_spine_addr_       = {};
  semp_subscribe_pending_  = false;
  semp_read_status_        = SempReadStatus::DISCONNECTED;
  semp_subscription_.status = SempRegistrationStatus::DISCONNECTED;
  semp_binding_.status = SempRegistrationStatus::DISCONNECTED;
  semp_gate_.reset();
  semp_cleanup_pending_ = false;
  pairing_state_      = remote_ski_.empty() ? "Inaktiv" : "Getrennt — suche Gerät...";
  /* Re-announce mDNS so the remote device reconnects immediately (eebus-go: checkAutoReannounce on disconnect) */
  set_mdns_register(false);

  /* Do NOT stop the heartbeat on disconnect — eebus-go never stops it.
   * Keeping it running ensures the feature data is always fresh for the
   * next time the remote device connects and subscribes. */

  for (auto* t : disconnected_triggers_) t->trigger();
}

void EebusEgComponent::on_power_limit_ack(float watts, bool active) {
  active_limit_w_ = active && std::isfinite(watts) ? watts : 0.0f;
  if (pending_limit_w_ >= 0.0f && !lpc_limit_matches(pending_limit_w_, watts, active, pending_limit_active_)) {
    active_limit_confirmed_ = false;
    ESP_LOGD(TAG, "%s LPC state %.0f W active=%s does not confirm pending %.0f W",
             instance_name_.c_str(), watts, active ? "yes" : "no", pending_limit_w_);
    return;
  }
  if (active) {
    ESP_LOGD(TAG, "%s ACK limit %.0f W active=yes", instance_name_.c_str(), watts);
    active_limit_w_ = watts;
  } else {
    ESP_LOGD(TAG, "%s ACK limit cleared (active=no)", instance_name_.c_str());
    active_limit_w_ = 0.0f;
  }
  pending_limit_w_ = -1.0f;  /* ACK received — cancel any pending retry */
  active_limit_confirmed_ = active && std::isfinite(watts) && watts >= 0.0f;
}

void EebusEgComponent::on_mpc_measurement(float watts) {
  current_power_w_ = watts;
  current_power_updated_ms_ = millis();
  for (auto* t : power_triggers_) t->trigger(watts);
}

/* =========================================================================
 * NVS certificate helpers
 * ====================================================================== */

bool EebusEgComponent::store_cert_nvs_(
    const uint8_t* c, size_t cl, const uint8_t* k, size_t kl)
{
  nvs_handle_t h;
  if (nvs_open(nvs_ns_.c_str(), NVS_READWRITE, &h) != ESP_OK) return false;
  bool ok = (nvs_set_blob(h, NVS_KEY_CERT, c, cl) == ESP_OK) &&
            (nvs_set_blob(h, NVS_KEY_KEY,  k, kl) == ESP_OK) &&
            (nvs_commit(h) == ESP_OK);
  nvs_close(h);
  return ok;
}

bool EebusEgComponent::load_cert_nvs_(
    uint8_t** c, size_t* cl, uint8_t** k, size_t* kl)
{
  nvs_handle_t h;
  if (nvs_open(nvs_ns_.c_str(), NVS_READONLY, &h) != ESP_OK) return false;
  size_t clen = 0, klen = 0;
  bool ok = false;
  do {
    if (nvs_get_blob(h, NVS_KEY_CERT, nullptr, &clen) != ESP_OK || clen == 0) break;
    if (nvs_get_blob(h, NVS_KEY_KEY,  nullptr, &klen) != ESP_OK || klen == 0) break;
    *c = (uint8_t*)malloc(clen); *k = (uint8_t*)malloc(klen);
    if (!*c || !*k) { free(*c); *c = nullptr; free(*k); *k = nullptr; break; }
    if (nvs_get_blob(h, NVS_KEY_CERT, *c, &clen) != ESP_OK) break;
    if (nvs_get_blob(h, NVS_KEY_KEY,  *k, &klen) != ESP_OK) break;
    *cl = clen; *kl = klen; ok = true;
  } while (false);
  nvs_close(h);
  if (!ok) { free(*c); free(*k); *c = *k = nullptr; }
  return ok;
}

void EebusEgComponent::save_remote_ski_nvs_(const char* ski) {
  if (!ski) return;
  /* Allow empty string to clear NVS; reject "unknown" and suspiciously short strings */
  if (strlen(ski) > 0 && (strcmp(ski, "unknown") == 0 || strlen(ski) < 20)) {
    ESP_LOGW(TAG, "save_remote_ski_nvs_: ignoring invalid SKI '%s'", ski);
    return;
  }
  nvs_handle_t h;
  if (nvs_open(nvs_ns_.c_str(), NVS_READWRITE, &h) != ESP_OK) return;
  if (ski[0] == '\0') {
    nvs_erase_key(h, NVS_KEY_SKI);
  } else {
    nvs_set_str(h, NVS_KEY_SKI, ski);
  }
  nvs_commit(h);
  nvs_close(h);
}

std::string EebusEgComponent::load_remote_ski_nvs_() {
  nvs_handle_t h;
  if (nvs_open(nvs_ns_.c_str(), NVS_READONLY, &h) != ESP_OK) return {};
  size_t len = 0;
  std::string result;
  if (nvs_get_str(h, NVS_KEY_SKI, nullptr, &len) == ESP_OK && len > 1) {
    result.resize(len);
    nvs_get_str(h, NVS_KEY_SKI, &result[0], &len);
    result.resize(len - 1);  /* strip NUL terminator included in len */
  }
  nvs_close(h);
  return result;
}

bool EebusEgComponent::load_or_generate_cert_(
    uint8_t** cert_out, size_t* cl_out,
    uint8_t** key_out,  size_t* kl_out)
{
  /* All large buffers and mbedtls contexts are heap-allocated to avoid overflowing
   * the 8 KB task stack when this function is called from setup(). */
  static const size_t KEY_BUF_SZ  = 2048;
  static const size_t CERT_BUF_SZ = 4096;

  auto* pk      = (mbedtls_pk_context*)      malloc(sizeof(mbedtls_pk_context));
  auto* crt     = (mbedtls_x509write_cert*)  malloc(sizeof(mbedtls_x509write_cert));
  auto* entropy = (mbedtls_entropy_context*) malloc(sizeof(mbedtls_entropy_context));
  auto* drbg    = (mbedtls_ctr_drbg_context*)malloc(sizeof(mbedtls_ctr_drbg_context));
  auto* key_buf = (uint8_t*)malloc(KEY_BUF_SZ);
  auto* cert_buf= (uint8_t*)malloc(CERT_BUF_SZ);

  if (!pk || !crt || !entropy || !drbg || !key_buf || !cert_buf) {
    ESP_LOGE(TAG, "%s: OOM in cert generation", instance_name_.c_str());
    free(pk); free(crt); free(entropy); free(drbg); free(key_buf); free(cert_buf);
    return false;
  }
  memset(key_buf,  0, KEY_BUF_SZ);
  memset(cert_buf, 0, CERT_BUF_SZ);

  mbedtls_pk_init(pk);
  mbedtls_x509write_crt_init(crt);
  mbedtls_entropy_init(entropy);
  mbedtls_ctr_drbg_init(drbg);

  bool ok = false;
  do {
    const char* pers = "eebus_wp_eg";
    if (mbedtls_ctr_drbg_seed(drbg, mbedtls_entropy_func, entropy,
                               (const unsigned char*)pers, strlen(pers)) != 0) break;
    if (mbedtls_pk_setup(pk, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)) != 0) break;
    /* ECC key generation takes 2-4 s on ESP32 — reset WDT before and after */
    esp_task_wdt_reset();
    int keygen_ret = mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(*pk),
                                          mbedtls_ctr_drbg_random, drbg);
    esp_task_wdt_reset();
    if (keygen_ret != 0) break;

    int key_len = mbedtls_pk_write_key_der(pk, key_buf, KEY_BUF_SZ);
    if (key_len <= 0) break;
    uint8_t* key_p = key_buf + KEY_BUF_SZ - key_len;

    char cn_buf[64];
    snprintf(cn_buf, sizeof(cn_buf), "CN=%s-%s,O=%s,C=DE",
             device_model_.c_str(), instance_name_.c_str(), device_brand_.c_str());
    mbedtls_x509write_crt_set_subject_key(crt, pk);
    mbedtls_x509write_crt_set_issuer_key(crt, pk);
    if (mbedtls_x509write_crt_set_subject_name(crt, cn_buf) != 0) break;
    if (mbedtls_x509write_crt_set_issuer_name(crt, cn_buf) != 0) break;
    mbedtls_x509write_crt_set_version(crt, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(crt, MBEDTLS_MD_SHA256);
    uint8_t serial_bytes[] = {0x01};
    mbedtls_x509write_crt_set_serial_raw(crt, serial_bytes, sizeof(serial_bytes));
    mbedtls_x509write_crt_set_validity(crt, "20250101000000", "20350101000000");

    /* Compute SHA-1 of raw EC public key point for SubjectKeyIdentifier.
     * Use mbedtls_sha1_context directly — avoids the PSA/mbedtls_md path used by
     * mbedtls_x509write_crt_set_subject_key_identifier which can silently fail and
     * generate a cert without an SKI extension, causing TlsCertificateParseX509KeyPair
     * to reject it (openeebus CheckSki() requires the extension to be present). */
    uint8_t pk_pt[100]; uint8_t* pk_pt_p = pk_pt + sizeof(pk_pt);
    int pk_pt_len = mbedtls_pk_write_pubkey(&pk_pt_p, pk_pt, pk);
    if (pk_pt_len <= 0) break;
    uint8_t ski_hash[20];
    {
      mbedtls_sha1_context sha1;
      mbedtls_sha1_init(&sha1);
      mbedtls_sha1_starts(&sha1);
      mbedtls_sha1_update(&sha1, pk_pt_p, (size_t)pk_pt_len);
      mbedtls_sha1_finish(&sha1, ski_hash);
      mbedtls_sha1_free(&sha1);
    }
    /* SubjectKeyIdentifier value: OCTET STRING (04 14) wrapping the 20-byte SHA-1 */
    uint8_t ski_ext[22] = {0x04, 0x14};
    memcpy(ski_ext + 2, ski_hash, 20);
    if (mbedtls_x509write_crt_set_extension(crt,
            MBEDTLS_OID_SUBJECT_KEY_IDENTIFIER,
            MBEDTLS_OID_SIZE(MBEDTLS_OID_SUBJECT_KEY_IDENTIFIER),
            0, ski_ext, sizeof(ski_ext)) != 0) break;
    /* AuthorityKeyIdentifier for self-signed cert: SEQUENCE { [0] IMPLICIT keyIdentifier } */
    uint8_t aki_ext[24] = {0x30, 0x16, 0x80, 0x14};
    memcpy(aki_ext + 4, ski_hash, 20);
    if (mbedtls_x509write_crt_set_extension(crt,
            MBEDTLS_OID_AUTHORITY_KEY_IDENTIFIER,
            MBEDTLS_OID_SIZE(MBEDTLS_OID_AUTHORITY_KEY_IDENTIFIER),
            0, aki_ext, sizeof(aki_ext)) != 0) break;

    int cert_len = mbedtls_x509write_crt_der(crt, cert_buf, CERT_BUF_SZ,
                                              mbedtls_ctr_drbg_random, drbg);
    if (cert_len <= 0) break;
    uint8_t* cert_p = cert_buf + CERT_BUF_SZ - cert_len;

    *cert_out = (uint8_t*)malloc((size_t)cert_len);
    *key_out  = (uint8_t*)malloc((size_t)key_len);
    if (!*cert_out || !*key_out) { free(*cert_out); free(*key_out); *cert_out = *key_out = nullptr; break; }
    memcpy(*cert_out, cert_p, (size_t)cert_len); *cl_out = (size_t)cert_len;
    memcpy(*key_out,  key_p,  (size_t)key_len);  *kl_out = (size_t)key_len;

    /* Persist to NVS — best-effort; service starts from memory even if this fails */
    store_cert_nvs_(cert_p, (size_t)cert_len, key_p, (size_t)key_len);

    ok = true;
  } while (false);

  mbedtls_pk_free(pk);
  mbedtls_x509write_crt_free(crt);
  mbedtls_entropy_free(entropy);
  mbedtls_ctr_drbg_free(drbg);
  free(pk); free(crt); free(entropy); free(drbg); free(key_buf); free(cert_buf);
  return ok;
}

/* =========================================================================
 * start_eebus_service_() — correct pattern from openeebus examples/hems
 * ====================================================================== */

bool EebusEgComponent::start_eebus_service_(
    const uint8_t* cert_der, size_t cert_len,
    const uint8_t* key_der,  size_t key_len)
{
  /* Parse TLS certificate */
  TlsCertificateObject* tls_cert = TlsCertificateParseX509KeyPair(
      (const char*)cert_der, cert_len, (const char*)key_der, key_len);
  if (!tls_cert) { ESP_LOGE(TAG, "TlsCertificateParse failed"); return false; }

  const char* local_ski = TLS_CERTIFICATE_GET_SKI(tls_cert);
  if (local_ski) {
    local_ski_ = local_ski;
  } else {
    /* Fallback: TLS_CERTIFICATE_GET_SKI returned null (unusual for correctly generated certs).
     * Compute SKI directly from the cert's public key via mbedtls. */
    mbedtls_x509_crt crt_fb;
    mbedtls_x509_crt_init(&crt_fb);
    if (mbedtls_x509_crt_parse_der(&crt_fb, cert_der, cert_len) == 0) {
      uint8_t pk_buf[100]; uint8_t* pk_p = pk_buf + sizeof(pk_buf);
      int pk_len = mbedtls_pk_write_pubkey(&pk_p, pk_buf, &crt_fb.pk);
      if (pk_len > 0) {
        uint8_t sha[20];
        mbedtls_sha1_context sha1;
        mbedtls_sha1_init(&sha1);
        mbedtls_sha1_starts(&sha1);
        mbedtls_sha1_update(&sha1, pk_p, (size_t)pk_len);
        mbedtls_sha1_finish(&sha1, sha);
        mbedtls_sha1_free(&sha1);
        char ski_hex[41];
        for (int i = 0; i < 20; i++) snprintf(ski_hex + 2 * i, 3, "%02x", sha[i]);
        ski_hex[40] = '\0';
        local_ski_ = ski_hex;
        ESP_LOGW(TAG, "%s: TLS_CERTIFICATE_GET_SKI null — mbedtls fallback SKI: %s",
                 instance_name_.c_str(), ski_hex);
      }
    }
    mbedtls_x509_crt_free(&crt_fb);
  }
  ESP_LOGI(TAG, "%s local SKI: %s", instance_name_.c_str(), local_ski_.c_str());

  /* Build service config — ship_id must be unique per instance so the WP does
   * not auto-trust EG2 because its SHIP ID matches EG1's paired identity.
   * Parse instance_name_ ("EG1" → "HEMS-EG-01", "EG2" → "HEMS-EG-02"). */
  std::string _ship_prefix;
  int _ship_num = 0;
  for (char c : instance_name_) {
    if (std::isdigit((unsigned char)c)) _ship_num = _ship_num * 10 + (c - '0');
    else _ship_prefix += c;
  }
  if (_ship_num == 0) _ship_num = 1;
  char _ship_id_buf[32];
  snprintf(_ship_id_buf, sizeof(_ship_id_buf), "HEMS-%s-%02d", _ship_prefix.c_str(), _ship_num);
  std::string ship_id(_ship_id_buf);
  EebusServiceConfig* cfg = EebusServiceConfigCreate(
      "DIY",
      device_brand_.c_str(),
      device_model_.c_str(),
      ship_id.c_str(),
      "EnergyManagementSystem",
      ship_port_);
  if (!cfg) { ESP_LOGE(TAG, "EebusServiceConfigCreate failed"); return false; }

  EebusServiceConfigSetRegisterAutoAccept(cfg, false);  /* pairing requires explicit activation */

  /* Remember the mDNS service instance name the library will register —
   * needed for instance-qualified TXT updates (three _ship services share
   * one daemon; type-based lookups would hit the wrong instance). */
  mdns_instance_name_ = EebusServiceConfigGetMdnsServiceName(cfg);

  /* Set up ServiceReader vtable */
  SERVICE_READER_INTERFACE(&service_reader_) = &kServiceReaderMethods;
  service_reader_.self = this;

  service_ = EebusServiceCreate(cfg, "auto", tls_cert,
                                 SERVICE_READER_OBJECT(&service_reader_));
  EebusServiceConfigDelete(cfg);
  if (!service_) { ESP_LOGE(TAG, "EebusServiceCreate failed"); return false; }

  if (!remote_ski_.empty() && remote_ski_ != "unknown" && remote_ski_.length() >= 40) {
    EEBUS_SERVICE_REGISTER_REMOTE_SKI(service_, remote_ski_.c_str(), true);
    ESP_LOGI(TAG, "Registered remote %s SKI: %s", instance_name_.c_str(), remote_ski_.c_str());
  } else {
    if (!remote_ski_.empty()) {
      ESP_LOGW(TAG, "Ignoring invalid remote SKI from config: '%s'", remote_ski_.c_str());
      remote_ski_.clear();
    }
    ESP_LOGI(TAG, "%s no remote SKI — pairing mode must be activated explicitly", instance_name_.c_str());
  }
  pairing_mode_active_ = false;
  pairing_deadline_ms_ = 0;

  /* Get local SPINE device */
  DeviceLocalObject* device_local = EEBUS_SERVICE_GET_LOCAL_DEVICE(service_);
  if (!device_local) { ESP_LOGE(TAG, "GetLocalDevice failed"); return false; }

  /* Create local CEM entity with heartbeat timeout.
   * This is the critical step — without a proper entity the heartbeat
   * manager is never created and WP raises a connection fault. */
  uint32_t entity_id = 1;
  local_entity_ = EntityLocalCreate(
      device_local,
      kEntityTypeTypeCEM,      /* CEM = Controller Entity Manager (EG role) */
      &entity_id,
      1,
      kHeartbeatTimeoutSeconds /* ← drives the FreeRTOS heartbeat timer */
  );
  if (!local_entity_) { ESP_LOGE(TAG, "EntityLocalCreate failed"); return false; }

  /* Create EG/LPC use case against the entity (not the service) */
  EG_LP_LISTENER_INTERFACE(&eg_listener_) = &kEgListenerMethods;
  eg_listener_.self = this;

  eg_lpc_ = EgLpcUseCaseCreate(local_entity_, EG_LP_LISTENER_OBJECT(&eg_listener_));
  if (!eg_lpc_) { ESP_LOGE(TAG, "EgLpcUseCaseCreate failed"); return false; }

  /* MaMpc (Monitoring of Power Consumption): required so the WP can report its
   * power draw to the HEMS and shows "EEBus verbunden" on its own display.
   * The Go bridge (eebus-ha-bridge) registers this as its "Monitoring" use case. */
  MA_MPC_LISTENER_INTERFACE(&mpc_listener_) = &kMpcListenerMethods;
  mpc_listener_.self = this;
  ma_mpc_ = MaMpcUseCaseCreate(local_entity_, MA_MPC_LISTENER_OBJECT(&mpc_listener_));
  if (!ma_mpc_) { ESP_LOGW(TAG, "MaMpcUseCaseCreate failed — %s may not show EEBus verbunden", instance_name_.c_str()); }

  /* Add a local SmartEnergyManagementPs client feature so we can subscribe to the remote
   * Compressor entity's SEMP server when OSSHPCF use case is active. */
  local_semp_feature_ = ENTITY_LOCAL_ADD_FEATURE_WITH_TYPE_AND_ROLE(
      local_entity_, kFeatureTypeTypeSmartEnergyManagementPs, kRoleTypeClient);
  if (!local_semp_feature_)
    ESP_LOGW(TAG, "SEMP client feature init failed — OSSHPCF data unavailable");
  else
    FEATURE_LOCAL_SET_FUNCTION_OPERATIONS(local_semp_feature_, kFunctionTypeSmartEnergyManagementPsData, true, false);
  ESP_LOGI(TAG, "%s OSSHPCF setup: diagnostic SEMP client; CEM use case not advertised; subscription/binding await remote HPCF; control commands disabled",
           instance_name());

  /* Register entity with device so it is advertised via SPINE/mDNS */
  DEVICE_LOCAL_ADD_ENTITY(device_local, local_entity_);

  /* Subscribe so remote SPINE announcements appear in log under tag "eebus" */
  EVENTS_SUBSCRIBE(
      DEVICE_LOCAL_GET_EVENTS_MANAGER(device_local),
      kEventHandlerLevelApplication,
      spine_event_handler,
      this);

  /* Service start is deferred to refresh_heartbeat() (called on the first
   * on_time_sync event from SNTP or HA).  This guarantees the remote device cannot
   * subscribe while the stored DeviceDiagnosis heartbeat data still carries
   * an epoch timestamp — the root cause of its persistent "no connection"
   * display state. */
  ESP_LOGI(TAG, "EEBus %s setup complete — awaiting time sync before service start", instance_name_.c_str());
  return true;
}

/* =========================================================================
 * Pairing management
 * ====================================================================== */

void EebusEgComponent::on_ship_data_exchange_(const char* ski) {
  ESP_LOGW(TAG, "%s data exchange active — SKI persisted: %s", instance_name_.c_str(), ski);
  if (pairing_mode_active_) {
    pairing_mode_active_ = false;
    pairing_deadline_ms_ = 0;
    if (service_) EEBUS_SERVICE_SET_PAIRING_POSSIBLE(service_, false);
    set_mdns_register(false);
    ESP_LOGW(TAG, "%s: mDNS: register TXT -> false (data exchange active)", instance_name_.c_str());
    ESP_LOGW(TAG, "%s pairing mode exited after successful connection", instance_name_.c_str());
  }
}

void EebusEgComponent::enter_pairing_mode() {
  ESP_LOGW(TAG, "%s pairing mode activated (window: %u s)", instance_name_.c_str(), kPairingWindowMs / 1000);
  pairing_mode_active_ = true;
  pairing_deadline_ms_ = millis() + kPairingWindowMs;
  if (!service_started_ && service_ && time_synced_) {
    service_started_ = true;
    EEBUS_SERVICE_START(service_);
    ESP_LOGI(TAG, "%s service started on pairing mode activation", instance_name_.c_str());
  }
  if (service_) EEBUS_SERVICE_SET_PAIRING_POSSIBLE(service_, true);
  /* immediate first advert; loop() repeats every 5 s while pairing window is open */
  set_mdns_register(true);
  pairing_advert_at_ms_ = millis() + 5000;
  pairing_state_ = "Pairing-Modus aktiv — warte auf Verbindung...";
}

void EebusEgComponent::set_mdns_register(bool val) {
  if (mdns_instance_name_.empty()) {
    ESP_LOGW(TAG, "%s: mDNS: register TXT skipped — service not created yet", instance_name_.c_str());
    return;
  }
  /* Instance-qualified: three _ship services share one mDNS daemon; the
   * type-based mdns_service_txt_item_set() would update the first match,
   * i.e. potentially another instance's record. hostname=NULL = local host. */
  esp_err_t err = mdns_service_txt_item_set_for_host(
      mdns_instance_name_.c_str(), "_ship", "_tcp", nullptr,
      "register", val ? "true" : "false");
  ESP_LOGW(TAG, "%s: mDNS: register TXT -> %s (%s, err=%d)", instance_name_.c_str(),
           val ? "true" : "false", mdns_instance_name_.c_str(), (int)err);
}

void EebusEgComponent::reject_reconnect(const char* ski) {
  ESP_LOGW(TAG, "%s: rejecting reconnect from unregistered device %s (pairing mode off)",
           instance_name_.c_str(), ski);
  if (service_) EEBUS_SERVICE_CANCEL_PAIRING_WITH_SKI(service_, ski);
}

void EebusEgComponent::forget_pairing() {
  ESP_LOGW(TAG, "%s: pairing cleared", instance_name_.c_str());
  std::string old_ski = remote_ski_;
  save_remote_ski_nvs_("");
  remote_ski_.clear();
  device_label_.clear();

  // Tear down the SHIP session before clearing connected_ so the SPINE
  // disconnect callback (on_entity_disconnect) can still fire and run triggers.
  if (service_ && !old_ski.empty()) {
    EEBUS_SERVICE_UNREGISTER_REMOTE_SKI(service_, old_ski.c_str());
    EEBUS_SERVICE_CANCEL_PAIRING_WITH_SKI(service_, old_ski.c_str());
  }

  // Fire disconnect triggers if there was a live connection; on_entity_disconnect()
  // guards on connected_==true so we must fire before clearing it.
  if (connected_) {
    for (auto* t : disconnected_triggers_) t->trigger();
  }

  connected_           = false;
  mpc_connected_       = false;
  last_heartbeat_ms_   = 0;
  have_remote_entity_  = false;
  active_limit_w_      = 0.0f;
  active_limit_confirmed_ = false;
  current_power_updated_ms_ = 0;
  current_power_w_     = 0.0f;
  pending_limit_w_     = -1.0f;
  limit_readback_ready_ = false;
  uc_dump_at_ms_       = 0;
  remote_uc_seen_      = {};
  remote_spine_addr_   = {};
  semp_subscribe_pending_ = false;
  semp_read_status_    = SempReadStatus::DISCONNECTED;
  semp_gate_.reset();
  semp_cleanup_pending_ = false;
  semp_subscription_.status = SempRegistrationStatus::DISCONNECTED;
  semp_binding_.status = SempRegistrationStatus::DISCONNECTED;
  failsafe_set_        = false;
  heartbeat_alarm_     = false;
  pairing_state_       = "Inaktiv";
}

void EebusEgComponent::refresh_heartbeat() {
  if (!eg_lpc_) return;
  if (!time_synced_) {
    time_synced_ = true;
    // Prime the heartbeat timestamp so data is ready when the service starts and a
    // subscriber connects. Only needed when there is a reason to start the service.
    if (!remote_ski_.empty() || pairing_mode_active_) {
      EgLpcStartHeartbeat(eg_lpc_);
    }
  }
  if (!service_started_ && service_ && (!remote_ski_.empty() || pairing_mode_active_)) {
    service_started_ = true;
    /* Startup announcement logged here (after time sync) so esphome logs captures it */
    ESP_LOGD("eebus", "SPINE local: device=EnergyManagementSystem entity=CEM(id=1) heartbeat=%us",
             kHeartbeatTimeoutSeconds);
    ESP_LOGD("eebus", "SPINE local use-case: actor=EnergyGuard(9) useCase=limitationOfPowerConsumption(14) [EG/LPC]");
    ESP_LOGD("eebus", "SPINE local use-case: actor=MonitoringAppliance(19) useCase=monitoringOfPowerConsumption(25) [MA/MPC]");
    EEBUS_SERVICE_START(service_);
    pairing_state_ = remote_ski_.empty() ? "Inaktiv" : "Suche Gerät via mDNS...";
    ESP_LOGI(TAG, "EEBus %s service started after time sync", instance_name_.c_str());
  }
}

}  // namespace eebus_eg
}  // namespace esphome
