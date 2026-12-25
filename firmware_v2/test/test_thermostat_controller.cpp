#include <unity.h>

#include "../src/thermostat_controller.h"

namespace {
class FakeOutputDriver : public OutputDriver {
 public:
  explicit FakeOutputDriver(bool on = false, bool known = true) {
    status_.on = on;
    status_.known = known;
    status_.description = known ? (on ? "known on" : "known off") : "unknown";
  }

  bool begin() override {
    return true;
  }

  bool setState(bool on) override {
    ++set_state_calls_;
    last_requested_state_ = on;
    if ((on && fail_on_true_) || (!on && fail_on_false_)) {
      return false;
    }
    status_.known = true;
    status_.on = on;
    status_.description = on ? "known on" : "known off";
    return true;
  }

  bool refresh() override {
    return true;
  }

  DriverStatus status() const override {
    return status_;
  }

  void setStatus(bool on, bool known) {
    status_.on = on;
    status_.known = known;
  }

  void setFailOnTrue(bool fail) {
    fail_on_true_ = fail;
  }

  void setFailOnFalse(bool fail) {
    fail_on_false_ = fail;
  }

  int setStateCalls() const {
    return set_state_calls_;
  }

  bool lastRequestedState() const {
    return last_requested_state_;
  }

 private:
  DriverStatus status_;
  bool fail_on_true_ = false;
  bool fail_on_false_ = false;
  int set_state_calls_ = 0;
  bool last_requested_state_ = false;
};

FermentationConfig baseConfig() {
  FermentationConfig config;
  config.valid = true;
  config.mode = "thermostat";
  config.thermostat.setpoint_c = 20.0f;
  config.thermostat.hysteresis_c = 0.5f;
  config.thermostat.heating_delay_s = 0;
  config.thermostat.cooling_delay_s = 0;
  config.sensors.control_sensor = "primary";
  config.sensors.secondary_enabled = false;
  return config;
}

SensorSnapshot nominalSensors(float beer_c, float chamber_c = 20.0f) {
  SensorSnapshot snapshot;
  snapshot.beer.present = true;
  snapshot.beer.valid = true;
  snapshot.beer.stale = false;
  snapshot.beer.adjusted_c = beer_c;
  snapshot.chamber.present = true;
  snapshot.chamber.valid = true;
  snapshot.chamber.stale = false;
  snapshot.chamber.adjusted_c = chamber_c;
  return snapshot;
}

const ControllerState &runCycle(ThermostatController &controller, const FermentationConfig &config,
                                const SensorSnapshot &sensors, FakeOutputDriver &heating, FakeOutputDriver &cooling,
                                uint32_t now_ms = 0, const ProfileRuntimeState &profile = ProfileRuntimeState()) {
  controller.evaluate(config, profile, sensors, now_ms);
  controller.apply(heating, cooling, now_ms);
  return controller.state();
}

// One direction of a stuck-switch case: the output that runs and the opposite one.
struct Rig {
  explicit Rig(bool heating_run) : heating_run(heating_run) {}

  FakeOutputDriver &running() {
    return heating_run ? heating : cooling;
  }

  FakeOutputDriver &opposite() {
    return heating_run ? cooling : heating;
  }

  const char *runningFailure() const {
    return heating_run ? "heating output shutoff failed" : "cooling output shutoff failed";
  }

  const char *oppositeFailure() const {
    return heating_run ? "cooling output shutoff failed" : "heating output shutoff failed";
  }

  // offset_c is how far from the setpoint, on the side that asks for the running output.
  SensorSnapshot sensors(float offset_c) const {
    return nominalSensors(heating_run ? 20.0f - offset_c : 20.0f + offset_c);
  }

  const ControllerState &cycle(const FermentationConfig &config, float offset_c, uint32_t now_ms = 0) {
    return runCycle(controller, config, sensors(offset_c), heating, cooling, now_ms);
  }

  void stickOpposite() {
    opposite().setStatus(true, true);
    opposite().setFailOnFalse(true);
  }

  const bool heating_run;
  ThermostatController controller;
  FakeOutputDriver heating;
  FakeOutputDriver cooling;
};
}  // namespace

#include "../src/thermostat_controller.cpp"

void test_primary_invalid_sensor_faults_controller() {
  ThermostatController controller;
  FermentationConfig config = baseConfig();
  SensorSnapshot snapshot = nominalSensors(18.0f);
  snapshot.beer.valid = false;
  snapshot.beer.adjusted_c = NAN;

  const ControllerState &state = controller.evaluate(config, ProfileRuntimeState(), snapshot, 0);

  TEST_ASSERT_EQUAL_STRING("fault", state.controller_state.c_str());
  TEST_ASSERT_EQUAL_STRING("control sensor invalid", state.controller_reason.c_str());
  TEST_ASSERT_EQUAL_STRING("beer sensor invalid", state.fault.c_str());
  TEST_ASSERT_FALSE(state.heating_command);
  TEST_ASSERT_FALSE(state.cooling_command);
}

void test_stale_primary_sensor_faults_controller() {
  ThermostatController controller;
  FermentationConfig config = baseConfig();
  SensorSnapshot snapshot = nominalSensors(18.0f);
  snapshot.beer.stale = true;

  const ControllerState &state = controller.evaluate(config, ProfileRuntimeState(), snapshot, 0);

  TEST_ASSERT_EQUAL_STRING("fault", state.controller_state.c_str());
  TEST_ASSERT_EQUAL_STRING("control sensor stale", state.controller_reason.c_str());
  TEST_ASSERT_EQUAL_STRING("beer sensor stale", state.fault.c_str());
}

void test_secondary_control_sensor_is_used_when_enabled() {
  ThermostatController controller;
  FermentationConfig config = baseConfig();
  config.sensors.control_sensor = "secondary";
  config.sensors.secondary_enabled = true;
  SensorSnapshot snapshot = nominalSensors(18.0f, 22.0f);

  const ControllerState &state = controller.evaluate(config, ProfileRuntimeState(), snapshot, 0);

  TEST_ASSERT_FALSE(state.heating_command);
  TEST_ASSERT_TRUE(state.cooling_command);
  TEST_ASSERT_EQUAL_STRING("cooling", state.controller_state.c_str());
}

