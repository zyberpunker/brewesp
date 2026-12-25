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
- local HTTP fallback page for status, manual control, thermostat edits, sensor settings, probe roles, and one stored profile directly on the ESP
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

- `GET /` local owner page plus fallback thermostat/probe/sensor/profile controls
- `POST /manual-output` save local `manual` mode with `off`, `heating`, or `cooling`
- `POST /thermostat/save` save thermostat settings locally and optionally switch mode to `thermostat`
- `POST /probes/save` save the probe roles in `system_config` (form fields `beer_probe_rom` and `chamber_probe_rom`; both are required, an empty value clears the role)
- `POST /sensors/save` save sensor settings locally (form fields `primary_offset_c`, `secondary_enabled`, `secondary_offset_c`, `secondary_limit_hysteresis_c`, `control_sensor`)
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

Profile position while a profile is running:

- a local save that leaves the profile unchanged keeps the step, phase, pause and elapsed time, for example saving thermostat settings without leaving profile mode
- "Start profile" always restarts from step 1
- a local save that changes the profile restarts from step 1: the profile id, the number of steps, or any step's id, target, hold duration, ramp duration or advance policy, also when only a later step changed
- leaving profile mode (Stop, saving manual mode, or saving and switching to thermostat) discards the position
- every restart also clears a pause
- any changed MQTT config restarts from step 1, also when the profile or the version number is the same; a replay identical to the active config, such as a retained message after a reconnect, does not
- "Save local profile" can change the profile more than you intended. The form builds step ids from the label and the step's slot, so web-authored ids are replaced even if you edit nothing, and renaming a step or re-saving after unchecking an earlier step changes ids. It also rewrites the profile id to lowercase letters, digits and dashes, rounds targets to 0.01 C and durations to 0.01 h, and keeps only the first 7 steps

Current local thermostat behavior:

- thermostat setpoint, hysteresis, and output delays can be saved locally from the same fallback page
- thermostat settings can be saved without changing mode (except on a first save, see below), or saved while switching the active mode back to `thermostat`
- an output starts when the control temperature is outside `setpoint +/- hysteresis` and runs until the setpoint is reached; it never starts inside the band (same rule in profile mode)
- a run also ends on control-sensor fault, chamber limit or reboot; after a reboot it is not resumed inside the band, but a Wi-Fi plug that cannot be reached stays as it is until it can be reached again
- an output switched off from outside starts the same output delay as a normal stop, counted from when the controller reads it as off (also after a switch-off that could not be confirmed); after the delay it is started again only outside the band (in manual mode, whenever it is still selected)
- switching from manual to thermostat or profile mode inside the band lets a running output continue to setpoint
- if the opposite output cannot be switched off, the running output is switched off too; the fault stays while the switch-off is retried, and a plug that does not answer may still be on

Current local probe roles:

- "Probe roles" lists the probes found with their raw temperature (no offset) and saves one ROM per role in `system_config`; writable only when `config_owner=local`. A save is applied at once with a new sensor reading, without a restart
- each role takes "Not set", a probe found on the bus or an already saved ROM. A saved probe that is missing stays selected, so saving while it is loose keeps its role. One probe cannot have both roles
- set manual off before warming a probe or changing roles, since both can start or stop outputs. An offset belongs to the role, not the probe, so check the offsets after changing roles
- roles without a saved ROM follow the order on the bus: with no saved ROMs, if the beer probe is lost, the chamber probe can be read as the beer probe without a fault. Warm one probe by hand to tell them apart. While roles are not saved, also set manual off before connecting probes
- a saved ROM is never used for the other role; with a saved beer ROM, a lost beer probe faults and turns the outputs off when beer is the control sensor (with `control_sensor=secondary` only the chamber probe faults control)
- switching `config_owner` to `external` keeps the saved ROMs; MQTT patches do not change them

Current local sensor settings:

- writable only when `config_owner=local`: beer probe offset and chamber probe offset (-5 to 5 C), chamber probe use, chamber limit (0.1 to 25 C) and control sensor (`primary` is the beer probe, `secondary` the chamber probe)
- all three numbers are checked on every save, also when the chamber probe is not used; a value outside its limits, empty or not numeric rejects the whole save
- the limits apply to this form only; saved or MQTT config outside them still loads
- offsets apply at the next sensor reading
- the chamber limit is the distance from the setpoint where heating or cooling is blocked; it only works in thermostat and profile mode when the beer probe controls, not in manual mode, and it is not overheating protection. If the chamber probe stays unusable for `sensor_stale_s` (the last good reading is used until then; after a restart there is none), beer control continues without the limit and without a fault
- selecting the chamber probe as control sensor requires "Use chamber probe"
- the form shows values rounded to 0.01, and saving stores the rounded value
- when the chamber probe is used but its status is not `ok`, the page warns. If it is the control probe, outputs stay off. Otherwise, in thermostat and profile mode, the limit is dropped about `sensor_stale_s` after the last good reading, or at once after a restart, a blocked output can then start, and `controller_reason` reports it; check the probe and its cable. With no saved probe ROMs check both probes, since a lost beer probe can also show up here
- switching `config_owner` to `external` lets the retained MQTT config replace the local values

First save on a device without a valid `fermentation_config`:

- "Save sensor settings", "Save thermostat settings" and "Save local profile" store `mode=manual` with output `off`, so no automatic control starts
- start control with "Save and switch to thermostat", "Start profile" or a manual output button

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
