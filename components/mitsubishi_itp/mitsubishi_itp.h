#pragma once

#include "esphome/core/application.h"
#include "esphome/core/component.h"
#include "esphome/components/uart/uart.h"
#ifdef USE_TIME
#include "esphome/components/time/real_time_clock.h"
#endif
#include "esphome/components/climate/climate.h"
#include "mitp_listener.h"
#include "itp_packets.h"
#include "itp_mhk.h"
#include "itp_heatpump.h"
#include "itp_thermostat.h"
#include "esphome/core/log.h"
#include <map>

using namespace itp_packet;

namespace esphome {
namespace mitsubishi_itp {

static constexpr char TAG[] = "mitsubishi_itp";

const uint8_t MITP_MIN_TEMP = 16;  // Degrees C
const uint8_t MITP_MAX_TEMP = 31;  // Degrees C
const float MITP_TEMPERATURE_STEP = 0.5;
// Minimum low/high setpoint gap in HEAT_COOL, where it's the deadband for MITP's own heat/cool changeover
const float MITP_HEAT_COOL_MIN_SETPOINT_GAP = 2.0;  // Degrees C

// Enhanced thermostats report humidity about every 2 minutes; after 10 without a report, clear it
const uint32_t MITP_HUMIDITY_TIMEOUT_MS = 600000;

inline constexpr char TEMPERATURE_SOURCE_INTERNAL[] = "Internal";
inline constexpr char TEMPERATURE_SOURCE_THERMOSTAT[] = "Thermostat";

class UARTComponentByteProvider : public ITPByteProvider {
 public:
  UARTComponentByteProvider(uart::UARTComponent *uart) : uart_(uart) {}
  size_t available() override { return uart_ ? uart_->available() : 0; }
  bool read_array(uint8_t *data, size_t len) override { return uart_ ? uart_->read_array(data, len) : false; };
  bool read_byte(uint8_t *data) override { return uart_ ? uart_->read_byte(data) : false; };
  void write_array(const uint8_t *data, size_t len) override {
    if (uart_)
      uart_->write_array(data, len);
  };

 private:
  uart::UARTComponent *uart_;
};

class MitsubishiUART : public PollingComponent, public climate::Climate, public ITPPacketReceiver {
 public:
  /**
   * Create a new MitsubishiUART with the specified esphome::uart::UARTComponent.
   */
  MitsubishiUART(uart::UARTComponent *hp_uart_comp);

  // Used to restore state of previous MITP-specific settings (like temperature source or pass-thru mode)
  // Most other climate-state is preserved by the heatpump itself and will be retrieved after connection
  void setup() override;

  // Called repeatedly (used for UART receiving/forwarding)
  void loop() override;

  // Called periodically as PollingComponent (used for UART sending periodically)
  void update() override;

  // Returns default traits for MITP
  climate::ClimateTraits traits() override { return climate_traits_; }

  // Returns a reference to traits for MITP to be used during configuration
  // TODO: Maybe replace this with specific functions for the traits needed in configuration (a la the override
  // fuctions)
  climate::ClimateTraits &config_traits() { return climate_traits_; }

  // Dumps some configuration data that we may have missed in the real-time logs
  void dump_config() override;

  // Persist the last sent remote temperature before a clean restart (OTA, restart button, API reboot)
  void on_safe_shutdown() override;
  void on_shutdown() override;

  // Called to instruct a change of the climate controls
  void control(const climate::ClimateCall &call) override;

  // Set thermostat UART component
  void set_thermostat_uart(uart::UARTComponent *uart);

  // Register listener sensors with MITP for logic events, and ITPSystemState for ITP packets
  void register_listener(MITPListener *listener) {
    this->listeners_.push_back(listener);
    this->itp_sys_state_.register_receiver(listener);
  }

  // Temperature Source config
  void set_temperature_source_timeout_ms(const uint32_t timeout) { this->temperature_source_timeout_ms_ = timeout; }
  void set_temperature_source_echo_ms(const uint32_t echo_interval) {
    this->temperature_source_echo_ms_ = echo_interval;
  }
  // Restore-on-boot: persist the last remote temperature sent to the heat pump and re-send it right after the
  // heat pump connects at boot, so the unit does not fall back to its own thermistor while the configured source
  // (external sensor or MHK thermostat) is still reconnecting.
  void set_restore_remote_temperature(const bool restore) { this->restore_remote_temperature_ = restore; }
  void set_restore_timeout_ms(const uint32_t timeout) { this->restore_timeout_ms_ = timeout; }

  // Returns true if select was valid (even if not yet successful) to indicate select component
  // should optimistically publish
  bool select_temperature_source(const std::string &state);
  bool select_vane_position(const std::string &state);
  bool select_horizontal_vane_position(const std::string &state);

  // Used by external sources to report a temperature
  void temperature_source_report(const std::string &temperature_source, const float &v);