void test_secondary_control_setting_falls_back_to_primary_when_disabled() {
  ThermostatController controller;
  FermentationConfig config = baseConfig();
  config.sensors.control_sensor = "secondary";
  config.sensors.secondary_enabled = false;
  SensorSnapshot snapshot = nominalSensors(18.0f, 22.0f);

  const ControllerState &state = controller.evaluate(config, ProfileRuntimeState(), snapshot, 0);

  TEST_ASSERT_TRUE(state.heating_command);
  TEST_ASSERT_FALSE(state.cooling_command);
  TEST_ASSERT_EQUAL_STRING("heating", state.controller_state.c_str());
}

void test_manual_mode_respects_heating_delay() {
  ThermostatController controller;
  FermentationConfig config = baseConfig();
  config.mode = "manual";
  config.manual.output = "heating";
  config.thermostat.heating_delay_s = 10;
  SensorSnapshot snapshot = nominalSensors(18.0f);

  const ControllerState &state = controller.evaluate(config, ProfileRuntimeState(), snapshot, 0);

  TEST_ASSERT_FALSE(state.heating_command);
  TEST_ASSERT_EQUAL_STRING("manual heating delay active", state.controller_reason.c_str());
}

void test_fault_forces_known_outputs_off() {
  ThermostatController controller;
  FermentationConfig config = baseConfig();
  SensorSnapshot snapshot = nominalSensors(18.0f);
  snapshot.beer.valid = false;
  snapshot.beer.adjusted_c = NAN;
  FakeOutputDriver heating(true, true);
  FakeOutputDriver cooling(true, true);

  controller.evaluate(config, ProfileRuntimeState(), snapshot, 0);
  controller.apply(heating, cooling, 0);

  TEST_ASSERT_EQUAL(1, heating.setStateCalls());
  TEST_ASSERT_EQUAL(1, cooling.setStateCalls());
  TEST_ASSERT_FALSE(heating.status().on);
  TEST_ASSERT_FALSE(cooling.status().on);
}

void test_heating_handover_turns_cooling_off_first() {
  ThermostatController controller;
  FermentationConfig config = baseConfig();
  SensorSnapshot snapshot = nominalSensors(18.0f);
  FakeOutputDriver heating(false, true);
  FakeOutputDriver cooling(true, true);

  controller.evaluate(config, ProfileRuntimeState(), snapshot, 0);
  controller.apply(heating, cooling, 0);

  TEST_ASSERT_FALSE(cooling.status().on);
  TEST_ASSERT_TRUE(heating.status().on);
  TEST_ASSERT_TRUE(heating.lastRequestedState());
  TEST_ASSERT_FALSE(cooling.lastRequestedState());
}

void test_failed_cooling_shutdown_surfaces_output_fault() {
  ThermostatController controller;
  FermentationConfig config = baseConfig();
  SensorSnapshot snapshot = nominalSensors(18.0f);
  FakeOutputDriver heating(false, true);
  FakeOutputDriver cooling(true, true);
  cooling.setFailOnFalse(true);

  controller.evaluate(config, ProfileRuntimeState(), snapshot, 0);
  controller.apply(heating, cooling, 0);

  TEST_ASSERT_FALSE(heating.status().on);
  TEST_ASSERT_TRUE(cooling.status().on);
  TEST_ASSERT_EQUAL_STRING("cooling output shutoff failed", controller.state().fault.c_str());
  TEST_ASSERT_EQUAL_STRING("fault", controller.state().controller_state.c_str());
}

void test_unknown_opposite_output_is_confirmed_off_before_start() {
  ThermostatController controller;
  FermentationConfig config = baseConfig();
  FakeOutputDriver heating(false, true);
  FakeOutputDriver cooling(true, false);

  controller.evaluate(config, ProfileRuntimeState(), nominalSensors(18.0f), 0);
  controller.apply(heating, cooling, 0);

  TEST_ASSERT_EQUAL(1, cooling.setStateCalls());
  TEST_ASSERT_FALSE(cooling.status().on);
  TEST_ASSERT_TRUE(heating.status().on);
}

void test_unreachable_opposite_output_blocks_heating_and_cooling_start() {
  FermentationConfig config = baseConfig();
  for (const float beer_c : {18.0f, 22.0f}) {
    ThermostatController controller;
    FakeOutputDriver starting(false, true);
    FakeOutputDriver unreachable(true, false);
    unreachable.setFailOnFalse(true);
    const bool heating_demand = beer_c < 20.0f;

    controller.evaluate(config, ProfileRuntimeState(), nominalSensors(beer_c), 0);
    controller.apply(heating_demand ? starting : unreachable, heating_demand ? unreachable : starting, 0);

    TEST_ASSERT_FALSE(starting.status().on);
    TEST_ASSERT_EQUAL_STRING("fault", controller.state().controller_state.c_str());
  }
}

void test_running_output_survives_opposite_output_becoming_unknown() {
  const FermentationConfig config = baseConfig();
  for (const bool heating_run : {true, false}) {
    Rig rig(heating_run);
    rig.running().setStatus(true, true);
    rig.opposite().setStatus(false, false);
    rig.opposite().setFailOnFalse(true);

    const ControllerState &state = rig.cycle(config, 2.0f);

    TEST_ASSERT_TRUE(rig.running().status().on);
    TEST_ASSERT_EQUAL_STRING(heating_run ? "heating" : "cooling", state.controller_state.c_str());
    TEST_ASSERT_EQUAL(0, rig.opposite().setStateCalls());
    TEST_ASSERT_TRUE(state.fault.isEmpty());
  }
}

