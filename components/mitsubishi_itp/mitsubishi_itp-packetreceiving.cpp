#include "mitsubishi_itp.h"

namespace esphome {
namespace mitsubishi_itp {

// Packet Receivers
void MitsubishiUART::receive_packet(const Packet &packet) {
  ESP_LOGI(TAG, "Generic unhandled packet type %x received.", packet.get_packet_type());
  ESP_LOGD(TAG, "%s", packet.to_string().c_str());
}

void MitsubishiUART::receive_packet(const CapabilitiesResponsePacket &packet) {
  ESP_LOGV(TAG, "Processing %s", packet.to_string().c_str());
  ESP_LOGI(TAG, "Received heat pump identification packet.");
}

void MitsubishiUART::receive_packet(const SettingsGetResponsePacket &packet) {
  ESP_LOGV(TAG, "Processing %s", packet.to_string().c_str());

  float packet_temp = packet.get_target_temp();

  // Mode
  const climate::ClimateMode old_mode = mode;
  if (packet.get_power()) {
    switch (packet.get_mode()) {
      case 0x01:
      case 0x09:  // i-see
      case 0x21:  // unsure when 0x21 or 0x23 would ever be sent, as they seem to be Kumo exclusive, but let's handle
                  // them anyways.
        if (mode != climate::CLIMATE_MODE_HEAT_COOL) {
         set_mode(climate::CLIMATE_MODE_HEAT);
        }
        break;
      case 0x02:
      case 0x0A:  // i-see
        set_mode(climate::CLIMATE_MODE_DRY);
        break;
      case 0x03:
      case 0x0B:  // i-see
      case 0x23:  // unsure when 0x21 or 0x23 would ever be sent, as they seem to be Kumo exclusive, but let's handle
                  // them anyways.
        if (mode != climate::CLIMATE_MODE_HEAT_COOL) {
          set_mode(climate::CLIMATE_MODE_COOL);
        }
        break;
      case 0x07:
        set_mode(climate::CLIMATE_MODE_FAN_ONLY);
        break;
      case 0x08:  // Auto
        // Override built-in auto with HEAT_COOL
        set_mode(climate::CLIMATE_MODE_HEAT_COOL);
        break;
      default:
        set_mode(climate::CLIMATE_MODE_OFF);
    }
  } else {
    set_mode(climate::CLIMATE_MODE_OFF);
  }

  if (old_mode != mode) {
    // If the mode has changed, mark for publishing recalculate action
    publish_on_update_ = true;
    update_action_();
  }

  // Temperature
  switch (packet.get_mode()) {
    case 0x02:  // Dry
    case 0x0A:  // i-See Dry
    case 0x03:  // Cool
    case 0x0B:  // i-See Cool
    case 0x23:  // Auto-Cool (not sure this will ever be returned outside Kumo)
      if (cool_setpoint_ != packet_temp) {
        set_cool_setpoint(packet_temp);
        if (thermostat_) {
          thermostat_->set_cooldry_setpoint(cool_setpoint_);
        }
        publish_on_update_ = true;
      }
      break;
    case 0x01:  // Heat
    case 0x09:  // i-See Heat
    case 0x21:  // Auto-Heat (not sure this will ever be returned outside Kumo)
      if (heat_setpoint_ != packet_temp) {
        set_heat_setpoint(packet_temp);
        if (thermostat_) {
          thermostat_->set_heat_setpoint(heat_setpoint_);
        }
        publish_on_update_ = true;
      }
      break;
    case 0x07:  // Fan
                // Do nothing, setpoint for fan isn't really valid/tracked
    case 0x08:  // Auto
      // Do nothing, this mode is fleeting
      break;
    default:
      break;
  }

  // Fan
  bool fan_changed = false;
  switch (packet.get_fan()) {
    case 0x00:
      fan_changed = set_fan_mode_(climate::CLIMATE_FAN_AUTO);
      break;
    case 0x01:
      fan_changed = set_fan_mode_(climate::CLIMATE_FAN_QUIET);
      break;
    case 0x02:
      fan_changed = set_fan_mode_(climate::CLIMATE_FAN_LOW);
      break;
    case 0x03:
      fan_changed = set_fan_mode_(climate::CLIMATE_FAN_MEDIUM);
      break;
    case 0x05:
      fan_changed = set_fan_mode_(climate::CLIMATE_FAN_HIGH);
      break;
    case 0x06:
      fan_changed = set_custom_fan_mode_(FAN_MODE_VERYHIGH);
      break;
  }

  publish_on_update_ |= fan_changed;
}

void MitsubishiUART::receive_packet(const CurrentTempGetResponsePacket &packet) {
  ESP_LOGV(TAG, "Processing %s", packet.to_string().c_str());

  float packet_temp = packet.get_current_temp();

  // It appears that some heat pumps will forget that we told them to use an
  // external temperature when they're switched off, and report their internal
  // temperature. Ignore their output in this case.
  if (mode == climate::CLIMATE_MODE_OFF && !temperature_source_timeout_ &&
      selected_temperature_source_ != TEMPERATURE_SOURCE_INTERNAL) {
    const auto report = temperature_reports_.find(selected_temperature_source_);
    if (report != temperature_reports_.end() && !isnan(report->second.temperature)) {
      packet_temp = report->second.temperature;
    }
  }

  const float old_current_temperature = current_temperature;
  current_temperature = packet_temp;

  publish_on_update_ |= (old_current_temperature != current_temperature);

  // Use the presense of ThermostatStateUploadPacket as a proxy for an auto-capable thermostat being attached
  if (mode == climate::CLIMATE_MODE_HEAT_COOL &&
      !(itp_sys_state_.get_thermostat_cache_age<ThermostatStateUploadPacket>() &&
        itp_sys_state_.get_thermostat_cache_age<ThermostatStateUploadPacket>() < 900000)) {
    if (itp_sys_state_.is_heatpump_on_heat() && current_temperature >= cool_setpoint_) {
      ESP_LOGV(TAG, "No enhanced thermostat detected, changing over to COOL");
      // If we're on heat, but the temperature has hit the high-setpoint, switch to COOL
      ClimateCommand cmd = ClimateCommand();
      cmd.mode(itp_packet::SettingsSetRequestPacket::ModeByte::MODE_BYTE_COOL)
          .target_temperature_degC(cool_setpoint_);
      heatpump_.send_command(cmd);
    } else if (itp_sys_state_.is_heatpump_on_cool() && current_temperature <= heat_setpoint_) {
      ESP_LOGV(TAG, "No enhanced thermostat detected, changing over to HEAT");
      // If we're on cool, but the temperature has hit the low-setpoint, switch to HEAT
      ClimateCommand cmd = ClimateCommand();
      cmd.mode(itp_packet::SettingsSetRequestPacket::ModeByte::MODE_BYTE_HEAT)
          .target_temperature_degC(heat_setpoint_);
      heatpump_.send_command(cmd);
    }
  }
}

void MitsubishiUART::receive_packet(const StatusGetResponsePacket &packet) {
  ESP_LOGV(TAG, "Processing %s", packet.to_string().c_str());

  // Update our local operating_ state
  set_operating(packet.get_operating());
}

void MitsubishiUART::update_action_() {
  const climate::ClimateAction old_action = action;

  // If mode is off, action is off
  if (mode == climate::CLIMATE_MODE_OFF) {
    action = climate::CLIMATE_ACTION_OFF;
  }
  // If mode is fan only, packet.getOperating() may be false, but the fan is running
  else if (mode == climate::CLIMATE_MODE_FAN_ONLY) {
    action = climate::CLIMATE_ACTION_FAN;
  }
  // If mode is anything other than off or fan, and the unit is operating, determine the action
  else if (operating_) {
    switch (mode) {
      case climate::CLIMATE_MODE_HEAT:
        action = climate::CLIMATE_ACTION_HEATING;
        break;
      case climate::CLIMATE_MODE_COOL:
        action = climate::CLIMATE_ACTION_COOLING;
        break;
      case climate::CLIMATE_MODE_DRY:
        action = climate::CLIMATE_ACTION_DRYING;
        break;
      case climate::CLIMATE_MODE_HEAT_COOL:
        if (itp_sys_state_.is_heatpump_on_cool()) {
          action = climate::CLIMATE_ACTION_COOLING;
        } else if (itp_sys_state_.is_heatpump_on_heat()) {
          action = climate::CLIMATE_ACTION_HEATING;
        }
        // This is a little wishy-washy because we have to assume that a GetSettingsResponse was cached
        // just before this to ensure the heat pump's state is correctly known, but it should either happen that way
        // or will be corrected within one update cycle
        break;
      default:
        ESP_LOGW(TAG, "Unhandled mode %i.", mode);
        break;
    }
  }
  // If we're not operating (but not off or in fan mode), we're idle
  // Should be relatively safe to fall through any unknown modes into showing IDLE
  else {
    action = climate::CLIMATE_ACTION_IDLE;
  }

  publish_on_update_ |= (old_action != action);
}

void MitsubishiUART::receive_packet(const RemoteTemperatureSetRequestPacket &packet) {
  ESP_LOGV(TAG, "Processing %s", packet.to_string().c_str());

  // Report the temperature only if the thermostat isn't requesting internal
  if (!packet.get_use_internal_temperature()) {
    float t = packet.get_remote_temperature();
    temperature_source_report(TEMPERATURE_SOURCE_THERMOSTAT, t);
  }
}

void MitsubishiUART::receive_packet(const ThermostatSensorStatusPacket &packet) {
  ESP_LOGV(TAG, "Processing %s", packet.to_string().c_str());

  if (!climate_traits_.has_feature_flags(climate::CLIMATE_SUPPORTS_CURRENT_HUMIDITY)) {
    return;
  }

  const uint8_t humidity = packet.get_indoor_humidity_percent();
  if (humidity == 0 || humidity > 100) {
    return;  // Not a usable reading
  }

  humidity_timestamp_ = millis();
  // Also true when current_humidity is NAN
  if (current_humidity != humidity) {
    current_humidity = humidity;
    publish_on_update_ = true;
  }
}

void MitsubishiUART::receive_packet(const ThermostatStateUploadPacket &packet) {
  if (packet.get_flags() & 0x04) {
    if (packet.get_auto_mode() > 0x00) {
      set_mode(climate::CLIMATE_MODE_HEAT_COOL);
      publish_on_update_ = true;
    } else {
      // If the MHK2 is turning auto off, assume we're back in the last reported mode
      if (itp_sys_state_.check_heatpump_cache<SettingsGetResponsePacket>(90000U)) {
        SettingsGetResponsePacket last_settings = *itp_sys_state_.check_heatpump_cache<SettingsGetResponsePacket>();
        if (last_settings.get_power()) {
          switch (last_settings.get_mode()) {
            case 0x02:  // Dry
            case 0x0A:  // i-See Dry
              set_mode(climate::CLIMATE_MODE_DRY);
              break;
            case 0x03:  // Cool
            case 0x0B:  // i-See Cool
            case 0x23:  // Auto-Cool (not sure this will ever be returned outside Kumo)
              set_mode(climate::CLIMATE_MODE_COOL);
              break;
            case 0x01:  // Heat
            case 0x09:  // i-See Heat
            case 0x21:  // Auto-Heat (not sure this will ever be returned outside Kumo)
              set_mode(climate::CLIMATE_MODE_HEAT);
              break;
            case 0x07:  // Fan
              set_mode(climate::CLIMATE_MODE_FAN_ONLY);
              break;
            case 0x08:  // Auto
              // Do nothing, this mode is fleeting
              break;
            default:
              set_mode(climate::CLIMATE_MODE_OFF);
              break;
          }
        } else {
          // Power is off, mode is OFF
          set_mode(climate::CLIMATE_MODE_OFF);
        }

      } else {
        // We have no idea what state the heat pump is in (it hasn't reported in 90+ seconds), just report state as off.
        set_mode(climate::CLIMATE_MODE_OFF);
      }
      publish_on_update_ = true;
    }
  }
  if (packet.get_flags() & 0x08) {
    float new_low = thermostat_->mhk_fahrenheit_correction_is_on() ? mhk_temp_to_actual(packet.get_heat_setpoint())
                                                                   : packet.get_heat_setpoint();
    if (thermostat_->mhk_fahrenheit_correction_is_on()) {
      ESP_LOGD(TAG, "StateUpload Fahrenheit Conversion %f -> %f", packet.get_heat_setpoint(),
               mhk_temp_to_actual(packet.get_heat_setpoint()));
    }
    if (heat_setpoint_ != new_low) {
      set_heat_setpoint(new_low);
      publish_on_update_ = true;
    }
  }
  if (packet.get_flags() & 0x10) {
    float new_high = thermostat_->mhk_fahrenheit_correction_is_on() ? mhk_temp_to_actual(packet.get_cool_setpoint())
                                                                    : packet.get_cool_setpoint();
    if (thermostat_->mhk_fahrenheit_correction_is_on()) {
      ESP_LOGD(TAG, "StateUpload Fahrenheit Conversion %f -> %f", packet.get_cool_setpoint(),
               mhk_temp_to_actual(packet.get_cool_setpoint()));
    }
    if (cool_setpoint_ != new_high) {
      set_cool_setpoint(new_high);
      publish_on_update_ = true;
    }
  }
}

}  // namespace mitsubishi_itp
}  // namespace esphome
