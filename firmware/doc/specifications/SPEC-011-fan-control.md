# SPEC-011 - fan (two-mode fan control)

**Classes:** `FanController`, pure core `fan_core`
**Synopsis:** LEDC PWM drive, edge-timed tacho, pure PI closed loop, soft start,
stall handling and the NVS-persisted mode/setting.
**Implements:** `REQ-009-01` ... `REQ-009-08`, `NFR-000-05`.
**Status:** Implemented (finalised 2026-12-12)

---

## Object lifecycle

A single static instance. `fan_init()` runs at boot step 6 (`REQ-002-01`) in
the warning-only step after the SSH server (step 5): it loads the persisted
setting (invalid/unreadable -> defaults + log, never blocks boot), holds
`s_mutex` while publishing the loaded/default setting, drives the GPIO to the
safe state (duty 0) and starts the task only when
`CONFIG_APP_FAN_ENABLE=y`. The task paces at 100 ms until reset.
If the hardware initialisation or the task creation fails, boot continues
(warning-only), the output stays in the safe state (duty 0), the tacho poll
timer is not left running, the live snapshot reports `off` at duty 0, and the
drive is reported as unavailable: `fan_drive_on()`/`fan_drive_off()` reject
with "fan hardware unavailable" while the setting is still accepted,
persisted and reported.

Module readiness (`s_ready`, atomic bool) is published with release ordering
at the end of `fan_init()` only after the setting is loaded and published
and, when the drive is enabled, the task exists and the drive start was
applied. Every public entry point acquire-loads it before touching `s_mutex`
or any guarded state, because the SSH server started at step 5 may serve
commands before step 6 completes: before readiness `fan_setting()` and
`fan_live_state()` return safe default snapshots (open loop, duty 0,
setpoint 0, source `default`; live state `off`, duty/rpm/tacho 0) and
`fan_set_closed()`, `fan_set_open()`, `fan_drive_on()` and `fan_drive_off()`
report "fan control unavailable" without locking. If `fan_init()` fails to
create its mutexes or load the setting, readiness is never published and the
module stays unavailable (warning-only boot).

## Dependencies

- External: `esp_driver_ledc`, `esp_driver_pcnt`, `esp_driver_gpio`,
  `esp_timer`, `esp_hw_support` + `hal` (LEDC reset and the `duty_start`
  guard, see below), `nvs_flash`, FreeRTOS (static task, mutex).
- Internal: `config`, `util`.
- Dependents: `ssh_commands` (`fan ...`), `status`.
- Pure core `src/fan_core.hpp` (host-tested, `REQ-009-08`): PI step, clamps,
  `TachoEstimator` (edge-interval conversions and smoothing), soft-start ramp,
  stall state machine - explicit sample time parameter, no ESP-IDF types.

## Public interface description

`header/fan.hpp`:

- `esp_err_t fan_init()`.
- `FanSetting fan_setting()` - `{mode, duty_pct, setpoint_rpm, source}`
  snapshot (source = `nvs`/`default`); `FanLiveState fan_live_state()` -
  `{state, duty_pct, rpm, tacho_hz}`. Both mutex-guarded snapshots for the
  SSH task (`SPEC-002` shared-state table); before module readiness or when
  the mutex is unavailable they return the safe default snapshots described
  above.
- `Result fan_set_closed(std::optional<std::int32_t> rpm)` - validate the
  setpoint against `CONFIG_APP_FAN_RPM_MIN/MAX` (defaults 100/5000;
  out-of-range is rejected, not clamped, 2026-12-12 decision), persist mode
  `closed` + setpoint, restart the drive through the soft-start ramp.
- `Result fan_set_open(std::optional<int> pct)` - integer percent; `0` is
  rejected (use `fan off`); values outside `CONFIG_APP_FAN_DUTY_MIN/MAX`
  (defaults 5/90) are clamped and the applied value is reported
  (`REQ-009-03/06`); persist mode `open` + duty; soft start.
- `Result fan_drive_on()` / `Result fan_drive_off()` - runtime only, never
  persisted (`REQ-009-06`, `NFR-000-03`); `on` resumes the stored setting.
  `off` reports an error when duty 0 cannot be applied yet; the drive is
  already disabled and the control loop keeps retrying duty 0 (fail-safe).