void test_cooling_runs_to_setpoint() {
  ThermostatController controller;
  const FermentationConfig config = baseConfig();
  FakeOutputDriver heating;
  FakeOutputDriver cooling;
  const float beer_c[] = {20.6f, 20.5f, 20.1f, 20.0f, 20.5f, 20.6f};
  const bool expected_on[] = {true, true, true, false, false, true};

  for (int i = 0; i < 6; ++i) {
    runCycle(controller, config, nominalSensors(beer_c[i]), heating, cooling);
    TEST_ASSERT_EQUAL(expected_on[i], cooling.status().on);
    TEST_ASSERT_FALSE(heating.status().on);
    if (i == 2) {
      TEST_ASSERT_EQUAL_STRING("cooling to setpoint", controller.state().controller_reason.c_str());
    }
  }
}

void test_heating_runs_to_setpoint() {
  ThermostatController controller;
  const FermentationConfig config = baseConfig();
  FakeOutputDriver heating;
  FakeOutputDriver cooling;
  const float beer_c[] = {19.4f, 19.5f, 19.9f, 20.0f, 19.5f, 19.4f};
  const bool expected_on[] = {true, true, true, false, false, true};

  for (int i = 0; i < 6; ++i) {
    runCycle(controller, config, nominalSensors(beer_c[i]), heating, cooling);
    TEST_ASSERT_EQUAL(expected_on[i], heating.status().on);
    TEST_ASSERT_FALSE(cooling.status().on);
    if (i == 2) {
      TEST_ASSERT_EQUAL_STRING("heating to setpoint", controller.state().controller_reason.c_str());
    }
  }
}

void test_off_output_does_not_start_inside_band() {
  ThermostatController controller;
  const FermentationConfig config = baseConfig();
  FakeOutputDriver heating;
  FakeOutputDriver cooling;

  for (const float beer_c : {19.5f, 19.8f, 20.0f, 20.2f, 20.5f}) {
    runCycle(controller, config, nominalSensors(beer_c), heating, cooling);
  }

  TEST_ASSERT_EQUAL(0, heating.setStateCalls());
  TEST_ASSERT_EQUAL(0, cooling.setStateCalls());
}

void test_output_on_at_boot_inside_band_is_switched_off() {
  ThermostatController controller;
  const FermentationConfig config = baseConfig();
  FakeOutputDriver heating(true, true);
  FakeOutputDriver cooling;
  heating.setFailOnFalse(true);

  for (int i = 0; i < 3; ++i) {
    const ControllerState &state = runCycle(controller, config, nominalSensors(19.8f), heating, cooling);
    TEST_ASSERT_FALSE(state.heating_command);
  }
  TEST_ASSERT_EQUAL(3, heating.setStateCalls());
  TEST_ASSERT_TRUE(heating.status().on);

  heating.setFailOnFalse(false);
  runCycle(controller, config, nominalSensors(19.8f), heating, cooling);

  TEST_ASSERT_EQUAL(4, heating.setStateCalls());
  TEST_ASSERT_FALSE(heating.status().on);

  ThermostatController cooling_controller;
  FakeOutputDriver idle_heating;
  FakeOutputDriver stuck_cooling(true, true);
  stuck_cooling.setFailOnFalse(true);

  for (int i = 0; i < 3; ++i) {
    const ControllerState &state =
        runCycle(cooling_controller, config, nominalSensors(20.2f), idle_heating, stuck_cooling);
    TEST_ASSERT_FALSE(state.cooling_command);
  }
  TEST_ASSERT_EQUAL(3, stuck_cooling.setStateCalls());
  TEST_ASSERT_TRUE(stuck_cooling.status().on);

  stuck_cooling.setFailOnFalse(false);
  runCycle(cooling_controller, config, nominalSensors(20.2f), idle_heating, stuck_cooling);

  TEST_ASSERT_EQUAL(4, stuck_cooling.setStateCalls());
  TEST_ASSERT_FALSE(stuck_cooling.status().on);
}

void test_unknown_output_at_boot_is_not_adopted() {
  ThermostatController controller;
  const FermentationConfig config = baseConfig();
  FakeOutputDriver heating(false, false);
  FakeOutputDriver cooling;

  runCycle(controller, config, nominalSensors(19.8f), heating, cooling);
  TEST_ASSERT_EQUAL(0, heating.setStateCalls());

  heating.setStatus(true, true);
  runCycle(controller, config, nominalSensors(19.8f), heating, cooling);
  TEST_ASSERT_FALSE(heating.status().on);
  runCycle(controller, config, nominalSensors(19.8f), heating, cooling);
  TEST_ASSERT_FALSE(heating.status().on);
  TEST_ASSERT_EQUAL(1, heating.setStateCalls());
}

void test_failed_start_is_not_retried_inside_band() {
  ThermostatController controller;
  const FermentationConfig config = baseConfig();
  FakeOutputDriver heating;
  FakeOutputDriver cooling;
  heating.setFailOnTrue(true);

  runCycle(controller, config, nominalSensors(19.4f), heating, cooling);
  heating.setFailOnTrue(false);
  runCycle(controller, config, nominalSensors(19.6f), heating, cooling);

  TEST_ASSERT_EQUAL(1, heating.setStateCalls());
  TEST_ASSERT_FALSE(heating.status().on);

  ThermostatController cooling_controller;
  FakeOutputDriver idle_heating;
  FakeOutputDriver failing_cooling;
  failing_cooling.setFailOnTrue(true);

  runCycle(cooling_controller, config, nominalSensors(20.6f), idle_heating, failing_cooling);
  failing_cooling.setFailOnTrue(false);
  runCycle(cooling_controller, config, nominalSensors(20.4f), idle_heating, failing_cooling);

  TEST_ASSERT_EQUAL(1, failing_cooling.setStateCalls());
  TEST_ASSERT_FALSE(failing_cooling.status().on);
}

