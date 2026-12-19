/*
 * Copyright 2025 bgewehr (bg-hems branch)
 * Licensed under the Apache License, Version 2.0
 */
/**
 * @file eebus_eg.h
 * @brief ESPHome component: EEBus EG/LPC sender to heat pump EG gateway.
 *
 * Heartbeat: openeebus drives the heartbeat automatically via its internal
 * FreeRTOS 1-second tick (DeviceLocal1sTickCallback → HEARTBEAT_MANAGER_TICK).
 * EgLpcStartHeartbeat() activates the HeartbeatManager; the timeout is set
 * at EntityLocalCreate() time (kHeartbeatTimeoutSeconds = 60 s, SPINE spec standard).
 * WP raises a fault if no heartbeat is received within 2× the timeout.
 *
 * API for YAML lambdas:
 *   id(eg1).set_limit(watts)     — send LPC limit now (min 4200 W)
 *   id(eg1).clear_limit()        — remove limit (full power)
 *   id(eg1).current_power_w()    — last MPC reading from WP (W)
 *   id(eg1).is_connected()       — WP connection state
 *   id(eg1).remote_ski()         — Remote WP SKI
 */

#pragma once

#include <atomic>
#include <string>
#include <vector>
#include "lpc_limit.h"
#include "semp_diagnostics.h"

#include "esphome/core/component.h"
#include "esphome/core/automation.h"
#include "esphome/core/log.h"
#include "esphome/components/text_sensor/text_sensor.h"

extern "C" {
#include "src/service/api/eebus_service_interface.h"
#include "src/service/api/eebus_service_config.h"
#include "src/service/api/service_reader_interface.h"
#include "src/ship/model/types.h"
#include "src/use_case/api/eg_lp_listener_interface.h"
#include "src/use_case/actor/eg/lpc/eg_lpc.h"
#include "src/use_case/actor/ma/mpc/ma_mpc.h"
#include "src/use_case/api/ma_mpc_listener_interface.h"
#include "src/use_case/model/mpc_types.h"
#include "src/use_case/model/load_limit_types.h"
#include "src/use_case/model/scaled_value.h"
#include "src/spine/api/entity_local_interface.h"
}

namespace esphome {
namespace eebus_eg {

static const char* const TAG = "eebus_eg";

class EebusEgComponent;

/* -------------------------------------------------------------------------
 * Triggers
 * ---------------------------------------------------------------------- */
class EgConnectedTrigger    : public Trigger<>      { public: explicit EgConnectedTrigger(EebusEgComponent* p); };
class EgDisconnectedTrigger : public Trigger<>      { public: explicit EgDisconnectedTrigger(EebusEgComponent* p); };
class EgPowerReadingTrigger : public Trigger<float> { public: explicit EgPowerReadingTrigger(EebusEgComponent* p); };

/* -------------------------------------------------------------------------
 * Main component
 * ---------------------------------------------------------------------- */

class EebusEgComponent : public Component {
 public:
  void setup() override;
  void loop() override;
  float get_setup_priority() const override { return setup_priority::AFTER_WIFI; }
  void dump_config() override;

  /* Config setters */
  void set_ship_port(uint16_t p)               { ship_port_           = p; }
  void set_remote_ski(const std::string& s)    { remote_ski_          = s; }
  void set_instance_name(const std::string& n) { instance_name_       = n; }
  void set_device_brand(const std::string& b)  { device_brand_        = b; }
  void set_device_type(const std::string& t)   { device_type_         = t; }
  void set_device_model(const std::string& m)  { device_model_        = m; }
  void set_failsafe_limit_w(float w)           { failsafe_limit_w_    = w; }
  void set_failsafe_duration_s(uint32_t s)     { failsafe_duration_s_ = s; }
  void set_supported_use_cases_text_sensor(text_sensor::TextSensor* sensor) {
    supported_use_cases_text_sensor_ = sensor;
  }

