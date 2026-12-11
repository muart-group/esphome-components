#include "mitsubishi_itp.h"

namespace esphome {
namespace mitsubishi_itp {

////
// MitsubishiUART
////

MitsubishiUART::MitsubishiUART(uart::UARTComponent *hp_uart_comp)
    : hp_uart_{*hp_uart_comp}, hp_uart_byte_(hp_uart_comp), heatpump_(&hp_uart_byte_, &itp_sys_state_) {
  /**
   * Climate pushes all its data to Home Assistant immediately when the API connects, this causes
   * the default 0 to be sent as temperatures, but since this is a valid value (0 deg C), it
   * can cause confusion and mess with graphs when looking at the state in HA.  Setting this to
   * NAN gets HA to treat this value as "unavailable" until we have a real value to publish.
   */
  target_temperature = NAN;
  current_temperature = NAN;

  // We do support this!
  climate_traits_.add_feature_flags(climate::CLIMATE_SUPPORTS_TWO_POINT_TARGET_TEMPERATURE);

  // TODO: Unclear the purpose of this-- may need to readd if initial startup has issues.
  // target_temperature_low = 17.0;
  // target_temperature_high = 28.0;

  // Register to receive heatpump and thermostat packets
  itp_sys_state_.register_receiver(this);
}

// This value should be changed if the structure of the preferences object changes
// to invalidate previously stored preferences.
const uint MITP_PREFERENCE_VERSION = 3;

// Used to restore state of previous MITP-specific settings (like temperature source or pass-thru mode)
// Most other climate-state is preserved by the heatpump itself and will be retrieved after connection
void MitsubishiUART::setup() {
  // Set Heatpump update interval to same as ESPHome update interval (because Heatpump interval is
  // *between* updates, this will drift, but that's fine, everything will be synced within 2x the interval)
  heatpump_.set_update_interval(this->update_interval_);

  for (auto *listener : listeners_) {
    listener->setup();
  }
  preferences_ = this->make_entity_preference<MITPPreferences>(MITP_PREFERENCE_VERSION);
  restore_preferences_();

#ifdef USE_TIME
  this->time_source_->add_on_time_sync_callback([this] {
    this->time_sync_ = true;
    if (this->thermostat_) {
      this->thermostat_->set_timestruct_source(std::bind(&MitsubishiUART::get_timestruct, this));
    }
  });
#endif
}

void MitsubishiUART::restore_preferences_() {
  MITPPreferences prefs;
  if (preferences_.load(&prefs)) {
    if (!std::isnan(prefs.last_cool_setpoint)) {
      set_cool_setpoint(prefs.last_cool_setpoint);
      if (thermostat_) {
        thermostat_->set_cooldry_setpoint(cool_setpoint_);
      }
    }

    if (!std::isnan(prefs.last_heat_setpoint)) {
      set_heat_setpoint(prefs.last_heat_setpoint);
      if (thermostat_) {
        thermostat_->set_heat_setpoint(heat_setpoint_);
      }
    }

    ESP_LOGCONFIG(TAG, "Loaded previous setpoints. Low:%f High:%f", heat_setpoint_, cool_setpoint_);

    if (prefs.auto_mode) {
      set_mode(climate::ClimateMode::CLIMATE_MODE_HEAT_COOL);
      if (thermostat_) {
        thermostat_->set_auto_mode(0x01);  // Tell thermostat we're in auto
        // Thermostat defaults auto_mode to off, so no need to set false on boot
      }
      ESP_LOGCONFIG(TAG, "Recovering to HEAT_COOL mode");
    }

    do_publish_();  // Publish right away so HA shows temperatures
  }
}

void MitsubishiUART::save_preferences_() {
  MITPPreferences prefs{};
  prefs.last_cool_setpoint = cool_setpoint_;
  prefs.last_heat_setpoint = heat_setpoint_;
  prefs.auto_mode = (mode == climate::ClimateMode::CLIMATE_MODE_HEAT_COOL);
  preferences_.save(&prefs);
}

// /* Calls the appropriate loop() functions on Heatpump and Thermostat to read bytes from the UART devices.
// Also tracks temperature reporting timeout to switch back to Internal source
// */
void MitsubishiUART::loop() {
  heatpump_.loop();
  if (thermostat_) {
    thermostat_->loop();
  }

  // If we're not on timeout and not on Internal
  if (!temperature_source_timeout_ && selected_temperature_source_ != TEMPERATURE_SOURCE_INTERNAL) {
    // if it's been too long since we got a report for our current selected source
    if (millis() - temperature_reports_[selected_temperature_source_].timestamp > temperature_source_timeout_ms_) {
      // Alert user and set heatpump to internal
      ESP_LOGW(TAG, "No temperature received from %s for %lu milliseconds, reverting to Internal source",
               selected_temperature_source_.c_str(), (unsigned long) temperature_source_timeout_ms_);
      // Let listeners know we've changed to the Internal temperature source (but do not change
      // selected_temperature_source)
      alert_listeners_internal_temp_(true);
      temperature_source_timeout_ = true;
      // Send a packet to the heat pump to tell it to switch to internal temperature sensing
      heatpump_.use_internal_temperature();
    } else if (temperature_source_echo_ms_ > 0 &&
               millis() - temperature_source_echo_last_timestamp_ > temperature_source_echo_ms_) {
      // If we haven't timed out, and an echo is set, check and send the last temperature for the selected source
      if (!isnan(temperature_reports_[selected_temperature_source_].temperature)) {
        ESP_LOGD(TAG, "Echoing last received temperature");
        heatpump_.set_remote_temperature(temperature_reports_[selected_temperature_source_].temperature);
        temperature_source_echo_last_timestamp_ = millis();
      }
    }
  }
}

void MitsubishiUART::dump_config() {
  optional<CapabilitiesResponsePacket> opt_cap = itp_sys_state_.check_heatpump_cache<CapabilitiesResponsePacket>();
  if (opt_cap) {
    ESP_LOGCONFIG(TAG, "Discovered Capabilities: %s", opt_cap.value().to_string().c_str());
  }

  // if ()) {
  //   ESP_LOGCONFIG(TAG, "MHK Enhanced Protocol Mode is ENABLED! This is currently *experimental* and things may
  //   break!");
  // }
}

// Set thermostat UART component
void MitsubishiUART::set_thermostat_uart(uart::UARTComponent *uart) {
  ESP_LOGCONFIG(TAG, "Thermostat uart was set.");
  ts_uart_ = uart;
  ts_uart_byte_ = UARTComponentByteProvider(uart);
  thermostat_ = make_unique<Thermostat>(&ts_uart_byte_, &heatpump_, &itp_sys_state_);

  thermostat_->intercept_remote_temperatures(true);  // MITP will be handling all remote temperatures
}

/* Called periodically as PollingComponent; used to send packets to connect or request updates.

Possible TODO: If we only publish during updates, since data is received during loop, updates will always
be about `update_interval` late from their actual time.  Generally the update interval should be low enough
(default is 5seconds) this won't pose a practical problem.
*/
void MitsubishiUART::update() {
  check_heatpump_connection_();

  // Notify all listeners a publish is happening, they will decide if actual publish is needed.
  for (auto *listener : listeners_) {
    listener->publish();
  }

  // If the thermostat has stopped reporting humidity, clear it
  if (!std::isnan(current_humidity) && millis() - humidity_timestamp_ > MITP_HUMIDITY_TIMEOUT_MS) {
    ESP_LOGW(TAG, "No humidity received from thermostat for %lu milliseconds",
             (unsigned long) MITP_HUMIDITY_TIMEOUT_MS);
    current_humidity = NAN;
    publish_on_update_ = true;
  }

  // If any climate values have changed, publish
  if (publish_on_update_) {
    do_publish_();

    publish_on_update_ = false;
  }
}

void MitsubishiUART::check_heatpump_connection_() {
  const bool connected = itp_sys_state_.is_connected();
  if (heatpump_connected_.has_value() && heatpump_connected_.value() == connected) {
    return;
  }

  // A heat pump that has stopped answering (see itp-packet's MAX_CONSECUTIVE_TIMEOUTS) leaves its last readings
  // behind. Clear the current temperature, which can be shown as unknown; the next response after a reconnect
  // restores it. The action is left alone: it has no unknown value, and idle would be a guess.
  if (heatpump_connected_.has_value() && !connected) {
    ESP_LOGW(TAG, "Heat pump stopped responding, clearing current temperature until it reconnects");
    current_temperature = NAN;
    publish_on_update_ = true;
  }

  heatpump_connected_ = connected;
  for (auto *listener : listeners_) {
    listener->heatpump_connected(connected);
  }
}

// Copies the remembered setpoints to the published targets. NAN tells Home Assistant there's no target.
// Call after changing the mode or a setpoint: the API can read the targets at any time (e.g. when a client connects).
void MitsubishiUART::update_published_targets_() {
  bool show_low = true;
  bool show_high = true;

  if (hide_unused_setpoints_) {
    show_low = mode == climate::CLIMATE_MODE_HEAT || mode == climate::CLIMATE_MODE_HEAT_COOL;
    // DRY is sent the cool setpoint (see control())
    show_high = mode == climate::CLIMATE_MODE_COOL || mode == climate::CLIMATE_MODE_HEAT_COOL ||
                mode == climate::CLIMATE_MODE_DRY;
  }

  target_temperature_low = show_low ? heat_setpoint_ : NAN;
  target_temperature_high = show_high ? cool_setpoint_ : NAN;
}

void MitsubishiUART::do_publish_() {
  publish_state();
  // We can safely do this on every publish as ESPPreferences collects changes and only writes if different
  save_preferences_();
}

bool MitsubishiUART::select_temperature_source(const std::string &state) {
  selected_temperature_source_ = state;

  // If we've switched to internal, let the HP know right away
  if (TEMPERATURE_SOURCE_INTERNAL == state) {
    alert_listeners_internal_temp_(true);
    heatpump_.use_internal_temperature();
  } else {
    // If we have a fresh temperature already, go ahead and send it immediately.
    if (millis() - temperature_reports_[selected_temperature_source_].timestamp < temperature_source_timeout_ms_ &&
        !isnan(temperature_reports_[selected_temperature_source_].temperature)) {
      heatpump_.set_remote_temperature(temperature_reports_[selected_temperature_source_].temperature);
      alert_listeners_internal_temp_(false);
    } else {
      // Otherwise, reset that report so it doesn't immediately timeout
      temperature_reports_[selected_temperature_source_].timestamp = millis();
      temperature_reports_[selected_temperature_source_].temperature = NAN;
    }
  }

  return true;
}

// Called by temperature_source sensors, and packetprocessing to report new temperature values. Only
// sends temperature information on to heat pump if it matches the current selected_temperature_source
void MitsubishiUART::temperature_source_report(const std::string &temperature_source, const float &v) {
  ESP_LOGI(TAG, "Received temperature from %s of %f. (Current source: %s)", temperature_source.c_str(), v,
           selected_temperature_source_.c_str());

  if (isnan(v) || v >= 63.5 || v <= -64.0) {
    ESP_LOGW(TAG, "Temperature %f from %s is out of range and will be ignored.", v, temperature_source.c_str());
    return;
  }

  // Record report in map
  temperature_reports_[temperature_source].temperature = v;
  temperature_reports_[temperature_source].timestamp = millis();

  for (const auto &pair : temperature_reports_) {
    ESP_LOGD(TAG, "%s: %f , %lus ago", pair.first.c_str(), pair.second.temperature,
             (millis() - pair.second.timestamp) / 1000);
  }

  // Only proceed if the incomming source matches our chosen source.
  if (selected_temperature_source_ == temperature_source) {
    // Reset the timeout for received temperature
    temperature_source_timeout_ = false;

    // Tell the heat pump about the temperature asap, but don't worry about setting it locally, the next update() will
    // get it
    heatpump_.set_remote_temperature(v);

    // If we're using echos, update the last sent so the echo waits properly
    if (temperature_source_echo_ms_ > 0) {
      temperature_source_echo_last_timestamp_ = millis();
    }

    // If we've sent a remote temperature, we're not using the internal one
    alert_listeners_internal_temp_(false);
  }
}

bool MitsubishiUART::set_zone_active(uint8_t zone, bool active) {
  ESP_LOGI(TAG, "Setting zone %d to %s", zone + 1, active ? "ON" : "OFF");
  return heatpump_.set_zone_active(zone, active);
}

void MitsubishiUART::reset_filter_status() {
  ESP_LOGI(TAG, "Received a request to reset the filter status.");

  heatpump_.reset_filter();
}

tm MitsubishiUART::get_timestruct() {
#ifdef USE_TIME
  if (this->time_sync_) {
    esphome::ESPTime now = this->time_source_->now();
    return tm{
        .tm_sec = now.second,
        .tm_min = now.minute,
        .tm_hour = now.hour,
        .tm_mday = now.day_of_month,
        .tm_mon = now.month - 1,
        .tm_year = now.year - 1900,

    };
  }
#endif
  ESP_LOGW(TAG, "Time source is not synchronized. Cannot provide accurate time! (Make sure you have a time component "
                "defined in your config)");
  return tm{.tm_mday = 1, .tm_mon = 0, .tm_year = 124};  // 2024-01-01 00:00:00Z
}

}  // namespace mitsubishi_itp
}  // namespace esphome