void test_external_off_does_not_restart_inside_band() {
  ThermostatController controller;
  const FermentationConfig config = baseConfig();
  FakeOutputDriver heating;
  FakeOutputDriver cooling;

  runCycle(controller, config, nominalSensors(19.4f), heating, cooling);
  runCycle(controller, config, nominalSensors(19.8f), heating, cooling);
  heating.setStatus(false, true);
  const int calls = heating.setStateCalls();
  runCycle(controller, config, nominalSensors(19.8f), heating, cooling);
  TEST_ASSERT_EQUAL_STRING("idle", controller.state().controller_state.c_str());
  TEST_ASSERT_EQUAL_STRING("output switched off externally", controller.state().controller_reason.c_str());
  runCycle(controller, config, nominalSensors(19.8f), heating, cooling);

  TEST_ASSERT_EQUAL(calls, heating.setStateCalls());
  TEST_ASSERT_FALSE(heating.status().on);
}

void test_unknown_status_keeps_run_without_restart() {
  ThermostatController controller;
  const FermentationConfig config = baseConfig();
  FakeOutputDriver heating;
  FakeOutputDriver cooling;

  runCycle(controller, config, nominalSensors(20.6f), heating, cooling);
  cooling.setStatus(true, false);
  for (int i = 0; i < 2; ++i) {
    const ControllerState &state = runCycle(controller, config, nominalSensors(20.2f), heating, cooling);
    TEST_ASSERT_TRUE(state.cooling_command);
  }
  TEST_ASSERT_EQUAL(1, cooling.setStateCalls());

  cooling.setStatus(false, true);
  runCycle(controller, config, nominalSensors(20.2f), heating, cooling);
  TEST_ASSERT_FALSE(controller.state().cooling_command);
  TEST_ASSERT_EQUAL_STRING("idle", controller.state().controller_state.c_str());
  TEST_ASSERT_EQUAL_STRING("output switched off externally", controller.state().controller_reason.c_str());
  runCycle(controller, config, nominalSensors(20.2f), heating, cooling);
  TEST_ASSERT_EQUAL(1, cooling.setStateCalls());
  TEST_ASSERT_FALSE(cooling.status().on);
}

void test_failed_shutoff_at_setpoint_does_not_resume_run() {
  ThermostatController controller;
  const FermentationConfig config = baseConfig();
  FakeOutputDriver heating;
  FakeOutputDriver cooling;

  runCycle(controller, config, nominalSensors(19.4f), heating, cooling);
  heating.setStatus(true, false);
  heating.setFailOnFalse(true);
  runCycle(controller, config, nominalSensors(20.0f), heating, cooling);
  runCycle(controller, config, nominalSensors(19.9f), heating, cooling);
  TEST_ASSERT_FALSE(controller.state().heating_command);

  heating.setFailOnFalse(false);
  runCycle(controller, config, nominalSensors(19.9f), heating, cooling);
  TEST_ASSERT_FALSE(heating.status().on);
}

void test_sensor_fault_ends_run() {
  ThermostatController controller;
  const FermentationConfig config = baseConfig();
  FakeOutputDriver heating;
  FakeOutputDriver cooling;
  SensorSnapshot stale = nominalSensors(19.8f);
  stale.beer.stale = true;

  runCycle(controller, config, nominalSensors(19.4f), heating, cooling);
  runCycle(controller, config, stale, heating, cooling);
  TEST_ASSERT_FALSE(heating.status().on);
  runCycle(controller, config, nominalSensors(19.8f), heating, cooling);
  TEST_ASSERT_FALSE(heating.status().on);
}

void test_chamber_limit_ends_run_without_chatter() {
  ThermostatController controller;
  FermentationConfig config = baseConfig();
  config.sensors.secondary_enabled = true;
  config.sensors.secondary_limit_hysteresis_c = 1.5f;
  FakeOutputDriver heating;
  FakeOutputDriver cooling;

  runCycle(controller, config, nominalSensors(20.6f), heating, cooling);
  runCycle(controller, config, nominalSensors(20.3f, 18.6f), heating, cooling);
  TEST_ASSERT_TRUE(cooling.status().on);
  runCycle(controller, config, nominalSensors(20.3f, 18.5f), heating, cooling);
  TEST_ASSERT_FALSE(cooling.status().on);
  TEST_ASSERT_EQUAL_STRING("chamber low limit active", controller.state().controller_reason.c_str());

  const int calls = cooling.setStateCalls();
  for (const float chamber_c : {18.6f, 18.4f, 19.5f}) {
    runCycle(controller, config, nominalSensors(20.3f, chamber_c), heating, cooling);
  }
  TEST_ASSERT_EQUAL(calls, cooling.setStateCalls());
}

void test_stuck_opposite_output_stops_run_inside_band() {
  const FermentationConfig config = baseConfig();
  for (const bool heating_run : {true, false}) {
    Rig rig(heating_run);
    rig.cycle(config, 0.6f);
    rig.stickOpposite();

    const ControllerState &state = rig.cycle(config, 0.2f);
    TEST_ASSERT_FALSE(rig.running().status().on);
    TEST_ASSERT_TRUE(rig.opposite().status().on);
    TEST_ASSERT_EQUAL_STRING(rig.oppositeFailure(), state.fault.c_str());
    rig.cycle(config, 0.2f);
    TEST_ASSERT_FALSE(rig.running().status().on);
    rig.cycle(config, 0.2f);
    TEST_ASSERT_FALSE(rig.running().status().on);
  }
}

void test_stuck_opposite_output_stops_running_output() {
  const FermentationConfig config = baseConfig();
  for (const bool heating_run : {true, false}) {
    Rig rig(heating_run);
    rig.cycle(config, 2.0f);
    rig.stickOpposite();
    const int running_calls = rig.running().setStateCalls();
    const int opposite_calls = rig.opposite().setStateCalls();

    for (int i = 1; i <= 4; ++i) {
      const ControllerState &state = rig.cycle(config, 2.0f);
      TEST_ASSERT_FALSE(rig.running().status().on);
      TEST_ASSERT_EQUAL(opposite_calls + i, rig.opposite().setStateCalls());
      TEST_ASSERT_EQUAL_STRING(rig.oppositeFailure(), state.fault.c_str());
      TEST_ASSERT_EQUAL_STRING("fault", state.controller_state.c_str());
    }
    TEST_ASSERT_EQUAL(running_calls + 1, rig.running().setStateCalls());
  }
}

