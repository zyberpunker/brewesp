#include <unity.h>

#include "../src/probe_roles.h"
#include "../src/profile_runtime.h"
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

#include "../src/profile_runtime.cpp"
#include "../src/thermostat_controller.cpp"

// Fake NVS for the profile runtime. Simplified from config_store.cpp: it has the version check and adds running time
// on save with the same signed millis guard, but omits the size limit.
namespace {
struct FakeRuntimeStorage {
  bool present = false;
  bool fail_save = false;
  uint32_t config_version = 0;
  ProfileRuntimeState runtime;
};
FakeRuntimeStorage g_stored;
}  // namespace

bool ConfigStore::saveFermentationConfig(const FermentationConfig &) {
  return true;
}

bool ConfigStore::loadProfileRuntime(uint32_t expected_config_version, ProfileRuntimeState &runtime) {
  if (!g_stored.present || g_stored.config_version != expected_config_version) {
    return false;
  }
  runtime = g_stored.runtime;
  return runtime.active;
}

bool ConfigStore::saveProfileRuntime(uint32_t config_version, const ProfileRuntimeState &runtime, uint32_t now_ms) {
  if (g_stored.fail_save) {
    return false;
  }
  const bool timers_running = !runtime.paused && runtime.phase != "faulted" && runtime.phase != "completed";
  ProfileRuntimeState stored = runtime;
  if (timers_running && runtime.step_started_ms != 0 && static_cast<int32_t>(now_ms - runtime.step_started_ms) >= 0) {
    stored.step_base_elapsed_s += (now_ms - runtime.step_started_ms) / 1000UL;
  }
  if (timers_running && runtime.step_hold_started_ms != 0 &&
      static_cast<int32_t>(now_ms - runtime.step_hold_started_ms) >= 0) {
    stored.hold_base_elapsed_s += (now_ms - runtime.step_hold_started_ms) / 1000UL;
  }
  stored.step_started_ms = 0;
  stored.step_hold_started_ms = 0;
  g_stored.present = true;
  g_stored.config_version = config_version;
  g_stored.runtime = stored;
  return true;
}

bool ConfigStore::clearProfileRuntime() {
  g_stored.present = false;
  return true;
}

namespace {
// Uptimes stay far above any elapsed time so stepStartedAtSeconds() never clamps to 0.
constexpr uint32_t kStartMs = 10000000UL;
constexpr uint32_t kRebootMs = 20000000UL;

uint32_t after(uint32_t seconds) {
  return kStartMs + seconds * 1000UL;
}

uint32_t stepElapsed(const ProfileRuntimeManager &runtime, uint32_t now_ms) {
  return now_ms / 1000UL - runtime.stepStartedAtSeconds(now_ms);
}

uint32_t holdElapsed(const ProfileRuntimeManager &runtime, uint32_t now_ms) {
  return now_ms / 1000UL - runtime.stepHoldStartedAtSeconds(now_ms);
}

ProfileStepConfig profileStep(const char *id, float target_c, uint32_t hold_s, uint32_t ramp_s) {
  ProfileStepConfig step;
  step.id = id;
  step.label = id;
  step.target_c = target_c;
  step.hold_duration_s = hold_s;
  step.ramp_duration_s = ramp_s;
  return step;
}

FermentationConfig profileRunConfig() {
  FermentationConfig config = baseConfig();
  config.mode = "profile";
  config.version = 1;
  config.profile.id = "ale";
  config.profile.step_count = 3;
  config.profile.steps[0] = profileStep("step-1", 18.0f, 100, 0);
  config.profile.steps[1] = profileStep("step-2", 20.0f, 3600, 1000);
  config.profile.steps[2] = profileStep("step-3", 22.0f, 100, 0);
  return config;
}

// Starts a run and advances it to the beginning of step 2 (ramp) at 100 s.
void startStep2(ProfileRuntimeManager &runtime, ConfigStore &store, const FermentationConfig &config) {
  g_stored = FakeRuntimeStorage();
  runtime.syncToConfig(config, store, kStartMs);
  runtime.update(config, true, store, after(100));
  TEST_ASSERT_EQUAL_INT(1, runtime.state().active_step_index);
}

// Saves `config` with only the version bumped, then reboots, and expects the same position both times.
void assertPositionKept(ProfileRuntimeManager &runtime, ConfigStore &store, const FermentationConfig &config,
                        uint32_t save_ms, const char *phase, const char *phase_after_reboot) {
  TEST_ASSERT_EQUAL_STRING(phase, runtime.state().phase.c_str());
  const int step_index = runtime.state().active_step_index;
  const uint32_t step_s = stepElapsed(runtime, save_ms);
  const bool hold_started = runtime.hasStepHoldStarted();
  const uint32_t hold_s = hold_started ? holdElapsed(runtime, save_ms) : 0;
  const float target_c = runtime.effectiveTargetC(config);
  const bool paused = runtime.state().paused;
  const bool waiting = runtime.state().waiting_for_manual_release;

  FermentationConfig saved = config;
  saved.version = config.version + 1;
  runtime.syncToConfig(saved, store, save_ms, &config.profile);

  TEST_ASSERT_EQUAL_INT(step_index, runtime.state().active_step_index);
  TEST_ASSERT_EQUAL_STRING(phase, runtime.state().phase.c_str());
  TEST_ASSERT_EQUAL_UINT32(step_s, stepElapsed(runtime, save_ms));
  TEST_ASSERT_EQUAL_UINT32(hold_s, hold_started ? holdElapsed(runtime, save_ms) : 0);
  TEST_ASSERT_EQUAL_FLOAT(target_c, runtime.effectiveTargetC(saved));
  TEST_ASSERT_EQUAL(paused, runtime.state().paused);
  TEST_ASSERT_EQUAL(waiting, runtime.state().waiting_for_manual_release);
  TEST_ASSERT_EQUAL_UINT32(saved.version, g_stored.config_version);

  ProfileRuntimeManager rebooted;
  rebooted.syncToConfig(saved, store, kRebootMs);

  TEST_ASSERT_EQUAL_INT(step_index, rebooted.state().active_step_index);
  TEST_ASSERT_EQUAL_STRING(phase_after_reboot, rebooted.state().phase.c_str());
  TEST_ASSERT_EQUAL_UINT32(step_s, stepElapsed(rebooted, kRebootMs));
  TEST_ASSERT_EQUAL_UINT32(hold_s, rebooted.hasStepHoldStarted() ? holdElapsed(rebooted, kRebootMs) : 0);
  TEST_ASSERT_EQUAL_FLOAT(target_c, rebooted.effectiveTargetC(saved));
  TEST_ASSERT_EQUAL(paused, rebooted.state().paused);
}
}  // namespace

