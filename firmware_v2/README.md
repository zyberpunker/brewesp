# Firmware v2

Fresh ESP32 firmware rewrite for `0.2.0-dev`.

This tree is intentionally separate from the legacy firmware so the new control
path can be rebuilt from the repository documentation without inheriting old
implementation problems.

Current scope in this rewrite:

- local `system_config` persisted in NVS
- explicit `config_owner` in `system_config` with `local` or `external` runtime ownership
- recovery AP with onboarding page for Wi-Fi and MQTT bootstrap
- automatic return from the recovery AP to normal operation when the saved Wi-Fi network is back
- minimal local HTTP control-owner page/API in normal operation for live owner switching without reboot
- local HTTP fallback page for status, manual control, thermostat edits, and one stored profile directly on the ESP
- cached `fermentation_config` persisted in NVS
- local `manual`, `thermostat`, and `profile` fermentation modes
- local profile runtime persisted in NVS for reboot recovery
- DS18B20 beer/chamber probe handling on a shared OneWire bus
- thermostat control with heating/cooling hysteresis, delays, and fault shutdown
- pluggable output drivers for `gpio`, `shelly_http_rpc`, and `kasa_local`
- MQTT availability, heartbeat, state, telemetry, config apply, and profile control handling

Current transport limits in `firmware_v2`:

- MQTT uses plain TCP only for now; `mqtt.tls=true` is rejected
- Shelly output uses HTTP RPC only for now; `https=true` is rejected

Current ownership behavior:

- `config_owner=external` keeps MQTT config and command handling enabled
- `config_owner=local` disables inbound MQTT control and allows local-only drift ownership
- switching owner over the local HTTP interface does not reboot the ESP32
- switching to `external` fails in place if Wi-Fi or MQTT connectivity is not ready

Current local owner endpoints in normal operation:

- `GET /` local owner page plus fallback thermostat/profile controls
- `POST /manual-output` save local `manual` mode with `off`, `heating`, or `cooling`
- `POST /thermostat/save` save thermostat settings locally and optionally switch mode to `thermostat`
- `POST /profile/save` save one local profile with up to 7 steps
- `POST /profile/command` local `profile_start`, `profile_pause`, `profile_resume`, `profile_release_hold`, or `profile_stop`
- `GET /api/runtime/state` current owner/runtime summary plus sensors, outputs, fault, uptime, Wi-Fi/MQTT, and stored profile data
- `POST /api/control-owner` JSON body `{"owner":"local"}` or `{"owner":"external"}`
- `POST /api/manual-output` JSON body `{"output":"heating"}`, `{"output":"cooling"}`, or `{"output":"off"}`

Current local profile-editor behavior:

- writable only when `config_owner=local`
- saves one stored profile with up to 7 locally editable steps
- each visible step has an `Active` checkbox; unchecked steps are ignored on save
- step durations are entered as hours in the fallback form and serialized as seconds in `fermentation_config`
- `profile_start` switches the active mode to `profile` and restarts from step 1
- `profile_stop` returns to `thermostat` while keeping the stored profile saved locally

Current local thermostat behavior:

- thermostat setpoint, hysteresis, and output delays can be saved locally from the same fallback page
- thermostat settings can be saved without changing mode, or saved while switching the active mode back to `thermostat`
- an output starts when the control temperature is outside `setpoint +/- hysteresis` and runs until the setpoint is reached; it never starts inside the band (same rule in profile mode)
- a run also ends on control-sensor fault, chamber limit or reboot; after a reboot it is not resumed inside the band, but a Wi-Fi plug that cannot be reached stays as it is until it can be reached again
- an output switched off from outside starts the same output delay as a normal stop, counted from when the controller reads it as off (also after a switch-off that could not be confirmed); after the delay it is started again only outside the band (in manual mode, whenever it is still selected)
- switching from manual to thermostat or profile mode inside the band lets a running output continue to setpoint
- if the opposite output cannot be switched off, the running output is switched off too; the fault stays while the switch-off is retried, and a plug that does not answer may still be on

Current local manual behavior:

- manual output can be switched locally between `off`, `heating`, and `cooling`
- saving manual output stores `mode=manual` in the local cached `fermentation_config`
- control-sensor faults still force outputs off while in manual mode
- manual mode reuses the configured heating/cooling output delays instead of bypassing them
- a failed switch-off of the opposite output also stops the manual output and reports a fault

Initial build commands:

```powershell
cd C:\Users\ola\git\brewesp\firmware_v2
pio run
pio run -t upload --upload-port COM4
pio device monitor --port COM4 --baud 115200
```

Host-side controller tests:

- the repo now includes a native unit-test target for controller fault handling,
  control-sensor selection, delay behavior, and output handover safety
- run `pio test -e native-tests` from `firmware_v2`
- the native target requires a host C/C++ compiler such as `gcc/g++` to be
  available on `PATH`