  // Button triggers
  void reset_filter_status();

  // Zone control
  bool set_zone_active(uint8_t zone, bool active);
  void set_zones_enabled(bool enabled) { heatpump_.enable_zones(enabled); }

  // Turns on or off Kumo emulation mode
  void set_enhanced_mhk_support(const bool supports) {
    if (thermostat_) {
      thermostat_->enchanced_mhk(supports);
      // Thermostats only report humidity with the enhanced protocol
      if (supports) {
        climate_traits_.add_feature_flags(climate::CLIMATE_SUPPORTS_CURRENT_HUMIDITY);
      }
    }
  }

  // Turns on or off MHK Fahrenheit conversion correction
  void set_mhk_f_correction(const bool enabled) {
    if (thermostat_) {
      thermostat_->mhk_fahrenheit_correction(enabled);
    }
  }

  // Publish only the setpoints the current mode uses (none in OFF and FAN_ONLY). Hidden setpoints are still remembered.
  void set_hide_unused_setpoints(const bool hide) { hide_unused_setpoints_ = hide; }

  // Returns a tm struct with the current date and time (for Thermostat sync)
  tm get_timestruct();

#ifdef USE_TIME
  void set_time_source(time::RealTimeClock *rtc) { time_source_ = rtc; }
#endif

  // Sets the climate mode (USE THIS instead of setting `mode =` directly!)
  void set_mode(const esphome::climate::ClimateMode new_mode){
    mode = new_mode;
    update_action_(); // Re-calculate action since mode may have changed
    update_published_targets_(); // Re-calculate published setpoints
    alert_listeners_climate_state_();
  }

  // Sets operating_ (USE THIS instead of setting `operating_ =` directly!)
  void set_operating(const bool new_operating) {
    operating_ = new_operating;
    update_action_(); // Recalculate our climate "action" based on changes to operating_
  }

  // Sets the climate high setpoint with appropriate updates (USE THIS instead of setting `cool_setpoint_` or `target_temperature_high`)
  void set_cool_setpoint(const float new_cool_setpoint){
    cool_setpoint_ = new_cool_setpoint;
    update_published_targets_(); // Copy to target_temperature_high (gated based on hide_unused_setpoints_)
    alert_listeners_climate_state_();
  }
  // Sets the climate low setpoint with appropriate updates (USE THIS instead of setting `heat_setpoint_` or `target_temperature_low`)
  void set_heat_setpoint(const float new_heat_setpoint) {
    heat_setpoint_ = new_heat_setpoint;
    update_published_targets_(); // Copy to target_temperature_low (gated based on hide_unused_setpoints_)
    alert_listeners_climate_state_();
  }

 protected:
  void receive_packet(const Packet &packet) override;
  // Heatpump
  void receive_packet(const CapabilitiesResponsePacket &packet) override;
  void receive_packet(const CurrentTempGetResponsePacket &packet) override;
  void receive_packet(const SettingsGetResponsePacket &packet) override;
  void receive_packet(const StatusGetResponsePacket &packet) override;

  // Thermostat
  void receive_packet(const RemoteTemperatureSetRequestPacket &packet) override;
  void receive_packet(const ThermostatSensorStatusPacket &packet) override;
  void receive_packet(const ThermostatStateUploadPacket &packet) override;

  // Sets the published target temperatures from the setpoints
  void update_published_targets_();

  // Calculates the current action based on mode and operating_
  void update_action_();

  // Publishes climate state
  void do_publish_();

 private:
  // Default climate_traits for MITP
  climate::ClimateTraits climate_traits_ = []() -> climate::ClimateTraits {
    climate::ClimateTraits ct = climate::ClimateTraits();

    ct.add_feature_flags(climate::CLIMATE_SUPPORTS_ACTION);
    ct.add_feature_flags(climate::CLIMATE_SUPPORTS_CURRENT_TEMPERATURE);
    ct.set_visual_min_temperature(MITP_MIN_TEMP);
    ct.set_visual_max_temperature(MITP_MAX_TEMP);
    ct.set_visual_temperature_step(MITP_TEMPERATURE_STEP);

    return ct;
  }();

  // UARTComponent connected to heatpump
  uart::UARTComponent &hp_uart_;
  // Heatpump UART wrapper for ITP library
  UARTComponentByteProvider hp_uart_byte_;

  // UARTComponent connected to thermostat
  uart::UARTComponent *ts_uart_ = nullptr;
  // Thermostat UART wrapper for ITP library
  UARTComponentByteProvider ts_uart_byte_{nullptr};

  // Stores latest receives packets from ITP hardware
  ITPSystemState itp_sys_state_ = ITPSystemState();

  // ITP Heatpump/Thermostat
  Heatpump heatpump_;
  std::unique_ptr<Thermostat> thermostat_ = nullptr;