void test_local_save_keeps_holding_position() {
  ProfileRuntimeManager runtime;
  ConfigStore store;
  const FermentationConfig config = profileRunConfig();
  startStep2(runtime, store, config);
  runtime.update(config, true, store, after(1100));

  assertPositionKept(runtime, store, config, after(1600), "holding", "holding");
}

void test_local_save_keeps_ramp_position() {
  ProfileRuntimeManager runtime;
  ConfigStore store;
  const FermentationConfig config = profileRunConfig();
  startStep2(runtime, store, config);
  runtime.update(config, true, store, after(600));
  TEST_ASSERT_EQUAL_FLOAT(19.0f, runtime.effectiveTargetC(config));

  assertPositionKept(runtime, store, config, after(600), "ramping", "ramping");
}

void test_local_save_keeps_paused_position() {
  ProfileRuntimeManager runtime;
  ConfigStore store;
  FermentationConfig config = profileRunConfig();
  startStep2(runtime, store, config);
  runtime.update(config, true, store, after(1100));
  TEST_ASSERT_TRUE(runtime.handleCommand(config, "profile_pause", "", store, after(1600)));

  assertPositionKept(runtime, store, config, after(2000), "paused", "paused");
}

void test_local_save_keeps_faulted_position() {
  ProfileRuntimeManager runtime;
  ConfigStore store;
  const FermentationConfig config = profileRunConfig();
  startStep2(runtime, store, config);
  runtime.update(config, true, store, after(1100));
  runtime.update(config, false, store, after(1600));

  assertPositionKept(runtime, store, config, after(2000), "faulted", "holding");
}

void test_local_save_keeps_manual_release_position() {
  ProfileRuntimeManager runtime;
  ConfigStore store;
  FermentationConfig config = profileRunConfig();
  config.profile.steps[1].advance_policy = "manual_release";
  startStep2(runtime, store, config);
  runtime.update(config, true, store, after(1100));

  assertPositionKept(runtime, store, config, after(1600), "waiting_manual_release", "waiting_manual_release");
}

void test_local_save_keeps_completed_position() {
  ProfileRuntimeManager runtime;
  ConfigStore store;
  const FermentationConfig config = profileRunConfig();
  startStep2(runtime, store, config);
  runtime.update(config, true, store, after(1100));
  runtime.update(config, true, store, after(4700));
  runtime.update(config, true, store, after(4800));

  assertPositionKept(runtime, store, config, after(5000), "completed", "completed");
}

void test_label_only_edit_keeps_position() {
  ProfileRuntimeManager runtime;
  ConfigStore store;
  const FermentationConfig config = profileRunConfig();
  startStep2(runtime, store, config);
  FermentationConfig saved = config;
  saved.version = 2;
  saved.profile.steps[1].label = "Diacetyl rest";

  runtime.syncToConfig(saved, store, after(600), &config.profile);

  TEST_ASSERT_EQUAL_INT(1, runtime.state().active_step_index);
  TEST_ASSERT_EQUAL_UINT32(500, stepElapsed(runtime, after(600)));
}

void test_changed_profile_restarts() {
  void (*const edits[])(ProfileConfig &) = {
      [](ProfileConfig &profile) { profile.id = "lager"; },
      [](ProfileConfig &profile) { profile.step_count = 2; },
      [](ProfileConfig &profile) { profile.steps[2].id = "step-3b"; },
      [](ProfileConfig &profile) { profile.steps[1].target_c = 21.0f; },
      [](ProfileConfig &profile) { profile.steps[1].hold_duration_s = 7200; },
      [](ProfileConfig &profile) { profile.steps[1].ramp_duration_s = 2000; },
      [](ProfileConfig &profile) { profile.steps[1].advance_policy = "manual_release"; },
  };
  for (const auto edit : edits) {
    ProfileRuntimeManager runtime;
    ConfigStore store;
    const FermentationConfig config = profileRunConfig();
    startStep2(runtime, store, config);
    FermentationConfig saved = config;
    saved.version = 2;
    edit(saved.profile);

    runtime.syncToConfig(saved, store, after(600), &config.profile);

    TEST_ASSERT_EQUAL_INT(0, runtime.state().active_step_index);
    TEST_ASSERT_EQUAL_UINT32(0, stepElapsed(runtime, after(600)));
  }
}

// Covers both "Start profile" while running and a new MQTT config version.
void test_new_version_without_previous_profile_restarts() {
  ProfileRuntimeManager runtime;
  ConfigStore store;
  FermentationConfig config = profileRunConfig();
  startStep2(runtime, store, config);
  config.version = 2;

  runtime.syncToConfig(config, store, after(600));

  TEST_ASSERT_EQUAL_INT(0, runtime.state().active_step_index);
  TEST_ASSERT_EQUAL_UINT32(0, stepElapsed(runtime, after(600)));
}

// handleFermentationConfigMessage clears the runtime for this reason; main.cpp itself is not compiled here.
void test_cleared_runtime_is_not_adopted_by_same_version_config() {
  ProfileRuntimeManager runtime;
  ConfigStore store;
  FermentationConfig config = profileRunConfig();
  startStep2(runtime, store, config);
  TEST_ASSERT_TRUE(runtime.handleCommand(config, "profile_pause", "", store, after(600)));
  FermentationConfig changed = config;
  changed.profile.steps[0].target_c = 5.0f;
  changed.profile.steps[1].target_c = 5.0f;

  // Without the clear, the matching version and step id adopt the paused position.
  runtime.syncToConfig(changed, store, after(700));
  TEST_ASSERT_EQUAL_INT(1, runtime.state().active_step_index);
  TEST_ASSERT_TRUE(runtime.state().paused);

  store.clearProfileRuntime();
  runtime.syncToConfig(changed, store, after(800));

  TEST_ASSERT_EQUAL_INT(0, runtime.state().active_step_index);
  TEST_ASSERT_FALSE(runtime.state().paused);
  TEST_ASSERT_EQUAL_FLOAT(5.0f, runtime.effectiveTargetC(changed));
}

void test_leaving_profile_mode_clears_runtime() {
  ProfileRuntimeManager runtime;
  ConfigStore store;
  const FermentationConfig config = profileRunConfig();
  startStep2(runtime, store, config);
  FermentationConfig saved = config;
  saved.version = 2;
  saved.mode = "thermostat";

  runtime.syncToConfig(saved, store, after(600), &config.profile);

  TEST_ASSERT_FALSE(runtime.active());
  TEST_ASSERT_FALSE(g_stored.present);
}

void test_failed_runtime_persist_keeps_position_in_ram() {
  ProfileRuntimeManager runtime;
  ConfigStore store;
  const FermentationConfig config = profileRunConfig();
  startStep2(runtime, store, config);
  FermentationConfig saved = config;
  saved.version = 2;
  g_stored.fail_save = true;

  runtime.syncToConfig(saved, store, after(600), &config.profile);

  TEST_ASSERT_EQUAL_INT(1, runtime.state().active_step_index);
  TEST_ASSERT_EQUAL_UINT32(500, stepElapsed(runtime, after(600)));
}

