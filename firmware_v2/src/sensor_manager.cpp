#include "sensor_manager.h"

SensorManager::SensorManager() = default;

void SensorManager::begin(int gpio) {
  if (gpio_ == gpio && sensors_) {
    return;
  }
  gpio_ = gpio;
  onewire_.reset(new OneWire(gpio_));
  sensors_.reset(new DallasTemperature(onewire_.get()));
  // shortcut: a parasite-powered probe added after boot is not recognised as parasitic until restart, as
  // SensorManager::begin() returns early for the same GPIO. If parasite wiring is ever supported,
  // call sensors_->begin() again when the probes change.
  sensors_->begin();
  sensors_->setWaitForConversion(true);
  last_poll_ms_ = 0;
}

const SensorSnapshot &SensorManager::snapshot() const {
  return snapshot_;
}

const FoundProbe *SensorManager::foundProbes() const {
  return found_;
}

size_t SensorManager::foundProbeCount() const {
  return found_count_;
}

void SensorManager::requestPoll() {
  poll_requested_ = true;
}

void SensorManager::tick(const SystemConfig &system_config, const FermentationConfig &fermentation_config, uint32_t now_ms) {
  if (!sensors_) {
    begin(system_config.sensors.onewire_gpio);
  }

  const uint32_t poll_interval_ms = system_config.sensors.poll_interval_s * 1000UL;
  const uint32_t stale_limit_ms = (fermentation_config.valid ? fermentation_config.alarms.sensor_stale_s : 30) * 1000UL;
  if (!poll_requested_ && (now_ms - last_poll_ms_) < poll_interval_ms) {
    resetSnapshot(now_ms, stale_limit_ms);
    return;
  }

  poll_requested_ = false;
  last_poll_ms_ = now_ms;

  // Searched at every poll: DallasTemperature only knows the probes that were there in begin().
  for (FoundProbe &found : found_) {
    found = FoundProbe();
  }
  found_count_ = 0;
  DeviceAddress addresses[kMaxDevices];
  onewire_->reset_search();
  while (found_count_ < kMaxDevices && onewire_->search(addresses[found_count_])) {
    // A failed address keeps its slot, or the next probe would move up into its role.
    if (sensors_->validAddress(addresses[found_count_])) {
      found_[found_count_].rom = addressToString(addresses[found_count_]);
    }
    ++found_count_;
  }

  sensors_->requestTemperatures();
  for (size_t index = 0; index < found_count_; ++index) {
    if (!found_[index].rom.isEmpty()) {
      found_[index].raw_c = sensors_->getTempC(addresses[index]);
    }
  }

  const ProbeRoleSelection roles = selectProbeRoles(found_, found_count_, system_config.sensors.beer_probe_rom,
                                                    system_config.sensors.chamber_probe_rom);
  updateProbe(snapshot_.beer, system_config.sensors.beer_probe_rom, roles.beer >= 0 ? &found_[roles.beer] : nullptr,
              fermentation_config.valid ? fermentation_config.sensors.primary_offset_c : 0.0f, now_ms, stale_limit_ms);
  updateProbe(snapshot_.chamber, system_config.sensors.chamber_probe_rom,
              roles.chamber >= 0 ? &found_[roles.chamber] : nullptr,
              fermentation_config.valid ? fermentation_config.sensors.secondary_offset_c : 0.0f, now_ms, stale_limit_ms);
}

void SensorManager::resetSnapshot(uint32_t now_ms, uint32_t stale_limit_ms) {
  auto updateStale = [&](ProbeReading &probe) {
    probe.stale = !probe.valid || probe.last_seen_ms == 0 || (now_ms - probe.last_seen_ms) > stale_limit_ms;
  };
  updateStale(snapshot_.beer);
  updateStale(snapshot_.chamber);
}

void SensorManager::updateProbe(ProbeReading &probe, const String &expected_rom, const FoundProbe *found,
                                float offset_c, uint32_t now_ms, uint32_t stale_limit_ms) {
  if (!found) {
    probe.present = false;
    probe.valid = false;
    probe.raw_c = NAN;
    probe.adjusted_c = NAN;
    probe.rom = expected_rom;
    probe.stale = probe.last_seen_ms == 0 || (now_ms - probe.last_seen_ms) > stale_limit_ms;
    return;
  }

  probe.present = true;
  probe.rom = found->rom;
  const float temperature = found->raw_c;
  probe.raw_c = temperature;
  probe.valid = temperature != DEVICE_DISCONNECTED_C && !isnan(temperature);
  if (probe.valid) {
    probe.adjusted_c = temperature + offset_c;
    probe.last_seen_ms = now_ms;
  } else {
    probe.adjusted_c = NAN;
  }
  probe.stale = !probe.valid || probe.last_seen_ms == 0 || (now_ms - probe.last_seen_ms) > stale_limit_ms;
}

String SensorManager::addressToString(const DeviceAddress address) {
  char buffer[17];
  snprintf(buffer, sizeof(buffer), "%02x%02x%02x%02x%02x%02x%02x%02x", address[0], address[1], address[2], address[3],
           address[4], address[5], address[6], address[7]);
  return String(buffer);
}
