#include "oclean.h"
// each of these pulls in its platform, which is only in the build when the
// yaml declares it
#ifdef USE_BUTTON
#include "oclean_button.h"
#endif
#ifdef USE_SWITCH
#include "oclean_switch.h"
#endif
#ifdef USE_SELECT
#include "oclean_select.h"
#endif
#ifdef USE_NUMBER
#include "oclean_number.h"
#endif
#include <algorithm>
#include <cmath>

#include "oclean_cloud_receiver.h"

#ifdef USE_ESP32

#include "esphome/core/alloc_helpers.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"
#ifdef USE_NETWORK
#include "esphome/components/network/util.h"
#endif
#ifdef USE_OCLEAN_CLOUD_RECEIVER
#include "esphome/components/web_server_base/web_server_base.h"
#endif
#ifdef USE_OCLEAN_WEATHER
#include "esphome/components/api/homeassistant_service.h"
#endif

namespace esphome::oclean {

static const char *const TAG = "oclean";

static const espbt::ESPBTUUID &oclean_service_uuid() {
  static const espbt::ESPBTUUID SERVICE = espbt::ESPBTUUID::from_raw(OCLEAN_SERVICE_UUID);
  return SERVICE;
}

// Cap on queued writes. Bounds the worst case where HA floods send_command (a
// runaway automation or a debounce bug) while the brush is asleep and the queue
// cannot drain. Above this the newest write is dropped with a warning.
static const size_t MAX_PENDING_WRITES = 16;

// DIS strings are device-controlled input. A hostile or buggy peripheral may
// report a multi-kilobyte length, so clamp before allocating the std::string.
static const uint16_t MAX_DIS_STRING_LEN = 64;

// Max notifies per round before the peer counts as flooding and the link drops.
// A full 32-record ring plus status/settings/battery stays under 200; the rest
// is headroom.
static const uint32_t NOTIFY_FLOOD_CAP = 256;

void OcleanHub::setup() {
  this->set_state_(State::IDLE);
  // Dedup watermark, keyed off the brush MAC so two hubs never share a slot.
  // Unset loads as 0, which emits the whole ring once.
  uint32_t const hub_hash = this->pref_salt();
  this->session_wm_pref_ = esphome::global_preferences->make_preference<uint32_t>(hub_hash ^ 0x05E5510Eu);
  this->session_wm_pref_.load(&this->last_session_emitted_);
  this->synced_pref_ = esphome::global_preferences->make_preference<SyncedValues>(hub_hash ^ 0x5A7ED0F1u);
  if (!this->synced_pref_.load(&this->synced_))
    this->synced_ = {};
  this->publish_written_();
#ifdef USE_OCLEAN_CLOUD_RECEIVER
  this->cloud_delivered_pref_ = esphome::global_preferences->make_preference<DeliveredRecords>(hub_hash ^ 0xC10DDE11u);
  if (!this->cloud_delivered_pref_.load(&this->cloud_delivered_))
    this->cloud_delivered_ = {};
#endif
  this->session_last_pref_ = esphome::global_preferences->make_preference<PersistedSession>(hub_hash ^ 0x5E55D47Au);
  PersistedSession last{};
  bool loaded = this->session_last_pref_.load(&last);
  if (!loaded) {
    // same key, the size versions 1 and 2 were stored with
    auto old_pref = esphome::global_preferences->make_preference<PersistedSessionV2>(hub_hash ^ 0x5E55D47Au);
    PersistedSessionV2 old{};
    if (old_pref.load(&old) && old.magic == PERSISTED_SESSION_MAGIC &&
        (old.version == PERSISTED_SESSION_VERSION_V1 || old.version == PERSISTED_SESSION_VERSION_V2)) {
      last = {
          .magic = PERSISTED_SESSION_MAGIC,
          .version = old.version,
          .partial = old.partial,
          .record = session_record_from_v2(old.record),
      };
      loaded = true;
    }
  }
  if (loaded) {
    bool const v1 = last.magic == PERSISTED_SESSION_MAGIC && last.version == PERSISTED_SESSION_VERSION_V1;
    if (v1) {
      last.record.tz_index = 0;
      std::ranges::fill(last.record.quadrants, SESSION_ZONE_ABSENT);
      if (last.record.score == SESSION_SCORE_VOID)
        last.record.has_score = false;
    }
    bool const v2 = last.magic == PERSISTED_SESSION_MAGIC && last.version == PERSISTED_SESSION_VERSION_V2;
    if (v1 || v2 || (last.magic == PERSISTED_SESSION_MAGIC && last.version == PERSISTED_SESSION_VERSION)) {
      this->newest_record_epoch_ =
          restored_newest_epoch(session_record_epoch(last.record), this->last_session_emitted_);
      SessionDetail detail = SessionDetail::FULL;
      if (last.partial == static_cast<uint8_t>(SessionDetail::HEAD)) {
        detail = SessionDetail::HEAD;
      } else if (last.partial != 0) {
        detail = SessionDetail::NO_SCORE;
      }
      this->publish_session_record_(last.record, detail);
    } else {
      // right length, wrong content; the next ring download refills the entities
      ESP_LOGW(TAG, "[%s] stored session is not v%u (magic 0x%04X, version %u): discarded",
               this->parent_->address_str(), (unsigned)PERSISTED_SESSION_VERSION, (unsigned)last.magic,
               (unsigned)last.version);
    }
  }
  // static value, so once here instead of on every poll
  esphome::oclean::OcleanHub::publish_(this->mac_text_sensor_, std::string(this->parent_->address_str()));
#ifdef USE_OCLEAN_CLOUD_RECEIVER
  if (this->cloud_receiver_enabled_ && web_server_base::global_web_server_base != nullptr)
    cloud_receiver_register(this, web_server_base::global_web_server_base);
  // idle until enqueue_cloud_record wakes it
  this->disable_loop();
#ifdef USE_OCLEAN_WEATHER
  if (this->weather_enabled()) {
    this->subscribe_homeassistant_state(&OcleanHub::weather_on_state_, this->weather_entity_);
    this->subscribe_homeassistant_state(&OcleanHub::weather_on_temperature_, this->weather_entity_, "temperature");
    this->set_interval("weather_tick", 10000, [this] { this->weather_tick_(); });
  }
#endif
#endif
  // BLEClient sets up later (AFTER_BLUETOOTH) and leaves itself enabled, so a
  // plain set_enabled(false) here is overridden and the client auto-connects at
  // boot, outside any poll cycle.
  this->defer([this] {
    if (this->state_ == State::IDLE && this->parent_ != nullptr) {
      this->parent_->set_enabled(false);
    }
  });
}

void OcleanHub::dump_config() {
  ESP_LOGCONFIG(TAG, "Oclean Hub:");
  ESP_LOGCONFIG(TAG, "  MAC: %s", this->parent_->address_str());
  ESP_LOGCONFIG(TAG, "  Hub: %d of %d", this->hub_index_, this->total_hubs_);
  // the tick runs at the docked cadence and update() gates the off-dock one, so
  // get_update_interval() alone would misreport an off-dock brush
  ESP_LOGCONFIG(TAG, "  Poll interval: %u ms docked / %u ms off dock", (unsigned)this->charging_interval_ms_,
                (unsigned)this->battery_interval_ms_);
  ESP_LOGCONFIG(TAG, "  Hold link while docked: %s", YESNO(this->hold_while_docked_));
  ESP_LOGCONFIG(TAG, "  Model: %s", brush_model_key(this->model_));
  ESP_LOGCONFIG(TAG, "  Read-only: %s", YESNO(this->read_only_));
#ifdef USE_OCLEAN_WEATHER
  if (this->weather_enabled())
    ESP_LOGCONFIG(TAG, "  Weather: %s", this->weather_entity_.c_str());
#endif
  // whether, not which: the values are personal
  auto const confirmed = [this](SyncSlot slot) {
    return this->value_confirmed_(slot) ? "confirmed by the brush" : "not confirmed yet";
  };
  bool keeps = this->birthday_month_ != BIRTHDAY_UNSET;
  if (keeps)
    ESP_LOGCONFIG(TAG, "  Birthday greeting: set, %s", confirmed(SyncSlot::BIRTHDAY));
#ifdef USE_OCLEAN_CLOUD_RECEIVER
  if (this->cloud_receiver_enabled_) {
    keeps = true;
    ESP_LOGCONFIG(TAG, "  Cloud host: this node, %s", confirmed(SyncSlot::CLOUD_HOST));
  }
#endif
#ifdef USE_OCLEAN_BLUFI
  if (!this->blufi_ssid_.empty()) {
    keeps = true;
    ESP_LOGCONFIG(TAG, "  Wi-Fi: '%s', %s", this->blufi_ssid_.c_str(), confirmed(SyncSlot::WIFI));
  }
#endif
  if (keeps)
    ESP_LOGCONFIG(TAG, "  Retry unconfirmed values: %s", this->retry_unconfirmed_ ? "daily" : "once per boot");
  // Active protocol profile: the default until the first poll reads the DIS
  // model string and selects the per-device profile.
  ESP_LOGCONFIG(TAG, "  Profile: %s (confidence %u)", this->profile_->name, (unsigned)this->profile_->confidence);
}

void OcleanHub::publish_(sensor::Sensor *s, float value) {
  if (s != nullptr)
    s->publish_state(value);
}

void OcleanHub::publish_(binary_sensor::BinarySensor *s, bool value) {
  if (s != nullptr)
    s->publish_state(value);
}

void OcleanHub::publish_(text_sensor::TextSensor *s, const std::string &value) {
  if (s != nullptr)
    s->publish_state(value);
}

const char *OcleanHub::state_name_(State s) {
  switch (s) {
    case State::IDLE:
      return "IDLE";
    case State::CONNECTING:
      return "CONNECTING";
    case State::DISCOVERING:
      return "DISCOVERING";
    case State::POLLING:
      return "POLLING";
    case State::DISCONNECTING:
      return "DISCONNECTING";
  }
  return "?";
}

void OcleanHub::set_state_(State s) {
  if (this->state_ == s)
    return;
  ESP_LOGD(TAG, "[%s] state %s -> %s", this->parent_->address_str(), this->state_name_(this->state_),
           this->state_name_(s));
  this->state_ = s;
}

void OcleanHub::set_ble_user_enabled(bool en) {
  if (en == this->ble_user_enabled_)
    return;
  this->ble_user_enabled_ = en;
  if (!en) {
    // Drop queued config writes: a disabled hub must not accumulate mutations
    // that would fire unannounced on a later connect.
    this->pending_writes_.clear();
    this->clock_sync_due_ = false;
    this->capture_armed_ = false;
    if (this->state_ != State::IDLE) {
      // Tear down the in-flight cycle immediately. The brush buffers sessions
      // internally, so an aborted download loses nothing. disconnect_ also
      // clears held mode, so a held link is dropped here too.
      if (this->holding_)
        ESP_LOGI(TAG, "[%s] leaving held mode (bt off)", this->parent_->address_str());
      this->disconnect_();
    } else {
      // Idle path still covers the boot race where BLEClient setup leaves
      // itself enabled.
      this->parent_->set_enabled(false);
    }
    ESP_LOGI(TAG, "[%s] BLE user-disabled, halting all activity", this->parent_->address_str());
  } else {
    // Resume immediately: a user flipping the switch back on expects the hub
    // to act now, not at the next timer tick. Marking a poll pending
    // lifts the adaptive off-dock gate for this one cycle. If a teardown from
    // the OFF flip is still in flight, update() skips and the next tick polls.
    this->poll_pending_ = true;
    ESP_LOGI(TAG, "[%s] BLE user-enabled, polling now", this->parent_->address_str());
    this->update();
  }
}

void OcleanHub::update() {
  PollTickState st{};
  st.now_ms = millis();
  st.last_poll_ms = this->last_poll_ms_;
  st.boot_stagger_ms = uint32_t(this->hub_index_) * BOOT_STAGGER_MS;
  st.charging_interval_ms = this->charging_interval_ms_;
  st.battery_interval_ms = this->battery_interval_ms_;
  st.ble_enabled = this->ble_user_enabled_;
  st.link_busy = this->node_state == espbt::ClientState::ESTABLISHED || this->parent_->enabled;
  st.poll_pending = this->poll_pending_;
  st.adaptive = this->adaptive_poll_;
  st.docked = this->docked_last_;
  st.boot_stagger_done = this->boot_stagger_done_;

  PollDecision const d = plan_poll_tick(st);
  switch (d.action) {
    case PollAction::SKIP_BLE_OFF:
      // master BLE switch off; also covers the adaptive charging-interval ticks
      ESP_LOGV(TAG, "[%s] poll skipped (BLE user-disabled)", this->parent_->address_str());
      return;
    case PollAction::SKIP_LINK_BUSY:
      if (this->state_ == State::CONNECTING) {
        ESP_LOGD(TAG, "[%s] still waiting for the brush to advertise", this->parent_->address_str());
      } else {
        ESP_LOGW(TAG, "[%s] poll cycle still active (state=%s), skipping tick", this->parent_->address_str(),
                 this->state_name_(this->state_));
      }
      return;
    case PollAction::DEFER_BOOT_STAGGER:
      // latch it. A millis() wrap reads as "still in the boot window" and would
      // re-defer a hub that has been running for weeks
      this->boot_stagger_done_ = true;
      ESP_LOGI(TAG, "[%s] first poll deferred %ums (boot stagger)", this->parent_->address_str(), (unsigned)d.defer_ms);
      this->set_timeout("boot_stagger", d.defer_ms, [this] { this->update(); });
      return;
    case PollAction::SKIP_NOT_DUE:
      ESP_LOGV(TAG, "[%s] poll skipped (off-dock, battery interval not due)", this->parent_->address_str());
      return;
    case PollAction::POLL:
      break;
  }

  ESP_LOGD(TAG, "[%s] starting poll cycle", this->parent_->address_str());
  this->begin_connect_cycle_(true);
}

void OcleanHub::arm_cycle_(bool stamp_cadence) {
  this->cycle_stamps_cadence_ = stamp_cadence;
  if (stamp_cadence) {
    this->poll_pending_ = false;
    this->last_poll_ms_ = millis();
  }
  this->got_battery_ = false;
  this->got_model_ = false;
  this->start_watchdog_();
}

void OcleanHub::begin_connect_cycle_(bool stamp_cadence) {
  // handles belong to the connection that resolved them; SEARCH_CMPL re-resolves
  this->battery_handle_ = 0;
  this->model_handle_ = 0;
  this->hw_rev_handle_ = 0;
  this->fw_rev_handle_ = 0;
  this->sw_rev_handle_ = 0;
  this->rx_main_handle_ = 0;
  this->rx_session_handle_ = 0;
  this->tx_session_handle_ = 0;
  this->tx_main_handle_ = 0;
  this->battery_cccd_ = 0;
  this->rx_main_cccd_ = 0;
  this->rx_session_cccd_ = 0;
  this->set_state_(State::CONNECTING);
  this->parent_->set_enabled(true);
  this->arm_cycle_(stamp_cadence);
}

void OcleanHub::start_watchdog_() {
  this->set_timeout("poll_watchdog", WHOLE_POLL_TIMEOUT_MS, [this] {
    if (this->state_ == State::IDLE)
      return;
    // out of range or asleep otherwise reads in HA like "nothing changed"
    if (this->state_ == State::CONNECTING) {
      // The X Ultra 20 advertises only for about 2.5 min after a button, motion
      // or charger wake, with no timer wake, so a timed attempt rarely meets it.
      // The client stays enabled and the cycle runs on the next advertisement.
      ESP_LOGW(TAG, "[%s] brush not reachable, waiting for its advertisement", this->parent_->address_str());
      this->status_set_warning("brush not reachable");
      return;
    }
    ESP_LOGW(TAG, "[%s] poll watchdog fired, forcing disconnect", this->parent_->address_str());
    this->status_set_warning("poll timed out");
    this->disconnect_();
  });
}

void OcleanHub::disconnect_() {
  this->cancel_timeout("poll_watchdog");
  this->cancel_timeout("capture_hold");
  this->cancel_timeout("clock_readback");
  this->cancel_timeout("enrichment_wait");
  this->cancel_timeout("notify_reg_wait");
  this->awaiting_model_ = false;
  this->round_starting_ = false;
  this->cccd_writes_pending_ = 0;
  // Leaving held mode on every disconnect path: cancel the re-query timer and
  // clear the flag so a torn-down link never leaves a zombie held timer running.
  this->clear_hold_();
  this->holding_ = false;
  this->capture_active_ = false;
  this->set_state_(State::DISCONNECTING);
  // Dropping the link conserves both the ESP32 BLE slot and the brush battery.
  this->parent_->set_enabled(false);
}

// ESPHome's BLEClient dispatches GATTC events on the main loop task, not on the
// Bluedroid BT task: the BT callback enqueues each event and the registered
// handlers run synchronously from BLEClient::loop(). update(), the entity
// control() paths and this handler therefore all run on the same task, so the
// member state touched here needs no locking.
void OcleanHub::gattc_event_handler(esp_gattc_cb_event_t event, esp_gatt_if_t gattc_if,
                                    esp_ble_gattc_cb_param_t *param) {
  switch (event) {
    case ESP_GATTC_OPEN_EVT: {
      if (param->open.status != ESP_GATT_OK) {
        // Failed open: the link never reached the brush. poll_pending_ retries on
        // the next tick rather than waiting out the full off-dock interval.
        ESP_LOGW(TAG, "[%s] connection open failed, status=%d", this->parent_->address_str(), param->open.status);
        this->status_set_warning("connection failed");
        esphome::oclean::OcleanHub::publish_(this->connected_binary_sensor_, false);
        if (this->state_ == State::CONNECTING)
          this->poll_pending_ = true;
        this->disconnect_();
        break;
      }
      ESP_LOGI(TAG, "[%s] connection opened", this->parent_->address_str());
      esphome::oclean::OcleanHub::publish_(this->connected_binary_sensor_, true);
      if (!this->ble_user_enabled_) {
        // A stray connect raced the user-disable (e.g. boot auto-connect before
        // the restored switch state applied). Drop it instead of adopting.
        ESP_LOGW(TAG, "[%s] dropping connection: BLE user-disabled", this->parent_->address_str());
        this->disconnect_();
        break;
      }
      if (this->state_ == State::IDLE) {
        // Connection initiated outside update(), e.g. a boot auto-connect
        // racing the deferred disable. Adopt it as a regular poll cycle so
        // it still reads and then disconnects instead of idling forever.
        // Stamp the cycle so the adaptive gate does not fire an extra poll
        // right after this adopted cycle completes.
        this->arm_cycle_(true);
      } else if (this->state_ == State::CONNECTING) {
        // the wait for the advertisement can last hours: the connected phase
        // gets its own watchdog and the cadence counts from here
        if (this->cycle_stamps_cadence_)
          this->last_poll_ms_ = millis();
        this->start_watchdog_();
      }
      this->set_state_(State::DISCOVERING);
      break;
    }
    case ESP_GATTC_DISCONNECT_EVT: {
      ESP_LOGI(TAG, "[%s] disconnected", this->parent_->address_str());
      esphome::oclean::OcleanHub::publish_(this->connected_binary_sensor_, false);
      this->node_state = espbt::ClientState::IDLE;
      // Restore the discovery connection type. The notify-registration path
      // flips it to the cache type to dodge a faulting descriptor lookup; the
      // next cycle needs the discovery type so services are searched and
      // handles are re-resolved.
      this->parent_->set_connection_type(espbt::ConnectionType::V1);
      this->cancel_timeout("poll_watchdog");
      this->cancel_timeout("capture_hold");
      this->cancel_timeout("clock_readback");
      this->cancel_timeout("enrichment_wait");
      this->cancel_timeout("notify_reg_wait");
      this->awaiting_model_ = false;
      this->round_starting_ = false;
      this->cccd_writes_pending_ = 0;
      // A remote disconnect while holding (e.g. brush lifted off the dock and
      // dropped the link) must clear the held timer and flag so the next cycle
      // returns to normal adaptive cadence.
      if (this->holding_)
        ESP_LOGI(TAG, "[%s] leaving held mode (remote disconnect)", this->parent_->address_str());
      this->clear_hold_();
      this->holding_ = false;
      this->capture_active_ = false;
      this->set_state_(State::IDLE);
      break;
    }
    case ESP_GATTC_SEARCH_CMPL_EVT: {
      ESP_LOGD(TAG, "[%s] service discovery complete", this->parent_->address_str());
      // A BLEClientNode must mark itself established; nothing else does it,
      // and the settle callback below bails out on a non-established state.
      this->node_state = espbt::ClientState::ESTABLISHED;
      // Resolve handles synchronously here. The characteristic table is only
      // valid during this event; a deferred lookup from the settle callback
      // returns nullptr for everything.
      this->resolve_handles_();
#if ESPHOME_LOG_LEVEL >= ESPHOME_LOG_LEVEL_VERBOSE
      this->dump_gatt_map_();
#endif
      // Settle before issuing reads; some firmware drops early requests. By
      // now every handle is cached, so the callback only reads and never looks
      // characteristics up again.
      this->set_timeout("settle", POST_CONNECT_SETTLE_MS, [this] {
        if (this->node_state != espbt::ClientState::ESTABLISHED)
          return;
        this->set_state_(State::POLLING);
        // The link reached the brush: stamp the freshness sensor now so a stale
        // value flags an unreachable brush even if no reading changed. Also drops
        // a warning left by an earlier failed cycle.
        this->publish_last_seen_();
        this->status_clear_warning();
        // Device info is static, so read it at most once a day and serve it
        // from cache on the polls in between to keep each link short.
        bool const dis_fresh = this->dis_cached_ && (millis() - this->last_dis_read_ms_) < DIS_CACHE_MS;
        if (dis_fresh) {
          this->got_model_ = true;
          // Re-assert the profile from the cached model string so a cached boot
          // routes commands by the right profile without re-reading DIS.
          this->profile_ = profile_for_model(this->model_string_.c_str(), this->model_string_.size());
          if (this->model_text_sensor_ != nullptr && !this->model_string_.empty())
            this->model_text_sensor_->publish_state(this->model_string_);
          if (this->hw_rev_text_sensor_ != nullptr && !this->hw_rev_string_.empty())
            this->hw_rev_text_sensor_->publish_state(this->hw_rev_string_);
          if (this->sw_rev_text_sensor_ != nullptr && !this->sw_rev_string_.empty())
            this->sw_rev_text_sensor_->publish_state(this->sw_rev_string_);
          ESP_LOGD(TAG, "[%s] device info served from cache (%s, profile %s)", this->parent_->address_str(),
                   this->model_string_.c_str(), this->profile_->name);
        } else {
          this->awaiting_model_ = this->read_handle_(this->model_handle_, "dis-model");
          this->read_handle_(this->hw_rev_handle_, "dis-hw-rev");
          this->read_handle_(this->fw_rev_handle_, "dis-fw-rev");
          this->read_handle_(this->sw_rev_handle_, "dis-sw-rev");
        }
        if (!this->awaiting_model_)
          this->begin_queries_();
      });
      break;
    }
    case ESP_GATTC_REG_FOR_NOTIFY_EVT: {
      if (param->reg_for_notify.status != ESP_GATT_OK) {
        ESP_LOGW(TAG, "[%s] register_for_notify failed handle=0x%04X status=%d", this->parent_->address_str(),
                 param->reg_for_notify.handle, param->reg_for_notify.status);
      }
      break;
    }
    case ESP_GATTC_WRITE_DESCR_EVT: {
      if (this->cccd_writes_pending_ == 0)
        break;
      if (param->write.status != ESP_GATT_OK) {
        ESP_LOGW(TAG, "[%s] CCCD 0x%04X write failed, status=%d", this->parent_->address_str(), param->write.handle,
                 param->write.status);
      }
      this->cccd_writes_pending_--;
      if (this->cccd_writes_pending_ == 0)
        this->set_timeout("notify_reg_wait", QUERY_STAGGER_MS, [this] { this->start_query_round_(); });
      break;
    }
    case ESP_GATTC_READ_CHAR_EVT: {
      if (param->read.status != ESP_GATT_OK) {
        ESP_LOGW(TAG, "[%s] read handle=0x%04X failed status=%d", this->parent_->address_str(), param->read.handle,
                 param->read.status);
        if (param->read.handle == this->model_handle_)
          this->model_read_finished_();
        break;
      }
      uint16_t const h = param->read.handle;
      if (h == this->battery_handle_) {
        this->handle_battery_(param->read.value, param->read.value_len);
      } else if (h == this->model_handle_) {
        this->handle_dis_read_(DIS_MODEL_UUID16, param->read.value, param->read.value_len);
        this->model_read_finished_();
      } else if (h == this->hw_rev_handle_) {
        this->handle_dis_read_(DIS_HW_REV_UUID16, param->read.value, param->read.value_len);
      } else if (h == this->fw_rev_handle_) {
        this->handle_dis_read_(DIS_FW_REV_UUID16, param->read.value, param->read.value_len);
      } else if (h == this->sw_rev_handle_) {
        this->handle_dis_read_(DIS_SW_REV_UUID16, param->read.value, param->read.value_len);
      } else {
        ESP_LOGD(TAG, "[%s] read handle=0x%04X len=%u data=%s", this->parent_->address_str(), h,
                 (unsigned)param->read.value_len, format_hex_pretty(param->read.value, param->read.value_len).c_str());
      }
      break;
    }
    case ESP_GATTC_WRITE_CHAR_EVT: {
      // Writes are time-staggered, not ACK-paced; the completion event is
      // inspected only so a failed write (e.g. congestion) is visible.
      if (param->write.status != ESP_GATT_OK) {
        ESP_LOGW(TAG, "[%s] write failed on handle 0x%04X, status=%d", this->parent_->address_str(),
                 param->write.handle, param->write.status);
      }
      break;
    }
    case ESP_GATTC_NOTIFY_EVT: {
      if (++this->notify_count_this_round_ > NOTIFY_FLOOD_CAP) {
        // Over the cap: flooding peer. Drop the link once, ignore the rest.
        if (!this->notify_flood_warned_) {
          this->notify_flood_warned_ = true;
          ESP_LOGW(TAG, "[%s] notify flood (> %u this round), dropping link", this->parent_->address_str(),
                   (unsigned)NOTIFY_FLOOD_CAP);
          this->disconnect_();
        }
        break;
      }
      const uint8_t *buf = param->notify.value;
      const size_t len = param->notify.value_len;
      // Hex-dump every notify: the raw feed for protocol analysis.
      ESP_LOGD(TAG, "[%s] notify h=0x%04X len=%u data=%s", this->parent_->address_str(), param->notify.handle,
               (unsigned)len, format_hex_pretty(buf, len).c_str());
      if (param->notify.handle == this->battery_handle_) {
        this->handle_battery_(buf, len);
      } else if (param->notify.handle == this->rx_session_handle_) {
        this->handle_session_notify_(buf, len);
      } else if (param->notify.handle == this->rx_main_handle_) {
        this->handle_main_notify_(buf, len);
      }
#ifdef USE_OCLEAN_BLUFI
      else if (this->blufi_notify_handle_ != 0 && param->notify.handle == this->blufi_notify_handle_) {
        this->handle_blufi_notify_(buf, len);
      }
#endif
      break;
    }
    default:
      break;
  }
}

void OcleanHub::resolve_handles_() {
  // parsed once, not on every discovery
  static const auto RX_MAIN = espbt::ESPBTUUID::from_raw(READ_NOTIFY_CHAR_UUID);
  static const auto RX_SESSION = espbt::ESPBTUUID::from_raw(RECEIVE_BRUSH_UUID);
  static const auto TX_SESSION = espbt::ESPBTUUID::from_raw(SEND_BRUSH_CMD_UUID);
  static const auto TX_MAIN = espbt::ESPBTUUID::from_raw(WRITE_CHAR_UUID);

  auto const resolve16 = [this](uint16_t svc, uint16_t chr) -> uint16_t {
    const auto *c = this->parent_->get_characteristic(svc, chr);
    return c == nullptr ? 0 : c->handle;
  };
  auto const resolve_full = [this](const espbt::ESPBTUUID &chr) -> uint16_t {
    const auto *c = this->parent_->get_characteristic(oclean_service_uuid(), chr);
    return c == nullptr ? 0 : c->handle;
  };

  this->battery_handle_ = resolve16(BATTERY_SERVICE_UUID16, BATTERY_CHAR_UUID16);
  this->model_handle_ = resolve16(DIS_SERVICE_UUID16, DIS_MODEL_UUID16);
  this->hw_rev_handle_ = resolve16(DIS_SERVICE_UUID16, DIS_HW_REV_UUID16);
  this->fw_rev_handle_ = resolve16(DIS_SERVICE_UUID16, DIS_FW_REV_UUID16);
  this->sw_rev_handle_ = resolve16(DIS_SERVICE_UUID16, DIS_SW_REV_UUID16);
  this->rx_main_handle_ = resolve_full(RX_MAIN);
  this->rx_session_handle_ = resolve_full(RX_SESSION);
  this->tx_session_handle_ = resolve_full(TX_SESSION);
  this->tx_main_handle_ = resolve_full(TX_MAIN);
#ifdef USE_OCLEAN_BLUFI
  this->blufi_write_handle_ = resolve16(BLUFI_SERVICE_UUID16, BLUFI_WRITE_CHAR_UUID16);
  this->blufi_notify_handle_ = resolve16(BLUFI_SERVICE_UUID16, BLUFI_NOTIFY_CHAR_UUID16);
#endif

  ESP_LOGD(TAG,
           "[%s] handles bat=0x%04X model=0x%04X hw=0x%04X fw=0x%04X sw=0x%04X "
           "rx-main=0x%04X rx-session=0x%04X tx-session=0x%04X tx-main=0x%04X",
           this->parent_->address_str(), this->battery_handle_, this->model_handle_, this->hw_rev_handle_,
           this->fw_rev_handle_, this->sw_rev_handle_, this->rx_main_handle_, this->rx_session_handle_,
           this->tx_session_handle_, this->tx_main_handle_);

  // A missing DIS model must not stall the cycle waiting on a read event.
  if (this->model_handle_ == 0) {
    this->got_model_ = true;
  }

  // BLEClient releases the stack's GATT cache right after this event, so the
  // descriptors are looked up now and written later by handle.
  if (!this->profile_->skip_cccd_write || this->parent_->get_service(BLUFI_SERVICE_UUID16) != nullptr) {
    this->battery_cccd_ = this->lookup_cccd_(this->battery_handle_);
    this->rx_main_cccd_ = this->lookup_cccd_(this->rx_main_handle_);
    this->rx_session_cccd_ = this->lookup_cccd_(this->rx_session_handle_);
    ESP_LOGD(TAG, "[%s] cccd bat=0x%04X rx-main=0x%04X rx-session=0x%04X", this->parent_->address_str(),
             this->battery_cccd_, this->rx_main_cccd_, this->rx_session_cccd_);
#ifdef USE_OCLEAN_BLUFI
    this->blufi_notify_cccd_ = this->lookup_cccd_(this->blufi_notify_handle_);
    ESP_LOGD(TAG, "[%s] blufi cccd=0x%04X", this->parent_->address_str(), this->blufi_notify_cccd_);
#endif
  }
}

uint16_t OcleanHub::lookup_cccd_(uint16_t char_handle) {
  if (char_handle == 0)
    return 0;
  esp_bt_uuid_t cccd_uuid{};
  cccd_uuid.len = ESP_UUID_LEN_16;
  cccd_uuid.uuid.uuid16 = ESP_GATT_UUID_CHAR_CLIENT_CONFIG;
  esp_gattc_descr_elem_t descr{};
  uint16_t count = 1;
  if (esp_ble_gattc_get_descr_by_char_handle(this->parent_->get_gattc_if(), this->parent_->get_conn_id(), char_handle,
                                             cccd_uuid, &descr, &count) != ESP_GATT_OK ||
      count == 0)
    return 0;
  return descr.handle;
}

bool OcleanHub::write_cccd_(uint16_t cccd_handle) {
  uint8_t notify_on[] = {0x01, 0x00};
  auto const status =
      esp_ble_gattc_write_char_descr(this->parent_->get_gattc_if(), this->parent_->get_conn_id(), cccd_handle,
                                     sizeof(notify_on), notify_on, ESP_GATT_WRITE_TYPE_RSP, ESP_GATT_AUTH_REQ_NONE);
  if (status != ESP_OK) {
    ESP_LOGW(TAG, "[%s] CCCD 0x%04X write failed status=%d", this->parent_->address_str(), cccd_handle, status);
    return false;
  }
  return true;
}

#if ESPHOME_LOG_LEVEL >= ESPHOME_LOG_LEVEL_VERBOSE
void OcleanHub::dump_gatt_map_() {
  auto const uuid_text = [](const esp_bt_uuid_t &u) {
    return ble_uuid_text(reinterpret_cast<const uint8_t *>(&u.uuid), u.len);
  };
  for (uint16_t s = 0;; s++) {
    esp_gattc_service_elem_t svc{};
    uint16_t svc_count = 1;
    if (esp_ble_gattc_get_service(this->parent_->get_gattc_if(), this->parent_->get_conn_id(), nullptr, &svc,
                                  &svc_count, s) != ESP_GATT_OK ||
        svc_count == 0)
      break;
    ESP_LOGV(TAG, "[%s] GATT service %s handles 0x%04X-0x%04X", this->parent_->address_str(),
             uuid_text(svc.uuid).c_str(), svc.start_handle, svc.end_handle);
    for (uint16_t c = 0;; c++) {
      esp_gattc_char_elem_t chr{};
      uint16_t chr_count = 1;
      if (esp_ble_gattc_get_all_char(this->parent_->get_gattc_if(), this->parent_->get_conn_id(), svc.start_handle,
                                     svc.end_handle, &chr, &chr_count, c) != ESP_GATT_OK ||
          chr_count == 0)
        break;
      ESP_LOGV(TAG, "[%s] GATT char %s handle 0x%04X props %s", this->parent_->address_str(),
               uuid_text(chr.uuid).c_str(), chr.char_handle, gatt_props_text(chr.properties).c_str());
    }
  }
}
#endif

void OcleanHub::begin_queries_() {
  if (this->state_ != State::POLLING)
    return;
#ifdef USE_OCLEAN_BLUFI
  // Wi-Fi the brush has not confirmed diverts this cycle to BluFi instead of
  // the Oclean query round; the normal poll resumes on the next cycle.
  if (this->wifi_sync_due_()) {
    this->start_blufi_provision_();
    return;
  }
#endif
  // The base client enables notifications by walking the stack's GATT cache,
  // which is released by now (an earlier walk at this point faulted the node on
  // the validated brushes). The cache connection type keeps it off that path;
  // the hub writes the CCCD itself where the profile needs it. Reset on
  // disconnect.
  this->parent_->set_connection_type(espbt::ConnectionType::V3_WITH_CACHE);
  this->round_starting_ = true;
  this->cccd_writes_pending_ = 0;
  // after the model read: only the profile knows whether 0x2A19 can be trusted
  bool const battery_char = this->profile_->battery_char_reliable;
  if (!battery_char || !this->read_handle_(this->battery_handle_, "battery"))
    this->got_battery_ = true;
  if (battery_char)
    this->register_notify_handle_(this->battery_handle_, "battery");
  this->register_notify_handle_(this->rx_main_handle_, "rx-main");
  this->register_notify_handle_(this->rx_session_handle_, "rx-session");
  if (!this->profile_->skip_cccd_write) {
    uint16_t const battery_cccd = battery_char ? this->battery_cccd_ : 0;
    for (uint16_t const cccd : {battery_cccd, this->rx_main_cccd_, this->rx_session_cccd_}) {
      if (cccd != 0 && this->write_cccd_(cccd))
        this->cccd_writes_pending_++;
    }
    if (this->cccd_writes_pending_ == 0) {
      ESP_LOGW(TAG, "[%s] profile %s wants the CCCD written but none was found", this->parent_->address_str(),
               this->profile_->name);
    }
  }
  if (this->cccd_writes_pending_ == 0) {
    this->start_query_round_();
    return;
  }
  this->set_timeout("notify_reg_wait", NOTIFY_REG_TIMEOUT_MS, [this] {
    ESP_LOGW(TAG, "[%s] %u CCCD write(s) unconfirmed, querying anyway", this->parent_->address_str(),
             (unsigned)this->cccd_writes_pending_);
    this->start_query_round_();
  });
}

void OcleanHub::model_read_finished_() {
  if (!this->awaiting_model_)
    return;
  this->awaiting_model_ = false;
  this->begin_queries_();
}

void OcleanHub::start_query_round_() {
  this->cancel_timeout("notify_reg_wait");
  this->round_starting_ = false;
  this->cccd_writes_pending_ = 0;
  if (this->state_ != State::POLLING)
    return;
  this->query_device_(this->capture_armed_);
  this->capture_armed_ = false;
}

bool OcleanHub::read_handle_(uint16_t handle, const char *name) {
  if (handle == 0) {
    ESP_LOGD(TAG, "[%s] no handle for %s, skipping read", this->parent_->address_str(), name);
    return false;
  }
  auto const status = esp_ble_gattc_read_char(this->parent_->get_gattc_if(), this->parent_->get_conn_id(), handle,
                                              ESP_GATT_AUTH_REQ_NONE);
  if (status != ESP_OK) {
    ESP_LOGW(TAG, "[%s] read %s failed status=%d", this->parent_->address_str(), name, status);
    return false;
  }
  return true;
}

bool OcleanHub::register_notify_handle_(uint16_t handle, const char *name) {
  if (handle == 0) {
    ESP_LOGD(TAG, "[%s] notify char %s not found, skipping", this->parent_->address_str(), name);
    return false;
  }
  auto const status =
      esp_ble_gattc_register_for_notify(this->parent_->get_gattc_if(), this->parent_->get_remote_bda(), handle);
  if (status != ESP_OK) {
    ESP_LOGD(TAG, "[%s] register_for_notify %s failed status=%d", this->parent_->address_str(), name, status);
    return false;
  }
  return true;
}

void OcleanHub::log_refusal_(const char *name, const uint8_t *bytes, size_t len) {
  if (this->read_only_) {
    ESP_LOGW(TAG, "[%s] read-only: refusing %s -> %s", this->parent_->address_str(), name,
             format_hex_pretty(bytes, len).c_str());
  } else {
    ESP_LOGW(TAG, "[%s] profile %s: refusing %s -> %s", this->parent_->address_str(), this->profile_->name, name,
             format_hex_pretty(bytes, len).c_str());
  }
}

bool OcleanHub::write_raw_(uint16_t handle, const uint8_t *bytes, size_t len, const char *name) {
  if (!command_permitted(this->read_only_, *this->profile_, bytes, len)) {
    this->log_refusal_(name, bytes, len);
    return false;
  }
  if (handle == 0) {
    ESP_LOGW(TAG, "[%s] write char for %s not found", this->parent_->address_str(), name);
    return false;
  }
  ESP_LOGI(TAG, "[%s] write %s -> %s", this->parent_->address_str(), name, format_hex_pretty(bytes, len).c_str());
  // Write With Response is mandatory; the device drops Write No Response.
  auto const status =
      esp_ble_gattc_write_char(this->parent_->get_gattc_if(), this->parent_->get_conn_id(), handle, len,
                               const_cast<uint8_t *>(bytes), ESP_GATT_WRITE_TYPE_RSP, ESP_GATT_AUTH_REQ_NONE);
  if (status != ESP_OK) {
    ESP_LOGW(TAG, "[%s] write %s failed status=%d", this->parent_->address_str(), name, status);
    return false;
  }
  return true;
}

bool OcleanHub::send_command(std::vector<uint8_t> bytes, const char *name) {
  if (!this->ble_user_enabled_) {
    // Drop, do not queue: a write queued while disabled would fire unannounced
    // whenever BLE comes back, and the optimistic entity state would lie until
    // then.
    ESP_LOGW(TAG, "[%s] command %s ignored: BLE user-disabled", this->parent_->address_str(), name);
    return false;
  }
  if (!command_permitted(this->read_only_, *this->profile_, bytes.data(), bytes.size())) {
    this->log_refusal_(name, bytes.data(), bytes.size());
    return false;
  }
  if (this->pending_writes_.size() >= MAX_PENDING_WRITES) {
    // Queue is full (brush asleep and not draining). Drop the newest write
    // instead of growing the queue without bound. Leave the BLE link alone.
    ESP_LOGW(TAG, "[%s] command %s dropped: write queue full (%u pending)", this->parent_->address_str(), name,
             (unsigned)this->pending_writes_.size());
    return false;
  }
  ESP_LOGI(TAG, "[%s] queued command %s (%u bytes)", this->parent_->address_str(), name, (unsigned)bytes.size());
  this->pending_writes_.push_back(PendingWrite{.bytes = std::move(bytes), .name = name});
  this->kick_link_();
  return true;
}

void OcleanHub::kick_link_() {
  // Bring the link up if it is down; queued work runs in the query window once
  // discovery completes. If a cycle is already in flight it runs in that window
  // (or the next one). Mirrors the capture trigger.
  bool const connected = this->node_state == espbt::ClientState::ESTABLISHED;
  if (this->holding_ && this->state_ == State::POLLING) {
    // Held link is up and idle between re-queries. Run a re-query round now so
    // the write flushes promptly instead of waiting out the charging interval.
    ESP_LOGI(TAG, "[%s] flushing queued command on held link", this->parent_->address_str());
    this->held_requery_();
    return;
  }
  if (!connected && !this->parent_->enabled) {
    ESP_LOGI(TAG, "[%s] starting poll cycle to flush queued command", this->parent_->address_str());
    // not a scheduled poll, cadence untouched
    this->begin_connect_cycle_(false);
  }
}

void OcleanHub::sync_clock() {
#ifdef USE_TIME
  if (this->time_ == nullptr) {
    ESP_LOGW(TAG, "[%s] sync-clock pressed but no time source configured", this->parent_->address_str());
    return;
  }
  std::vector<uint8_t> cmd;
  if (!this->build_clock_command_(&cmd)) {
    ESP_LOGW(TAG, "[%s] sync-clock pressed but local time is not synced yet", this->parent_->address_str());
    return;
  }
  if (!this->ble_user_enabled_) {
    ESP_LOGW(TAG, "[%s] command sync-clock ignored: BLE user-disabled", this->parent_->address_str());
    return;
  }
  if (!command_permitted(this->read_only_, *this->profile_, cmd.data(), cmd.size())) {
    this->log_refusal_("sync-clock", cmd.data(), cmd.size());
    return;
  }
  this->clock_sync_due_ = true;
  ESP_LOGI(TAG, "[%s] sync-clock due at the end of the next query round", this->parent_->address_str());
  this->kick_link_();
#else
  ESP_LOGW(TAG, "[%s] sync-clock pressed but the firmware was built without time support",
           this->parent_->address_str());
#endif
}

#ifdef USE_TIME
// Civil fields of an ESPTime as a Unix epoch, same basis as civil_to_epoch.
static int64_t epoch_of(const ESPTime &t) {
  return civil_to_epoch(t.year, t.month, t.day_of_month, t.hour, t.minute, t.second);
}
#endif

uint8_t OcleanHub::effective_tz_index_() {
#ifdef USE_TIME
  if (this->time_ != nullptr) {
    ESPTime const local = this->time_->now();
    ESPTime const utc = this->time_->utcnow();
    if (local.is_valid() && utc.is_valid()) {
      uint8_t const idx = tz_index_for_offset_seconds((int32_t)(epoch_of(local) - epoch_of(utc)));
      if (idx != 0)
        return idx;
    }
  }
#endif
  return this->tz_index_;
}

int64_t OcleanHub::local_now_epoch_() {
#ifdef USE_TIME
  if (this->time_ != nullptr) {
    ESPTime const now = this->time_->now();
    if (now.is_valid())
      return epoch_of(now);
  }
#endif
  return 0;
}

bool OcleanHub::build_clock_command_(std::vector<uint8_t> *out) {
#ifdef USE_TIME
  if (this->time_ == nullptr)
    return false;
  ESPTime const now = this->time_->now();
  if (!now.is_valid())
    return false;
  // ESPTime day_of_week is 1=Sunday..7=Saturday; the device wants 0=Sunday..6.
  uint8_t const weekday = (now.day_of_week >= 1) ? (uint8_t)(now.day_of_week - 1) : 0;
  *out = build_set_clock_command(now.year, now.month, now.day_of_month, now.hour, now.minute, now.second, weekday,
                                 this->effective_tz_index_());
  return true;
#else
  (void)out;
  return false;
#endif
}

void OcleanHub::maybe_auto_sync_clock_(const DeviceSettings &ds) {
#ifdef USE_TIME
  if (this->clock_sync_due_ || !this->auto_sync_time_ || !clock_write_permitted(this->read_only_, *this->profile_) ||
      this->time_ == nullptr || !ds.clock_valid)
    return;
  ESPTime const now = this->time_->now();
  if (!now.is_valid())
    return;
  int64_t const brush_epoch = civil_to_epoch(ds.year, ds.month, ds.day, ds.hour, ds.minute, ds.second);
  int64_t const local_epoch = epoch_of(now);
  if (!should_resync_clock(brush_epoch, local_epoch, this->sync_drift_threshold_s_))
    return;
  ESP_LOGI(TAG, "[%s] clock drift %lld s exceeds %u s, setting it at the end of this round",
           this->parent_->address_str(), (long long)(brush_epoch - local_epoch),
           (unsigned)this->sync_drift_threshold_s_);
  this->clock_sync_due_ = true;
#else
  (void)ds;
#endif
}

bool OcleanHub::write_due_clock_() {
  if (!this->clock_sync_due_ || this->state_ != State::POLLING)
    return false;
  if (this->round_brush_clock_ == 0) {
    ESP_LOGD(TAG, "[%s] sync-clock waits for a round with a settings reply", this->parent_->address_str());
    return false;
  }
  this->clock_sync_due_ = false;
  std::vector<uint8_t> cmd;
  if (!this->build_clock_command_(&cmd))
    return false;
  int64_t const shift = clock_set_shift(this->round_brush_clock_, millis() - this->round_brush_clock_ms_,
                                        set_clock_command_epoch(cmd.data(), cmd.size()));
  uint16_t const handle = this->tx_handle_(this->profile_->config_write_target);
  if (!this->write_raw_(handle, cmd.data(), cmd.size(), "sync-clock"))
    return false;
  this->clock_shift_pending_s_ = clock_shift_applies(shift) ? shift : 0;
  ESP_LOGI(TAG, "[%s] brush clock was %lld s off", this->parent_->address_str(), (long long)shift);
  return true;
}

void OcleanHub::confirm_clock_shift_(const DeviceSettings &ds) {
  int64_t const shift = this->clock_shift_pending_s_;
  int64_t const local = this->local_now_epoch_();
  if (shift == 0 || !ds.clock_valid || local <= 0)
    return;
  this->clock_shift_pending_s_ = 0;
  int64_t const drift = civil_to_epoch(ds.year, ds.month, ds.day, ds.hour, ds.minute, ds.second) - local;
  if (!clock_set_confirmed(shift, drift)) {
    ESP_LOGW(TAG, "[%s] clock set not taken (drift %lld s), stored sessions keep their time base",
             this->parent_->address_str(), (long long)drift);
    return;
  }
  this->last_session_emitted_ = shift_epoch_back(this->last_session_emitted_, shift);
  this->session_wm_pref_.save(&this->last_session_emitted_);
  this->newest_record_epoch_ = shift_epoch_back(this->newest_record_epoch_, shift);
  ESP_LOGI(TAG, "[%s] clock set back %lld s, session watermark moved with it (ts=%u)", this->parent_->address_str(),
           (long long)shift, (unsigned)this->last_session_emitted_);
}

SessionClocks OcleanHub::session_clocks_() {
  SessionClocks c{.node_local = this->local_now_epoch_(), .brush = 0};
  if (this->round_brush_clock_ != 0)
    c.brush = this->round_brush_clock_ + static_cast<int64_t>((millis() - this->round_brush_clock_ms_) / 1000);
  return c;
}

void OcleanHub::publish_clock_drift_(const DeviceSettings &ds) {
#ifdef USE_TIME
  if (this->clock_drift_sensor_ == nullptr || this->time_ == nullptr || !ds.clock_valid)
    return;
  ESPTime const now = this->time_->now();
  if (!now.is_valid())
    return;
  // Same local-time basis as the auto-sync check. Signed: positive means the
  // brush clock runs ahead of real time, negative means it lags behind.
  int64_t const brush_epoch = civil_to_epoch(ds.year, ds.month, ds.day, ds.hour, ds.minute, ds.second);
  int64_t const local_epoch = epoch_of(now);
  this->clock_drift_sensor_->publish_state((float)clamp_clock_drift(brush_epoch - local_epoch));
#else
  (void)ds;
#endif
}

void OcleanHub::publish_last_seen_() {
#ifdef USE_TIME
  if (this->last_seen_text_sensor_ == nullptr || this->time_ == nullptr)
    return;
  ESPTime now = this->time_->utcnow();
  if (!now.is_valid())
    return;
  // RFC3339 in UTC, e.g. 2026-06-06T12:34:56Z. The timestamp device class on the
  // text sensor turns this into a relative "x ago" in Home Assistant.
  char buf[24];
  now.strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ");
  this->last_seen_text_sensor_->publish_state(buf);
#endif
}

uint32_t OcleanHub::flush_pending_writes_() {
  // a refusal can only answer this round's writes
  this->round_writes_.clear();
  this->queue_value_sync_();
  uint32_t const gen = ++this->round_write_gen_;
  if (this->pending_writes_.empty())
    return 0;
  // Config writes go to the characteristic named by the active profile (the
  // main tx char on every active profile).
  uint16_t const write_handle = this->tx_handle_(this->profile_->config_write_target);
  this->round_writes_.swap(this->pending_writes_);
  uint32_t offset = 0;
  for (size_t i = 0; i < this->round_writes_.size(); i++) {
    // Nameless timeout: these are fire-once and must not cancel one another, so
    // they cannot share a name.
    this->set_timeout(offset, [this, write_handle, gen, i] {
      if (gen != this->round_write_gen_ || i >= this->round_writes_.size())
        return;
      const PendingWrite &pw = this->round_writes_[i];
      // The watchdog can disconnect before this fires. Drop the write unless
      // the link is still in the query phase, so it never lands on a dead or
      // freshly reopened connection.
      if (this->state_ != State::POLLING) {
        ESP_LOGD(TAG, "[%s] dropping queued write %s, no longer polling", this->parent_->address_str(), pw.name);
        return;
      }
      if (pw.settled)
        return;
      this->write_raw_(write_handle, pw.bytes.data(), pw.bytes.size(), pw.name);
    });
    offset += PENDING_WRITE_STAGGER_MS;
  }
  ESP_LOGI(TAG, "[%s] flushing %u queued command(s)", this->parent_->address_str(),
           (unsigned)this->round_writes_.size());
  return offset;
}

void OcleanHub::handle_battery_(const uint8_t *data, size_t len) {
  uint8_t level = 0;
  if (!parse_battery_level(data, len, &level)) {
    ESP_LOGW(TAG, "[%s] battery payload invalid (len=%u): %s", this->parent_->address_str(), (unsigned)len,
             format_hex_pretty(data, len).c_str());
    return;
  }
  ESP_LOGD(TAG, "[%s] battery %u%%", this->parent_->address_str(), level);
  esphome::oclean::OcleanHub::publish_(this->battery_sensor_, level);
  this->got_battery_ = true;
  this->maybe_finish_poll_();
}

void OcleanHub::handle_dis_read_(uint16_t uuid16, const uint8_t *data, size_t len) {
  // A device may answer a DIS read with status OK but a null value pointer;
  // std::string(nullptr, 0) is undefined, so reject it like every other reader.
  if (data == nullptr)
    return;
  // len comes straight from the device (value_len), so clamp it before building
  // the string to bound the heap a hostile peripheral could otherwise pin.
  size_t const n = std::min(len, (size_t)MAX_DIS_STRING_LEN);
  if (uuid16 == DIS_HW_REV_UUID16) {
    ESP_LOGI(TAG, "[%s] DIS hw revision raw: %s", this->parent_->address_str(), format_hex_pretty(data, n).c_str());
    HwRevisionCode code{};
    if (decode_hw_revision_code(data, n, &code)) {
      ESP_LOGI(TAG, "[%s] DIS hw revision: HH protocol 0x%04X ota 0x%04X", this->parent_->address_str(),
               (unsigned)code.protocol, (unsigned)code.ota_type);
    }
    this->hw_rev_string_ = hw_revision_text(data, n);
    esphome::oclean::OcleanHub::publish_(this->hw_rev_text_sensor_, this->hw_rev_string_);
    return;
  }
  // DIS strings come from an unauthenticated peripheral; keep printable ASCII only.
  std::string const s = dis_printable_text(data, n);
  switch (uuid16) {
    case DIS_MODEL_UUID16:
      this->model_string_ = s;
      // Select the runtime protocol profile from the model string. Every known
      // model shares the TYPE1 GATT layout, so handle resolution is identical;
      // only command routing, session decode and settings framing differ
      // between profiles.
      this->profile_ = profile_for_model(this->model_string_.c_str(), this->model_string_.size());
      ESP_LOGI(TAG, "[%s] model: %s (profile %s, confidence %u)", this->parent_->address_str(), s.c_str(),
               this->profile_->name, this->profile_->confidence);
      // Once per device-info read, so at boot and then daily rather than on
      // every poll.
      if (this->profile_->entity_model != this->model_) {
        ESP_LOGW(TAG,
                 "[%s] this brush reports %s, but the hub is built for model: %s, so its entity set does not "
                 "match the brush. Set `model: %s` on the hub in the yaml.",
                 this->parent_->address_str(), s.c_str(), brush_model_key(this->model_),
                 brush_model_key(this->profile_->entity_model));
      }
      esphome::oclean::OcleanHub::publish_(this->model_text_sensor_, s);
      this->got_model_ = true;
      this->dis_cached_ = true;
      this->last_dis_read_ms_ = millis();
      this->maybe_finish_poll_();
      break;
    case DIS_FW_REV_UUID16:
      ESP_LOGI(TAG, "[%s] DIS firmware revision: %s", this->parent_->address_str(), s.c_str());
      break;
    case DIS_SW_REV_UUID16:
      this->sw_rev_string_ = s;
      ESP_LOGI(TAG, "[%s] sw rev: %s", this->parent_->address_str(), s.c_str());
      esphome::oclean::OcleanHub::publish_(this->sw_rev_text_sensor_, s);
      break;
    default:
      break;
  }
}

void OcleanHub::publish_session_record_(const SessionRecord &r, SessionDetail detail) {
  this->shown_session_ = r;
  this->shown_session_valid_ = true;
  // Score is 0-100; a spoofed byte outside that (0xFF already means "no score")
  // is clamped so downstream stats never see an out-of-range reading.
  float score = NAN;
  if (detail == SessionDetail::FULL && r.has_score)
    score = (float)(r.score > 100 ? 100 : r.score);
  esphome::oclean::OcleanHub::publish_(this->session_score_sensor_, score);
  // Durations are 16-bit fields from the peer; bound them like score so a
  // spoofed 65535 s never reaches the entities or recorder statistics.
  bool const has_brushed_time = detail != SessionDetail::HEAD;
  esphome::oclean::OcleanHub::publish_(this->session_duration_sensor_, (float)clamp_session_duration(r.duration_s));
  esphome::oclean::OcleanHub::publish_(this->session_valid_duration_sensor_,
                                       has_brushed_time ? (float)clamp_session_duration(r.valid_duration_s) : NAN);
  if (this->session_mode_text_sensor_ != nullptr) {
    // Decode the scheme id into the select's option label; an id outside the
    // preset table falls back to the bare number.
    std::string scheme_name;
#ifdef USE_SELECT
    if (this->scheme_select_ != nullptr && this->profile_->cloud_scheme_ids)
      scheme_name = this->scheme_select_->name_for_pnum(r.scheme);
#endif
    if (scheme_name.empty())
      scheme_name = to_string((unsigned)r.scheme);
    this->session_mode_text_sensor_->publish_state(scheme_name);
  }
  esphome::oclean::OcleanHub::publish_(
      this->session_coverage_sensor_,
      has_brushed_time ? session_coverage_percent(r.valid_duration_s, r.duration_s) : NAN);
  for (size_t i = 0; i < SESSION_ZONES_MAX; i++) {
    bool const known = detail == SessionDetail::FULL && r.zones[i] != SESSION_ZONE_ABSENT;
    esphome::oclean::OcleanHub::publish_(this->zone_sensors_[i], known ? (float)r.zones[i] : NAN);
  }
  bool const has_pressure = detail == SessionDetail::FULL && r.over_pressure_s != SESSION_PRESSURE_ABSENT;
  esphome::oclean::OcleanHub::publish_(this->session_over_pressure_sensor_,
                                       has_pressure ? (float)clamp_session_duration(r.over_pressure_s) : NAN);
  esphome::oclean::OcleanHub::publish_(this->session_max_pressure_sensor_, has_pressure ? (float)r.pressure_max : NAN);
  for (size_t i = 0; i < SESSION_QUADRANTS_COUNT; i++) {
    bool const known = detail == SessionDetail::FULL && r.quadrants[i] <= 100;
    esphome::oclean::OcleanHub::publish_(this->quadrant_sensors_[i], known ? (float)r.quadrants[i] : NAN);
  }
  if (this->session_time_text_sensor_ != nullptr) {
    // 32, not 24: date fields are unvalidated uint8, three digits each in the
    // worst case (26 bytes with the terminator)
    char ts_buf[32];
    snprintf(ts_buf, sizeof(ts_buf), "%04u-%02u-%02u %02u:%02u:%02u", r.year, r.month, r.day, r.hour, r.minute,
             r.second);
    this->session_time_text_sensor_->publish_state(ts_buf);
  }
}

void OcleanHub::schedule_next_session_publish_() {
  if (this->pending_session_publish_.empty())
    return;
  // Publish one queued backfill record per loop iteration. Spacing past the API
  // batch delay guarantees each record's entity states flush (landing their own
  // recorder row) before the next record overwrites them.
  this->set_timeout("session_publish", SESSION_PUBLISH_STAGGER_MS, [this] {
    if (this->pending_session_publish_.empty())
      return;
    SessionRecord const rec = this->pending_session_publish_.front();
    this->pending_session_publish_.erase(this->pending_session_publish_.begin());
    this->publish_session_record_(rec, SessionDetail::FULL);
    this->schedule_next_session_publish_();
  });
}

void OcleanHub::handle_session_notify_(const uint8_t *data, size_t len) {
  switch (this->profile_->session_format) {
    case SessionFormat::FIXED_42:
      this->handle_fixed_session_notify_(data, len);
      break;
    case SessionFormat::VARIABLE:
      this->handle_variable_session_notify_(data, len);
      break;
    case SessionFormat::NONE:
      // unknown record layout: the dispatcher already hex-dumped the bytes, and
      // decoding them on a guess would publish nonsense
      break;
  }
}

bool OcleanHub::skip_after_inline_(const uint8_t *data, size_t len) {
  if (!this->inline_seen_this_round_)
    return false;
  // A brush in the middle of a session answers count=0 and still streams its
  // unread records behind the header. Nothing is confirmed this round, so the
  // next poll gets them whole.
  if (!this->after_inline_logged_) {
    this->after_inline_logged_ = true;
    ESP_LOGD(TAG, "[%s] record packets after a count=0 header, left for the next poll: %s",
             this->parent_->address_str(), format_hex_pretty(data, len).c_str());
  }
  return true;
}

void OcleanHub::handle_fixed_session_notify_(const uint8_t *data, size_t len) {
  // past the end of the stream everything on this channel is an enrichment
  // push, not more record bytes
  if (this->session_asm_.complete()) {
    this->handle_enrichment_notify_(data, len);
    return;
  }
  if (this->session_asm_.failed() || this->skip_after_inline_(data, len))
    return;
  // Inline count=0 reply: no unread sessions, but the head of ring slot 0 rides
  // along, the oldest session of the last batch handed over. Published live and
  // never persisted, since a genuinely new session always arrives as a full
  // ring. The epoch gate keeps it from replacing a newer session and from
  // blanking that one's score and zones.
  SessionRecord inl{};
  if (!this->session_asm_.started() && decode_inline_0307(data, len, &inl)) {
    this->inline_seen_this_round_ = true;
    uint32_t const ts = session_record_epoch(inl);
    ESP_LOGI(TAG,
             "[%s] inline session %04u-%02u-%02u %02u:%02u:%02u "
             "scheme=%u dur=%us valid=%us (no unread ring)",
             this->parent_->address_str(), inl.year, inl.month, inl.day, inl.hour, inl.minute, inl.second,
             (unsigned)inl.scheme, (unsigned)inl.duration_s, (unsigned)inl.valid_duration_s);
    if (accept_inline_record(inl, this->newest_record_epoch_,
                             this->shown_session_valid_ ? &this->shown_session_ : nullptr, this->session_clocks_())) {
      this->publish_session_record_(inl, SessionDetail::NO_SCORE);
      this->newest_record_epoch_ = ts;
    }
    return;
  }
  bool const done = this->session_asm_.feed(data, len);
  if (this->session_asm_.failed()) {
    ESP_LOGW(TAG, "[%s] session stream rejected (bad header)", this->parent_->address_str());
    return;
  }
  if (!done)
    return;

  uint16_t const count = this->session_asm_.record_count();
  ESP_LOGD(TAG, "[%s] session stream complete: %u records", this->parent_->address_str(), (unsigned)count);
  // one decode pass; every decision below, newest included, runs on this vector
  std::vector<SessionRecord> records;
  records.reserve(count);
  for (uint16_t i = 0; i < count; i++) {
    SessionRecord rec{};
    if (this->session_asm_.record(i, &rec))
      records.push_back(rec);
  }
  // indexed off the reassembler, not the plan, so a failed decode only
  // mislabels the raw dump
  int const slot = this->session_asm_.newest_index();
  const uint8_t *raw = slot >= 0 ? this->session_asm_.raw_record((uint16_t)slot) : nullptr;
  this->ingest_session_records_(records, raw, raw != nullptr ? SESSION_RECORD_SIZE : 0);
}

void OcleanHub::handle_variable_session_notify_(const uint8_t *data, size_t len) {
  VarSessionAssembler &assembler = this->session_v20_asm_;
  if (assembler.complete() || assembler.empty() || assembler.failed() || this->skip_after_inline_(data, len))
    return;
  SessionRecord inl{};
  if (!assembler.started() && decode_inline_0307_v20(data, len, &inl)) {
    this->inline_seen_this_round_ = true;
    ESP_LOGI(TAG,
             "[%s] inline record %04u-%02u-%02u %02u:%02u:%02u "
             "scheme=%u program=%us brushed=%us (oldest in the store)",
             this->parent_->address_str(), inl.year, inl.month, inl.day, inl.hour, inl.minute, inl.second,
             (unsigned)inl.scheme, (unsigned)inl.duration_s, (unsigned)inl.valid_duration_s);
    if (this->profile_->inline_is_session) {
      this->ingest_inline_session_(inl);
    } else if (accept_inline_record(inl, this->newest_record_epoch_,
                                    this->shown_session_valid_ ? &this->shown_session_ : nullptr,
                                    this->session_clocks_())) {
      this->publish_session_record_(inl, SessionDetail::HEAD);
      this->newest_record_epoch_ = session_record_epoch(inl);
    }
    return;
  }
  bool const done = assembler.feed(data, len);
  if (assembler.failed()) {
    ESP_LOGW(TAG, "[%s] session stream rejected (bad header)", this->parent_->address_str());
    return;
  }
  if (assembler.empty()) {
    ESP_LOGD(TAG, "[%s] no sessions on the brush", this->parent_->address_str());
    return;
  }
  if (!done)
    return;

  size_t const count = assembler.record_count();
  ESP_LOGD(TAG, "[%s] session stream complete: %u records", this->parent_->address_str(), (unsigned)count);
  std::vector<SessionRecord> records;
  records.reserve(count);
  for (size_t i = 0; i < count; i++) {
    SessionRecord rec{};
    if (assembler.record(i, &rec))
      records.push_back(rec);
  }
  int const slot = assembler.newest_index();
  size_t raw_len = 0;
  const uint8_t *raw = slot >= 0 ? assembler.raw_record((size_t)slot, &raw_len) : nullptr;
  this->ingest_session_records_(records, raw, raw_len);
}

void OcleanHub::ingest_session_records_(const std::vector<SessionRecord> &records, const uint8_t *newest_raw,
                                        size_t newest_raw_len) {
  SessionIngestPlan plan =
      plan_session_ingest(records, this->last_session_emitted_, this->newest_record_epoch_, this->session_clocks_());

  for (const auto &rec : plan.implausible) {
    ESP_LOGW(TAG, "[%s] dropping session dated %04u-%02u-%02u: implausibly future", this->parent_->address_str(),
             rec.year, rec.month, rec.day);
  }
  // events are not batched, entity state is. Hence the one-per-loop publish below.
  for (const auto &rec : plan.to_publish)
    this->emit_session_event_(rec, session_record_epoch(rec));
  if (plan.new_watermark > this->last_session_emitted_) {
    this->last_session_emitted_ = plan.new_watermark;
    this->session_wm_pref_.save(&this->last_session_emitted_);
  }
  ESP_LOGD(TAG, "[%s] session events emitted: %u (watermark ts=%u)", this->parent_->address_str(),
           (unsigned)plan.to_publish.size(), (unsigned)this->last_session_emitted_);
  // Confirmed only now, with the events out and the watermark stored: once the
  // brush has its 0202, a record lost on the way is not served again.
  if (this->state_ == State::POLLING && should_confirm_sessions(this->profile_->sends_clear_running_data, plan)) {
    static const uint8_t CLEAR_RUNNING_DATA_CMD[] = {0x02, 0x02};
    this->write_raw_(this->tx_main_handle_, CLEAR_RUNNING_DATA_CMD, sizeof(CLEAR_RUNNING_DATA_CMD),
                     "CLEAR_RUNNING_DATA");
  } else if (!plan.implausible.empty()) {
    ESP_LOGD(TAG, "[%s] sessions not confirmed: %u held back", this->parent_->address_str(),
             (unsigned)plan.implausible.size());
  }

  if (plan.have_newest) {
    const SessionRecord &r = plan.newest;
    char score_buf[8];
    if (r.has_score) {
      snprintf(score_buf, sizeof(score_buf), "%u", (unsigned)r.score);
    } else {
      snprintf(score_buf, sizeof(score_buf), "%s", session_voided(r) ? "void" : "-");
    }
    ESP_LOGD(TAG,
             "[%s] newest session %04u-%02u-%02u %02u:%02u:%02u "
             "scheme=%u dur=%us valid=%us score=%s",
             this->parent_->address_str(), r.year, r.month, r.day, r.hour, r.minute, r.second, (unsigned)r.scheme,
             (unsigned)r.duration_s, (unsigned)r.valid_duration_s, score_buf);

    // Persisted because the brush never resends an already-read ring: without
    // this a reboot blanks the session entities until the next brushing.
    if (plan.persist_newest) {
      PersistedSession const ps{
          .magic = PERSISTED_SESSION_MAGIC,
          .version = PERSISTED_SESSION_VERSION,
          .partial = 0,
          .record = r,
      };
      this->session_last_pref_.save(&ps);
      this->newest_record_epoch_ = plan.new_newest_epoch;
    }

    // bytes past the mapped offsets are still unidentified
    if (newest_raw != nullptr) {
      ESP_LOGI(TAG, "[%s] newest raw: %s", this->parent_->address_str(),
               format_hex_pretty(newest_raw, newest_raw_len).c_str());
    }
  }

  // The oldest goes out now, so the common case of one new session costs no
  // extra latency; the rest are staggered, newest last. A re-served ring with
  // nothing new is republished to keep the live state right without adding a
  // history row.
  if (!plan.to_publish.empty()) {
    this->publish_session_record_(plan.to_publish.front(), SessionDetail::FULL);
    this->pending_session_publish_.assign(plan.to_publish.begin() + 1, plan.to_publish.end());
    this->schedule_next_session_publish_();
  } else if (plan.have_newest && plan.newest_plausible) {
    this->publish_session_record_(plan.newest, SessionDetail::FULL);
  }

  // The record stream is in. Hold the link a short while longer for a possible
  // brush-areas enrichment push (021f), which the device sends after the stream
  // only when fresh sessions are present, then disconnect.
  this->cancel_timeout("capture_hold");
  this->set_timeout("enrichment_wait", ENRICHMENT_WAIT_MS, [this] {
    ESP_LOGI(TAG, "[%s] enrichment window ended", this->parent_->address_str());
    // maybe_finish_poll_ may have already torn the link down by now. Only act
    // if the link is still up, to avoid a spurious second teardown.
    if (this->state_ != State::IDLE && this->state_ != State::DISCONNECTING) {
      this->end_query_window_("enrichment window ended");
    } else {
      this->capture_active_ = false;
    }
  });
}

void OcleanHub::ingest_inline_session_(const SessionRecord &inl) {
  SessionDetail const detail = inl.valid_duration_s != 0 ? SessionDetail::NO_SCORE : SessionDetail::HEAD;
  SessionIngestPlan const plan =
      plan_session_ingest({inl}, this->last_session_emitted_, this->newest_record_epoch_, this->session_clocks_());
  if (!plan.implausible.empty()) {
    ESP_LOGW(TAG, "[%s] dropping session dated %04u-%02u-%02u: implausibly future", this->parent_->address_str(),
             inl.year, inl.month, inl.day);
    return;
  }
  for (const auto &rec : plan.to_publish)
    this->emit_session_event_(rec, session_record_epoch(rec));
  if (plan.new_watermark > this->last_session_emitted_) {
    this->last_session_emitted_ = plan.new_watermark;
    this->session_wm_pref_.save(&this->last_session_emitted_);
  }
  // the entities move only forward: the oldest stored record can predate the
  // session they show
  if (plan.persist_newest) {
    PersistedSession const ps{
        .magic = PERSISTED_SESSION_MAGIC,
        .version = PERSISTED_SESSION_VERSION,
        .partial = static_cast<uint8_t>(detail),
        .record = inl,
    };
    this->session_last_pref_.save(&ps);
    this->newest_record_epoch_ = plan.new_newest_epoch;
    this->publish_session_record_(inl, detail);
  }
  uint32_t const epoch = session_record_epoch(inl);
  if (this->state_ != State::POLLING ||
      !should_clear_inline(this->profile_->clears_inline_when_docked, this->round_status_seen_, this->docked_last_,
                           plan, epoch, this->inline_cleared_epoch_))
    return;
  if (this->read_only_) {
    ESP_LOGD(TAG, "[%s] read-only: inline record left in the store", this->parent_->address_str());
    return;
  }
  // the next session then lands at the start of the store and heads the next reply
  static const uint8_t CLEAR_RUNNING_DATA_CMD[] = {0x02, 0x02};
  if (this->write_raw_(this->tx_main_handle_, CLEAR_RUNNING_DATA_CMD, sizeof(CLEAR_RUNNING_DATA_CMD),
                       "CLEAR_RUNNING_DATA"))
    this->inline_clear_sent_epoch_ = epoch;
}

bool OcleanHub::handle_inline_clear_ack_(const uint8_t *data, size_t len) {
  if (!is_bare_ack(data, len, 0x02, 0x02))
    return false;
  if (this->inline_clear_sent_epoch_ != 0) {
    this->inline_cleared_epoch_ = this->inline_clear_sent_epoch_;
    this->inline_clear_sent_epoch_ = 0;
    ESP_LOGD(TAG, "[%s] 0202 acked, store cleared after the inline record", this->parent_->address_str());
  } else {
    ESP_LOGD(TAG, "[%s] 0202 acked, sessions confirmed", this->parent_->address_str());
  }
  return true;
}

void OcleanHub::emit_session_event_(const SessionRecord &r, uint32_t ts) {
  // The brush clock runs on local wall time, so the record epoch (civil fields
  // read as if UTC) is local-as-UTC. The record's own time zone gives the true
  // UTC instant even for a session read after a DST change; a record without
  // one falls back to the node offset now. The dedup watermark (the ts
  // argument) stays on the unshifted record epoch, so this conversion does not
  // touch session ordering or persisted state.
  int64_t node_offset = 0;
#ifdef USE_TIME
  if (this->time_ != nullptr) {
    ESPTime const local = this->time_->now();
    ESPTime const utc = this->time_->utcnow();
    if (local.is_valid() && utc.is_valid())
      node_offset = epoch_of(local) - epoch_of(utc);
  }
#endif
  auto const event_ts = (uint32_t)((int64_t)ts - session_utc_offset_seconds(r, node_offset));
  std::map<std::string, std::string> data;
  data["device"] = this->parent_->address_str();
  data["ts"] = to_string(event_ts);
  data["local"] = str_sprintf("%04u-%02u-%02uT%02u:%02u:%02u", r.year, r.month, r.day, r.hour, r.minute, r.second);
  // Clamp score/coverage/durations the same way the entity publish does: an
  // out-of-range field from a spoofed record must not reach the recorder
  // statistics.
  unsigned const score = r.score > 100 ? 100 : r.score;
  data["score"] = r.has_score ? to_string(score) : std::string("-");
  data["duration"] = to_string((unsigned)clamp_session_duration(r.duration_s));
  data["valid"] = to_string((unsigned)clamp_session_duration(r.valid_duration_s));
  data["scheme"] = to_string((unsigned)r.scheme);
  uint32_t coverage =
      r.duration_s > 0 ? (uint32_t)(((100UL * (uint32_t)r.valid_duration_s) + (r.duration_s / 2)) / r.duration_s) : 0;
  if (coverage > 100)
    coverage = 100;
  data["coverage"] = to_string(coverage);
  std::string zones;
  for (size_t i = 0; i < session_zone_count(r); i++) {
    if (i > 0)
      zones += ',';
    zones += r.zones[i] == SESSION_ZONE_ABSENT ? std::string("-") : to_string((unsigned)r.zones[i]);
  }
  data["zones"] = zones;
  if (r.over_pressure_s != SESSION_PRESSURE_ABSENT) {
    data["over_pressure"] = to_string((unsigned)clamp_session_duration(r.over_pressure_s));
    data["max_pressure"] = to_string((unsigned)r.pressure_max);
  }
  ESP_LOGI(TAG, "[%s] session event %s score=%s scheme=%s", this->parent_->address_str(), data["local"].c_str(),
           data["score"].c_str(), data["scheme"].c_str());
  // fires whether or not the HA event below is compiled in
  for (auto *trigger : this->session_triggers_)
    trigger->trigger(r);
  // without homeassistant_services the api component turns this call into a
  // static_assert, so gate it and let the firmware build without events
#ifdef USE_API_HOMEASSISTANT_SERVICES
  this->fire_homeassistant_event("esphome.oclean_session", data);
#endif
}

void OcleanHub::handle_enrichment_notify_(const uint8_t *data, size_t len) {
  // Post-stream notify on the session channel: brush-areas push (021f) or meta.
  // This channel is fully peer-controlled, so keep the raw dump at DEBUG rather
  // than amplifying it to INFO. Never observed on the owned Y3P brushes.
  ESP_LOGD(TAG, "[%s] post-stream notify (enrichment) len=%u data=%s", this->parent_->address_str(), (unsigned)len,
           format_hex_pretty(data, len).c_str());
  BrushAreasPush ba{};
  if (decode_brush_areas_push(data, len, &ba)) {
    // 8 values x 3 digits + 7 separators = 31. Clamp keeps the arithmetic sound
    // if that ever stops holding.
    char b[48];
    size_t n = 0;
    for (size_t i = 0; i < BRUSH_AREAS_COUNT && n < sizeof(b) - 1; i++) {
      int const w = snprintf(b + n, sizeof(b) - n, "%s%u", i ? "," : "", ba.values[i]);
      if (w <= 0)
        break;
      n = std::min(n + (size_t)w, sizeof(b) - 1);
    }
    ESP_LOGD(TAG, "[%s] brush-areas push (left=0-3 right=4-7): [%s]", this->parent_->address_str(), b);
  }
}

void OcleanHub::handle_main_notify_(const uint8_t *data, size_t len) {
  if (len >= 2 && data[0] == 0x03 && data[1] == 0x03) {
    StatusResponse st{};
    if (parse_status_response(data, len, &st)) {
      bool const charging = status_is_charging(st.charging_raw);
      bool const docked = status_is_docked(st.charging_raw);
      ESP_LOGI(TAG, "[%s] status: battery %u%% %umV charging=%s docked=%s (byte2=0x%02X)", this->parent_->address_str(),
               st.battery, (unsigned)st.voltage_mv, ONOFF(charging), ONOFF(docked), st.charging_raw);
      this->round_status_seen_ = true;
      // STATUS carries the same battery byte as the battery characteristic,
      // which is only read at connect; publishing from here keeps the sensor
      // moving on a held link that never re-reads it.
      esphome::oclean::OcleanHub::publish_(this->battery_sensor_, (float)st.battery);
      if (status_voltage_plausible(st.voltage_mv))
        esphome::oclean::OcleanHub::publish_(this->battery_voltage_sensor_, (float)st.voltage_mv / 1000.0f);
      // Remember the dock-presence state so the next adaptive-poll tick picks the
      // fast (docked) or slow (battery) interval. The HA charging sensor below
      // tracks the narrower actively-charging state instead.
      this->charging_last_ = charging;
      this->docked_last_ = docked;
      esphome::oclean::OcleanHub::publish_(this->charging_binary_sensor_, charging);
      esphome::oclean::OcleanHub::publish_(this->docked_binary_sensor_, docked);
      // A held link ends on the first STATUS that reports the brush off the dock.
      // The brush sends nothing unasked, so that is the next held re-query, up to
      // charging_interval after the lift. A fully-charged brush still on the dock
      // stays held.
      if (this->holding_ && !docked) {
        ESP_LOGI(TAG, "[%s] leaving held mode (off dock)", this->parent_->address_str());
        this->disconnect_();
        return;
      }
    }
  } else if (len >= 2 && data[0] == 0x03 && data[1] == 0x02 &&
             this->profile_->settings_kind != SettingsKind::SETTINGS_NONE) {
    // The settings response is a two-frame transfer. Feed both 0302 frames into
    // the reassembler and publish from the 34-byte buffer as fields arrive. Both
    // settings kinds share the transfer and the continuation region.
    bool const had_start = this->settings_asm_.has_start();
    this->settings_asm_.feed(data, len);
    // once per transfer: has_start stays set while the continuation frame arrives
    bool const start_arrived = !had_start && this->settings_asm_.has_start();
    DeviceSettings ds{};
    parse_device_settings(this->settings_asm_.buffer(), &ds);
    if (this->settings_asm_.has_cont()) {
      // Continuation region: device clock, config toggles, brush-head usage.
      ESP_LOGI(TAG,
               "[%s] settings: clock %04u-%02u-%02u %02u:%02u:%02u "
               "over_pressure=%s area_reminder=%s head_days=%u head_sessions=%u "
               "tz=%u head_max=%umin lang=%u",
               this->parent_->address_str(), ds.year, ds.month, ds.day, ds.hour, ds.minute, ds.second,
               ONOFF(ds.over_pressure), ONOFF(ds.area_reminder), ds.head_used_days, ds.head_used_times, ds.tz_index,
               ds.head_max, ds.device_language);
      if (this->device_clock_text_sensor_ != nullptr && ds.clock_valid) {
        // clock_valid bounds the fields to two digits, but the compiler cannot
        // see that; 32 keeps -Wformat-truncation quiet
        char clk[32];
        snprintf(clk, sizeof(clk), "%04u-%02u-%02u %02u:%02u:%02u", ds.year, ds.month, ds.day, ds.hour, ds.minute,
                 ds.second);
        this->device_clock_text_sensor_->publish_state(clk);
      }
      if (ds.clock_valid) {
        this->round_brush_clock_ = civil_to_epoch(ds.year, ds.month, ds.day, ds.hour, ds.minute, ds.second);
        this->round_brush_clock_ms_ = millis();
      }
      this->confirm_clock_shift_(ds);
      this->publish_clock_drift_(ds);
      this->maybe_auto_sync_clock_(ds);
#ifdef USE_SWITCH
      if (this->over_pressure_switch_ != nullptr)
        this->over_pressure_switch_->publish_state(ds.over_pressure);
      if (this->area_reminder_switch_ != nullptr)
        this->area_reminder_switch_->publish_state(ds.area_reminder);
#endif
      esphome::oclean::OcleanHub::publish_(this->head_used_days_sensor_, (float)clamp_head_counter(ds.head_used_days));
      esphome::oclean::OcleanHub::publish_(this->head_used_times_sensor_,
                                           (float)clamp_head_counter(ds.head_used_times));
      esphome::oclean::OcleanHub::publish_(this->timezone_text_sensor_, timezone_index_to_string(ds.tz_index));
#ifdef USE_SELECT
      if (this->language_select_ != nullptr)
        this->language_select_->publish_language(ds.device_language);
#endif
#ifdef USE_NUMBER
      // 0 sits below the entity's range, so it is logged and not published
      if (this->head_max_number_ != nullptr) {
        if (ds.head_max >= 1) {
          this->head_max_number_->publish_state((float)ds.head_max);
        } else {
          ESP_LOGD(TAG, "[%s] head_max readback 0, not published", this->parent_->address_str());
        }
      }
#endif
    }
    if (start_arrived && this->profile_->settings_kind == SettingsKind::SETTINGS_V20_34B) {
      this->publish_v20_start_settings_(this->settings_asm_.buffer());
    } else if (start_arrived) {
      // Start region: scheme pNum drives the select readback; the config toggles
      // and the raw indices correct their optimistic state.
#ifdef USE_SELECT
      if (this->scheme_select_ != nullptr)
        this->scheme_select_->publish_pnum(ds.scheme_pnum);
#endif
      ESP_LOGI(TAG,
               "[%s] settings: brush_mode=%s volume=%s calendar=%s auto=%s "
               "raise_wake=%s pause=%s fill=%s splash=%s theme=%u vol_idx=%u",
               this->parent_->address_str(), ONOFF(ds.brush_mode_on), ONOFF(ds.volume_enabled),
               ONOFF(ds.calendar_enabled), ONOFF(ds.auto_mode), ONOFF(ds.raise_wake), ONOFF(ds.brush_pause),
               ONOFF(ds.fill_brush), ONOFF(ds.splash_prevent), ds.device_theme, ds.volume_index);
      // Writable config toggles: correct their optimistic state from the buffer.
#ifdef USE_SWITCH
      if (this->brush_pause_switch_ != nullptr)
        this->brush_pause_switch_->publish_state(ds.brush_pause);
      if (this->raise_wake_switch_ != nullptr)
        this->raise_wake_switch_->publish_state(ds.raise_wake);
      if (this->brush_mode_switch_ != nullptr)
        this->brush_mode_switch_->publish_state(ds.brush_mode_on);
#endif
      // Read-only toggles stay binary sensors. fill_brush and auto_mode are here
      // too: the brush rejects their write opcodes, so they are state, not config.
      esphome::oclean::OcleanHub::publish_(this->volume_enabled_binary_sensor_, ds.volume_enabled);
      esphome::oclean::OcleanHub::publish_(this->calendar_enabled_binary_sensor_, ds.calendar_enabled);
      esphome::oclean::OcleanHub::publish_(this->splash_prevent_binary_sensor_, ds.splash_prevent);
      esphome::oclean::OcleanHub::publish_(this->fill_brush_binary_sensor_, ds.fill_brush);
      esphome::oclean::OcleanHub::publish_(this->auto_mode_binary_sensor_, ds.auto_mode);
      esphome::oclean::OcleanHub::publish_(this->device_theme_sensor_, (float)ds.device_theme);
      esphome::oclean::OcleanHub::publish_(this->volume_index_sensor_, (float)ds.volume_index);
      esphome::oclean::OcleanHub::publish_(this->head_used_time_sensor_, (float)clamp_head_counter(ds.head_used_time));
    }
  } else if (this->handle_write_refusal_(data, len) || this->handle_inline_clear_ack_(data, len) ||
             this->handle_value_sync_ack_(data, len) || this->handle_status_reply_(data, len)) {
    // handled inside
  } else {
    // Any other frame on the main notify char: device-info replies, command
    // ACKs and anything not yet mapped. Debug-level raw dump keeps ACKs
    // visible when diagnosing a write.
    ESP_LOGD(TAG, "[%s] main notify (unmapped): %s", this->parent_->address_str(),
             format_hex_pretty(data, len).c_str());
  }
}

void OcleanHub::publish_v20_start_settings_(const uint8_t *buf) {
  DeviceSettingsV20Start s{};
  parse_device_settings_v20_start(buf, &s);
  ESP_LOGI(TAG,
           "[%s] settings: battery=%u%% mode=%u mode_num=%u scheme_type=%u brush_mode=%s raise_wake=%s auto=%s "
           "voice=%s voice_fast=%s voice_pressure=%s festival=%s auto_update=%s network=%u bus=%u",
           this->parent_->address_str(), s.battery, s.mode, s.mode_num, s.scheme_type, ONOFF(s.brush_mode_on),
           ONOFF(s.raise_wake), ONOFF(s.auto_mode), ONOFF(s.voice), ONOFF(s.voice_fast_brushing),
           ONOFF(s.voice_pressure), ONOFF(s.festival_reminder), ONOFF(s.auto_update), s.network_status, s.bus_brushing);
  if (s.battery <= 100)
    esphome::oclean::OcleanHub::publish_(this->battery_sensor_, (float)s.battery);
  this->voice_prompts_[0] = s.voice;
  this->voice_prompts_[1] = s.voice_fast_brushing;
  this->voice_prompts_[2] = s.voice_pressure;
  this->voice_prompts_known_ = true;
#ifdef USE_SWITCH
  if (this->raise_wake_switch_ != nullptr)
    this->raise_wake_switch_->publish_state(s.raise_wake);
  if (this->brush_mode_switch_ != nullptr)
    this->brush_mode_switch_->publish_state(s.brush_mode_on);
  if (this->auto_mode_switch_ != nullptr)
    this->auto_mode_switch_->publish_state(s.auto_mode);
  if (this->festival_reminder_switch_ != nullptr)
    this->festival_reminder_switch_->publish_state(s.festival_reminder);
  if (this->voice_teaching_switch_ != nullptr)
    this->voice_teaching_switch_->publish_state(s.bus_brushing != 0);
  for (size_t i = 0; i < VOICE_PROMPT_COUNT; i++) {
    if (this->voice_prompt_switches_[i] != nullptr)
      this->voice_prompt_switches_[i]->publish_state(this->voice_prompts_[i]);
  }
#endif
#ifdef USE_SELECT
  // the active mode: 1-5 picked on the screen, 6 voice teaching, or the id of
  // the program written over BLE
  if (this->scheme_select_ != nullptr)
    this->scheme_select_->publish_pnum(s.mode);
#endif
  esphome::oclean::OcleanHub::publish_(this->auto_mode_binary_sensor_, s.auto_mode);
  esphome::oclean::OcleanHub::publish_(this->head_used_time_sensor_, (float)clamp_head_counter(s.head_used_time));
  esphome::oclean::OcleanHub::publish_(this->auto_update_binary_sensor_, s.auto_update);
  esphome::oclean::OcleanHub::publish_(this->network_binary_sensor_, s.network_status != 0);
  esphome::oclean::OcleanHub::publish_(this->voice_teaching_binary_sensor_, s.bus_brushing != 0);
  esphome::oclean::OcleanHub::publish_(this->device_mode_sensor_, (float)s.mode);
  esphome::oclean::OcleanHub::publish_(this->mode_number_sensor_, (float)s.mode_num);
}

bool OcleanHub::handle_status_reply_(const uint8_t *data, size_t len) {
  uint8_t status = 0;
  if (parse_status_reply(data, len, 0x03, 0x14, &status)) {
    ESP_LOGI(TAG, "[%s] running state: %u (%s)", this->parent_->address_str(), status,
             format_hex_pretty(data, len).c_str());
    esphome::oclean::OcleanHub::publish_(this->running_state_sensor_, (float)status);
    return true;
  }
  binary_sensor::BinarySensor *target = nullptr;
  const char *what = nullptr;
  bool on = false;
  if (parse_status_reply(data, len, 0x03, 0x16, &status)) {
    target = this->area_guidance_binary_sensor_;
    what = "zone guidance";
    on = status != 0;
  } else if (parse_status_reply(data, len, 0x03, 0xA0, &status)) {
    target = this->demo_mode_binary_sensor_;
    what = "retail display mode";
    on = status != 0;
  } else if (parse_status_reply(data, len, 0x02, 0x34, &status)) {
    // the app reads 1 as provisioned and stops its network check on anything else
    target = this->wifi_configured_binary_sensor_;
    what = "wi-fi provisioned";
    on = status == 1;
  } else {
    return false;
  }
  ESP_LOGI(TAG, "[%s] %s: %s (%s)", this->parent_->address_str(), what, ONOFF(on),
           format_hex_pretty(data, len).c_str());
  esphome::oclean::OcleanHub::publish_(target, on);
#ifdef USE_OCLEAN_BLUFI
  // The flag sits in the brush's NVS, so 0 means its Wi-Fi is gone (a factory
  // reset): what the hub confirmed no longer holds, provision again.
  if (data[0] == 0x02 && data[1] == 0x34 && !on && this->synced_.fp[static_cast<size_t>(SyncSlot::WIFI)] != 0) {
    this->sync_attempt_fp_[static_cast<size_t>(SyncSlot::WIFI)] = 0;
    this->store_synced_(SyncSlot::WIFI, 0, "Wi-Fi");
  }
#endif
#ifdef USE_SWITCH
  if (data[0] == 0x03 && data[1] == 0xA0 && this->demo_mode_switch_ != nullptr)
    this->demo_mode_switch_->publish_state(on);
#endif
  return true;
}

bool OcleanHub::handle_write_refusal_(const uint8_t *data, size_t len) {
  if (!is_write_refusal(data, len))
    return false;
  auto &writes = this->round_writes_;
  auto const it = std::ranges::find_if(writes, [data](const PendingWrite &pw) {
    return !pw.settled && pw.bytes.size() >= 2 && pw.bytes[0] == data[0] && pw.bytes[1] == data[1];
  });
  if (it == writes.end()) {
    ESP_LOGW(TAG, "[%s] write %02X%02X refused while brushing", this->parent_->address_str(), data[0], data[1]);
    return true;
  }
  auto const first = static_cast<size_t>(it - writes.begin());
  size_t last = first;
  // a program split over 0206 and 020B goes again as a pair
  if (data[1] == 0x06 && first + 1 < writes.size() && writes[first + 1].bytes.size() >= 2 &&
      writes[first + 1].bytes[0] == 0x02 && writes[first + 1].bytes[1] == 0x0B)
    last = first + 1;
  bool const retry = writes[first].retries == 0 && this->ble_user_enabled_ &&
                     this->pending_writes_.size() + (last - first) < MAX_PENDING_WRITES;
  for (size_t i = first; i <= last; i++) {
    writes[i].settled = true;
    if (retry) {
      this->pending_writes_.push_back(PendingWrite{
          .bytes = writes[i].bytes,
          .name = writes[i].name,
          .retries = static_cast<uint8_t>(writes[i].retries + 1),
          .settled = false,
      });
    }
  }
  if (retry) {
    ESP_LOGW(TAG, "[%s] %s refused while brushing, sending it again next round", this->parent_->address_str(),
             writes[first].name);
  } else {
    ESP_LOGW(TAG, "[%s] %s refused while brushing, dropped", this->parent_->address_str(), writes[first].name);
  }
  return true;
}

bool OcleanHub::language_available(uint8_t id) {
  uint8_t const last = max_language_id(this->model_string_.c_str(), this->model_string_.size());
  if (last == 0 || id <= last)
    return true;
  ESP_LOGW(TAG, "[%s] language %u not sent: %s firmware stops at %u and would show English",
           this->parent_->address_str(), id, this->model_string_.c_str(), last);
  return false;
}

bool OcleanHub::set_voice_prompt(uint8_t index, bool on) {
  if (index >= VOICE_PROMPT_COUNT)
    return false;
  if (!this->voice_prompts_known_) {
    ESP_LOGW(TAG, "[%s] voice prompts not read from the brush yet, write refused", this->parent_->address_str());
    return false;
  }
  if (!voice_prompt_write_takes(index, this->voice_prompts_[0])) {
    ESP_LOGW(TAG, "[%s] voice prompts are off, the brush would drop this flag; write refused",
             this->parent_->address_str());
    return false;
  }
  auto flags = this->voice_prompts_;
  flags[index] = on;
  if (!this->send_command(build_voice_prompts_command(flags), "voice-prompts"))
    return false;
  // a second toggle before the readback must build on this one, not undo it
  this->voice_prompts_[index] = on;
  return true;
}

uint32_t OcleanHub::value_fingerprint_(SyncSlot slot, const uint8_t *payload, size_t len) const {
  return sync_fingerprint(this->parent_->get_address(), slot, payload, len);
}

uint32_t OcleanHub::yaml_value_fingerprint_(SyncSlot slot) const {
  std::string value;
  switch (slot) {
    case SyncSlot::BIRTHDAY: {
      if (this->birthday_month_ == BIRTHDAY_UNSET)
        return 0;
      std::vector<uint8_t> const frame =
          build_birthday_command(this->user_gender_, this->user_age_, this->birthday_month_, this->birthday_day_);
      return this->value_fingerprint_(slot, frame.data(), frame.size());
    }
    case SyncSlot::CLOUD_HOST:
#ifdef USE_OCLEAN_CLOUD_RECEIVER
      if (this->cloud_receiver_enabled_)
        value = node_cloud_url_();
#endif
      break;
    case SyncSlot::WIFI:
#ifdef USE_OCLEAN_BLUFI
      if (!this->blufi_ssid_.empty()) {
        value = this->blufi_ssid_;
        value.push_back('\0');
        value += this->blufi_password_;
      }
#endif
      break;
  }
  if (value.empty())
    return 0;
  return this->value_fingerprint_(slot, reinterpret_cast<const uint8_t *>(value.data()), value.size());
}

bool OcleanHub::value_confirmed_(SyncSlot slot) const {
  uint32_t const fp = this->yaml_value_fingerprint_(slot);
  return fp != 0 && this->synced_.fp[static_cast<size_t>(slot)] == fp;
}

void OcleanHub::publish_written_() {
  auto const publish = [this](binary_sensor::BinarySensor *s, SyncSlot slot) {
    uint32_t const fp = this->yaml_value_fingerprint_(slot);
    if (s != nullptr && fp != 0)
      s->publish_state(this->synced_.fp[static_cast<size_t>(slot)] == fp);
  };
  publish(this->user_info_written_binary_sensor_, SyncSlot::BIRTHDAY);
  publish(this->wifi_written_binary_sensor_, SyncSlot::WIFI);
  publish(this->cloud_host_written_binary_sensor_, SyncSlot::CLOUD_HOST);
}

void OcleanHub::store_synced_(SyncSlot slot, uint32_t fp, const char *what) {
  this->synced_.fp[static_cast<size_t>(slot)] = fp;
  this->synced_pref_.save(&this->synced_);
  this->publish_written_();
  if (fp != 0) {
    ESP_LOGI(TAG, "[%s] %s confirmed by the brush", this->parent_->address_str(), what);
  } else {
    ESP_LOGI(TAG, "[%s] %s no longer confirmed", this->parent_->address_str(), what);
  }
}

void OcleanHub::sync_cloud_host() {
  if (this->read_only_ || !this->ble_user_enabled_) {
    ESP_LOGW(TAG, "[%s] sync-cloud-host ignored: %s", this->parent_->address_str(),
             this->read_only_ ? "read-only hub" : "BLE user-disabled");
    return;
  }
  auto const i = static_cast<size_t>(SyncSlot::CLOUD_HOST);
  this->sync_attempt_fp_[i] = 0;
  // stored, so a press while the brush sleeps outlives a node reboot
  if (this->synced_.fp[i] != 0)
    this->store_synced_(SyncSlot::CLOUD_HOST, 0, "cloud host");
  ESP_LOGI(TAG, "[%s] cloud host goes out with the next query round", this->parent_->address_str());
  this->kick_link_();
}

bool OcleanHub::sync_due_(SyncSlot slot, uint32_t fp) const {
  auto const i = static_cast<size_t>(slot);
  return sync_attempt_due(fp, this->synced_.fp[i], this->sync_attempt_fp_[i], millis() - this->sync_attempt_ms_[i],
                          this->retry_unconfirmed_);
}

void OcleanHub::note_sync_attempt_(SyncSlot slot, uint32_t fp) {
  auto const i = static_cast<size_t>(slot);
  this->sync_attempt_fp_[i] = fp;
  this->sync_attempt_ms_[i] = millis();
}

void OcleanHub::queue_value_sync_() {
  this->sync_sent_ = {};
  // the node address may have come up since boot
  this->publish_written_();
  if (this->read_only_ || !this->ble_user_enabled_ || !kept_values_permitted(*this->profile_))
    return;
  // pushed straight into this round's queue: send_command would kick the link
  auto const queue = [this](SyncSlot slot, std::vector<uint8_t> bytes, const char *name) {
    auto const i = static_cast<size_t>(slot);
    uint32_t const fp = this->yaml_value_fingerprint_(slot);
    if (!this->sync_due_(slot, fp))
      return;
    if (!command_permitted(this->read_only_, *this->profile_, bytes.data(), bytes.size())) {
      this->log_refusal_(name, bytes.data(), bytes.size());
      return;
    }
    if (this->pending_writes_.size() >= MAX_PENDING_WRITES)
      return;
    ESP_LOGI(TAG, "[%s] %s: the brush has not confirmed the yaml value, writing it", this->parent_->address_str(),
             name);
    this->pending_writes_.push_back(PendingWrite{.bytes = std::move(bytes), .name = name});
    this->sync_sent_[i] = fp;
    this->note_sync_attempt_(slot, fp);
  };
  if (this->birthday_month_ != BIRTHDAY_UNSET) {
    queue(SyncSlot::BIRTHDAY,
          build_birthday_command(this->user_gender_, this->user_age_, this->birthday_month_, this->birthday_day_),
          "birthday-sync");
  }
#ifdef USE_OCLEAN_CLOUD_RECEIVER
  if (this->cloud_receiver_enabled_) {
    std::string const url = node_cloud_url_();
    if (!url.empty())
      queue(SyncSlot::CLOUD_HOST, build_set_cloud_host_command(url), "cloud-host-sync");
  }
#endif
}

bool OcleanHub::handle_value_sync_ack_(const uint8_t *data, size_t len) {
  bool const birthday = is_bare_ack(data, len, 0x02, 0x11);
  if (!birthday && !is_bare_ack(data, len, 0x02, 0x33))
    return false;
  SyncSlot const slot = birthday ? SyncSlot::BIRTHDAY : SyncSlot::CLOUD_HOST;
  auto const i = static_cast<size_t>(slot);
  uint32_t const fp = this->sync_sent_[i];
  this->sync_sent_[i] = 0;
  if (fp == 0) {
    ESP_LOGD(TAG, "[%s] %02X%02X acked, not a write of ours", this->parent_->address_str(), data[0], data[1]);
  } else if (birthday) {
    this->store_synced_(SyncSlot::BIRTHDAY, fp, "birthday greeting");
  } else {
    // stored on the brush; the next request it sends here confirms it is used
    ESP_LOGI(TAG, "[%s] cloud host written, waiting for the brush's next upload", this->parent_->address_str());
  }
  return true;
}

std::string OcleanHub::node_cloud_url_() {
#if defined(USE_NETWORK) && defined(USE_OCLEAN_CLOUD_RECEIVER)
  // the receiver rides on the web server, so its port is the server's
  if (web_server_base::global_web_server_base == nullptr)
    return "";
  for (const auto &addr : network::get_ip_addresses()) {
    if (addr.is_set() && addr.is_ip4()) {
      char buf[network::IP_ADDRESS_BUFFER_SIZE];
      addr.str_to(buf);
      return "http://" + std::string(buf) + ":" + std::to_string(web_server_base::global_web_server_base->get_port());
    }
  }
#endif
  return "";
}

#ifdef USE_OCLEAN_CLOUD_RECEIVER
// a full inbound queue means a re-upload
static constexpr size_t CLOUD_INBOUND_MAX = 8;

void OcleanHub::loop() {
  std::vector<SessionRecord> batch;
  std::string host;
  bool host_fresh = false;
  {
    LockGuard const guard(this->cloud_mutex_);
    batch.swap(this->cloud_inbound_);
    host_fresh = this->cloud_host_fresh_;
    this->cloud_host_fresh_ = false;
    host.swap(this->cloud_host_seen_);
    // under the lock, so a record queued after the swap wakes the loop again
    this->disable_loop();
  }
  for (const SessionRecord &rec : batch)
    this->ingest_cloud_record_(rec);
  if (host_fresh)
    this->process_cloud_request_(host);
}

void OcleanHub::note_cloud_host(const std::string &host) {
  LockGuard const guard(this->cloud_mutex_);
  this->cloud_host_seen_ = host;
  this->cloud_host_fresh_ = true;
  this->enable_loop_soon_any_context();
}

void OcleanHub::process_cloud_request_(const std::string &host) {
#ifdef USE_OCLEAN_BLUFI
  // online after the hub gave it these credentials
  if (this->blufi_pending_fp_ != 0) {
    this->store_synced_(SyncSlot::WIFI, this->blufi_pending_fp_, "Wi-Fi");
    this->blufi_pending_fp_ = 0;
  }
#endif
  if (host != this->cloud_host_shown_) {
    this->cloud_host_shown_ = host;
    if (this->cloud_host_text_sensor_ != nullptr)
      this->cloud_host_text_sensor_->publish_state(host);
  }
  std::string const url = node_cloud_url_();
  if (url.empty())
    return;
  auto const i = static_cast<size_t>(SyncSlot::CLOUD_HOST);
  if (cloud_host_matches(host, url)) {
    uint32_t const fp = this->yaml_value_fingerprint_(SyncSlot::CLOUD_HOST);
    if (fp != this->synced_.fp[i]) {
      this->store_synced_(SyncSlot::CLOUD_HOST, fp, "cloud host");
    } else {
      this->publish_written_();
    }
    return;
  }
  ESP_LOGW(TAG, "[%s] the brush uploads to host %s, not %s; writing this node next round", this->parent_->address_str(),
           host.c_str(), url.c_str());
  this->sync_attempt_fp_[i] = 0;
  if (this->synced_.fp[i] != 0)
    this->store_synced_(SyncSlot::CLOUD_HOST, 0, "cloud host");
}

void OcleanHub::enqueue_cloud_record(const SessionRecord &rec, uint32_t epoch) {
  LockGuard const guard(this->cloud_mutex_);
  if (this->cloud_delivered_.contains(epoch))
    return;
  for (const SessionRecord &queued : this->cloud_inbound_) {
    if (session_record_epoch(queued) == epoch)
      return;
  }
  if (this->cloud_inbound_.size() >= CLOUD_INBOUND_MAX)
    return;
  this->cloud_inbound_.push_back(rec);
  this->enable_loop_soon_any_context();
}

bool OcleanHub::cloud_record_captured(uint32_t epoch) {
  LockGuard const guard(this->cloud_mutex_);
  return this->cloud_delivered_.contains(epoch);
}

void OcleanHub::cloud_remember_(uint32_t epoch) {
  {
    LockGuard const guard(this->cloud_mutex_);
    if (!this->cloud_delivered_.add(epoch))
      return;
  }
  // main loop only, and nothing else writes the list
  this->cloud_delivered_pref_.save(&this->cloud_delivered_);
}

bool OcleanHub::cloud_session_implausible(uint32_t epoch) {
  return !session_epoch_plausible(epoch, SessionClocks{.node_local = this->local_now_epoch_(), .brush = 0});
}

std::string OcleanHub::cloud_current_time() {
#ifdef USE_TIME
  if (this->time_ != nullptr) {
    // local wall time: the firmware reads the digits and mktime()s them, and
    // the records it stamps are local civil time
    ESPTime const now = this->time_->now();
    if (now.is_valid()) {
      char buf[32];
      snprintf(buf, sizeof(buf), "%04u%02u%02u%02u%02u%02u", now.year, now.month, now.day_of_month, now.hour,
               now.minute, now.second);
      return buf;
    }
  }
#endif
  return {};
}

#ifdef USE_OCLEAN_WEATHER
// far above the ids ESPHome's own homeassistant.action calls count up from 1
static constexpr uint32_t WEATHER_CALL_ID = 0x0C1EA700;
// Home Assistant takes actions only once it has subscribed to them, a moment
// after it connects
static constexpr uint32_t WEATHER_FIRST_ASK_DELAY_MS = 10000;
static constexpr uint32_t WEATHER_REFRESH_MS = 30 * 60 * 1000;
static constexpr uint32_t WEATHER_REPLY_TIMEOUT_MS = 30000;
// An action the device may not perform gets no answer at all. Granting the
// permission reloads the integration, and the new session asks again at once.
static constexpr uint32_t WEATHER_REFUSED_RETRY_MS = 6 * 3600 * 1000;

std::string OcleanHub::cloud_weather_reply() {
  WeatherSnapshot snap;
  {
    LockGuard const guard(this->cloud_mutex_);
    snap = this->weather_;
  }
  int64_t const local = this->local_now_epoch_();
  int32_t day = 0;
  uint8_t hour = 0;
  char hhmm[8] = "";
  if (local > 0) {
    day = static_cast<int32_t>(local / 86400);
    hour = static_cast<uint8_t>((local / 3600) % 24);
    snprintf(hhmm, sizeof(hhmm), "%02u:%02u", static_cast<unsigned>(hour), static_cast<unsigned>((local / 60) % 60));
  }
  return build_weather_reply(pick_weather(snap, day, hour), hhmm);
}

int64_t OcleanHub::node_utc_offset_s_() {
#ifdef USE_TIME
  if (this->time_ != nullptr) {
    ESPTime const local = this->time_->now();
    ESPTime const utc = this->time_->utcnow();
    if (local.is_valid() && utc.is_valid())
      return epoch_of(local) - epoch_of(utc);
  }
#endif
  return 0;
}

void OcleanHub::weather_on_state_(StringRef state) {
  std::string_view const condition(state.c_str(), state.size());
  BrushWeather const code = brush_weather_code(condition);
  if (code == BrushWeather::NONE && condition != "unavailable" && condition != "unknown" &&
      this->weather_unmapped_ != condition) {
    this->weather_unmapped_ = condition;
    ESP_LOGW(TAG, "[%s] weather condition '%s' has no brush icon", this->parent_->address_str(), state.c_str());
  }
  LockGuard const guard(this->cloud_mutex_);
  this->weather_.current_code = code;
}

void OcleanHub::weather_on_temperature_(StringRef value) {
  float const temp = parse_number<float>(value.str()).value_or(NAN);
  LockGuard const guard(this->cloud_mutex_);
  this->weather_.current_temp = temp;
}

void OcleanHub::weather_tick_() {
  // Home Assistant, not just any API client: a log viewer drops the action,
  // which would read as a refusal
  bool const connected =
      api::global_api_server != nullptr && api::global_api_server->is_connected_with_state_subscription();
  uint32_t const now = millis();
  if (connected && !this->weather_ha_connected_)
    this->weather_next_ask_ms_ = now + WEATHER_FIRST_ASK_DELAY_MS;
  this->weather_ha_connected_ = connected;
  if (connected && !this->weather_waiting_ && static_cast<int32_t>(now - this->weather_next_ask_ms_) >= 0)
    this->weather_request_forecast_();
}

void OcleanHub::weather_request_forecast_() {
  api::HomeassistantActionRequest req;
  req.service = ProgmemStringRef::from_lit("weather.get_forecasts");
  req.data.init(2);
  auto &entity = req.data.emplace_back();
  entity.key = ProgmemStringRef::from_lit("entity_id");
  entity.value = ProgmemStringRef(StringRef(this->weather_entity_));
  auto &type = req.data.emplace_back();
  type.key = ProgmemStringRef::from_lit("type");
  type.value = ProgmemStringRef::from_lit("daily");
  req.call_id = WEATHER_CALL_ID;
  req.wants_response = true;
  bool const sent = api::global_api_server->send_homeassistant_action(req);
  // one registration per call id: a refused call never answers, so the next ask reuses it
  if (!this->weather_callback_armed_) {
    api::global_api_server->register_action_response_callback(
        WEATHER_CALL_ID, sent, [this](const api::ActionResponse &response) { this->weather_on_forecast_(response); });
    this->weather_callback_armed_ = true;
  }
  this->weather_waiting_ = true;
  this->set_timeout("weather_wait", WEATHER_REPLY_TIMEOUT_MS, [this] {
    this->weather_waiting_ = false;
    this->weather_next_ask_ms_ = millis() + WEATHER_REFUSED_RETRY_MS;
    if (!this->weather_refusal_warned_) {
      this->weather_refusal_warned_ = true;
      ESP_LOGW(TAG,
               "[%s] no forecast from Home Assistant: allow this device to perform Home Assistant actions "
               "(ESPHome integration, device options). Answering with the current weather meanwhile",
               this->parent_->address_str());
    }
  });
}

void OcleanHub::weather_on_forecast_(const api::ActionResponse &response) {
  // the answer consumed the registration
  this->weather_callback_armed_ = false;
  this->weather_waiting_ = false;
  this->cancel_timeout("weather_wait");
  this->weather_next_ask_ms_ = millis() + WEATHER_REFRESH_MS;
  if (!response.is_success()) {
    ESP_LOGW(TAG, "[%s] weather forecast failed: %s", this->parent_->address_str(),
             response.get_error_message().c_str());
    return;
  }
  this->weather_refusal_warned_ = false;
  // {"response": {"<entity>": {"forecast": [{"datetime", "condition", "temperature", "templow", ...}]}}}
  JsonArrayConst const list =
      response.get_json()["response"][this->weather_entity_.c_str()]["forecast"].as<JsonArrayConst>();
  int64_t const offset = this->node_utc_offset_s_();
  std::array<WeatherDay, WEATHER_DAYS_MAX> days{};
  uint8_t count = 0;
  for (JsonObjectConst const entry : list) {
    if (count >= days.size())
      break;
    int64_t epoch = 0;
    BrushWeather const code = brush_weather_code(entry["condition"] | "");
    float const high = entry["temperature"] | NAN;
    float const low = entry["templow"] | NAN;
    if (!parse_iso8601_epoch(entry["datetime"] | "", &epoch) || code == BrushWeather::NONE || !std::isfinite(high) ||
        !std::isfinite(low))
      continue;
    days[count++] =
        WeatherDay{.local_day = static_cast<int32_t>((epoch + offset) / 86400), .code = code, .high = high, .low = low};
  }
  {
    LockGuard const guard(this->cloud_mutex_);
    this->weather_.days = days;
    this->weather_.day_count = count;
  }
  if (count == 0) {
    ESP_LOGW(TAG, "[%s] weather forecast had no usable day", this->parent_->address_str());
    return;
  }
  ESP_LOGD(TAG, "[%s] weather forecast: %u days, first code %u %.0f..%.0f", this->parent_->address_str(),
           static_cast<unsigned>(count), static_cast<unsigned>(days[0].code), days[0].low, days[0].high);
}
#endif  // USE_OCLEAN_WEATHER

void OcleanHub::ingest_cloud_record_(const SessionRecord &rec) {
  uint32_t const epoch = session_record_epoch(rec);
  SessionIngestPlan const plan =
      plan_cloud_record(rec, this->last_session_emitted_, this->newest_record_epoch_, this->session_clocks_());
  if (!plan.implausible.empty()) {
    ESP_LOGW(TAG, "[%s] cloud session dated %04u-%02u-%02u dropped: implausibly future", this->parent_->address_str(),
             rec.year, rec.month, rec.day);
    // ack so the brush store advances past a bad-clock record; off keeps it for inspection
    if (this->cloud_drop_future_enabled_)
      this->cloud_remember_(epoch);
    return;
  }
  for (const auto &pub : plan.to_publish)
    this->emit_session_event_(pub, session_record_epoch(pub));
  if (plan.new_watermark > this->last_session_emitted_) {
    this->last_session_emitted_ = plan.new_watermark;
    this->session_wm_pref_.save(&this->last_session_emitted_);
  }
  char score_buf[8];
  if (rec.has_score) {
    snprintf(score_buf, sizeof(score_buf), "%u", (unsigned)rec.score);
  } else {
    snprintf(score_buf, sizeof(score_buf), "%s", session_voided(rec) ? "void" : "-");
  }
  ESP_LOGI(TAG, "[%s] cloud session %04u-%02u-%02u %02u:%02u:%02u scheme=%u dur=%us valid=%us score=%s%s",
           this->parent_->address_str(), rec.year, rec.month, rec.day, rec.hour, rec.minute, rec.second,
           (unsigned)rec.scheme, (unsigned)rec.duration_s, (unsigned)rec.valid_duration_s, score_buf,
           plan.persist_newest ? "" : " (not newer than the one shown)");
  // newer record only: a backlog record must not pull the shown session back
  if (plan.have_newest && plan.persist_newest) {
    const SessionRecord &r = plan.newest;
    PersistedSession const ps{
        .magic = PERSISTED_SESSION_MAGIC,
        .version = PERSISTED_SESSION_VERSION,
        .partial = 0,
        .record = r,
    };
    this->session_last_pref_.save(&ps);
    this->newest_record_epoch_ = plan.new_newest_epoch;
    this->publish_session_record_(r, SessionDetail::FULL);
  }
  this->cloud_remember_(epoch);
}
#endif  // USE_OCLEAN_CLOUD_RECEIVER

#ifdef USE_OCLEAN_BLUFI
bool OcleanHub::wifi_sync_due_() {
  if (this->read_only_ || this->blufi_ssid_.empty() || this->blufi_write_handle_ == 0 ||
      !kept_values_permitted(*this->profile_))
    return false;
  uint32_t const fp = this->yaml_value_fingerprint_(SyncSlot::WIFI);
  if (!this->sync_due_(SyncSlot::WIFI, fp))
    return false;
  this->note_sync_attempt_(SyncSlot::WIFI, fp);
  this->blufi_pending_fp_ = fp;
  ESP_LOGI(TAG, "[%s] Wi-Fi not confirmed by the brush, provisioning it over BluFi", this->parent_->address_str());
  return true;
}

void OcleanHub::start_blufi_provision_() {
  if (this->read_only_) {
    ESP_LOGW(TAG, "[%s] BluFi provisioning refused: read-only hub", this->parent_->address_str());
    this->disconnect_();
    return;
  }
  if (this->blufi_write_handle_ == 0 || this->blufi_notify_handle_ == 0) {
    ESP_LOGW(TAG, "[%s] BluFi service not found (0xFF01/0xFF02); provisioning skipped", this->parent_->address_str());
    this->disconnect_();
    return;
  }
  ESP_LOGI(TAG, "[%s] BluFi provisioning: ssid '%s'", this->parent_->address_str(), this->blufi_ssid_.c_str());
  // keep the base client off the faulting CCCD walk, same as the query path
  this->parent_->set_connection_type(espbt::ConnectionType::V3_WITH_CACHE);
  // hold the link past the frames so the Wi-Fi status report is caught
  this->capture_active_ = true;
  this->blufi_seq_ = 0;
  this->register_notify_handle_(this->blufi_notify_handle_, "blufi-rx");
  if (this->blufi_notify_cccd_ != 0)
    this->write_cccd_(this->blufi_notify_cccd_);

  // one Write With Response outstanding at a time, so the frames are staggered.
  // Distinct literal timer names: the scheduler keys const char* by pointer.
  uint32_t const base = QUERY_STAGGER_MS;
  uint32_t const step = PENDING_WRITE_STAGGER_MS;
  this->set_timeout("blufi0", base, [this] {
    if (this->state_ != State::POLLING)
      return;
    const uint8_t sec = 0x00;
    this->write_blufi_frame_(build_blufi_frame(BLUFI_TYPE_CTRL, BLUFI_CTRL_SET_SEC_MODE, &sec, 1, this->blufi_seq_++),
                             "blufi set-sec");
  });
  this->set_timeout("blufi1", base + step, [this] {
    if (this->state_ != State::POLLING)
      return;
    const uint8_t opmode = BLUFI_OPMODE_STA;
    this->write_blufi_frame_(build_blufi_frame(BLUFI_TYPE_CTRL, BLUFI_CTRL_SET_OPMODE, &opmode, 1, this->blufi_seq_++),
                             "blufi set-opmode");
  });
  this->set_timeout("blufi2", base + (2 * step), [this] {
    if (this->state_ != State::POLLING)
      return;
    this->write_blufi_frame_(
        build_blufi_frame(BLUFI_TYPE_DATA, BLUFI_DATA_SSID, reinterpret_cast<const uint8_t *>(this->blufi_ssid_.data()),
                          this->blufi_ssid_.size(), this->blufi_seq_++),
        "blufi ssid");
  });
  this->set_timeout("blufi3", base + (3 * step), [this] {
    if (this->state_ != State::POLLING)
      return;
    this->write_blufi_frame_(build_blufi_frame(BLUFI_TYPE_DATA, BLUFI_DATA_PASSWORD,
                                               reinterpret_cast<const uint8_t *>(this->blufi_password_.data()),
                                               this->blufi_password_.size(), this->blufi_seq_++),
                             "blufi password", true);
  });
  this->set_timeout("blufi4", base + (4 * step), [this] {
    if (this->state_ != State::POLLING)
      return;
    this->write_blufi_frame_(build_blufi_frame(BLUFI_TYPE_CTRL, BLUFI_CTRL_CONNECT_AP, nullptr, 0, this->blufi_seq_++),
                             "blufi connect");
  });
  // give the brush ~2 s to attempt the join, then ask for a status report
  this->set_timeout("blufi5", base + (4 * step) + 2000, [this] {
    if (this->state_ != State::POLLING)
      return;
    this->write_blufi_frame_(build_blufi_frame(BLUFI_TYPE_CTRL, BLUFI_CTRL_GET_STATUS, nullptr, 0, this->blufi_seq_++),
                             "blufi get-status");
  });
  this->set_timeout("capture_hold", base + (4 * step) + 2000 + CAPTURE_HOLD_MS, [this] {
    ESP_LOGI(TAG, "[%s] BluFi provisioning window ended", this->parent_->address_str());
    this->end_query_window_("blufi provisioning done");
  });
}

bool OcleanHub::write_blufi_frame_(const std::vector<uint8_t> &frame, const char *name, bool redact) {
  if (this->read_only_) {
    ESP_LOGW(TAG, "[%s] read-only: refusing %s", this->parent_->address_str(), name);
    return false;
  }
  if (this->blufi_write_handle_ == 0) {
    ESP_LOGW(TAG, "[%s] BluFi write char not found for %s", this->parent_->address_str(), name);
    return false;
  }
  if (redact) {
    ESP_LOGI(TAG, "[%s] %s -> <redacted, %u bytes>", this->parent_->address_str(), name, (unsigned)frame.size());
  } else {
    ESP_LOGI(TAG, "[%s] %s -> %s", this->parent_->address_str(), name,
             format_hex_pretty(frame.data(), frame.size()).c_str());
  }
  auto const status = esp_ble_gattc_write_char(
      this->parent_->get_gattc_if(), this->parent_->get_conn_id(), this->blufi_write_handle_, frame.size(),
      const_cast<uint8_t *>(frame.data()), ESP_GATT_WRITE_TYPE_RSP, ESP_GATT_AUTH_REQ_NONE);
  if (status != ESP_OK) {
    ESP_LOGW(TAG, "[%s] %s write failed status=%d", this->parent_->address_str(), name, status);
    return false;
  }
  return true;
}

void OcleanHub::handle_blufi_notify_(const uint8_t *data, size_t len) {
  uint8_t opmode = 0;
  uint8_t sta_state = 0;
  if (parse_blufi_wifi_status(data, len, &opmode, &sta_state)) {
    bool const connected = sta_state == 0;
    ESP_LOGI(TAG, "[%s] BluFi Wi-Fi status: opmode=%u sta=%u (%s)", this->parent_->address_str(), (unsigned)opmode,
             (unsigned)sta_state, connected ? "connected" : "not connected");
    // the brush sends this once it has an IP on the network just written
    if (connected && this->blufi_pending_fp_ != 0) {
      this->store_synced_(SyncSlot::WIFI, this->blufi_pending_fp_, "Wi-Fi");
      this->blufi_pending_fp_ = 0;
    }
  }
}
#endif  // USE_OCLEAN_BLUFI

void OcleanHub::maybe_finish_poll_() {
  // While holding the link across a charging cycle, a spontaneous battery notify
  // must not tear the connection down. Held requery rounds run their own capture
  // window; the hold exits via the charging=false path, never from here.
  if (this->holding_)
    return;
  if (this->query_round_open_())
    return;
  if (this->got_battery_ && this->got_model_) {
    ESP_LOGD(TAG, "[%s] poll complete, disconnecting", this->parent_->address_str());
    this->disconnect_();
  }
}

void OcleanHub::set_custom_scheme_param(uint8_t kind, uint8_t index, uint8_t value, bool resend) {
#ifndef USE_SELECT
  // the parameters only reach the brush through the select; without it the
  // number entities are inert
  (void)kind;
  (void)index;
  (void)value;
  (void)resend;
#else
  if (this->scheme_select_ == nullptr)
    return;
  this->scheme_select_->set_custom_param(kind, index, value);
  if (!resend || !this->scheme_select_->custom_active())
    return;
  // Debounce: slider edits fire one control() per step, but only the final
  // program needs to reach the brush.
  this->set_timeout("custom-scheme-resend", CUSTOM_SCHEME_DEBOUNCE_MS, [this] {
    if (this->scheme_select_ != nullptr && this->scheme_select_->custom_active())
      this->scheme_select_->send_custom_program();
  });
#endif
}

void OcleanHub::trigger_session_capture() {
  if (!this->ble_user_enabled_) {
    ESP_LOGW(TAG, "[%s] session capture ignored: BLE user-disabled", this->parent_->address_str());
    return;
  }
  bool const connected = this->node_state == espbt::ClientState::ESTABLISHED;
  if (!connected) {
    ESP_LOGI(TAG, "[%s] session capture armed, starting poll cycle", this->parent_->address_str());
    this->capture_armed_ = true;
    // not a scheduled poll, so the cadence bookkeeping stays untouched
    if (!this->parent_->enabled)
      this->begin_connect_cycle_(false);
    return;
  }
  // Connected. Only run the query directly when the cycle has settled into
  // POLLING; firing query_device_ during DISCOVERING (settle still pending)
  // would double-run it and reset the assemblers mid-stream. In that case just
  // arm capture and let the settle-driven query_device_ pick it up.
  if (this->state_ == State::POLLING && !this->round_setup_pending_()) {
    if (this->capture_active_) {
      ESP_LOGI(TAG, "[%s] session capture ignored: query round already open", this->parent_->address_str());
      return;
    }
    this->query_device_(true);
  } else {
    this->capture_armed_ = true;
  }
}

// Permanent dev / diagnostic hook behind the hidden-by-default poll-now button:
// force an immediate full poll cycle, bypassing the adaptive off-dock gate.
void OcleanHub::trigger_immediate_poll() {
  if (!this->ble_user_enabled_) {
    ESP_LOGW(TAG, "[%s] poll-now ignored: BLE user-disabled", this->parent_->address_str());
    return;
  }
  // If the link is already up and settled (e.g. held while docked), run the
  // query directly on it instead of trying to start a new cycle: update() would
  // skip while connected. Same gate as trigger_session_capture.
  if (this->state_ == State::POLLING) {
    if (this->round_setup_pending_()) {
      this->capture_armed_ = true;
      ESP_LOGI(TAG, "[%s] poll-now pressed, query round being set up, capture hold armed",
               this->parent_->address_str());
      return;
    }
    if (this->capture_active_) {
      ESP_LOGI(TAG, "[%s] poll-now ignored: query round already open", this->parent_->address_str());
      return;
    }
    ESP_LOGI(TAG, "[%s] poll-now pressed, querying on live link", this->parent_->address_str());
    this->query_device_(true);
    return;
  }
  // Marking a poll pending lifts the adaptive off-dock gate; update() still
  // skips on its own if a poll cycle is already active.
  this->poll_pending_ = true;
  // Run this cycle in capture mode so the link stays open for the full capture
  // hold and any late or pushed response is logged.
  this->capture_armed_ = true;
  ESP_LOGI(TAG, "[%s] poll-now pressed, starting poll cycle (capture hold armed)", this->parent_->address_str());
  this->update();
}

void OcleanHub::query_device_(bool capture_mode) {
  ESP_LOGD(TAG, "[%s] querying status + settings, then session download", this->parent_->address_str());
  // keeps the link past the query window, for the replies and the record stream
  this->capture_active_ = true;
  this->round_status_seen_ = false;
  this->notify_count_this_round_ = 0;
  this->notify_flood_warned_ = false;
  this->inline_seen_this_round_ = false;
  this->after_inline_logged_ = false;
  this->session_asm_.reset();
  this->session_v20_asm_.reset();
  this->settings_asm_.reset();
  this->round_brush_clock_ = 0;
  // Writes go first and the reads start past them, so the readback reflects the
  // new state rather than the old. The clock is the exception, see
  // write_due_clock_.
  uint32_t const base = this->flush_pending_writes_();
  // 500 ms apart: Write With Response allows one outstanding write.
  //
  // The scheduler keys const char* timeouts by pointer identity, so a reused
  // buffer would make every query cancel the previous one and leave only the
  // last running. String literals have distinct stable addresses.
  static const char *const QUERY_TIMERS[] = {
      "query0", "query1", "query2", "query3", "query4", "query5", "query6", "query7",
  };
  const uint8_t query_timer_count = sizeof(QUERY_TIMERS) / sizeof(QUERY_TIMERS[0]);
  const OcleanProfile *prof = this->profile_;
  for (uint8_t i = 0; i < prof->query_cmd_count; i++) {
    if (i >= query_timer_count) {
      // out of distinct names: a shared one would cancel an earlier query
      ESP_LOGE(TAG,
               "[%s] profile has %u query commands, only %u timer slots; "
               "skipping the rest",
               this->parent_->address_str(), (unsigned)prof->query_cmd_count, (unsigned)query_timer_count);
      break;
    }
    const ProfileCmd &qc = prof->query_cmds[i];
    uint16_t const handle = this->tx_handle_(qc.target);
    const uint8_t *bytes = qc.bytes;
    uint8_t const len = qc.len;
    const char *wname = qc.name;
    const char *tname = QUERY_TIMERS[i];
    this->set_timeout(tname, base + (uint32_t(i) * QUERY_STAGGER_MS), [this, handle, bytes, len, wname] {
      // Skip the query if the watchdog tore the link down
      // before it fired.
      if (this->state_ != State::POLLING)
        return;
      this->write_raw_(handle, bytes, len, wname);
    });
  }
  // Capture mode only extends the hold below; every read query above already
  // runs on a normal poll. The longer window catches late or pushed responses.
  uint32_t const hold_ms = capture_mode ? CAPTURE_HOLD_MS : POLL_QUERY_HOLD_MS;
  this->set_timeout("capture_hold", base + hold_ms, [this] {
    ESP_LOGI(TAG, "[%s] query window ended", this->parent_->address_str());
    this->end_query_window_("query window ended");
  });
}

void OcleanHub::end_query_window_(const char *reason) {
  if (this->write_due_clock_()) {
    // read the new clock back on this link, so the clock entities do not wait a
    // whole poll interval for it; the round stays open until then
    this->settings_asm_.reset();
    this->set_timeout("clock_readback", QUERY_STAGGER_MS, [this] {
      const ProfileCmd *q = settings_query(*this->profile_);
      if (this->state_ != State::POLLING || q == nullptr)
        return;
      this->write_raw_(this->tx_handle_(q->target), q->bytes, q->len, q->name);
    });
    this->set_timeout("capture_hold", CLOCK_READBACK_MS, [this, reason] {
      this->capture_active_ = false;
      if (this->state_ != State::IDLE && this->state_ != State::DISCONNECTING)
        this->finish_or_hold_(reason);
    });
    return;
  }
  this->capture_active_ = false;
  this->finish_or_hold_(reason);
}

void OcleanHub::finish_or_hold_(const char *reason) {
  // Default end of a query window: drop the link. Hold it open instead only when
  // the option is set, BLE is user-enabled, and this round's STATUS reply says
  // the brush is docked (still charging or fully charged). A round with no
  // STATUS reply disconnects rather than re-holds on a stale dock state, so a
  // brush that goes silent on a held link cannot pin a BLE slot forever.
  // Holding off the dock would drain the brush battery, which the
  // connect-poll-disconnect cycle exists to avoid.
  if (should_hold_link(this->hold_while_docked_, this->ble_user_enabled_, this->docked_last_,
                       this->round_status_seen_)) {
    if (!this->holding_)
      ESP_LOGI(TAG, "[%s] holding connection while docked (%s)", this->parent_->address_str(), reason);
    this->enter_hold_();
    return;
  }
  // If a hold was active and the brush is no longer docked (or the option was
  // turned off), this disconnect returns it to the normal cadence.
  this->disconnect_();
}

void OcleanHub::enter_hold_() {
  this->holding_ = true;
  // The whole-poll watchdog guards the connect-poll-disconnect cycle; a held link
  // is intentionally long-lived, so disarm it for the held period. Each re-query
  // round re-arms its own watchdog.
  this->cancel_timeout("poll_watchdog");
  this->capture_active_ = false;
  // A completed poll: stamp the cadence bookkeeping exactly as a normal cycle end
  // does, so the adaptive timer treats this as a real poll.
  this->poll_pending_ = false;
  this->last_poll_ms_ = millis();
  // Re-query on the live link one charging interval out. Cancelled on every exit.
  this->clear_hold_();
  this->set_timeout("hold_requery", this->charging_interval_ms_, [this] { this->held_requery_(); });
}

void OcleanHub::held_requery_() {
  // Held link still up? If a disconnect slipped in, bail; disconnect_ already
  // cleared the timer and flag.
  if (!this->holding_ || this->node_state != espbt::ClientState::ESTABLISHED)
    return;
  // Writes queued while a round is open flush at the start of the next one.
  if (this->query_round_open_())
    return;
  ESP_LOGI(TAG, "[%s] held re-query", this->parent_->address_str());
  // Re-arm a watchdog for this round only: if the re-query hangs, disconnect and
  // fall back to the normal cadence rather than leave a zombie held link.
  this->set_timeout("poll_watchdog", WHOLE_POLL_TIMEOUT_MS, [this] {
    ESP_LOGW(TAG, "[%s] held re-query timed out, leaving held mode", this->parent_->address_str());
    // a brush that goes quiet on a held link is what this warning is for
    this->status_set_warning("held re-query timed out");
    this->disconnect_();
  });
  // query_device_ resets both assemblers and re-issues the read set, so it is
  // safe to run again on the same connection. It schedules a fresh query window
  // that funnels back through finish_or_hold_, re-entering the hold while docked.
  this->query_device_(false);
}

void OcleanHub::clear_hold_() {
  this->cancel_timeout("hold_requery");
}

}  // namespace esphome::oclean

#endif  // USE_ESP32