  /* Runtime update from UI — re-triggers failsafe negotiation with new value */
  void update_failsafe_limit_w(float w) {
    failsafe_limit_w_   = w;
    failsafe_precheck_pending_ = false;
    failsafe_set_       = false;
    failsafe_retry_ms_  = 0;
    failsafe_read_ready_ = 0;
  }
  void update_failsafe_duration_s(uint32_t s) {
    failsafe_duration_s_ = s;
    failsafe_precheck_pending_ = false;
    failsafe_set_        = false;
    failsafe_retry_ms_   = 0;
    failsafe_read_ready_ = 0;
  }

  /* Trigger registration */
  void add_on_eg_connected_trigger(EgConnectedTrigger* t)       { connected_triggers_.push_back(t); }
  void add_on_eg_disconnected_trigger(EgDisconnectedTrigger* t) { disconnected_triggers_.push_back(t); }
  void add_on_power_reading_trigger(EgPowerReadingTrigger* t)    { power_triggers_.push_back(t); }

  /* -----------------------------------------------------------------------
   * Public API — callable from YAML lambdas
   * -------------------------------------------------------------------- */
  void set_limit(float watts);
  void set_active_limit(float watts) { write_limit_(watts, true); }
  void clear_limit() { set_limit(0.0f); }
  void request_semp_read();
  const char* semp_read_status() const;
  const char* semp_binding_status() const;
  bool should_log_semp_line(const std::string& line, bool merged) {
    return (merged ? semp_merged_node_log_ : semp_raw_node_log_).should_log(line, semp_gate_.generation());
  }

  /* Minimum active limit in W. Limits below this are raised to it — needed for
   * devices that silently ignore lower values (WP: 4200 W). Set to 0 for devices
   * that accept any limit (wallbox). Default matches the WP behavior. */
  void set_min_limit_w(float w) { min_limit_w_ = w; }

  /** Call from on_time_sync (SNTP or HA) to push a fresh heartbeat timestamp.
   *  Prevents the remote CS device from seeing an epoch timestamp on its first subscription. */
  void refresh_heartbeat();

  /* Pairing management */
  void enter_pairing_mode();
  void forget_pairing();
  void set_mdns_register(bool val);
  bool is_pairing_mode() const { return pairing_mode_active_; }
  void reject_reconnect(const char* ski);  /* called from vtable: cancel unsolicited reconnect */
  const char* instance_name() const { return instance_name_.c_str(); }
  EebusServiceObject* service() const { return service_; }

  /* Cross-instance check: true when the SKI is already paired with another
   * EG instance in this process (used to keep foreign devices out of an open
   * pairing window). */
  static bool ski_paired_elsewhere(const EebusEgComponent* self, const char* ski);

  /* Diagnostic test: stop outbound heartbeat and block reconnect for 120 s.
   * The remote CS device will apply its failsafe after its heartbeat timeout (2× 60 s),
   * and cannot reconnect until the test period ends.
   * After the pause the heartbeat is restarted and the SKI re-registered. */
  void start_heartbeat_test();

