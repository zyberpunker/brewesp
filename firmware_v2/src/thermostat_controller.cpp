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

  if (config.sensors.control_sensor == "primary" && config.sensors.secondary_enabled && sensors.chamber.present &&
      sensors.chamber.valid && !sensors.chamber.stale) {
    const float chamber_limit = config.sensors.secondary_limit_hysteresis_c;
    if (cooling_demand && sensors.chamber.adjusted_c <= (setpoint - chamber_limit)) {
      cooling_blocked = true;
    }
    if (heating_demand && sensors.chamber.adjusted_c >= (setpoint + chamber_limit)) {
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
  return state_;
}

void ThermostatController::syncTrackedState(OutputDriver &heating, OutputDriver &cooling) {
  const DriverStatus heating_status = heating.status();
  const DriverStatus cooling_status = cooling.status();
  // An output switched off from outside ends its run, or apply() would restart it inside the band.
  if (heating_status.known) {
    if (heating_on_ && !heating_status.on && state_.heating_command) {
      state_.heating_command = false;
      state_.controller_state = "idle";
      state_.controller_reason = "output switched off externally";
    }
    heating_on_ = heating_status.on;
  }
  if (cooling_status.known) {
    if (cooling_on_ && !cooling_status.on && state_.cooling_command) {
      state_.cooling_command = false;
      state_.controller_state = "idle";
      state_.controller_reason = "output switched off externally";
    }
    cooling_on_ = cooling_status.on;
  }
}

void ThermostatController::apply(OutputDriver &heating, OutputDriver &cooling, uint32_t now_ms) {
  syncTrackedState(heating, cooling);
  if (!state_.fault.isEmpty()) {
    forceOff(heating, cooling, now_ms);
    return;
  }

  // An unreachable plug may still be on, so the opposite output must be confirmed off before a new start.
  if (state_.heating_command && (cooling_on_ || (!heating_on_ && !cooling.status().known))) {
    if (!cooling.setState(false)) {
      state_.heating_command = false;
      state_.controller_state = "fault";
      state_.controller_reason = "cooling output shutoff failed";
      state_.fault = "cooling output shutoff failed";
      return;
    }
    cooling_on_ = false;
    cooling_last_off_ms_ = now_ms;
  }
  if (state_.cooling_command && (heating_on_ || (!cooling_on_ && !heating.status().known))) {
    if (!heating.setState(false)) {
      state_.cooling_command = false;
      state_.controller_state = "fault";
      state_.controller_reason = "heating output shutoff failed";
      state_.fault = "heating output shutoff failed";
      return;
    }
    heating_on_ = false;
    heating_last_off_ms_ = now_ms;
  }

  if (state_.heating_command != heating_on_) {
    if (heating.setState(state_.heating_command)) {
      heating_on_ = state_.heating_command;
      if (!heating_on_) {
        heating_last_off_ms_ = now_ms;
      }
    }
  }
  if (state_.cooling_command != cooling_on_) {
    if (cooling.setState(state_.cooling_command)) {
      cooling_on_ = state_.cooling_command;
      if (!cooling_on_) {
        cooling_last_off_ms_ = now_ms;
      }
    }
  }
  if (state_.heating_command && cooling_on_) {
    if (cooling.setState(false)) {
      cooling_on_ = false;
      cooling_last_off_ms_ = now_ms;
    }
  }
  if (state_.cooling_command && heating_on_) {
    if (heating.setState(false)) {
      heating_on_ = false;
      heating_last_off_ms_ = now_ms;
    }
  }
}

const ControllerState &ThermostatController::state() const {
  return state_;
}

void ThermostatController::forceOff(OutputDriver &heating, OutputDriver &cooling, uint32_t now_ms) {
  syncTrackedState(heating, cooling);
  state_.heating_command = false;
  state_.cooling_command = false;
  state_.automatic_control_active = false;

  if (heating_on_ && heating.setState(false)) {
    heating_on_ = false;
    heating_last_off_ms_ = now_ms;
  }
  if (cooling_on_ && cooling.setState(false)) {
    cooling_on_ = false;
    cooling_last_off_ms_ = now_ms;
  }
}
