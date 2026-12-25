#pragma once

#include "app_types.h"
#include "output_driver.h"

struct ControllerState {
  bool heating_command = false;
  bool cooling_command = false;
  bool automatic_control_active = false;
  String controller_state = "idle";
  String controller_reason = "no active config";
  String fault;
};

class ThermostatController {
 public:
  const ControllerState &evaluate(const FermentationConfig &config, const ProfileRuntimeState &profile_runtime,
                                  const SensorSnapshot &sensors, uint32_t now_ms);
  void apply(OutputDriver &heating, OutputDriver &cooling, uint32_t now_ms);
  const ControllerState &state() const;

 private:
  void syncTrackedState(OutputDriver &heating, OutputDriver &cooling, uint32_t now_ms);
  void forceOff(OutputDriver &heating, OutputDriver &cooling, uint32_t now_ms);
  bool switchOff(OutputDriver &output, bool &tracked_on, uint32_t &last_off_ms, const char *failure, uint32_t now_ms);

  ControllerState state_;
  bool heating_on_ = false;
  bool cooling_on_ = false;
  uint32_t heating_last_off_ms_ = 0;
  uint32_t cooling_last_off_ms_ = 0;
  float held_chamber_c_ = NAN;
  uint32_t chamber_ok_ms_ = 0;
};
