#pragma once

#include <DallasTemperature.h>
#include <OneWire.h>

#include <memory>

#include "app_types.h"
#include "probe_roles.h"

class SensorManager {
 public:
  static constexpr size_t kMaxDevices = 8;

  SensorManager();
  void begin(int gpio);
  void tick(const SystemConfig &system_config, const FermentationConfig &fermentation_config, uint32_t now_ms);
  const SensorSnapshot &snapshot() const;
  // The probes of the last poll, foundProbeCount() of them.
  const FoundProbe *foundProbes() const;
  size_t foundProbeCount() const;
  // Makes the next tick() poll, whatever poll_interval_s says.
  void requestPoll();

 private:
  void resetSnapshot(uint32_t now_ms, uint32_t stale_limit_ms);
  void updateProbe(ProbeReading &probe, const String &expected_rom, const FoundProbe *found, float offset_c,
                   uint32_t now_ms, uint32_t stale_limit_ms);
  static String addressToString(const DeviceAddress address);

  std::unique_ptr<OneWire> onewire_;
  std::unique_ptr<DallasTemperature> sensors_;
  int gpio_ = -1;
  uint32_t last_poll_ms_ = 0;
  bool poll_requested_ = false;
  SensorSnapshot snapshot_;
  FoundProbe found_[kMaxDevices];
  size_t found_count_ = 0;
};