void test_shutoff_fault_persists_inside_band() {
  const FermentationConfig config = baseConfig();
  for (const bool heating_run : {true, false}) {
    Rig rig(heating_run);
    rig.cycle(config, 0.6f);
    rig.stickOpposite();
    const int opposite_calls = rig.opposite().setStateCalls();

    for (int i = 1; i <= 3; ++i) {
      const ControllerState &state = rig.cycle(config, 0.2f);
      TEST_ASSERT_EQUAL_STRING(rig.oppositeFailure(), state.fault.c_str());
      TEST_ASSERT_EQUAL_STRING("fault", state.controller_state.c_str());
      TEST_ASSERT_EQUAL(opposite_calls + i, rig.opposite().setStateCalls());
      // Real drivers report unknown after a failed command.
      rig.opposite().setStatus(true, false);
    }

    rig.opposite().setFailOnFalse(false);
    for (int i = 0; i < 2; ++i) {
      const ControllerState &state = rig.cycle(config, 0.2f);
      TEST_ASSERT_TRUE(state.fault.isEmpty());
      TEST_ASSERT_EQUAL_STRING("idle", state.controller_state.c_str());
      TEST_ASSERT_FALSE(rig.heating.status().on);
      TEST_ASSERT_FALSE(rig.cooling.status().on);
    }
  }
}

void test_shutoff_fault_persists_during_delay_and_run_resumes_after_it() {
  FermentationConfig config = baseConfig();
  config.thermostat.heating_delay_s = 300;
  config.thermostat.cooling_delay_s = 300;
  for (const bool heating_run : {true, false}) {
    Rig rig(heating_run);
    rig.cycle(config, 0.6f, 300000);
    TEST_ASSERT_TRUE(rig.running().status().on);
    rig.stickOpposite();
    rig.cycle(config, 0.6f, 400000);
    TEST_ASSERT_FALSE(rig.running().status().on);
    rig.opposite().setStatus(true, false);

    TEST_ASSERT_EQUAL_STRING(rig.oppositeFailure(), rig.cycle(config, 0.6f, 500000).fault.c_str());
    rig.opposite().setFailOnFalse(false);
    TEST_ASSERT_TRUE(rig.cycle(config, 0.6f, 600000).fault.isEmpty());
    rig.cycle(config, 0.6f, 699999);
    TEST_ASSERT_FALSE(rig.running().status().on);
    rig.cycle(config, 0.6f, 700000);
    TEST_ASSERT_TRUE(rig.running().status().on);
  }
}

void test_both_outputs_stuck_are_retried() {
  const FermentationConfig config = baseConfig();
  for (const bool heating_run : {true, false}) {
    Rig rig(heating_run);
    rig.cycle(config, 0.6f);
    rig.stickOpposite();
    rig.running().setFailOnFalse(true);
    const int running_calls = rig.running().setStateCalls();
    const int opposite_calls = rig.opposite().setStateCalls();

    for (int i = 1; i <= 2; ++i) {
      const ControllerState &state = rig.cycle(config, 0.6f);
      TEST_ASSERT_EQUAL(running_calls + i, rig.running().setStateCalls());
      TEST_ASSERT_EQUAL(opposite_calls + i, rig.opposite().setStateCalls());
      TEST_ASSERT_EQUAL_STRING(rig.oppositeFailure(), state.fault.c_str());
      TEST_ASSERT_EQUAL_STRING(rig.runningFailure(), state.controller_reason.c_str());
      TEST_ASSERT_EQUAL_STRING("fault", state.controller_state.c_str());
    }

    rig.running().setFailOnFalse(false);
    rig.cycle(config, 0.6f);
    TEST_ASSERT_FALSE(rig.running().status().on);
    rig.cycle(config, 0.6f);
    TEST_ASSERT_FALSE(rig.running().status().on);
    TEST_ASSERT_EQUAL(running_calls + 3, rig.running().setStateCalls());
    TEST_ASSERT_EQUAL(opposite_calls + 4, rig.opposite().setStateCalls());
  }
}

void test_stuck_opposite_output_stops_manual_output() {
  FermentationConfig config = baseConfig();
  config.mode = "manual";
  for (const bool heating_run : {true, false}) {
    config.manual.output = heating_run ? "heating" : "cooling";
    Rig rig(heating_run);
    rig.cycle(config, 0.0f);
    TEST_ASSERT_TRUE(rig.running().status().on);
    rig.stickOpposite();

    const ControllerState &state = rig.cycle(config, 0.0f);

    TEST_ASSERT_FALSE(rig.running().status().on);
    TEST_ASSERT_EQUAL_STRING(rig.oppositeFailure(), state.fault.c_str());
  }
}

void test_failed_shutoff_at_end_of_run_reports_fault() {
  const FermentationConfig config = baseConfig();
  for (const bool heating_run : {true, false}) {
    Rig rig(heating_run);
    rig.cycle(config, 0.6f);
    rig.running().setFailOnFalse(true);

    const ControllerState &state = rig.cycle(config, 0.0f);
    TEST_ASSERT_TRUE(rig.running().status().on);
    TEST_ASSERT_EQUAL_STRING(rig.runningFailure(), state.fault.c_str());
    TEST_ASSERT_EQUAL_STRING(rig.runningFailure(), state.controller_reason.c_str());
    TEST_ASSERT_EQUAL_STRING("fault", state.controller_state.c_str());

    rig.running().setFailOnFalse(false);
    TEST_ASSERT_TRUE(rig.cycle(config, 0.0f).fault.isEmpty());
    TEST_ASSERT_FALSE(rig.running().status().on);
  }
}