namespace {
constexpr uint64_t kHourMs = 3600000ULL;
constexpr uint64_t kDayMs = 24 * kHourMs;
constexpr uint32_t kDayS = 86400;

// millis() is the low 32 bits of this clock. Ticks are an hour apart to keep the suite fast.
struct LongRun {
  ProfileRuntimeManager runtime;
  ConfigStore store;
  FermentationConfig config;
  uint64_t clock_ms;

  explicit LongRun(const FermentationConfig &run_config, uint64_t start_ms = kStartMs)
      : config(run_config), clock_ms(start_ms) {
    g_stored = FakeRuntimeStorage();
    runtime.syncToConfig(config, store, now());
  }
  uint32_t now() const {
    return static_cast<uint32_t>(clock_ms);
  }
  bool tick(uint64_t duration_ms, bool allow_progress = true) {
    clock_ms += duration_ms;
    return runtime.update(config, allow_progress, store, now());
  }
  void runFor(uint64_t duration_ms, bool allow_progress = true) {
    for (const uint64_t end_ms = clock_ms + duration_ms; clock_ms < end_ms;) {
      tick(end_ms - clock_ms < kHourMs ? end_ms - clock_ms : kHourMs, allow_progress);
    }
  }
  void command(const char *name, const char *step_id = "") {
    TEST_ASSERT_TRUE(runtime.handleCommand(config, name, step_id, store, now()));
  }
  void reboot() {
    runtime = ProfileRuntimeManager();
    clock_ms = kRebootMs;
    runtime.syncToConfig(config, store, now());
  }
};

// One step that waits for release, so its timers run without limit.
FermentationConfig manualHoldConfig() {
  FermentationConfig config = profileRunConfig();
  config.profile.step_count = 1;
  config.profile.steps[0].advance_policy = "manual_release";
  return config;
}

// 18 C, then a 24 h ramp to 2 C that waits for release.
FermentationConfig coldCrashConfig() {
  FermentationConfig config = profileRunConfig();
  config.profile.step_count = 2;
  config.profile.steps[1] = profileStep("step-2", 2.0f, 0, kDayS);
  config.profile.steps[1].advance_policy = "manual_release";
  return config;
}

// Saved elapsed seconds of the step and the hold.
void assertSaved(uint32_t step_s, uint32_t hold_s) {
  TEST_ASSERT_EQUAL_UINT32(step_s, g_stored.runtime.step_base_elapsed_s);
  TEST_ASSERT_EQUAL_UINT32(hold_s, g_stored.runtime.hold_base_elapsed_s);
}

void assertPosition(const LongRun &run, int step_index, const char *phase, float target_c) {
  TEST_ASSERT_EQUAL_INT(step_index, run.runtime.state().active_step_index);
  TEST_ASSERT_EQUAL_STRING(phase, run.runtime.state().phase.c_str());
  TEST_ASSERT_EQUAL_FLOAT(target_c, run.runtime.effectiveTargetC(run.config));
}
}  // namespace

void test_long_manual_hold_after_ramp_keeps_target() {
  LongRun run(coldCrashConfig());
  run.command("profile_jump_to_step", "step-2");
  run.runFor(kDayMs);
  for (uint32_t hours = 25; hours <= 51 * 24; ++hours) {
    run.tick(kHourMs);
    assertPosition(run, 1, "waiting_manual_release", 2.0f);
    assertSaved(hours * 3600, (hours - 24) * 3600);
  }
}

void test_long_auto_holds_advance_and_complete_on_time() {
  FermentationConfig config = profileRunConfig();
  config.profile.steps[1] = profileStep("step-2", 2.0f, 30 * kDayS, kDayS);
  config.profile.steps[2] = profileStep("step-3", 4.0f, 30 * kDayS, 0);
  LongRun run(config);
  run.command("profile_jump_to_step", "step-2");

  run.runFor(kDayMs);
  run.runFor(30 * kDayMs - 1000);
  assertPosition(run, 1, "holding", 2.0f);
  assertSaved(31 * kDayS - 1, 30 * kDayS - 1);
  run.runFor(1000);
  assertPosition(run, 2, "holding", 4.0f);

  run.runFor(30 * kDayMs);
  assertPosition(run, 2, "completed", 4.0f);
  assertSaved(30 * kDayS, 30 * kDayS);
  run.runFor(kDayMs);
  assertSaved(30 * kDayS, 30 * kDayS);
}

void test_long_run_keeps_sub_second_remainder() {
  LongRun run(manualHoldConfig());
  while (run.clock_ms < kStartMs + 26 * kDayMs) {
    run.tick(kHourMs + 999);
    const uint32_t elapsed_s = static_cast<uint32_t>((run.clock_ms - kStartMs) / 1000);
    assertSaved(elapsed_s, elapsed_s);
  }
}

// Both timers start one hour before millis() wraps, so moving them forward at the wrap would give exactly 0.
void test_long_run_survives_start_landing_on_zero() {
  LongRun run(manualHoldConfig(), 0x100000000ULL - kHourMs);
  for (uint32_t hours = 1; hours <= 26 * 24; ++hours) {
    run.tick(kHourMs);
    assertSaved(hours * 3600, hours * 3600);
  }
}

void test_long_run_survives_reboot() {
  LongRun run(coldCrashConfig());
  run.command("profile_jump_to_step", "step-2");
  run.runFor(30 * kDayMs);

  run.reboot();

  assertPosition(run, 1, "waiting_manual_release", 2.0f);
  run.runFor(kDayMs);
  assertPosition(run, 1, "waiting_manual_release", 2.0f);
  assertSaved(31 * kDayS, 30 * kDayS);
}

void test_long_run_timers_stand_still_while_paused_or_faulted() {
  LongRun run(manualHoldConfig());
  run.runFor(26 * kDayMs);
  assertSaved(26 * kDayS, 26 * kDayS);

  run.command("profile_pause");
  run.runFor(30 * kDayMs);
  assertSaved(26 * kDayS, 26 * kDayS);
  run.command("profile_resume");
  run.runFor(kDayMs);
  assertSaved(27 * kDayS, 27 * kDayS);

  // The first faulted tick still counts the hour before it; the recovery tick counts nothing.
  run.runFor(30 * kDayMs, false);
  assertSaved(27 * kDayS + 3600, 27 * kDayS + 3600);
  run.runFor(kDayMs);
  assertSaved(28 * kDayS, 28 * kDayS);

  run.command("profile_pause");
  run.runFor(30 * kDayMs, false);
  run.runFor(kDayMs);
  assertPosition(run, 0, "paused", 18.0f);
  assertSaved(28 * kDayS, 28 * kDayS);
  run.command("profile_resume");
  run.runFor(kDayMs);
  assertSaved(29 * kDayS, 29 * kDayS);
}