  /* State accessors */
  bool        is_connected()       const { return connected_; }
  bool        is_heartbeat_alarm() const { return heartbeat_alarm_; }
  bool        mpc_connected()      const { return mpc_connected_; }
  float       current_power_w()    const { return current_power_w_; }
  uint32_t    current_power_updated_ms() const { return current_power_updated_ms_; }
  float       active_limit_w()     const { return active_limit_w_; }
  bool        active_limit_confirmed() const { return connected_ && active_limit_confirmed_; }
  std::string remote_ski()         const { return remote_ski_; }
  std::string remote_spine_addr()  const { return remote_spine_addr_; }
  std::string local_ski()          const { return local_ski_; }
  std::string pairing_state()      const { return pairing_state_; }
  std::string device_label()       const { return device_label_; }
  std::string supported_use_cases() const {
    if (!remote_uc_seen_.empty())
      return remote_uc_seen_.size() > 3 ? remote_uc_seen_.substr(3) : remote_uc_seen_;
    if (connected_ || mpc_connected_) return std::string("(ausstehend)");
    return std::string("(keine)");
  }
  std::string active_use_cases() const {
    std::string r;
    if (connected_)     r += " | CS/LPC";
    if (mpc_connected_) r += " | MU/MPC";
    if (connected_ && semp_gate_.available() &&
        semp_subscription_.status.load() == SempRegistrationStatus::CONFIRMED)
      r += " | OSSHPCF (lesend)";
    return r.empty() ? std::string("(keine)") : r.substr(3);
  }
  void on_remote_use_case(int actor, int uc_name_id, const char* uc_str, const char* actor_str, bool add);
  void publish_supported_use_cases_();

  /* Called from C vtable (public for EgServiceReader friend access) */
  void on_entity_connect(const EntityAddressType* addr);
  void on_entity_disconnect(const EntityAddressType* addr);
  void on_power_limit_ack(float watts, bool active);
  void on_mpc_measurement(float watts);
  void on_mpc_state_(bool connected) {
    mpc_connected_ = connected;
    current_power_updated_ms_ = 0;
  }
  void on_heartbeat_received_() { last_heartbeat_ms_ = millis(); }

  /* Public for ServiceReader vtable access */
  std::string pairing_state_       {"Inaktiv"};
  std::string remote_ski_          {};
  std::string remote_spine_addr_   {};
  std::string local_ski_           {};
  std::string device_label_        {};
  std::string mdns_instance_name_  {};  /* per-instance mDNS service instance name */
  static std::vector<EebusEgComponent*> instances_;  /* all EG instances in this process */
  bool        pairing_mode_active_ {false};
  uint32_t    pairing_deadline_ms_ {0};
  uint32_t    connected_since_ms_  {0};
  void save_remote_ski_nvs_(const char* ski);
  void on_ship_data_exchange_(const char* ski);  /* called by vtable on kDataExchange */

 protected:
  void write_limit_(float watts, bool active);
  bool load_or_generate_cert_(uint8_t** cert_out, size_t* cl_out, uint8_t** key_out, size_t* kl_out);
  bool store_cert_nvs_(const uint8_t* c, size_t cl, const uint8_t* k, size_t kl);
  bool load_cert_nvs_(uint8_t** c, size_t* cl, uint8_t** k, size_t* kl);
  std::string load_remote_ski_nvs_();
  bool start_eebus_service_(const uint8_t* cert, size_t cl,
                             const uint8_t* key,  size_t kl);
  void subscribe_semp_();
  void clear_semp_registrations_();
  void verify_semp_registrations_(DeviceRemoteObject* remote, FeatureRemoteObject* server);

  enum class SempRegistrationStatus { UNKNOWN, PENDING, CONFIRMED, ABSENT, FAILED, DISCONNECTED };
  static const char* registration_status_name_(SempRegistrationStatus status);
  struct SempRegistrationCheck {
    FunctionType function;
    std::atomic<SempRegistrationStatus> status{SempRegistrationStatus::UNKNOWN};
    EebusEgComponent* owner{nullptr};
    DeviceRemoteObject* remote{nullptr};
    FeatureRemoteObject* server{nullptr};
    uint32_t generation{0};
  };
  SempRegistrationCheck semp_subscription_{kFunctionTypeNodeManagementSubscriptionData};
  SempRegistrationCheck semp_binding_{kFunctionTypeNodeManagementBindingData};
  SempUseCaseGate semp_gate_;
  SempRegistrationRetry semp_registration_retry_;
  SempNodeLogFilter semp_raw_node_log_;
  SempNodeLogFilter semp_merged_node_log_;
  std::atomic<bool> semp_cleanup_pending_{false};