void test_failed_shutoff_keeps_sensor_fault() {
  const FermentationConfig config = baseConfig();
  for (const bool heating_run : {true, false}) {
    Rig rig(heating_run);
    rig.cycle(config, 0.6f);
    rig.running().setFailOnFalse(true);
    SensorSnapshot stale = rig.sensors(0.6f);
    stale.beer.stale = true;

    const ControllerState &state = runCycle(rig.controller, config, stale, rig.heating, rig.cooling);

    TEST_ASSERT_TRUE(rig.running().status().on);
    TEST_ASSERT_EQUAL_STRING("beer sensor stale", state.fault.c_str());
    TEST_ASSERT_EQUAL_STRING(rig.runningFailure(), state.controller_reason.c_str());
    TEST_ASSERT_EQUAL_STRING("fault", state.controller_state.c_str());
  }
}

void test_failed_start_is_not_a_shutoff_fault() {
  const FermentationConfig config = baseConfig();
  for (const bool heating_run : {true, false}) {
    Rig rig(heating_run);
    rig.running().setFailOnTrue(true);

    const ControllerState &state = rig.cycle(config, 0.6f);

    TEST_ASSERT_FALSE(rig.running().status().on);
    TEST_ASSERT_TRUE(state.fault.isEmpty());

    rig.running().setStatus(false, false);
    rig.cycle(config, 0.6f);
    TEST_ASSERT_EQUAL(2, rig.running().setStateCalls());
    TEST_ASSERT_TRUE(rig.cycle(config, 0.2f).fault.isEmpty());
    TEST_ASSERT_EQUAL(2, rig.running().setStateCalls());
  }
}

void test_failed_off_after_forced_stop_starts_delay() {
  FermentationConfig config = baseConfig();
  config.thermostat.heating_delay_s = 300;
  config.thermostat.cooling_delay_s = 300;
  for (const bool heating_run : {true, false}) {
    Rig rig(heating_run);
    rig.cycle(config, 0.6f, 300000);
    rig.stickOpposite();
    rig.running().setFailOnFalse(true);
    rig.cycle(config, 0.6f, 400000);
    rig.opposite().setFailOnFalse(false);
    const int running_calls = rig.running().setStateCalls();

    const ControllerState &state = rig.cycle(config, 0.6f, 500000);
    TEST_ASSERT_EQUAL(running_calls + 1, rig.running().setStateCalls());
    TEST_ASSERT_FALSE(rig.running().lastRequestedState());
    TEST_ASSERT_EQUAL_STRING(rig.runningFailure(), state.fault.c_str());

    // The off command reached the plug although it was never confirmed.
    rig.running().setStatus(false, true);
    rig.cycle(config, 0.6f, 600000);
    rig.cycle(config, 0.6f, 899999);
    TEST_ASSERT_FALSE(rig.running().status().on);
    rig.cycle(config, 0.6f, 900000);
    TEST_ASSERT_TRUE(rig.running().status().on);
  }
}

void test_failed_off_during_sensor_fault_starts_delay() {
  FermentationConfig config = baseConfig();
  config.thermostat.heating_delay_s = 300;
  config.thermostat.cooling_delay_s = 300;
  for (const bool heating_run : {true, false}) {
    Rig rig(heating_run);
    rig.cycle(config, 0.6f, 300000);
    rig.running().setFailOnFalse(true);
    SensorSnapshot stale = rig.sensors(0.6f);
    stale.beer.stale = true;
    runCycle(rig.controller, config, stale, rig.heating, rig.cooling, 400000);
    const int running_calls = rig.running().setStateCalls();
    rig.cycle(config, 0.6f, 450000);
    TEST_ASSERT_EQUAL(running_calls + 1, rig.running().setStateCalls());
    TEST_ASSERT_FALSE(rig.running().lastRequestedState());

    rig.running().setStatus(false, true);
    for (const uint32_t now_ms : {500000u, 500001u, 799999u}) {
      rig.cycle(config, 0.6f, now_ms);
      TEST_ASSERT_FALSE(rig.running().status().on);
    }
    rig.cycle(config, 0.6f, 800000);
    TEST_ASSERT_TRUE(rig.running().status().on);
  }
}

void test_forced_off_and_handover_start_delay() {
  FermentationConfig config = baseConfig();
  config.thermostat.heating_delay_s = 300;
  config.thermostat.cooling_delay_s = 300;
  for (const bool heating_run : {true, false}) {
    Rig faulted(heating_run);
    faulted.cycle(config, 0.6f, 300000);
    SensorSnapshot stale = faulted.sensors(0.6f);
    stale.beer.stale = true;
    runCycle(faulted.controller, config, stale, faulted.heating, faulted.cooling, 400000);
    faulted.cycle(config, 0.6f, 500000);
    TEST_ASSERT_FALSE(faulted.running().status().on);

    Rig rig(heating_run);
    rig.cycle(config, 0.6f, 300000);
    const int running_calls = rig.running().setStateCalls();
    rig.cycle(config, -0.6f, 400000);
    TEST_ASSERT_TRUE(rig.opposite().status().on);
    TEST_ASSERT_EQUAL(running_calls + 1, rig.running().setStateCalls());
    rig.cycle(config, 0.6f, 500000);
    TEST_ASSERT_FALSE(rig.running().status().on);
  }
}

void test_both_stuck_retried_without_a_command() {
  const FermentationConfig config = baseConfig();
  for (const bool heating_run : {true, false}) {
    for (const bool stale_sensor : {false, true}) {
      Rig rig(heating_run);
      rig.cycle(config, 0.6f);
      rig.stickOpposite();
      rig.running().setFailOnFalse(true);
      SensorSnapshot sensors = rig.sensors(0.2f);
      sensors.beer.stale = stale_sensor;
      runCycle(rig.controller, config, sensors, rig.heating, rig.cooling);
      const int running_calls = rig.running().setStateCalls();
      const int opposite_calls = rig.opposite().setStateCalls();

      runCycle(rig.controller, config, sensors, rig.heating, rig.cooling);

      TEST_ASSERT_EQUAL(running_calls + 1, rig.running().setStateCalls());
      TEST_ASSERT_EQUAL(opposite_calls + 1, rig.opposite().setStateCalls());
    }
  }
}