- Every public setter acquire-checks readiness, then takes the module mutex
  for validation and the runtime state update; the control task reads
  setting and drive flag, steps the PI
  loop, applies the duty and publishes the live state in one locked section,
  so the mutex guards the whole control state ({setting, integrator/stall
  state, drive flag, live state}), not only the snapshot readers (`SPEC-002`
  shared-state table). The blocking NVS store runs after the setter releases
  the module mutex, from a local setting snapshot, so the control task and
  other fan commands are not delayed by a flash write. A separate setter
  mutex serialises setter sequences and their persisted order; the control
  task never takes it.
- With `CONFIG_APP_FAN_ENABLE=n` the drive calls report "fan drive disabled
  in this build" while the setting is still accepted, persisted and reported
  (`REQ-009-07`).

## Control law (pure core)

- One fresh tacho estimate per 100 ms iteration; loop period
  `CONFIG_APP_FAN_TACHO_WINDOW_MS` (default 100 ms = 10 Hz, `REQ-009-03`). The
  tacho estimator consumes every edge timestamp as it arrives (both edges)
  and runs continuously between loop iterations; the loop takes no control
  action without a fresh estimate.
- PI step: `u = Kp * e + I` with `e = setpoint_rpm - rpm`,
  `I += Ki * e * dt` (`dt` = 0.1 s); output clamped to
  `[CONFIG_APP_FAN_DUTY_MIN, CONFIG_APP_FAN_DUTY_MAX]` (defaults 5...90 %)
  (`REQ-009-03`: clamps apply in both modes and bound the operating point).
- Anti-windup: the integrator is clamped to the same band and integration
  stops when the output is saturated and the error pushes further
  (conditional integration, `REQ-009-03`).
- Defaults (placeholders, to be tuned at hardware bring-up, `REQ-009-03`):
  `CONFIG_APP_FAN_KP` = 0.05 %duty/RPM (100 RPM error -> 5 % duty),
  `CONFIG_APP_FAN_KI` = 0.02 %duty/(RPM s). **Pure PI - no derivative term**
  (2026-12-12 decision: the derivative of a 2-pulse-per-rev tacho estimate is
  noise-dominated).
- Open loop: commanded duty = the stored fixed duty; no controller, no
  integrator, no dependence on feedback; works with the tacho absent,
  disconnected or stalled (`REQ-009-03`).

## Soft start (`REQ-009-04`)

On enable (boot, `fan on`, `fan auto`, `fan duty`, `fan <rpm>`), duty ramps
monotonically from 0 to the operating point over
`CONFIG_APP_FAN_SOFTSTART_MS` (default 1000 ms), stepped once per 100 ms
(~10 steps/s). The ramp is exempt from the `CONFIG_APP_FAN_DUTY_MIN` minimum
(it passes through the band from 0) and is interruptible by `fan off`, a mode
change, a new duty/setpoint or a stall. A mode change takes effect at the next
iteration through the ramp - never an instantaneous duty jump (`REQ-009-03`).
Rationale: protect L1 (1 mH) and the BD136/BAT54C path from inrush
(`NFR-000-05`).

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
- ESP32 LEDC `duty_start` hazard (IDF 5.5): `ledc_update_duty()` busy-waits
  for the hardware `duty_start` bit to self-clear with interrupts disabled
  and no timeout, and a CPU or panic reset does not reset the LEDC
  peripheral. A stale bit left set makes `fan_init()` spin in
  `ledc_channel_config()` until the interrupt watchdog panics, and every
  reset keeps the bit set (unbounded boot loop). Two guards: `fan_hw_init()`
  resets the LEDC peripheral (`periph_module_reset(PERIPH_LEDC_MODULE)`)
  before the driver configures it, and `fan_drive_apply()` skips an update
  while `conf1.duty_start` is still set (and skips unchanged duties); the
  next call retries, including from the 100 ms loop while the drive is off,
  so a deferred `fan off` is not lost. It checks both `ledc_set_duty()` and
  `ledc_update_duty()` and records the applied duty only after both succeed,
  so a failed write is retried as well; the live state reports the last
  applied duty and stays `running` rather than `off` until duty 0 is applied.