  enum class SempReadStatus { IDLE, QUEUED, PENDING, RECEIVED, EMPTY, TIMEOUT, FAILED, DISCONNECTED, UNAVAILABLE };
  std::atomic<SempReadStatus> semp_read_status_{SempReadStatus::IDLE};
  uint32_t semp_read_generation_{0};

  /* Config */
  uint16_t    ship_port_          {4713};
  std::string instance_name_      {"EG"};
  std::string device_brand_       {"DIY"};
  std::string device_type_        {"HEMS"};
  std::string device_model_       {"ESP32-HEMS-14a"};
  float       failsafe_limit_w_   {4200.0f};
  uint32_t    failsafe_duration_s_{7200};

  /* Runtime — nvs_ns_ computed in setup() from ship_port_; migrates legacy "eebus_wp" namespace */
  std::string nvs_ns_             {};
  bool        connected_          {false};
  bool        mpc_connected_      {false};
  std::string remote_uc_seen_     {};
  bool        heartbeat_alarm_    {false};
  uint32_t    heartbeat_test_until_ms_ {0}; /* non-zero while failsafe test is active */
  bool        time_synced_        {false};
  bool        service_started_    {false};
  bool        failsafe_set_       {false};
  bool        failsafe_precheck_pending_ {false};
  uint32_t    failsafe_retry_ms_  {0};
  std::atomic<bool> failsafe_read_requested_{false};
  std::atomic<uint8_t> failsafe_read_ready_{0};
  bool        startup_mdns_done_  {false};
  uint32_t    startup_mdns_at_ms_ {0};
  uint32_t    pairing_advert_at_ms_{0};
  std::atomic<float> current_power_w_{0.0f};
  std::atomic<uint32_t> current_power_updated_ms_{0};
  std::atomic<float> active_limit_w_{0.0f};
  std::atomic<bool> active_limit_confirmed_{false};
  float       min_limit_w_        {0.0f};
  float       pending_limit_w_    {-1.0f};  /* -1 = no pending limit */
  bool        pending_limit_active_{false};
  uint32_t    pending_limit_ms_   {0};
  std::atomic<bool> limit_readback_ready_{false};
  uint32_t    uc_dump_at_ms_      {0};
  uint32_t    last_heartbeat_ms_  {0};
  text_sensor::TextSensor* supported_use_cases_text_sensor_ {nullptr};

  EntityAddressType remote_entity_addr_{};
  bool              have_remote_entity_{false};
  std::atomic<bool>  semp_subscribe_pending_{false};

  /* openeebus objects */
  EebusServiceObject*  service_            {nullptr};
  EntityLocalObject*   local_entity_       {nullptr};
  EgLpUseCaseObject*   eg_lpc_             {nullptr};
  MaMpcUseCaseObject*  ma_mpc_             {nullptr};
  FeatureLocalObject*  local_semp_feature_ {nullptr};

  /* Trigger lists */
  std::vector<EgConnectedTrigger*>    connected_triggers_;
  std::vector<EgDisconnectedTrigger*> disconnected_triggers_;
  std::vector<EgPowerReadingTrigger*> power_triggers_;

  /* C-vtable wrappers */
  struct EgServiceReader {
    ServiceReaderObject obj;   /* must be first */
    EebusEgComponent*  self;
  } service_reader_{};

 public:  /* public so free C-linkage vtable functions can reinterpret_cast */
  struct EgListener {
    EgLpListenerObject obj;   /* must be first */
    EebusEgComponent* self;
  } eg_listener_{};

