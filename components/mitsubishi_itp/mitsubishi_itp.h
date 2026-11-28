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
  void set_boot_bridge_timeout_ms(const uint32_t timeout) { this->boot_bridge_timeout_ms_ = timeout; }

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
    }
  }

  // Turns on or off MHK Fahrenheit conversion correction
  void set_mhk_f_correction(const bool enabled) {
    if (thermostat_) {
      thermostat_->mhk_fahrenheit_correction(enabled);
    }
  }

  // Returns a tm struct with the current date and time (for Thermostat sync)
  tm get_timestruct();

#ifdef USE_TIME
  void set_time_source(time::RealTimeClock *rtc) { time_source_ = rtc; }
#endif

 protected:
  void receive_packet(const Packet &packet) override;
  // Heatpump
  void receive_packet(const CapabilitiesResponsePacket &packet) override;
  void receive_packet(const CurrentTempGetResponsePacket &packet) override;
  void receive_packet(const SettingsGetResponsePacket &packet) override;
  void receive_packet(const StatusGetResponsePacket &packet) override;

  // Thermostat
  void receive_packet(const RemoteTemperatureSetRequestPacket &packet) override;
  void receive_packet(const ThermostatStateUploadPacket &packet) override;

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

  // Should we call publish on the next update?
  bool publish_on_update_ = false;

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

  // When a call leaves HEAT_COOL's setpoints closer than MITP_HEAT_COOL_MIN_SETPOINT_GAP, decides which one to keep.
  // prev_mode is the mode before the call. Returns true to keep the high (cool) setpoint and move the low one.
  bool heat_cool_keeps_high_setpoint_(climate::ClimateMode prev_mode, bool low_changed, bool high_changed);

  // Preferences
  void save_preferences_();
  void restore_preferences_();
  ESPPreferenceObject preferences_;

  // Restore-on-boot of the last remote temperature (see set_restore_remote_temperature)
  bool restore_remote_temperature_ = false;
  uint32_t boot_bridge_timeout_ms_ = 180000;  // 3min default
  ESPPreferenceObject remote_temperature_preference_;
  float last_sent_remote_temperature_ = NAN;  // Last value actually sent to the heat pump
  float saved_remote_temperature_ = NAN;      // Last value handed to the preference store
  uint32_t remote_temperature_saved_millis_ = 0;
  float boot_bridge_temperature_ = NAN;  // Restored value waiting to be sent once the heat pump connects
  bool boot_bridge_pending_ = false;
  bool boot_bridge_active_ = false;            // Restored value sent, selected source has not reported yet
  uint32_t boot_bridge_report_timestamp_ = 0;  // Timestamp given to the bridge report (changes on a real report)
  uint32_t boot_bridge_last_sent_ = 0;         // Last time the bridge value was (re)sent

  // Sends a remote temperature to the heat pump and remembers it for restore-on-boot
  void send_remote_temperature_(float temperature);
  // Hands the last sent remote temperature to the preference store if it changed enough (or if force is true)
  void save_remote_temperature_(bool force);
  // Called from loop(): once the heat pump is connected after boot, re-send the restored temperature
  void apply_boot_bridge_();
};

// Periodic saves of the last sent remote temperature only happen when it moved at least this much...
const float REMOTE_TEMPERATURE_SAVE_THRESHOLD = 0.5;  // Degrees C
// ...and no more often than this (clean shutdowns always save). ESPPreferences additionally only writes to
// flash when a value actually changed, batched by `preferences: flash_write_interval`.
const uint32_t REMOTE_TEMPERATURE_SAVE_MIN_INTERVAL_MS = 600000;  // 10min
// While bridging after boot, re-send the restored value this often (independent of echo_interval), because some
// units revert to their own thermistor ~25-65 s after the last remote temperature, and an MHK thermostat can take
// ~60 s to reconnect after an ESP restart.
const uint32_t BOOT_BRIDGE_RESEND_MS = 20000;

struct MITPPreferences {
  float last_cool_setpoint = NAN;
  float last_heat_setpoint = NAN;
  bool auto_mode = false;
};

}  // namespace mitsubishi_itp
}  // namespace esphome