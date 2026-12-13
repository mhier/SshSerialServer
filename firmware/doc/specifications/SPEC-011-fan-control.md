# SPEC-011 - fan (two-mode fan control)

**Classes:** `FanController`, pure core `fan_core`
**Synopsis:** LEDC PWM drive, PCNT tacho, pure PI closed loop, soft start,
stall handling and the NVS-persisted mode/setting.
**Implements:** `REQ-009-01` ... `REQ-009-08`, `NFR-000-05`.
**Status:** Implemented (finalised 2026-12-12)

---

## Object lifecycle

A single static instance. `fan_init()` runs at boot step 6 (`REQ-002-01`): it
loads the persisted setting (invalid/unreadable -> defaults + log, never
blocks boot), drives the GPIO to the safe state (duty 0) and starts the task
only when `CONFIG_APP_FAN_ENABLE=y`. The task paces at 100 ms until reset.

## Dependencies

- External: `esp_driver_ledc`, `esp_driver_pcnt`, `esp_driver_gpio`,
  `nvs_flash`, FreeRTOS (static task, mutex).
- Internal: `config`, `util`.
- Dependents: `ssh_commands` (`fan ...`), `status`.
- Pure core `src/fan_core.hpp` (host-tested, `REQ-009-08`): PI step, clamps,
  RPM conversion, soft-start ramp, stall state machine - explicit 100 ms
  sample time parameter, no ESP-IDF types.

## Public interface description

`header/fan.hpp`:

- `esp_err_t fan_init()`.
- `FanSetting fan_setting()` - `{mode, duty_pct, setpoint_rpm, source}`
  snapshot (source = `nvs`/`default`); `FanLiveState fan_live_state()` -
  `{state, duty_pct, rpm, tacho_hz}`. Both mutex-guarded snapshots for the
  SSH task (`SPEC-002` shared-state table).
- `Result fan_set_closed(std::optional<std::int32_t> rpm)` - validate the
  setpoint against `CONFIG_APP_FAN_RPM_MIN/MAX` (defaults 100/5000;
  out-of-range is rejected, not clamped, 2026-12-12 decision), persist mode
  `closed` + setpoint, restart the drive through the soft-start ramp.
- `Result fan_set_open(std::optional<int> pct)` - integer percent; `0` is
  rejected (use `fan off`); values outside 5...90 are clamped and the applied
  value is reported (`REQ-009-03/06`); persist mode `open` + duty; soft start.
- `Result fan_drive_on()` / `Result fan_drive_off()` - runtime only, never
  persisted (`REQ-009-06`, `NFR-000-03`); `on` resumes the stored setting.
- Every public setter takes the module mutex; the control task reads setting
  and drive flag, steps the PI loop, applies the duty and publishes the live
  state in one locked section, so the mutex guards the whole control state
  ({setting, integrator/stall state, drive flag, live state}), not only the
  snapshot readers (`SPEC-002` shared-state table).
- With `CONFIG_APP_FAN_ENABLE=n` the drive calls report "fan drive disabled
  in this build" while the setting is still accepted, persisted and reported
  (`REQ-009-07`).

## Control law (pure core)

- One fresh RPM sample per 100 ms iteration; loop period = tacho window
  (`CONFIG_APP_FAN_TACHO_WINDOW_MS` default 100 = `CONFIG_APP_FAN_LOOP_HZ`
  10, `REQ-009-03`); no interpolation, no control action without a fresh
  measurement.
- PI step: `u = Kp * e + I` with `e = setpoint_rpm - rpm`,
  `I += Ki * e * dt` (`dt` = 0.1 s); output clamped to
  `[CONFIG_APP_FAN_DUTY_MIN, CONFIG_APP_FAN_DUTY_MAX]` = `[5, 90]` %
  (`REQ-009-03`: clamps apply in both modes and bound the operating point).
- Anti-windup: the integrator is clamped to the same band and integration
  stops when the output is saturated and the error pushes further
  (conditional integration, `REQ-009-03`).
- Defaults (placeholders, to be tuned at hardware bring-up, `REQ-009-03`):
  `CONFIG_APP_FAN_KP` = 0.05 %duty/RPM (100 RPM error -> 5 % duty),
  `CONFIG_APP_FAN_KI` = 0.02 %duty/(RPM s). **Pure PI - no derivative term**
  (2026-12-12 decision: the derivative of a 2-pulse-per-rev tacho at 10 Hz is
  noise-dominated).
- Open loop: commanded duty = the stored fixed duty; no controller, no
  integrator, no dependence on feedback; works with the tacho absent,
  disconnected or stalled (`REQ-009-03`).

## Soft start (`REQ-009-04`)

