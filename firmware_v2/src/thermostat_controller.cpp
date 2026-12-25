#include "thermostat_controller.h"

namespace {
const ProbeReading *selectControlProbe(const FermentationConfig &config, const SensorSnapshot &sensors) {
  if (config.sensors.control_sensor == "secondary" && config.sensors.secondary_enabled) {
    return &sensors.chamber;
  }
  return &sensors.beer;
}

bool validateControlProbe(const FermentationConfig &config, const SensorSnapshot &sensors, ControllerState &state,
                          const ProbeReading *&control_probe) {
  control_probe = selectControlProbe(config, sensors);
  const bool using_secondary = control_probe == &sensors.chamber;
  const String control_name = using_secondary ? "chamber" : "beer";
  if (!control_probe->present) {
    state.fault = control_name + " sensor missing";
    state.controller_reason = "control sensor missing";
    state.controller_state = "fault";
    return false;
  }
  if (!control_probe->valid) {
    state.fault = control_name + " sensor invalid";
    state.controller_reason = "control sensor invalid";
    state.controller_state = "fault";
    return false;
  }
  if (control_probe->stale) {
    state.fault = control_name + " sensor stale";
    state.controller_reason = "control sensor stale";
    state.controller_state = "fault";
    return false;
  }
  return true;
}

float effectiveSetpointC(const FermentationConfig &config, const ProfileRuntimeState &profile_runtime) {
  if (config.mode == "profile" && profile_runtime.active) {
    return profile_runtime.effective_target_c;
  }
  return config.thermostat.setpoint_c;
}
}  // namespace

const ControllerState &ThermostatController::evaluate(const FermentationConfig &config,
                                                      const ProfileRuntimeState &profile_runtime,
                                                      const SensorSnapshot &sensors, uint32_t now_ms) {
  // Both are needed: *_on_ alone adopts a plug that was on at boot, the command alone retries a failed start.
  const bool heating_running = state_.heating_command && heating_on_;
  const bool cooling_running = state_.cooling_command && cooling_on_;
  state_ = ControllerState();
  // Held for sensor_stale_s, so one bad read does not start an output the chamber limit blocks.
  if (sensors.chamber.present && sensors.chamber.valid && !sensors.chamber.stale) {
    held_chamber_c_ = sensors.chamber.adjusted_c;
    chamber_ok_ms_ = now_ms;
  } else if (now_ms - chamber_ok_ms_ > config.alarms.sensor_stale_s * 1000UL) {
    held_chamber_c_ = NAN;
  }

  if (!config.valid) {
    state_.controller_reason = "no active config";
    return state_;
  }

  const ProbeReading *control_probe = nullptr;
  if (config.mode == "manual") {
    if (!validateControlProbe(config, sensors, state_, control_probe)) {
      return state_;
    }

    state_.automatic_control_active = false;
    if (config.manual.output == "heating") {
      if ((now_ms - heating_last_off_ms_) >= config.thermostat.heating_delay_s * 1000UL) {
        state_.heating_command = true;
        state_.controller_state = "heating";
        state_.controller_reason = "manual heating selected";
      } else {
        state_.controller_reason = "manual heating delay active";
      }
    } else if (config.manual.output == "cooling") {
      if ((now_ms - cooling_last_off_ms_) >= config.thermostat.cooling_delay_s * 1000UL) {
        state_.cooling_command = true;
        state_.controller_state = "cooling";
        state_.controller_reason = "manual cooling selected";
      } else {
        state_.controller_reason = "manual cooling delay active";
      }
    } else {
      state_.controller_reason = "manual output off";
    }
    return state_;
  }
  if (config.mode != "thermostat" && config.mode != "profile") {
    state_.fault = "unsupported mode";
    state_.controller_reason = "unsupported mode";
    state_.controller_state = "fault";
    return state_;
  }
  if (config.mode == "profile" && !profile_runtime.active) {
    state_.fault = "profile runtime inactive";
    state_.controller_reason = "profile runtime inactive";
    state_.controller_state = "fault";
    return state_;
  }

  if (!validateControlProbe(config, sensors, state_, control_probe)) {
    return state_;
  }

  const float setpoint = effectiveSetpointC(config, profile_runtime);
  const float hysteresis = config.thermostat.hysteresis_c;
  const float control_temp = control_probe->adjusted_c;
  // Start outside the band, run until the setpoint is reached.
  bool heating_demand = control_temp < (heating_running ? setpoint : setpoint - hysteresis);
  bool cooling_demand = control_temp > (cooling_running ? setpoint : setpoint + hysteresis);
  bool heating_blocked = false;
  bool cooling_blocked = false;

  const bool chamber_limits = config.sensors.control_sensor == "primary" && config.sensors.secondary_enabled;
  if (chamber_limits) {
    const float chamber_limit = config.sensors.secondary_limit_hysteresis_c;
    if (cooling_demand && held_chamber_c_ <= (setpoint - chamber_limit)) {
      cooling_blocked = true;
    }
    if (heating_demand && held_chamber_c_ >= (setpoint + chamber_limit)) {
      heating_blocked = true;
    }
  }

  state_.automatic_control_active = true;
  state_.controller_state = "idle";
  state_.controller_reason = "within hysteresis";
  if (heating_demand && !heating_blocked) {
    if ((now_ms - heating_last_off_ms_) >= config.thermostat.heating_delay_s * 1000UL) {
      state_.heating_command = true;
      state_.controller_state = "heating";
      state_.controller_reason = "heating to setpoint";
    } else {
      state_.controller_reason = "heating delay active";
    }
  } else if (heating_blocked) {
    state_.controller_reason = "chamber high limit active";
  }

  if (cooling_demand && !cooling_blocked) {
    if ((now_ms - cooling_last_off_ms_) >= config.thermostat.cooling_delay_s * 1000UL) {
      state_.cooling_command = true;
      state_.controller_state = "cooling";
      state_.controller_reason = "cooling to setpoint";
    } else if (!state_.heating_command) {
      state_.controller_reason = "cooling delay active";
    }
  } else if (cooling_blocked && !state_.heating_command) {
    state_.controller_reason = "chamber low limit active";
  }

  if (state_.heating_command && state_.cooling_command) {
    state_.cooling_command = false;
    state_.controller_state = "heating";
    state_.controller_reason = "mutual exclusion enforced";
  }
  if (chamber_limits && isnan(held_chamber_c_)) {
    const char *problem = !sensors.chamber.present ? "missing" : !sensors.chamber.valid ? "invalid" : "stale";
    state_.controller_reason += String(" (chamber sensor ") + problem + ", limit not applied)";
  }
  return state_;
}