  struct MpcListener {
    MaMpcListenerObject obj;  /* must be first */
    EebusEgComponent*  self;
  } mpc_listener_{};

};

/* -------------------------------------------------------------------------
 * C vtable for EgLpListenerInterface
 * ---------------------------------------------------------------------- */

extern "C" {

/* ---- MaMpc listener vtable ---- */

static bool EgL_FromPairedDevice(EebusEgComponent* self, const EntityAddressType* addr);

static void MpcL_Destruct(MaMpcListenerObject*) {}

static void MpcL_OnRemoteMuAdded(MaMpcListenerObject* o, const EntityAddressType* addr) {
  auto* self = reinterpret_cast<EebusEgComponent::MpcListener*>(o)->self;
  if (self->mpc_connected()) return;
  // Guard: reject MU entity connects from devices other than our paired LPC device.
  // addr->device is the SPINE device address (e.g. d:_i:46863_K40RF-…), not the TLS SKI.
  // remote_spine_addr_ is populated when our paired device's LPC entity connects.
  if (!self->is_connected()) return;
  const char* dev = (addr && addr->device) ? addr->device : "";
  const std::string& expected = self->remote_spine_addr();
  if (expected.empty() || expected != dev) {
    ESP_LOGD("eebus_eg", "%s: MPC entity connect from %s ignored — not paired device",
             self->instance_name(), dev[0] ? dev : "?");
    return;
  }
  ESP_LOGW("eebus_eg", "%s MPC: remote measurement unit connected (device=%s)",
           self->instance_name(), dev);
  self->on_mpc_state_(true);
}
static void MpcL_OnRemoteMuRemoved(MaMpcListenerObject* o, const EntityAddressType* addr) {
  auto* self = reinterpret_cast<EebusEgComponent::MpcListener*>(o)->self;
  if (!self->mpc_connected()) return;
  // Same guard as connect: ignore foreign devices' entity removals
  const char* dev = (addr && addr->device) ? addr->device : "";
  const std::string& expected = self->remote_spine_addr();
  if (expected.empty() || dev[0] == '\0' || expected != dev) {
    ESP_LOGD("eebus_eg", "%s: MPC entity disconnect from %s ignored — not paired device",
             self->instance_name(), dev[0] ? dev : "?");
    return;
  }
  ESP_LOGW("eebus_eg", "%s MPC: remote measurement unit disconnected", self->instance_name());
  self->on_mpc_state_(false);
}
static void MpcL_OnMeasurementReceive(
    MaMpcListenerObject* o,
    MuMpcMeasurementNameId name_id,
    const ScaledValue* val,
    const EntityAddressType* entity_addr)
{
  if (!val) return;
  auto* self = reinterpret_cast<EebusEgComponent::MpcListener*>(o)->self;
  if (!EgL_FromPairedDevice(self, entity_addr)) return;
  float v = (float)val->value * powf(10.0f, (float)val->scale);
  if (!std::isfinite(v)) return;
  const char* name = MuMpcMeasurementGetName(name_id);
  /* Log raw ScaledValue (value * 10^scale) so diagnostics survive float truncation */
  ESP_LOGV("eebus_eg", "MPC measurement [id=%d]: %s = %lld * 10^%d = %.3f W (from: %s)",
           (int)name_id,
           name ? name : "unknown",
           (long long)val->value, (int)val->scale,
           (double)v,
           (entity_addr && entity_addr->device) ? entity_addr->device : "?");
  if (name_id == kMpcPowerTotal) {
    self->on_mpc_measurement(v);
  }
}

static const MaMpcListenerInterface kMpcListenerMethods = {
  .destruct               = MpcL_Destruct,
  .on_remote_mu_added     = MpcL_OnRemoteMuAdded,
  .on_remote_mu_removed   = MpcL_OnRemoteMuRemoved,
  .on_measurement_receive = MpcL_OnMeasurementReceive,
};

/* ---- EgLp listener vtable ---- */

static void EgL_Destruct(EgLpListenerObject*) {}

/* True when the event's entity belongs to the connected paired device.
 * Foreign devices (the WP gateway probes every EG port) also generate
 * listener events; without this check their limit ACKs and heartbeats
 * would corrupt this instance's state. */
static bool EgL_FromPairedDevice(EebusEgComponent* self, const EntityAddressType* addr) {
  if (!self->is_connected()) return false;
  const char* dev = (addr && addr->device) ? addr->device : "";
  const std::string expected = self->remote_spine_addr();
  return !expected.empty() && dev[0] != '\0' && expected == dev;
}

static void EgL_OnRemoteCsAdded(EgLpListenerObject* o, const EntityAddressType* addr) {
  auto* self = reinterpret_cast<EebusEgComponent::EgListener*>(o)->self;
  ESP_LOGI("eebus", "%s SPINE remote EG/LPC entity connected: ski=%s",
           self->instance_name(), (addr && addr->device) ? addr->device : "?");
  self->on_entity_connect(addr);
}
static void EgL_OnRemoteCsRemoved(EgLpListenerObject* o, const EntityAddressType* addr) {
  auto* self = reinterpret_cast<EebusEgComponent::EgListener*>(o)->self;
  /* Events are process-global: another instance's device disconnecting (e.g.
   * EG2's wallbox) must not clear this instance's connection state. Real
   * disconnects of our own SHIP session are additionally delivered per
   * instance via SR_OnRemoteSkiDisconnected. */
  if (!EgL_FromPairedDevice(self, addr)) {
    ESP_LOGD("eebus_eg", "%s: entity disconnect from foreign device %s ignored",
             self->instance_name(), (addr && addr->device) ? addr->device : "?");
    return;
  }
  self->on_entity_disconnect(addr);
}
static void EgL_OnPowerLimitReceive(
    EgLpListenerObject* o, const EntityAddressType* addr,
    const ScaledValue* limit, const DurationType*, bool active)
{
  if (!limit) return;
  auto* self = reinterpret_cast<EebusEgComponent::EgListener*>(o)->self;
  if (!EgL_FromPairedDevice(self, addr)) return;
  float w = (float)limit->value * powf(10.0f, (float)limit->scale);
  self->on_power_limit_ack(w, active);
}
static void EgL_OnFailsafePowerLimitReceive(EgLpListenerObject*, const EntityAddressType*, const ScaledValue*) {}
static void EgL_OnFailsafeDurationReceive(EgLpListenerObject*, const EntityAddressType*, const DurationType*) {}
static void EgL_OnHeartbeatReceive(EgLpListenerObject* o, const EntityAddressType* addr, uint64_t /*hb_counter*/) {
  auto* self = reinterpret_cast<EebusEgComponent::EgListener*>(o)->self;
  if (!EgL_FromPairedDevice(self, addr)) return;
  self->on_heartbeat_received_();
}

static const EgLpListenerInterface kEgListenerMethods = {
  .destruct                        = EgL_Destruct,
  .on_remote_cs_added              = EgL_OnRemoteCsAdded,
  .on_remote_cs_removed            = EgL_OnRemoteCsRemoved,
  .on_power_limit_receive          = EgL_OnPowerLimitReceive,
  .on_failsafe_power_limit_receive = EgL_OnFailsafePowerLimitReceive,
  .on_failsafe_duration_receive    = EgL_OnFailsafeDurationReceive,
  .on_heartbeat_receive            = EgL_OnHeartbeatReceive,
  .on_power_nominal_max_receive    = [](EgLpListenerObject*, const EntityAddressType*, const ScaledValue*) {},
};

}  // extern "C"

/* Trigger constructors */
inline EgConnectedTrigger::EgConnectedTrigger(EebusEgComponent* p)
  { p->add_on_eg_connected_trigger(this); }
inline EgDisconnectedTrigger::EgDisconnectedTrigger(EebusEgComponent* p)
  { p->add_on_eg_disconnected_trigger(this); }
inline EgPowerReadingTrigger::EgPowerReadingTrigger(EebusEgComponent* p)
  { p->add_on_power_reading_trigger(this); }

}  // namespace eebus_eg
}  // namespace esphome