On enable (boot, `fan on`, `fan auto`, `fan duty`, `fan <rpm>`), duty ramps
monotonically from 0 to the operating point over
`CONFIG_APP_FAN_SOFTSTART_MS` (default 1000 ms), stepped once per 100 ms
(~10 steps/s). The ramp is exempt from the 5 % minimum (it passes through the
band from 0) and is interruptible by `fan off`, a mode change, a new
duty/setpoint or a stall. A mode change takes effect at the next iteration
through the ramp - never an instantaneous duty jump (`REQ-009-03`). Rationale:
protect L1 (1 mH) and the BD136/BAT54C path from inrush (`NFR-000-05`).

## Stall detection and handling (`REQ-009-05`)

- Definition: `rpm < CONFIG_APP_FAN_STALL_RPM` (default 50) for longer than
  `CONFIG_APP_FAN_STALL_TIME_MS` (a whole number of 100 ms samples) while
  duty > `CONFIG_APP_FAN_DUTY_MIN`.
- Closed loop: stop integrating, command duty 0, `fan_state = stall`, log and
  report in `status`; after `CONFIG_APP_FAN_STALL_RETRY_MS` (default 2000 ms)
  restart through the normal soft-start ramp and resume the PI loop; repeat
  - the retry loop is deliberately unbounded (an unattended device must keep
  attempting to cool).
- Open loop: a stall is still detected, logged and reported, but the fixed
  duty is not modified (the operator decides); an absent tacho is not a
  fault.
- A stalled or absent tacho can never drive duty to 100 % (`NFR-000-05`):
  the closed-loop output is clamped and the stall response commands duty 0.

## PWM and tacho hardware (`REQ-009-01/02`)

- LEDC: IO21 (`CONFIG_APP_FAN_PWM_GPIO`), 25 kHz
  (`CONFIG_APP_FAN_PWM_HZ`), APB 80 MHz source, duty resolution
  `CONFIG_APP_FAN_PWM_DUTY_BITS` (default 10; 11 bits is achievable at
  25 kHz - verified 2026-12-12 against the ESP32 LEDC frequency/resolution
  relation), non-inverted (high duty = fan on; the Q2/Q1 chain is
  non-inverting). `fan off` sets duty 0 and keeps the timer running for an
  instant restart (2026-12-12 decision).
- PCNT: IO13 (`CONFIG_APP_FAN_TACHO_GPIO`), edge counting with a glitch
  filter (~1 us, covering the R3/R7/D2/D3/C4-DNP conditioning), read + clear
  per 100 ms window;
  `RPM = pulses * 60000 / (window_ms * pulses_per_rev)`;
  `CONFIG_APP_FAN_PULSES_PER_REV` default 2. `fan_rpm` and `fan_tacho_hz`
  appear in `status`.
- `CONFIG_APP_FAN_ENABLE=n`: no task; IO21 driven to a safe low state; NVS
  load/store/report still work; `fan ...` commands answer "fan drive disabled
  in this build" while still accepting the setting (`REQ-009-07`).

## Task

100 ms period, priority 5, stack 4096 B, static allocation, task watchdog
subscribed; never blocks the SSH task (`REQ-009-07`, `SPEC-002`).

## NVS record (`REQ-009-06`)

Namespace `fanconf`, one versioned record:
`[u32 version = 1][u8 mode][u8 duty_pct][u16 setpoint_rpm]`. Committed on
every accepted change, but NVS is written only when the value actually
changes (write policy, `REQ-009-06`); the write is synchronous and its result
is reported - a failed store is an error, the new setting still applies at
runtime. An unreadable/invalid record is treated as no stored setting
(defaults: open loop, 50 %) and logged; it must not prevent boot. The record
survives reboot, power loss and OTA (NVS untouched by OTA). `fan off` is
never persisted: after a reboot the stored mode runs again (`NFR-000-03`).

## Tests

- Host (`SPEC-012`, `REQ-009-08`): proportional-only response, integral
  windup clamp, duty/RPM conversions, soft-start ramp shape (monotonic 0 ->
  operating point, exempt minimum, interruption), stall/retry FSM
  (detect -> duty 0 -> wait -> restart, unbounded; open-loop no-action),
  clamps and applied-value reporting, setpoint bounds.
- QEMU-02/QEMU-10 (first-boot default open/50/`default`; `fan duty 30` ->
  restart -> open/30/`nvs`; `fan 900` -> restart -> closed/900; `fan off` +
  restart -> stored mode again; `fan duty 0` rejected; `fan duty 99` clamped
  to 90 with the applied value reported) - with `CONFIG_APP_FAN_ENABLE=n`
  (`SPEC-012`).
- Hardware checklist: ramp shape on a scope, closed-loop RPM accuracy against
  a reference, the open-loop duty->RPM curve, stall with the fan blocked,
  inrush into L1 (`REQ-009-08`, `REQ-012-03`).