- Tacho: IO13 (`CONFIG_APP_FAN_TACHO_GPIO`), PCNT hardware counter with
  both edge actions increasing and a 1 us hardware glitch filter. A periodic
  `esp_timer` poll (`CONFIG_APP_FAN_TACHO_POLL_US`, default 1 ms) reads and
  clears the count; a single edge records `esp_timer_get_time()` into a
  static 64-entry lock-free SPSC ring, while a count > 1 (noise or missed
  poll) is discarded. There is no GPIO interrupt. The fan task drains the
  ring each iteration and feeds `fan_core::TachoEstimator`. The signal is a
  50 % duty square wave, so pulse period = 2 * edge interval; consecutive
  edge intervals are averaged with a time-weighted moving average (tau 500 ms)
  that uses both edges and is insensitive to duty-cycle asymmetry. Filtering:
  the hardware filter rejects < 1 us pulses, the estimator ignores edge
  intervals < 1 ms, a gap longer than 1 s restarts the average, and 500 ms
  without an edge reports 0 RPM / 0 Hz. Conversions:
  `RPM = 60000000 / (2 * edge_interval_us * pulses_per_rev)`,
  `f_pulse = 1000000 / (2 * edge_interval_us)`;
  `CONFIG_APP_FAN_PULSES_PER_REV` default 2. The estimate is not quantised to
  the 100 ms loop period (~1 RPM resolution). `fan_rpm` and `fan_tacho_hz`
  appear in `status`.
- `CONFIG_APP_FAN_ENABLE=n`: no task; IO21 driven to a safe low state; NVS
  load/store/report still work; `fan ...` commands answer "fan drive disabled
  in this build" while still accepting the setting (`REQ-009-07`).

## Task

100 ms period, priority 5, stack 4096 B, static allocation, task watchdog
subscribed; never blocks the SSH task (`REQ-009-07`, `SPEC-002`).

## NVS record (`REQ-009-06`)

Namespace `fanconf`, one versioned record:
`[u32 version = 1][u8 mode][u8 duty_pct][u16 setpoint_rpm]`, encoded and
decoded by the pure codec in `src/fan_core.hpp`. Committed on
every accepted change, but NVS is written only when the value actually
changes (write policy, `REQ-009-06`); the write is synchronous and its result
is reported - a failed store is an error, the new setting still applies at
runtime. The runtime update is published first and the store runs outside the
control-state mutex, so a flash write cannot stall the control loop. An
unreadable/invalid record is treated as no stored setting (defaults: open
loop at `CONFIG_APP_FAN_DEFAULT_DUTY_PCT`, default 50 %, source `default`)
and logged; it must not prevent boot. Invalid covers a wrong record length,
an unknown version, an invalid mode and a duty or setpoint outside the active
configured bounds: the decode validates against
`CONFIG_APP_FAN_DUTY_MIN/MAX` and `CONFIG_APP_FAN_RPM_MIN/MAX` - the same
bounds `fan_set_open` and `fan_set_closed` enforce - so a record written by
another configuration cannot load an operating point the setters would
reject. The Kconfig defaults are clamped into the same band, so an
inconsistent Kconfig combination still yields a valid, fail-safe default.
The record survives reboot, power loss and OTA (NVS untouched by OTA).
`fan off` is never persisted: after a reboot the stored mode runs again
(`NFR-000-03`).

## Tests

- Host (`SPEC-012`, `REQ-009-08`): proportional-only response, integral
  windup clamp, edge-interval to RPM/pulse-frequency conversions, tacho
  estimator stability (unquantised at constant speed, jitter and duty-cycle
  asymmetry averaged, glitch filter, signal timeout, gap restart), soft-start
  ramp shape (monotonic 0 -> operating point, exempt minimum, interruption),
  stall/retry FSM (detect -> duty 0 -> wait -> restart, unbounded; open-loop
  no-action), clamps and applied-value reporting, setpoint bounds, NVS
  setting record codec (round trip of the documented layout; wrong length,
  unknown version, invalid mode and duty/setpoint outside the configured
  bounds rejected, the bounds themselves accepted).
- QEMU-02/QEMU-10 (first-boot default open/50/`default`; `fan duty 30` ->
  restart -> open/30/`nvs`; `fan 900` -> restart -> closed/900; `fan off` +
  restart -> stored mode again; `fan duty 0` rejected; `fan duty 99` clamped
  to 90 with the applied value reported) - with `CONFIG_APP_FAN_ENABLE=n`
  (`SPEC-012`).
- Hardware checklist: ramp shape on a scope, closed-loop RPM accuracy against
  a reference, the open-loop duty->RPM curve, stall with the fan blocked,
  inrush into L1 (`REQ-009-08`, `REQ-012-03`).