void ThermostatController::syncTrackedState(OutputDriver &heating, OutputDriver &cooling, uint32_t now_ms) {
  const DriverStatus heating_status = heating.status();
  const DriverStatus cooling_status = cooling.status();
  // An output switched off from outside ends its run, or apply() would restart it inside the band.
  // The off reading also starts the output delay, or restarts it after an unconfirmed switch-off.
  if (heating_status.known) {
    if (heating_on_ && !heating_status.on) {
      heating_last_off_ms_ = now_ms;
      if (state_.heating_command) {
        state_.heating_command = false;
        state_.controller_state = "idle";
        state_.controller_reason = "output switched off externally";
      }
    }
    heating_on_ = heating_status.on;
  }
  if (cooling_status.known) {
    if (cooling_on_ && !cooling_status.on) {
      cooling_last_off_ms_ = now_ms;
      if (state_.cooling_command) {
        state_.cooling_command = false;
        state_.controller_state = "idle";
        state_.controller_reason = "output switched off externally";
      }
    }
    cooling_on_ = cooling_status.on;
  }
}

void ThermostatController::apply(OutputDriver &heating, OutputDriver &cooling, uint32_t now_ms) {
  syncTrackedState(heating, cooling, now_ms);
  if (!state_.fault.isEmpty()) {
    forceOff(heating, cooling, now_ms);
    return;
  }

  // An unreachable plug may still be on, so the opposite output must be confirmed off before a new start.
  if (state_.heating_command && (cooling_on_ || (!heating_on_ && !cooling.status().known))) {
    if (!switchOff(cooling, cooling_on_, cooling_last_off_ms_, "cooling output shutoff failed", now_ms)) {
      state_.heating_command = false;
      if (heating_on_) {
        switchOff(heating, heating_on_, heating_last_off_ms_, "heating output shutoff failed", now_ms);
      }
      return;
    }
  }
  if (state_.cooling_command && (heating_on_ || (!cooling_on_ && !heating.status().known))) {
    if (!switchOff(heating, heating_on_, heating_last_off_ms_, "heating output shutoff failed", now_ms)) {
      state_.cooling_command = false;
      if (cooling_on_) {
        switchOff(cooling, cooling_on_, cooling_last_off_ms_, "cooling output shutoff failed", now_ms);
      }
      return;
    }
  }

  if (!state_.heating_command && heating_on_) {
    switchOff(heating, heating_on_, heating_last_off_ms_, "heating output shutoff failed", now_ms);
  } else if (state_.heating_command && !heating_on_) {
    heating_on_ = heating.setState(true);
  }
  if (!state_.cooling_command && cooling_on_) {
    switchOff(cooling, cooling_on_, cooling_last_off_ms_, "cooling output shutoff failed", now_ms);
  } else if (state_.cooling_command && !cooling_on_) {
    cooling_on_ = cooling.setState(true);
  }
}

const ControllerState &ThermostatController::state() const {
  return state_;
}

void ThermostatController::forceOff(OutputDriver &heating, OutputDriver &cooling, uint32_t now_ms) {
  syncTrackedState(heating, cooling, now_ms);
  state_.heating_command = false;
  state_.cooling_command = false;
  state_.automatic_control_active = false;

  if (heating_on_) {
    switchOff(heating, heating_on_, heating_last_off_ms_, "heating output shutoff failed", now_ms);
  }
  if (cooling_on_) {
    switchOff(cooling, cooling_on_, cooling_last_off_ms_, "cooling output shutoff failed", now_ms);
  }
}

bool ThermostatController::switchOff(OutputDriver &output, bool &tracked_on, uint32_t &last_off_ms,
                                     const char *failure, uint32_t now_ms) {
  // Also on failure: an unconfirmed command may still have stopped a compressor.
  last_off_ms = now_ms;
  if (output.setState(false)) {
    tracked_on = false;
    return true;
  }
  state_.controller_state = "fault";
  state_.controller_reason = failure;
  // A sensor fault set earlier in the cycle stays; the reason still names the output.
  if (state_.fault.isEmpty()) {
    state_.fault = failure;
  }
  return false;
}
