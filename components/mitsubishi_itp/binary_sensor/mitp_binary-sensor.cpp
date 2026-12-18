#include "mitp_binary-sensor.h"
#include "esphome/core/log.h"
#include <cmath>

namespace esphome {
namespace mitsubishi_itp {

void ThermostatCommandReceivedSensor::receive_packet(const SettingsGetResponsePacket &packet) {
    has_last_packet_ = true;
    last_power_ = packet.get_power();
    last_mode_ = packet.get_mode();
    last_target_temp_ = packet.get_target_temp();
    last_fan_ = packet.get_fan();
    last_vane_ = packet.get_vane();
    last_horizontal_vane_ = packet.get_horizontal_vane();
}

/* In HEAT_COOL an MHK2 changes over between heat and cool by itself, with the same command it sends when someone
picks the other mode. The difference is that someone picking a mode takes the MHK2 out of auto, which it reports about a
second before the command, so by then the climate is no longer in HEAT_COOL.
*/
bool ThermostatCommandReceivedSensor::is_auto_changeover_(const SettingsSetRequestPacket &packet) const {
    if (climate_mode_ != climate::CLIMATE_MODE_HEAT_COOL) {
        return false;
    }

    // Only power, mode and target temperature, and power has to stay on
    if ((packet.get_flags() & ~0x07) || packet.get_flags_2() || !(packet.get_flags() & 0x02)) {
        return false;
    }
    if (!last_power_ || ((packet.get_flags() & 0x01) && !packet.get_power())) {
        return false;
    }

    // 0x09/0x0B are the i-See variants and 0x21/0x23 the Auto ones (see MitsubishiUART)
    const bool was_heating = last_mode_ == 0x01 || last_mode_ == 0x09 || last_mode_ == 0x21;
    const bool was_cooling = last_mode_ == 0x03 || last_mode_ == 0x0B || last_mode_ == 0x23;
    const bool to_cool = was_heating && packet.get_mode() == SettingsSetRequestPacket::MODE_BYTE_COOL;
    const bool to_heat = was_cooling && packet.get_mode() == SettingsSetRequestPacket::MODE_BYTE_HEAT;
    if (!to_cool && !to_heat) {
        return false;
    }

    // Setpoints from Home Assistant may not be on a half degree, and the thermostat's always are
    const float setpoint = to_cool ? cool_setpoint_ : heat_setpoint_;
    return !(packet.get_flags() & 0x04) || std::fabs(packet.get_target_temp() - setpoint) < 0.5f;
}

void ThermostatCommandReceivedSensor::receive_packet(const SettingsSetRequestPacket &packet) {
    /* MHK2s have been observed to re-send the current settings in certain circumstances when their
    RunState changes. This can make it appear as if the thermostat modified settings when it actually
    is just re-sending the current state. To avoid this, we're tracking the last state for
    (hopefully) all the important bytes, and only count this is a real change if one of them
    has been modified.
    */

    // If we haven't got any settings yet, just assume true for safety.
    if (!has_last_packet_) {
        mitp_binary_sensor_state_ = true;
        return;
    }

    if (is_auto_changeover_(packet)) {
        ESP_LOGD(LISTENER_TAG, "Thermostat changed over by itself, not counting it as a command");
        return;
    }

    if (packet.get_flags() & 0x01
        && packet.get_power() != last_power_) {
        mitp_binary_sensor_state_ = true;
        return;
    }

    if (packet.get_flags() & 0x02
        && packet.get_mode() != last_mode_) {
        mitp_binary_sensor_state_ = true;
        return;
    }

    if (packet.get_flags() & 0x04
        && packet.get_target_temp() != last_target_temp_) {
        mitp_binary_sensor_state_ = true;
        return;
    }

    if (packet.get_flags() & 0x08
        && packet.get_fan() != last_fan_) {
        mitp_binary_sensor_state_ = true;
        return;
    }

    if (packet.get_flags() & 0x10
        && packet.get_vane() != last_vane_) {
        mitp_binary_sensor_state_ = true;
        return;
    }

    if (packet.get_flags_2() & 0x01
        && packet.get_horizontal_vane() != last_horizontal_vane_) {
        mitp_binary_sensor_state_ = true;
        return;
    }

    // Nothing of note changed, so don't count this as a touch
}

}
}