void test_both_outputs_on_inside_band_are_switched_off() {
  ThermostatController controller;
  const FermentationConfig config = baseConfig();
  FakeOutputDriver heating(true, true);
  FakeOutputDriver cooling(true, true);

  runCycle(controller, config, nominalSensors(19.8f), heating, cooling);

  TEST_ASSERT_FALSE(heating.status().on);
  TEST_ASSERT_FALSE(cooling.status().on);
}

void test_setpoint_change_during_run() {
  ThermostatController controller;
  FermentationConfig config = baseConfig();
  FakeOutputDriver heating;
  FakeOutputDriver cooling;

  runCycle(controller, config, nominalSensors(20.6f), heating, cooling);
  config.thermostat.setpoint_c = 19.0f;
  runCycle(controller, config, nominalSensors(19.2f), heating, cooling);
  TEST_ASSERT_TRUE(cooling.status().on);
  config.thermostat.setpoint_c = 19.3f;
  runCycle(controller, config, nominalSensors(19.2f), heating, cooling);
  TEST_ASSERT_FALSE(cooling.status().on);
  TEST_ASSERT_FALSE(heating.status().on);
}

void test_profile_target_moves_during_run() {
  ThermostatController controller;
  FermentationConfig config = baseConfig();
  config.mode = "profile";
  ProfileRuntimeState profile;
  profile.active = true;
  profile.effective_target_c = 20.0f;
  FakeOutputDriver heating;
  FakeOutputDriver cooling;

  runCycle(controller, config, nominalSensors(19.4f), heating, cooling, 0, profile);
  profile.effective_target_c = 20.4f;
  runCycle(controller, config, nominalSensors(20.2f), heating, cooling, 0, profile);
  TEST_ASSERT_TRUE(heating.status().on);
  runCycle(controller, config, nominalSensors(20.4f), heating, cooling, 0, profile);
  TEST_ASSERT_FALSE(heating.status().on);
}

void test_manual_to_thermostat_continues_to_setpoint() {
  ThermostatController controller;
  FermentationConfig config = baseConfig();
  config.mode = "manual";
  config.manual.output = "heating";
  FakeOutputDriver heating;
  FakeOutputDriver cooling;

  runCycle(controller, config, nominalSensors(19.8f), heating, cooling);
  config.mode = "thermostat";
  runCycle(controller, config, nominalSensors(19.8f), heating, cooling);
  TEST_ASSERT_TRUE(heating.status().on);
  runCycle(controller, config, nominalSensors(20.0f), heating, cooling);
  TEST_ASSERT_FALSE(heating.status().on);
}

void test_opposite_demand_hands_over() {
  ThermostatController controller;
  FermentationConfig config = baseConfig();
  FakeOutputDriver heating;
  FakeOutputDriver cooling;

  runCycle(controller, config, nominalSensors(20.6f), heating, cooling);
  config.thermostat.setpoint_c = 21.2f;
  runCycle(controller, config, nominalSensors(20.6f), heating, cooling);

  TEST_ASSERT_FALSE(cooling.status().on);
  TEST_ASSERT_TRUE(heating.status().on);
}

void test_delay_counts_from_end_of_run() {
  ThermostatController controller;
  FermentationConfig config = baseConfig();
  config.thermostat.cooling_delay_s = 300;
  FakeOutputDriver heating;
  FakeOutputDriver cooling;

  runCycle(controller, config, nominalSensors(20.6f), heating, cooling, 300000);
  TEST_ASSERT_TRUE(cooling.status().on);
  runCycle(controller, config, nominalSensors(20.0f), heating, cooling, 400000);
  TEST_ASSERT_FALSE(cooling.status().on);
  runCycle(controller, config, nominalSensors(20.6f), heating, cooling, 699999);
  TEST_ASSERT_FALSE(cooling.status().on);
  runCycle(controller, config, nominalSensors(20.6f), heating, cooling, 700000);
  TEST_ASSERT_TRUE(cooling.status().on);
}

void test_external_off_starts_delay() {
  FermentationConfig config = baseConfig();
  config.thermostat.heating_delay_s = 300;
  config.thermostat.cooling_delay_s = 300;
  for (const bool manual : {false, true}) {
    config.mode = manual ? "manual" : "thermostat";
    for (const bool heating_run : {true, false}) {
      config.manual.output = heating_run ? "heating" : "cooling";
      const String delay_reason = String(manual ? "manual " : "") + config.manual.output + " delay active";
      Rig rig(heating_run);
      rig.cycle(config, 0.6f, 300000);
      rig.cycle(config, 0.6f, 300001);
      TEST_ASSERT_TRUE(rig.running().status().on);
      rig.running().setStatus(false, true);
      const int calls = rig.running().setStateCalls();

      const ControllerState &state = rig.cycle(config, 0.6f, 400000);
      TEST_ASSERT_EQUAL_STRING("output switched off externally", state.controller_reason.c_str());
      for (const uint32_t now_ms : {400001u, 699999u}) {
        rig.cycle(config, 0.6f, now_ms);
        TEST_ASSERT_EQUAL_STRING(delay_reason.c_str(), state.controller_reason.c_str());
      }
      TEST_ASSERT_EQUAL(calls, rig.running().setStateCalls());
      rig.cycle(config, 0.6f, 700000);
      TEST_ASSERT_TRUE(rig.running().status().on);
    }
  }
}

