#include "mitsubishi_itp.h"

namespace esphome {
namespace mitsubishi_itp {

// Called to instruct a change of the climate controls
void MitsubishiUART::control(const climate::ClimateCall &call) {
  ClimateCommand cmd = ClimateCommand();

  // Apply fan settings
  // Prioritize a custom fan mode if it's set.
  if (call.has_custom_fan_mode()) {
    if (call.get_custom_fan_mode() == FAN_MODE_VERYHIGH) {
      set_custom_fan_mode_(FAN_MODE_VERYHIGH);
      cmd.fan_speed(SettingsSetRequestPacket::FAN_4);
    }
  } else if (call.get_fan_mode().has_value()) {
    switch (call.get_fan_mode().value()) {
      case climate::CLIMATE_FAN_QUIET:
        set_fan_mode_(climate::CLIMATE_FAN_QUIET);
        cmd.fan_speed(SettingsSetRequestPacket::FAN_QUIET);
        break;
      case climate::CLIMATE_FAN_LOW:
        set_fan_mode_(climate::CLIMATE_FAN_LOW);
        cmd.fan_speed(SettingsSetRequestPacket::FAN_1);
        break;
      case climate::CLIMATE_FAN_MEDIUM:
        set_fan_mode_(climate::CLIMATE_FAN_MEDIUM);
        cmd.fan_speed(SettingsSetRequestPacket::FAN_2);
        break;
      case climate::CLIMATE_FAN_HIGH:
        set_fan_mode_(climate::CLIMATE_FAN_HIGH);
        cmd.fan_speed(SettingsSetRequestPacket::FAN_3);
        break;
      case climate::CLIMATE_FAN_AUTO:
        set_fan_mode_(climate::CLIMATE_FAN_AUTO);
        cmd.fan_speed(SettingsSetRequestPacket::FAN_AUTO);
        break;
      default:
        ESP_LOGW(TAG, "Unhandled fan mode %i!", call.get_fan_mode().value());
        break;
    }
  }

  // After a boot `mode` is only a guess (OFF by default, or a restored HEAT_COOL). Sending it could turn a running heat
  // pump off, or a stopped one on. It also decides which setpoint to send. So without a mode, only take over the fan.
  mode_known_ |= call.get_mode().has_value();
  if (!mode_known_) {
    if (call.has_custom_fan_mode() || call.get_fan_mode().has_value()) {
      heatpump_.send_command(cmd);
    }
    do_publish_();
    return;
  }

  // Target Temperature

  // Home Assistant tends to send both low and high targets even if only one has changed, so we need to track which
  // changed to know which one to keep if they're too close
  bool low_changed = false;
  bool high_changed = false;

  // Set the low/high target temperatures
  if (call.get_target_temperature_low().has_value()) {
    low_changed = call.get_target_temperature_low().value() != heat_setpoint_;
    set_heat_setpoint(call.get_target_temperature_low().value());
    if (thermostat_) {
      thermostat_->set_heat_setpoint(heat_setpoint_);
    }
  }

  if (call.get_target_temperature_high().has_value()) {
    high_changed = call.get_target_temperature_high().value() != cool_setpoint_;
    set_cool_setpoint(call.get_target_temperature_high().value());
    if (thermostat_) {
      thermostat_->set_cooldry_setpoint(cool_setpoint_);
    }
  }

  // Only HEAT_COOL uses both setpoints, so only it keeps them apart. Without an enhanced MHK2, MITP's own changeover
  // (CurrentTempGetResponsePacket handler) switches at each setpoint, so the gap is its deadband. Other modes store
  // both as sent, even equal or inverted, like ESPHome's thermostat. `mode` is still the mode before this call here.
  const climate::ClimateMode new_mode = call.get_mode().has_value() ? call.get_mode().value() : mode;
  if (new_mode == climate::CLIMATE_MODE_HEAT_COOL &&
      cool_setpoint_ - heat_setpoint_ < MITP_HEAT_COOL_MIN_SETPOINT_GAP) {
    if (heat_cool_keeps_high_setpoint_(mode, low_changed, high_changed)) {
      ITP_LOGW(TAG, "HEAT_COOL setpoints must be %.1f°C apart: keeping high %.1f, moving low %.1f -> %.1f",
               MITP_HEAT_COOL_MIN_SETPOINT_GAP, cool_setpoint_, heat_setpoint_,
               cool_setpoint_ - MITP_HEAT_COOL_MIN_SETPOINT_GAP);
      set_heat_setpoint(cool_setpoint_ - MITP_HEAT_COOL_MIN_SETPOINT_GAP);
      if (thermostat_) {
        thermostat_->set_heat_setpoint(heat_setpoint_);
      }
    } else {
      ITP_LOGW(TAG, "HEAT_COOL setpoints must be %.1f°C apart: keeping low %.1f, moving high %.1f -> %.1f",
               MITP_HEAT_COOL_MIN_SETPOINT_GAP, heat_setpoint_, cool_setpoint_,
               heat_setpoint_ + MITP_HEAT_COOL_MIN_SETPOINT_GAP);
      set_cool_setpoint(heat_setpoint_ + MITP_HEAT_COOL_MIN_SETPOINT_GAP);
      if (thermostat_) {
        thermostat_->set_cooldry_setpoint(cool_setpoint_);
      }
    }
  }

  // Mode

  if (call.get_mode().has_value()) {
    set_mode(call.get_mode().value());

    // Tell thermostat if we're in auto mode or not
    if (mode == climate::CLIMATE_MODE_HEAT_COOL) {
      if (thermostat_) {
        thermostat_->set_auto_mode(0x01);  // 0x01 for now (is 0x02 the other of heat vs cool?)
      }
    } else {
      if (thermostat_) {
        thermostat_->set_auto_mode(0x00);
      }
    }
  }

  /* Based on our mode (just updated above), send the appropriate command.
     Because we're tracking two targets now, any mode change potentially requires
     a target command in case the underlying mode switched on the heat pump. Set point
     changes only *require* a mode command in some HEAT_COOL circumstances, but for consistency
     since the command may or may not have also contained a mode switch, we'll set mode
     every time.
  */

  switch (mode) {
    case climate::CLIMATE_MODE_HEAT_COOL:
      // If we've just changed to (or already were in) HEAT_COOL and the
      // current_temperature calls for immediate action, do that.
      if (current_temperature >= cool_setpoint_) {
        cmd.power(true)
          .mode(itp_packet::SettingsSetRequestPacket::ModeByte::MODE_BYTE_COOL)
          .target_temperature_degC(cool_setpoint_);
      } else if (current_temperature <= heat_setpoint_) {
        cmd.power(true)
          .mode(itp_packet::SettingsSetRequestPacket::ModeByte::MODE_BYTE_HEAT)
          .target_temperature_degC(heat_setpoint_);
      } else {
        // Current temperature is somewhere in between setpoints so current heat
        // pump mode (and therefore target) is undefined

        // If it's currently on heat or cool, just reiterate the current mode
        // and pass on the appropriate (maybe just updated) target. NOTE: This could potentially
        // read a value from an "OFF" heatpump since it retains its mode, and it would resume
        // in whatever mode it was last in rather than using the midpoint.
        if (itp_sys_state_.is_heatpump_on_cool()){
          cmd.power(true)
            .mode(itp_packet::SettingsSetRequestPacket::ModeByte::MODE_BYTE_COOL)
            .target_temperature_degC(cool_setpoint_);
        } else if (itp_sys_state_.is_heatpump_on_heat()) {
          cmd.power(true)
            .mode(itp_packet::SettingsSetRequestPacket::ModeByte::MODE_BYTE_HEAT)
            .target_temperature_degC(heat_setpoint_);
        } else {
          // Otherwise set the mode and target based on the midpoint
          const float target_temperature_midpoint = (heat_setpoint_ + cool_setpoint_)/2;
          if (current_temperature >= target_temperature_midpoint) {
            cmd.power(true)
              .mode(itp_packet::SettingsSetRequestPacket::ModeByte::MODE_BYTE_COOL)
              .target_temperature_degC(cool_setpoint_);
          } else {
            cmd.power(true)
            .mode(itp_packet::SettingsSetRequestPacket::ModeByte::MODE_BYTE_HEAT)
            .target_temperature_degC(heat_setpoint_);
          }
        }
      }
      break;
    case climate::CLIMATE_MODE_COOL:
      cmd.power(true)
        .mode(SettingsSetRequestPacket::MODE_BYTE_COOL)
        .target_temperature_degC(cool_setpoint_);
      break;
    case climate::CLIMATE_MODE_HEAT:
      cmd.power(true)
        .mode(SettingsSetRequestPacket::MODE_BYTE_HEAT)
        .target_temperature_degC(heat_setpoint_);
      break;
    case climate::CLIMATE_MODE_FAN_ONLY:
      cmd.power(true).mode(SettingsSetRequestPacket::MODE_BYTE_FAN);
      // Don't change target as its a noop in this mode
      break;
    case climate::CLIMATE_MODE_DRY:
      cmd.power(true)
        .mode(SettingsSetRequestPacket::MODE_BYTE_DRY)
        .target_temperature_degC(cool_setpoint_);
      break;
    case climate::CLIMATE_MODE_OFF:
    default:
      cmd.power(false);
      break;
  }

  // We're assuming that every climate call *does* make some change worth sending to the heat pump
  heatpump_.send_command(cmd);

  // Publish state and any sensor changes (shouldn't be any a result of this function, but
  // since they lazy-publish, no harm in trying)
  do_publish_();
}

bool MitsubishiUART::heat_cool_keeps_high_setpoint_(const climate::ClimateMode prev_mode, const bool low_changed,
                                                    const bool high_changed) {
  // If the call changed just one setpoint (e.g. dragging one handle of Home Assistant's HEAT_COOL card), keep it.
  if (low_changed != high_changed) {
    return high_changed;
  }

  // Switching into HEAT_COOL: keep the setpoint the previous mode was using, so entering HEAT_COOL doesn't move the
  // target the heat pump was just working towards. (ESPHome's thermostat does the same, but only checks for COOL.)
  switch (prev_mode) {
    case climate::CLIMATE_MODE_HEAT:
      return false;
    case climate::CLIMATE_MODE_COOL:
    case climate::CLIMATE_MODE_DRY:
      return true;
    case climate::CLIMATE_MODE_OFF:
    case climate::CLIMATE_MODE_FAN_ONLY:
      // Neither setpoint is in use, so keep the one for the heat pump's last reported mode. When the unit is off, its
      // settings report still holds the mode it last ran in. In fan mode it reports fan instead, so coming from
      // FAN_ONLY this only helps if the unit hasn't reported since switching to fan. is_heatpump_on_heat/cool() don't
      // recognize dry or the i-See/Kumo variants yet, so those fall through to the previous behavior.
      if (itp_sys_state_.is_heatpump_on_heat()) {
        return false;
      }
      if (itp_sys_state_.is_heatpump_on_cool()) {
        return true;
      }
      break;
    default:
      // Already in HEAT_COOL (or an unknown mode): fall through to the previous behavior
      break;
  }

  // Previous behavior: keep the high setpoint if it changed (so also when both changed), otherwise keep the low one.
  return high_changed;
}

bool MitsubishiUART::select_vane_position(const std::string &state) {
  ClimateCommand cmd = ClimateCommand();

  // NOTE: Annoyed that C++ doesn't have switches for strings, but since this is going to be called
  // infrequently, this is probably a better solution than over-optimizing via maps or something

  if (state == "Auto") {
    cmd.vane(SettingsSetRequestPacket::VANE_AUTO);
  } else if (state == "1") {
    cmd.vane(SettingsSetRequestPacket::VANE_1);
  } else if (state == "2") {
    cmd.vane(SettingsSetRequestPacket::VANE_2);
  } else if (state == "3") {
    cmd.vane(SettingsSetRequestPacket::VANE_3);
  } else if (state == "4") {
    cmd.vane(SettingsSetRequestPacket::VANE_4);
  } else if (state == "5") {
    cmd.vane(SettingsSetRequestPacket::VANE_5);
  } else if (state == "Swing") {
    cmd.vane(SettingsSetRequestPacket::VANE_SWING);
  } else {
    ESP_LOGW(TAG, "Unknown vane position %s", state.c_str());
    return false;
  }

  heatpump_.send_command(cmd);

  return true;
}

bool MitsubishiUART::select_horizontal_vane_position(const std::string &state) {
  ClimateCommand cmd = ClimateCommand();

  // NOTE: Annoyed that C++ doesn't have switches for strings, but since this is going to be called
  // infrequently, this is probably a better solution than over-optimizing via maps or something

  if (state == "Auto") {
    cmd.horizontal_vane(SettingsSetRequestPacket::HV_AUTO);
  } else if (state == "<<") {
    cmd.horizontal_vane(SettingsSetRequestPacket::HV_LEFT_FULL);
  } else if (state == "<") {
    cmd.horizontal_vane(SettingsSetRequestPacket::HV_LEFT);
  } else if (state == "|") {
    cmd.horizontal_vane(SettingsSetRequestPacket::HV_CENTER);
  } else if (state == ">") {
    cmd.horizontal_vane(SettingsSetRequestPacket::HV_RIGHT);
  } else if (state == ">>") {
    cmd.horizontal_vane(SettingsSetRequestPacket::HV_RIGHT_FULL);
  } else if (state == "<>") {
    cmd.horizontal_vane(SettingsSetRequestPacket::HV_SPLIT);
  } else if (state == "Swing") {
    cmd.horizontal_vane(SettingsSetRequestPacket::HV_SWING);
  } else {
    ESP_LOGW(TAG, "Unknown horizontal vane position %s", state.c_str());
    return false;
  }

  heatpump_.send_command(cmd);

  return true;
}

}  // namespace mitsubishi_itp
}  // namespace esphome
