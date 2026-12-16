#pragma once

#include "esphome/components/climate/climate_mode.h"
#include "itp_packetreceiver.h"

namespace esphome {
namespace mitsubishi_itp {

static constexpr char LISTENER_TAG[] = "mitsubishi_itp.listener";

class MITPListener : public itp_packet::ITPPacketReceiver {
 public:
  virtual void publish() = 0;  // Publish only if the underlying state has changed

  virtual void setup(){};  // Called during hub-component setup();
  virtual void using_internal_temperature(const bool using_internal){};
  virtual void heatpump_connected(const bool connected){};  // Called when the heat pump connects or stops answering
  // Called when the climate's mode or a setpoint (degrees C, NAN if unknown) is set
  virtual void climate_state(const climate::ClimateMode mode, const float heat_setpoint, const float cool_setpoint){};
};

}  // namespace mitsubishi_itp
}  // namespace esphome