void test_external_off_after_unknown_status_starts_delay() {
  FermentationConfig config = baseConfig();
  config.thermostat.heating_delay_s = 300;
  config.thermostat.cooling_delay_s = 300;
  for (const bool heating_run : {true, false}) {
    Rig rig(heating_run);
    rig.cycle(config, 0.6f, 300000);
    // Shelly reports unknown as off when the reply has no output field.
    rig.running().setStatus(false, false);
    const int calls = rig.running().setStateCalls();
    rig.cycle(config, 0.6f, 400000);
    rig.cycle(config, 0.6f, 400001);
    TEST_ASSERT_EQUAL(calls, rig.running().setStateCalls());
    rig.running().setStatus(false, true);
    rig.cycle(config, 0.6f, 500000);
    rig.cycle(config, 0.6f, 799999);
    TEST_ASSERT_FALSE(rig.running().status().on);
    rig.cycle(config, 0.6f, 800000);
    TEST_ASSERT_TRUE(rig.running().status().on);
  }
}

void test_external_on_during_delay_restarts_delay() {
  FermentationConfig config = baseConfig();
  config.thermostat.heating_delay_s = 300;
  config.thermostat.cooling_delay_s = 300;
  for (const bool heating_run : {true, false}) {
    Rig rig(heating_run);
    rig.cycle(config, 0.6f, 300000);
    rig.running().setStatus(false, true);
    rig.cycle(config, 0.6f, 400000);
    rig.running().setStatus(true, true);
    rig.cycle(config, 0.6f, 500000);
    TEST_ASSERT_FALSE(rig.running().status().on);
    rig.cycle(config, 0.6f, 799999);
    TEST_ASSERT_FALSE(rig.running().status().on);
    rig.cycle(config, 0.6f, 800000);
    TEST_ASSERT_TRUE(rig.running().status().on);
  }
}

void test_external_off_does_not_delay_opposite_output() {
  FermentationConfig config = baseConfig();
  config.thermostat.heating_delay_s = 300;
  config.thermostat.cooling_delay_s = 300;
  for (const bool heating_run : {true, false}) {
    Rig rig(heating_run);
    rig.cycle(config, 0.6f, 300000);
    rig.running().setStatus(false, true);
    rig.cycle(config, 0.0f, 400000);
    rig.cycle(config, -0.6f, 400001);
    TEST_ASSERT_TRUE(rig.opposite().status().on);
    rig.cycle(config, 0.6f, 500000);
    TEST_ASSERT_FALSE(rig.running().status().on);
    TEST_ASSERT_FALSE(rig.opposite().status().on);
  }
}

int main(int argc, char **argv) {
  UNITY_BEGIN();
  RUN_TEST(test_primary_invalid_sensor_faults_controller);
  RUN_TEST(test_stale_primary_sensor_faults_controller);
  RUN_TEST(test_secondary_control_sensor_is_used_when_enabled);
  RUN_TEST(test_secondary_control_setting_falls_back_to_primary_when_disabled);
  RUN_TEST(test_manual_mode_respects_heating_delay);
  RUN_TEST(test_fault_forces_known_outputs_off);
  RUN_TEST(test_heating_handover_turns_cooling_off_first);
  RUN_TEST(test_failed_cooling_shutdown_surfaces_output_fault);
  RUN_TEST(test_unknown_opposite_output_is_confirmed_off_before_start);
  RUN_TEST(test_unreachable_opposite_output_blocks_heating_and_cooling_start);
  RUN_TEST(test_running_output_survives_opposite_output_becoming_unknown);
  RUN_TEST(test_cooling_runs_to_setpoint);
  RUN_TEST(test_heating_runs_to_setpoint);
  RUN_TEST(test_off_output_does_not_start_inside_band);
  RUN_TEST(test_output_on_at_boot_inside_band_is_switched_off);
  RUN_TEST(test_unknown_output_at_boot_is_not_adopted);
  RUN_TEST(test_failed_start_is_not_retried_inside_band);
  RUN_TEST(test_external_off_does_not_restart_inside_band);
  RUN_TEST(test_unknown_status_keeps_run_without_restart);
  RUN_TEST(test_failed_shutoff_at_setpoint_does_not_resume_run);
  RUN_TEST(test_sensor_fault_ends_run);
  RUN_TEST(test_chamber_limit_ends_run_without_chatter);
  RUN_TEST(test_stuck_opposite_output_stops_run_inside_band);
  RUN_TEST(test_stuck_opposite_output_stops_running_output);
  RUN_TEST(test_shutoff_fault_persists_inside_band);
  RUN_TEST(test_shutoff_fault_persists_during_delay_and_run_resumes_after_it);
  RUN_TEST(test_both_outputs_stuck_are_retried);
  RUN_TEST(test_stuck_opposite_output_stops_manual_output);
  RUN_TEST(test_failed_shutoff_at_end_of_run_reports_fault);
  RUN_TEST(test_failed_shutoff_keeps_sensor_fault);
  RUN_TEST(test_failed_start_is_not_a_shutoff_fault);
  RUN_TEST(test_failed_off_after_forced_stop_starts_delay);
  RUN_TEST(test_failed_off_during_sensor_fault_starts_delay);
  RUN_TEST(test_forced_off_and_handover_start_delay);
  RUN_TEST(test_both_stuck_retried_without_a_command);
  RUN_TEST(test_both_outputs_on_inside_band_are_switched_off);
  RUN_TEST(test_setpoint_change_during_run);
  RUN_TEST(test_profile_target_moves_during_run);
  RUN_TEST(test_manual_to_thermostat_continues_to_setpoint);
  RUN_TEST(test_opposite_demand_hands_over);
  RUN_TEST(test_delay_counts_from_end_of_run);
  RUN_TEST(test_external_off_starts_delay);
  RUN_TEST(test_external_off_after_unknown_status_starts_delay);
  RUN_TEST(test_external_on_during_delay_restarts_delay);
  RUN_TEST(test_external_off_does_not_delay_opposite_output);
  return UNITY_END();
}