// Older firmware saved only the elapsed seconds; the start fields are never stored.
void test_long_run_restores_runtime_saved_by_older_firmware() {
  LongRun run(manualHoldConfig());
  g_stored.runtime.step_base_elapsed_s = 20 * kDayS;
  g_stored.runtime.hold_base_elapsed_s = 20 * kDayS;

  run.reboot();
  run.runFor(26 * kDayMs);

  assertPosition(run, 0, "waiting_manual_release", 18.0f);
  assertSaved(46 * kDayS, 46 * kDayS);
}

void test_folding_elapsed_time_is_not_a_change() {
  LongRun run(manualHoldConfig());
  run.runFor(kDayMs);
  g_stored.present = false;

  TEST_ASSERT_FALSE(run.tick(1000));
  TEST_ASSERT_EQUAL_UINT32(kDayS + 1, run.runtime.state().hold_base_elapsed_s);
  TEST_ASSERT_FALSE(run.tick(298000));
  TEST_ASSERT_FALSE(g_stored.present);
  TEST_ASSERT_FALSE(run.tick(1000));
  TEST_ASSERT_TRUE(g_stored.present);
}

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

void test_sensor_stale_limit_is_clamped_to_supported_range() {
  TEST_ASSERT_EQUAL_UINT32(5U, clampSensorStaleS(0U));
  TEST_ASSERT_EQUAL_UINT32(5U, clampSensorStaleS(4U));
  TEST_ASSERT_EQUAL_UINT32(5U, clampSensorStaleS(5U));
  TEST_ASSERT_EQUAL_UINT32(300U, clampSensorStaleS(300U));
  TEST_ASSERT_EQUAL_UINT32(300U, clampSensorStaleS(301U));
  TEST_ASSERT_EQUAL_UINT32(300U, clampSensorStaleS(4294968U));
  TEST_ASSERT_EQUAL_UINT32(300U, clampSensorStaleS(4294967295U));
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

namespace {
struct ChamberLoss {
  void (*lose)(ProbeReading &);
  const char *suffix;
};

const ChamberLoss kChamberLosses[] = {
    {[](ProbeReading &probe) {
       probe.present = false;
       probe.valid = false;
       probe.adjusted_c = NAN;
     },
     " (chamber sensor missing, limit not applied)"},
    {[](ProbeReading &probe) {
       probe.valid = false;
       probe.stale = true;
       probe.adjusted_c = NAN;
     },
     " (chamber sensor invalid, limit not applied)"},
    {[](ProbeReading &probe) {
       probe.stale = true;
       probe.adjusted_c = NAN;
     },
     " (chamber sensor stale, limit not applied)"},
};

FermentationConfig chamberLimitConfig() {
  FermentationConfig config = baseConfig();
  config.sensors.secondary_enabled = true;
  config.sensors.secondary_limit_hysteresis_c = 5.0f;
  config.alarms.sensor_stale_s = 60;
  return config;
}

// chamber_offset_c is how far the chamber is past the setpoint on the side that blocks the rig's output.
SensorSnapshot chamberSensors(const Rig &rig, float beer_offset_c, float chamber_offset_c) {
  SensorSnapshot snapshot = rig.sensors(beer_offset_c);
  snapshot.chamber.adjusted_c = rig.heating_run ? 20.0f + chamber_offset_c : 20.0f - chamber_offset_c;
  return snapshot;
}

SensorSnapshot lost(const Rig &rig, float beer_offset_c, const ChamberLoss &loss = kChamberLosses[0]) {
  SensorSnapshot snapshot = rig.sensors(beer_offset_c);
  loss.lose(snapshot.chamber);
  return snapshot;
}

const ControllerState &step(Rig &rig, const FermentationConfig &config, const SensorSnapshot &sensors, uint32_t now_ms,
                            const ProfileRuntimeState &profile = ProfileRuntimeState()) {
  return runCycle(rig.controller, config, sensors, rig.heating, rig.cooling, now_ms, profile);
}

void assertReason(const ControllerState &state, const char *reason, const char *suffix = "") {
  TEST_ASSERT_EQUAL_STRING((String(reason) + suffix).c_str(), state.controller_reason.c_str());
}

const char *runReason(const Rig &rig) {
  return rig.heating_run ? "heating to setpoint" : "cooling to setpoint";
}

const char *limitReason(const Rig &rig) {
  return rig.heating_run ? "chamber high limit active" : "chamber low limit active";
}
}  // namespace

void test_lost_chamber_probe_releases_block_after_stale_time() {
  for (const bool profile_mode : {false, true}) {
    FermentationConfig config = chamberLimitConfig();
    ProfileRuntimeState profile;
    if (profile_mode) {
      config.mode = "profile";
      config.thermostat.setpoint_c = 30.0f;
      profile.active = true;
      profile.effective_target_c = 20.0f;
    }
    for (const bool heating_run : {true, false}) {
      for (const ChamberLoss &loss : kChamberLosses) {
        Rig rig(heating_run);
        assertReason(step(rig, config, chamberSensors(rig, 2.0f, 6.0f), 1000, profile), limitReason(rig));

        assertReason(step(rig, config, lost(rig, 2.0f, loss), 61000, profile), limitReason(rig));
        TEST_ASSERT_EQUAL(0, rig.running().setStateCalls());

        const ControllerState &state = step(rig, config, lost(rig, 2.0f, loss), 61001, profile);
        TEST_ASSERT_TRUE(rig.running().status().on);
        TEST_ASSERT_FALSE(rig.opposite().status().on);
        TEST_ASSERT_EQUAL_STRING(heating_run ? "heating" : "cooling", state.controller_state.c_str());
        TEST_ASSERT_TRUE(state.fault.isEmpty());
        assertReason(state, runReason(rig), loss.suffix);
      }
    }
  }
}

void test_running_output_without_chamber_probe_stops_at_setpoint() {
  const FermentationConfig config = chamberLimitConfig();
  for (const bool heating_run : {true, false}) {
    for (const ChamberLoss &loss : kChamberLosses) {
      Rig rig(heating_run);
      step(rig, config, chamberSensors(rig, 2.0f, 0.0f), 1000);

      assertReason(step(rig, config, lost(rig, 2.0f, loss), 2000), runReason(rig));
      assertReason(step(rig, config, lost(rig, 0.2f, loss), 61001), runReason(rig), loss.suffix);
      TEST_ASSERT_TRUE(rig.running().status().on);

      const ControllerState &state = step(rig, config, lost(rig, 0.0f, loss), 62000);
      TEST_ASSERT_FALSE(rig.running().status().on);
      TEST_ASSERT_EQUAL_STRING("idle", state.controller_state.c_str());
      TEST_ASSERT_TRUE(state.fault.isEmpty());
      assertReason(state, "within hysteresis", loss.suffix);
    }
  }
}

void test_held_chamber_value_still_limits_a_running_output() {
  for (const bool heating_run : {true, false}) {
    FermentationConfig config = chamberLimitConfig();
    Rig rig(heating_run);
    step(rig, config, chamberSensors(rig, 2.0f, 4.0f), 1000);
    TEST_ASSERT_TRUE(rig.running().status().on);
    // Moves the limit past the held chamber value.
    config.thermostat.setpoint_c = heating_run ? 19.0f : 21.0f;

    assertReason(step(rig, config, lost(rig, 2.0f), 2000), limitReason(rig));
    TEST_ASSERT_FALSE(rig.running().status().on);
  }
}

void test_idle_controller_reports_lost_chamber_probe_without_switching() {
  const FermentationConfig config = chamberLimitConfig();
  for (const bool heating_run : {true, false}) {
    Rig rig(heating_run);
    step(rig, config, chamberSensors(rig, 0.0f, 0.0f), 1000);

    const ControllerState &state = step(rig, config, lost(rig, 0.0f), 61001);

    TEST_ASSERT_EQUAL_STRING("idle", state.controller_state.c_str());
    assertReason(state, "within hysteresis", kChamberLosses[0].suffix);
    TEST_ASSERT_EQUAL(0, rig.heating.setStateCalls());
    TEST_ASSERT_EQUAL(0, rig.cooling.setStateCalls());
  }
}

void test_released_chamber_block_still_waits_for_output_delay() {
  FermentationConfig config = chamberLimitConfig();
  config.thermostat.heating_delay_s = 300;
  config.thermostat.cooling_delay_s = 300;
  for (const bool heating_run : {true, false}) {
    Rig rig(heating_run);
    step(rig, config, chamberSensors(rig, 2.0f, 0.0f), 300000);
    step(rig, config, chamberSensors(rig, 2.0f, 6.0f), 400000);
    TEST_ASSERT_FALSE(rig.running().status().on);

    assertReason(step(rig, config, lost(rig, 2.0f), 500000),
                 heating_run ? "heating delay active" : "cooling delay active", kChamberLosses[0].suffix);
    step(rig, config, lost(rig, 2.0f), 699999);
    TEST_ASSERT_FALSE(rig.running().status().on);
    step(rig, config, lost(rig, 2.0f), 700000);
    TEST_ASSERT_TRUE(rig.running().status().on);
  }
}

void test_returning_chamber_probe_applies_limit_again() {
  const FermentationConfig config = chamberLimitConfig();
  for (const bool heating_run : {true, false}) {
    Rig rig(heating_run);
    assertReason(step(rig, config, lost(rig, 2.0f), 1000), runReason(rig), kChamberLosses[0].suffix);
    const int calls = rig.running().setStateCalls();

    assertReason(step(rig, config, chamberSensors(rig, 2.0f, 0.0f), 2000), runReason(rig));
    TEST_ASSERT_TRUE(rig.running().status().on);
    TEST_ASSERT_EQUAL(calls, rig.running().setStateCalls());

    step(rig, config, lost(rig, 2.0f), 100000);
    assertReason(step(rig, config, chamberSensors(rig, 2.0f, 6.0f), 101000), limitReason(rig));
    TEST_ASSERT_FALSE(rig.running().status().on);
  }
}

void test_short_chamber_read_failure_does_not_start_blocked_output() {
  const FermentationConfig config = chamberLimitConfig();
  for (const bool heating_run : {true, false}) {
    for (const ChamberLoss &loss : kChamberLosses) {
      Rig rig(heating_run);
      step(rig, config, chamberSensors(rig, 2.0f, 6.0f), 1000);
      assertReason(step(rig, config, lost(rig, 2.0f, loss), 6000), limitReason(rig));
      step(rig, config, chamberSensors(rig, 2.0f, 6.0f), 50000);
      // The time counts from the latest good reading.
      assertReason(step(rig, config, lost(rig, 2.0f, loss), 110000), limitReason(rig));

      TEST_ASSERT_EQUAL(0, rig.heating.setStateCalls());
      TEST_ASSERT_EQUAL(0, rig.cooling.setStateCalls());
    }
  }
}

void test_chamber_probe_never_read_is_reported_from_first_cycle() {
  const FermentationConfig config = chamberLimitConfig();
  for (const bool heating_run : {true, false}) {
    for (const ChamberLoss &loss : kChamberLosses) {
      Rig rig(heating_run);

      const ControllerState &state = step(rig, config, lost(rig, 2.0f, loss), 0);

      TEST_ASSERT_TRUE(rig.running().status().on);
      TEST_ASSERT_TRUE(state.fault.isEmpty());
      assertReason(state, runReason(rig), loss.suffix);
    }
  }
}

void test_chamber_hold_time_survives_millis_wrap() {
  const FermentationConfig config = chamberLimitConfig();
  const uint32_t last_good_ms = UINT32_MAX - 10000u;
  for (const bool heating_run : {true, false}) {
    Rig rig(heating_run);
    step(rig, config, chamberSensors(rig, 2.0f, 6.0f), last_good_ms);

    step(rig, config, lost(rig, 2.0f), last_good_ms + 60000u);
    TEST_ASSERT_FALSE(rig.running().status().on);
    step(rig, config, lost(rig, 2.0f), last_good_ms + 60001u);
    TEST_ASSERT_TRUE(rig.running().status().on);
  }
}

void test_probe_hold_is_tracked_during_manual_mode() {
  const FermentationConfig config = chamberLimitConfig();
  FermentationConfig manual = config;
  manual.mode = "manual";
  manual.manual.output = "off";
  for (const bool heating_run : {true, false}) {
    Rig rig(heating_run);
    step(rig, manual, chamberSensors(rig, 2.0f, 6.0f), 100000);

    assertReason(step(rig, config, lost(rig, 2.0f), 101000), limitReason(rig));
    TEST_ASSERT_FALSE(rig.running().status().on);
  }
}

void test_unused_chamber_limit_is_not_reported_as_lost() {
  for (const bool heating_run : {true, false}) {
    FermentationConfig disabled = chamberLimitConfig();
    disabled.sensors.secondary_enabled = false;
    Rig without_chamber(heating_run);
    assertReason(step(without_chamber, disabled, lost(without_chamber, 2.0f), 100000), runReason(without_chamber));
    TEST_ASSERT_TRUE(without_chamber.running().status().on);

    FermentationConfig manual = chamberLimitConfig();
    manual.mode = "manual";
    manual.manual.output = heating_run ? "heating" : "cooling";
    Rig manual_rig(heating_run);
    assertReason(step(manual_rig, manual, lost(manual_rig, 2.0f), 100000),
                 heating_run ? "manual heating selected" : "manual cooling selected");
    TEST_ASSERT_TRUE(manual_rig.running().status().on);
  }
}

void test_lost_control_probe_still_faults_with_outputs_off() {
  const char *const faults[] = {"chamber sensor missing", "chamber sensor invalid", "chamber sensor stale"};
  const char *const reasons[] = {"control sensor missing", "control sensor invalid", "control sensor stale"};
  for (const bool heating_run : {true, false}) {
    for (int i = 0; i < 3; ++i) {
      FermentationConfig config = chamberLimitConfig();
      config.sensors.control_sensor = "secondary";
      Rig rig(heating_run);
      SensorSnapshot good = rig.sensors(2.0f);
      good.chamber.adjusted_c = good.beer.adjusted_c;
      step(rig, config, good, 1000);
      TEST_ASSERT_TRUE(rig.running().status().on);

      const ControllerState &state = step(rig, config, lost(rig, 2.0f, kChamberLosses[i]), 2000);

      TEST_ASSERT_EQUAL_STRING(faults[i], state.fault.c_str());
      assertReason(state, reasons[i]);
      TEST_ASSERT_FALSE(rig.heating.status().on);
      TEST_ASSERT_FALSE(rig.cooling.status().on);
    }

    const FermentationConfig config = chamberLimitConfig();
    Rig rig(heating_run);
    step(rig, config, chamberSensors(rig, 2.0f, 0.0f), 1000);
    SensorSnapshot both = lost(rig, 2.0f);
    kChamberLosses[0].lose(both.beer);

    const ControllerState &state = step(rig, config, both, 100000);

    TEST_ASSERT_EQUAL_STRING("beer sensor missing", state.fault.c_str());
    assertReason(state, "control sensor missing");
    TEST_ASSERT_FALSE(rig.heating.status().on);
    TEST_ASSERT_FALSE(rig.cooling.status().on);
  }
}

void test_failed_shutoff_wins_over_lost_chamber_probe() {
  const FermentationConfig config = chamberLimitConfig();
  for (const bool heating_run : {true, false}) {
    Rig rig(heating_run);
    step(rig, config, lost(rig, 2.0f), 100000);
    rig.running().setFailOnFalse(true);

    const ControllerState &state = step(rig, config, lost(rig, 0.0f), 101000);

    TEST_ASSERT_EQUAL_STRING(rig.runningFailure(), state.fault.c_str());
    assertReason(state, rig.runningFailure());
  }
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

void test_control_sensor_switch_stops_run_without_demand() {
  ThermostatController controller;
  FermentationConfig config = baseConfig();
  config.sensors.secondary_enabled = true;
  FakeOutputDriver heating;
  FakeOutputDriver cooling;

  runCycle(controller, config, nominalSensors(19.4f, 20.2f), heating, cooling);
  TEST_ASSERT_TRUE(heating.status().on);
  config.sensors.control_sensor = "secondary";
  runCycle(controller, config, nominalSensors(19.4f, 20.2f), heating, cooling);

  TEST_ASSERT_FALSE(heating.status().on);
  TEST_ASSERT_FALSE(cooling.status().on);
}

void test_control_sensor_switch_hands_over_with_delay() {
  ThermostatController controller;
  FermentationConfig config = baseConfig();
  config.sensors.secondary_enabled = true;
  config.thermostat.cooling_delay_s = 300;
  const SensorSnapshot sensors = nominalSensors(19.4f, 21.0f);
  FakeOutputDriver heating;
  FakeOutputDriver cooling;

  runCycle(controller, config, sensors, heating, cooling, 1000);
  TEST_ASSERT_TRUE(heating.status().on);
  config.sensors.control_sensor = "secondary";
  runCycle(controller, config, sensors, heating, cooling, 2000);
  TEST_ASSERT_FALSE(heating.status().on);
  TEST_ASSERT_FALSE(cooling.status().on);
  runCycle(controller, config, sensors, heating, cooling, 299999);
  TEST_ASSERT_FALSE(cooling.status().on);
  runCycle(controller, config, sensors, heating, cooling, 300000);
  TEST_ASSERT_TRUE(cooling.status().on);
  TEST_ASSERT_FALSE(heating.status().on);

  // Without a delay the handover is one cycle, and cooling must wait for heating to confirm off.
  ThermostatController stuck_controller;
  config.sensors.control_sensor = "primary";
  config.thermostat.cooling_delay_s = 0;
  FakeOutputDriver stuck_heating;
  FakeOutputDriver idle_cooling;

  runCycle(stuck_controller, config, sensors, stuck_heating, idle_cooling);
  stuck_heating.setFailOnFalse(true);
  config.sensors.control_sensor = "secondary";
  runCycle(stuck_controller, config, sensors, stuck_heating, idle_cooling);

  TEST_ASSERT_EQUAL(0, idle_cooling.setStateCalls());
  TEST_ASSERT_EQUAL_STRING("heating output shutoff failed", stuck_controller.state().fault.c_str());
}

void test_control_sensor_switch_to_missing_chamber_probe_faults() {
  ThermostatController controller;
  FermentationConfig config = baseConfig();
  config.sensors.secondary_enabled = true;
  SensorSnapshot sensors = nominalSensors(19.4f);
  sensors.chamber.present = false;
  sensors.chamber.valid = false;
  FakeOutputDriver heating;
  FakeOutputDriver cooling;

  runCycle(controller, config, sensors, heating, cooling);
  TEST_ASSERT_TRUE(heating.status().on);
  config.sensors.control_sensor = "secondary";
  runCycle(controller, config, sensors, heating, cooling);

  TEST_ASSERT_EQUAL_STRING("chamber sensor missing", controller.state().fault.c_str());
  TEST_ASSERT_FALSE(heating.status().on);
  TEST_ASSERT_FALSE(cooling.status().on);
}

void test_manual_off_commands_nothing_far_from_setpoint() {
  ThermostatController controller;
  FermentationConfig config = baseConfig();
  config.mode = "manual";
  config.manual.output = "off";
  FakeOutputDriver heating;
  FakeOutputDriver cooling;

  for (const float beer_c : {5.0f, 35.0f}) {
    const ControllerState &state = runCycle(controller, config, nominalSensors(beer_c), heating, cooling);
    TEST_ASSERT_FALSE(state.heating_command);
    TEST_ASSERT_FALSE(state.cooling_command);
  }
  TEST_ASSERT_EQUAL(0, heating.setStateCalls());
  TEST_ASSERT_EQUAL(0, cooling.setStateCalls());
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

namespace {
const char *const kBeerRom = "28aa000000000001";
const char *const kChamberRom = "28bb000000000002";

FoundProbe foundProbe(const char *rom, float raw_c = 20.0f) {
  FoundProbe probe;
  probe.rom = rom;
  probe.raw_c = raw_c;
  return probe;
}

void assertRoles(const FoundProbe *found, size_t count, const char *beer_rom, const char *chamber_rom, int beer,
                 int chamber) {
  const ProbeRoleSelection roles = selectProbeRoles(found, count, beer_rom, chamber_rom);
  TEST_ASSERT_EQUAL(beer, roles.beer);
  TEST_ASSERT_EQUAL(chamber, roles.chamber);
}
}  // namespace

void test_probe_roles_without_roms_follow_bus_order() {
  const FoundProbe found[] = {foundProbe(kBeerRom), foundProbe(kChamberRom)};
  assertRoles(found, 2, "", "", 0, 1);
}

void test_probe_roles_pinned_ignore_bus_order_and_case() {
  const FoundProbe found[] = {foundProbe(kChamberRom), foundProbe(kBeerRom)};
  assertRoles(found, 2, "28AA000000000001", "28BB000000000002", 1, 0);
}

void test_probe_roles_pinned_beer_absent() {
  const FoundProbe found[] = {foundProbe(kChamberRom)};
  assertRoles(found, 1, kBeerRom, kChamberRom, -1, 0);
}

void test_probe_roles_only_chamber_pinned_beer_absent() {
  const FoundProbe found[] = {foundProbe(kChamberRom)};
  assertRoles(found, 1, "", kChamberRom, -1, 0);
}

void test_probe_roles_only_chamber_pinned_first_on_bus() {
  const FoundProbe found[] = {foundProbe(kChamberRom), foundProbe(kBeerRom)};
  assertRoles(found, 2, "", kChamberRom, 1, 0);
}

void test_probe_roles_only_beer_pinned_beer_absent() {
  const FoundProbe found[] = {foundProbe(kChamberRom)};
  assertRoles(found, 1, kBeerRom, "", -1, 0);
}

void test_probe_roles_duplicate_roms_give_beer_only() {
  const FoundProbe found[] = {foundProbe(kBeerRom), foundProbe(kChamberRom)};
  assertRoles(found, 2, kBeerRom, kBeerRom, 0, -1);
}

void test_probe_roles_failed_address_keeps_its_place() {
  const FoundProbe found[] = {foundProbe("", NAN), foundProbe(kChamberRom)};
  assertRoles(found, 2, "", "", 0, 1);
}

// OneWire::search can report one device twice in a pass.
void test_probe_roles_doubled_chamber_never_fills_beer() {
  const FoundProbe found[] = {foundProbe(kChamberRom), foundProbe(kChamberRom), foundProbe(kBeerRom)};
  assertRoles(found, 2, "", kChamberRom, -1, 0);
  assertRoles(found, 3, "", kChamberRom, 2, 0);
}

void test_probe_roles_doubled_probe_fills_one_role() {
  const FoundProbe found[] = {foundProbe(kBeerRom), foundProbe(kBeerRom), foundProbe(kChamberRom)};
  assertRoles(found, 3, kBeerRom, "", 0, 2);
  assertRoles(found, 3, "", "", 0, 2);
  assertRoles(found, 2, kBeerRom, kBeerRom, 0, -1);
  const FoundProbe failed[] = {foundProbe("", NAN), foundProbe("", NAN), foundProbe(kChamberRom)};
  assertRoles(failed, 3, "", "", 0, 1);
}

void test_probe_roles_only_beer_pinned_leaves_its_probe() {
  const FoundProbe found[] = {foundProbe(kBeerRom), foundProbe(kChamberRom)};
  assertRoles(found, 2, kBeerRom, "", 0, 1);
}

void test_probe_roles_failed_second_slot_is_chamber() {
  const FoundProbe found[] = {foundProbe(kBeerRom), foundProbe("", NAN)};
  assertRoles(found, 2, "", "", 0, 1);
}

void test_probe_roles_empty_bus() {
  assertRoles(nullptr, 0, "", "", -1, -1);
  assertRoles(nullptr, 0, kBeerRom, kChamberRom, -1, -1);
}

void test_lost_pinned_beer_probe_stops_heating() {
  const FermentationConfig config = baseConfig();
  ThermostatController controller;
  FakeOutputDriver heating;
  FakeOutputDriver cooling;
  const auto sensors = [](const FoundProbe *found, size_t count) {
    const ProbeRoleSelection roles = selectProbeRoles(found, count, kBeerRom, kChamberRom);
    SensorSnapshot snapshot;
    const auto fill = [found](ProbeReading &probe, int index) {
      probe.present = probe.valid = index >= 0;
      probe.stale = index < 0;
      probe.adjusted_c = index >= 0 ? found[index].raw_c : NAN;
    };
    fill(snapshot.beer, roles.beer);
    fill(snapshot.chamber, roles.chamber);
    return snapshot;
  };
  const FoundProbe both[] = {foundProbe(kBeerRom, 18.0f), foundProbe(kChamberRom, 5.0f)};
  runCycle(controller, config, sensors(both, 2), heating, cooling, 1000);
  TEST_ASSERT_TRUE(heating.status().on);

  const ControllerState &state = runCycle(controller, config, sensors(both + 1, 1), heating, cooling, 2000);

  TEST_ASSERT_EQUAL_STRING("beer sensor missing", state.fault.c_str());
  TEST_ASSERT_FALSE(heating.status().on);
  TEST_ASSERT_FALSE(cooling.status().on);
}

namespace {
const char *const kBeerRomUpper = "28AA000000000001";
const char *const kOtherRom = "28cc000000000003";

bool rolesAccepted(const char *beer, const char *chamber, const FoundProbe *found, size_t count,
                   const char *saved_beer = "", const char *saved_chamber = "") {
  String error;
  const bool ok = validateProbeRoles(beer, chamber, found, count, saved_beer, saved_chamber, error);
  TEST_ASSERT_EQUAL(ok, error.isEmpty());
  return ok;
}
}  // namespace

void test_probe_rom_list_has_each_rom_once() {
  String roms[4];
  size_t count = 0;
  TEST_ASSERT_TRUE(addProbeRom(roms, count, kBeerRom));
  TEST_ASSERT_FALSE(addProbeRom(roms, count, kBeerRomUpper));
  TEST_ASSERT_FALSE(addProbeRom(roms, count, ""));
  TEST_ASSERT_TRUE(addProbeRom(roms, count, kChamberRom));
  TEST_ASSERT_EQUAL(2, count);
  TEST_ASSERT_EQUAL_STRING(kBeerRom, roms[0].c_str());
  TEST_ASSERT_EQUAL_STRING(kChamberRom, roms[1].c_str());
}

void test_probe_roles_save_accepts_empty_found_and_saved() {
  const FoundProbe found[] = {foundProbe("", NAN), foundProbe(kChamberRom), foundProbe(kBeerRom)};
  TEST_ASSERT_TRUE(rolesAccepted("", "", found, 3));
  TEST_ASSERT_TRUE(rolesAccepted("", "", nullptr, 0, kBeerRom, kChamberRom));
  TEST_ASSERT_TRUE(rolesAccepted(kBeerRom, kChamberRom, found, 3));
  TEST_ASSERT_TRUE(rolesAccepted(kBeerRomUpper, "", found, 3));
  // Saved but absent, also when the roles are swapped with one probe gone.
  TEST_ASSERT_TRUE(rolesAccepted(kBeerRom, kChamberRom, found, 2, kBeerRom, kChamberRom));
  TEST_ASSERT_TRUE(rolesAccepted(kBeerRom, kChamberRom, nullptr, 0, kBeerRom, kChamberRom));
  TEST_ASSERT_TRUE(rolesAccepted(kChamberRom, kBeerRom, found, 2, kBeerRom, kChamberRom));
}

void test_probe_roles_save_rejects_same_probe_twice() {
  const FoundProbe found[] = {foundProbe(kBeerRom)};
  TEST_ASSERT_FALSE(rolesAccepted(kBeerRom, kBeerRom, found, 1));
  TEST_ASSERT_FALSE(rolesAccepted(kBeerRom, kBeerRomUpper, found, 1));
}

void test_probe_roles_save_rejects_unknown_rom() {
  const FoundProbe found[] = {foundProbe("", NAN), foundProbe(kBeerRom)};
  TEST_ASSERT_FALSE(rolesAccepted(kOtherRom, "", found, 2, kBeerRom, ""));
  TEST_ASSERT_FALSE(rolesAccepted("", kOtherRom, found, 2));
}

int main(int argc, char **argv) {
  UNITY_BEGIN();
  RUN_TEST(test_primary_invalid_sensor_faults_controller);
  RUN_TEST(test_stale_primary_sensor_faults_controller);
  RUN_TEST(test_sensor_stale_limit_is_clamped_to_supported_range);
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
  RUN_TEST(test_lost_chamber_probe_releases_block_after_stale_time);
  RUN_TEST(test_running_output_without_chamber_probe_stops_at_setpoint);
  RUN_TEST(test_held_chamber_value_still_limits_a_running_output);
  RUN_TEST(test_idle_controller_reports_lost_chamber_probe_without_switching);
  RUN_TEST(test_released_chamber_block_still_waits_for_output_delay);
  RUN_TEST(test_returning_chamber_probe_applies_limit_again);
  RUN_TEST(test_short_chamber_read_failure_does_not_start_blocked_output);
  RUN_TEST(test_chamber_probe_never_read_is_reported_from_first_cycle);
  RUN_TEST(test_chamber_hold_time_survives_millis_wrap);
  RUN_TEST(test_probe_hold_is_tracked_during_manual_mode);
  RUN_TEST(test_unused_chamber_limit_is_not_reported_as_lost);
  RUN_TEST(test_lost_control_probe_still_faults_with_outputs_off);
  RUN_TEST(test_failed_shutoff_wins_over_lost_chamber_probe);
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
  RUN_TEST(test_local_save_keeps_holding_position);
  RUN_TEST(test_local_save_keeps_ramp_position);
  RUN_TEST(test_local_save_keeps_paused_position);
  RUN_TEST(test_local_save_keeps_faulted_position);
  RUN_TEST(test_local_save_keeps_manual_release_position);
  RUN_TEST(test_local_save_keeps_completed_position);
  RUN_TEST(test_label_only_edit_keeps_position);
  RUN_TEST(test_changed_profile_restarts);
  RUN_TEST(test_new_version_without_previous_profile_restarts);
  RUN_TEST(test_cleared_runtime_is_not_adopted_by_same_version_config);
  RUN_TEST(test_leaving_profile_mode_clears_runtime);
  RUN_TEST(test_failed_runtime_persist_keeps_position_in_ram);
  RUN_TEST(test_long_manual_hold_after_ramp_keeps_target);
  RUN_TEST(test_long_auto_holds_advance_and_complete_on_time);
  RUN_TEST(test_long_run_keeps_sub_second_remainder);
  RUN_TEST(test_long_run_survives_start_landing_on_zero);
  RUN_TEST(test_long_run_survives_reboot);
  RUN_TEST(test_long_run_timers_stand_still_while_paused_or_faulted);
  RUN_TEST(test_long_run_restores_runtime_saved_by_older_firmware);
  RUN_TEST(test_folding_elapsed_time_is_not_a_change);
  RUN_TEST(test_control_sensor_switch_stops_run_without_demand);
  RUN_TEST(test_control_sensor_switch_hands_over_with_delay);
  RUN_TEST(test_control_sensor_switch_to_missing_chamber_probe_faults);
  RUN_TEST(test_manual_off_commands_nothing_far_from_setpoint);
  RUN_TEST(test_external_off_starts_delay);
  RUN_TEST(test_external_off_after_unknown_status_starts_delay);
  RUN_TEST(test_external_on_during_delay_restarts_delay);
  RUN_TEST(test_external_off_does_not_delay_opposite_output);
  RUN_TEST(test_probe_roles_without_roms_follow_bus_order);
  RUN_TEST(test_probe_roles_pinned_ignore_bus_order_and_case);
  RUN_TEST(test_probe_roles_pinned_beer_absent);
  RUN_TEST(test_probe_roles_only_chamber_pinned_beer_absent);
  RUN_TEST(test_probe_roles_only_chamber_pinned_first_on_bus);
  RUN_TEST(test_probe_roles_only_beer_pinned_beer_absent);
  RUN_TEST(test_probe_roles_duplicate_roms_give_beer_only);
  RUN_TEST(test_probe_roles_failed_address_keeps_its_place);
  RUN_TEST(test_probe_roles_doubled_chamber_never_fills_beer);
  RUN_TEST(test_probe_roles_doubled_probe_fills_one_role);
  RUN_TEST(test_probe_roles_only_beer_pinned_leaves_its_probe);
  RUN_TEST(test_probe_roles_failed_second_slot_is_chamber);
  RUN_TEST(test_probe_roles_empty_bus);
  RUN_TEST(test_probe_rom_list_has_each_rom_once);
  RUN_TEST(test_probe_roles_save_accepts_empty_found_and_saved);
  RUN_TEST(test_probe_roles_save_rejects_same_probe_twice);
  RUN_TEST(test_probe_roles_save_rejects_unknown_rom);
  RUN_TEST(test_lost_pinned_beer_probe_stops_heating);
  return UNITY_END();
}