  // Setpoints for each side, remembered in every mode. Use these, not target_temperature_low/high: those are only
  // what's published, and may be NAN.
  float heat_setpoint_{NAN};
  float cool_setpoint_{NAN};
  bool hide_unused_setpoints_ = false;

  // Is the heat pump currently "operating" (versus idle)
  bool operating_ = false;

  // Should we call publish on the next update?
  bool publish_on_update_ = false;

  // Connection state last reported to listeners (empty until the first update)
  optional<bool> heatpump_connected_;

  // Tells listeners when the heat pump connects or stops answering
  void check_heatpump_connection_();

// Time Source
#ifdef USE_TIME
  time::RealTimeClock *time_source_ = nullptr;
  bool time_sync_ = false;
#endif

  // Listener-sensors
  std::vector<MITPListener *> listeners_{};

  // Alerts listeners that we've switched to internal temperature
  void alert_listeners_internal_temp_(const bool using_internal) const {
    for (auto *listener : this->listeners_) {
      listener->using_internal_temperature(using_internal);
    }
  }

  // Alerts listeners to the current mode and setpoints
  void alert_listeners_climate_state_() const {
    for (auto *listener : this->listeners_) {
      listener->climate_state(mode, heat_setpoint_, cool_setpoint_);
    }
  }

  // Temperature select extras
  struct TemperatureReport {
    float temperature = NAN;
    uint32_t timestamp = 0;  // From millis() (not actual time)
  };

  // Initialize to internal so this isn't undefined
  std::string selected_temperature_source_ = TEMPERATURE_SOURCE_INTERNAL;
  bool temperature_source_timeout_ = false;  // Has the current source timed out?
  std::map<std::string, TemperatureReport> temperature_reports_;
  uint32_t temperature_source_timeout_ms_ =
      420000;  // 7min default, some heat pumps revert on their own after 10min, some ~60seconds
  uint32_t temperature_source_echo_ms_ = 0;              // 0 = off by default
  uint32_t temperature_source_echo_last_timestamp_ = 0;  // Timestamp of last sent temperature

  uint32_t humidity_timestamp_ = 0;  // From millis(), last humidity report from the thermostat

  // When a call leaves HEAT_COOL's setpoints closer than MITP_HEAT_COOL_MIN_SETPOINT_GAP, decides which one to keep.
  // prev_mode is the mode before the call. Returns true to keep the high (cool) setpoint and move the low one.
  bool heat_cool_keeps_high_setpoint_(climate::ClimateMode prev_mode, bool low_changed, bool high_changed);

  // Preferences
  void save_preferences_();
  void restore_preferences_();
  ESPPreferenceObject preferences_;

  // Restore-on-boot of the last remote temperature (see set_restore_remote_temperature)
  bool restore_remote_temperature_ = false;
  uint32_t restore_timeout_ms_ = 180000;  // 3min default
  ESPPreferenceObject remote_temperature_preference_;
  float last_sent_remote_temperature_ = NAN;  // Last value actually sent to the heat pump
  float saved_remote_temperature_ = NAN;      // Last value handed to the preference store
  uint32_t remote_temperature_saved_millis_ = 0;
  float restored_temperature_ = NAN;  // Restored value waiting to be sent once the heat pump connects
  bool restore_pending_ = false;
  bool restore_active_ = false;            // Restored value sent, selected source has not reported yet
  uint32_t restore_report_timestamp_ = 0;  // Timestamp given to the restored report (changes on a real report)
  uint32_t restore_last_sent_ = 0;         // Last time the restored value was (re)sent

  // Sends a remote temperature to the heat pump and remembers it for restore-on-boot
  void send_remote_temperature_(float temperature);
  // Hands the last sent remote temperature to the preference store if it changed enough (or if force is true)
  void save_remote_temperature_(bool force);
  // Called from loop(): once the heat pump is connected after boot, re-send the restored temperature
  void apply_restored_temperature_();
};

// Periodic saves of the last sent remote temperature only happen when it moved at least this much...
const float REMOTE_TEMPERATURE_SAVE_THRESHOLD = 0.5;  // Degrees C
// ...and no more often than this (clean shutdowns always save). ESPPreferences additionally only writes to
// flash when a value actually changed, batched by `preferences: flash_write_interval`.
const uint32_t REMOTE_TEMPERATURE_SAVE_MIN_INTERVAL_MS = 600000;  // 10min
// While waiting for the source after boot, re-send the restored value this often (independent of echo_interval),
// because some units revert to their own thermistor ~25-65 s after the last remote temperature, and an MHK thermostat
// can take ~60 s to reconnect after an ESP restart.
const uint32_t RESTORE_RESEND_MS = 20000;

struct MITPPreferences {
  float last_cool_setpoint = NAN;
  float last_heat_setpoint = NAN;
  bool auto_mode = false;
};

}  // namespace mitsubishi_itp
}  // namespace esphome