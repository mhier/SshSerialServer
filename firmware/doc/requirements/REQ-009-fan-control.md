# REQ-009 — Fan Control

**Category:** Actuation / closed-loop fan control
**Status:** Draft

---

## REQ-009-01 — Output stage and PWM (Must)

- PWM on `FAN_PWM` = IO21 (Kconfig) via **LEDC** at **25 kHz**
  (`CONFIG_APP_FAN_PWM_HZ`), duty resolution high enough for ≤1 % steps at
  25 kHz (10-bit @ 25 kHz is achievable on the ESP32 LEDC).
- Duty is configured as **non-inverted**: high duty = fan on (the Q2/Q1
  high-side PNP chain is non-inverting).
- Idle/safe state at boot: duty 0 and the PWM channel configured, but only
  started when the fan task is enabled (`CONFIG_APP_FAN_ENABLE`).

## REQ-009-02 — Tachometer measurement (Must)

- `TACHO` = IO13 (Kconfig) via **PCNT** hardware counting **both edges**
  (`pos` and `neg` edge action increase) with a 1 us hardware glitch filter.
  A periodic poll timer (`CONFIG_APP_FAN_TACHO_POLL_US`, default 1 ms) reads
  the count and records a microsecond timestamp (`esp_timer_get_time()`) for
  each single-edge change; there is no GPIO interrupt, so a noisy tacho line
  cannot cause an interrupt storm. Both edges are used because the tacho
  signal is a square wave whose consecutive edges delimit half a pulse period.
- The pulse period is derived from the interval between consecutive edges:
  `pulse_period = 2 * edge_interval`. A time-weighted moving average of
  consecutive edge intervals (tau = 500 ms) uses the extra information of both
  edges and averages out duty-cycle asymmetry over time. With `pulses_per_rev`
  (Kconfig, default 2) `RPM = 60000000 / (2 * edge_interval_us * pulses_per_rev)`
  and `f_pulse = 1000000 / (2 * edge_interval_us)`.
- The measurement is independent of the **100 ms control-loop sample period**
  (`CONFIG_APP_FAN_TACHO_WINDOW_MS`, default 100): edges update the period
  estimator continuously and the control loop reads a fresh estimate each
  iteration. The RPM is therefore not quantised to the sample window and does
  not jump between whole-pulse counts at a constant fan speed (about 1 RPM
  resolution).
- Filtering: the PCNT hardware filters pulses shorter than 1 us; a poll
  count larger than one (noise or a missed poll) is discarded; the estimator
  additionally ignores edge intervals shorter than 1 ms (a 5000 RPM fan has
  a 3 ms half period, so there is ample margin). A gap longer than 1 s is
  treated as a stop/restart and discards the previous average; 500 ms without
  an edge reports 0 RPM / 0 Hz (stall input).
- RPM is exposed in `status` together with the measured pulse frequency.

## REQ-009-03 — Two operating modes: open loop and closed loop (Must)

The fan has exactly **two modes**, and the mode is part of the persisted setting
(`REQ-009-06`):

| Mode | Behaviour | Commanded duty |
|---|---|---|
| `open` | **open loop** — fixed duty cycle, no feedback; RPM is only measured and reported | the stored fixed duty |
| `closed` | **closed loop** — PI regulates the measured RPM to the stored setpoint | the controller output |

- **Open loop** is the simplest mode and the **first-boot default**
  (`REQ-009-06`): no controller, no integrator, no windup, no dependence on
  feedback. It must work even with the tacho absent, disconnected or stalled —
  that is its purpose (bring-up, diagnosis, cooling a fan whose tacho is
  unavailable).
- **Closed loop** uses the **PI** controller (no derivative term, decision
  2026-12-12):
  - **loop rate 10 Hz** (`CONFIG_APP_FAN_TACHO_WINDOW_MS`, default 100 ms); one
    iteration consumes one fresh estimate of the continuously updated period
    measurement and takes no control action without it;
  - setpoint in RPM; `CONFIG_APP_FAN_DEFAULT_RPM` (**500 RPM**) is used when the
    closed-loop mode is entered without an explicit value;
  - **anti-windup** on the integrator (clamp and stop integrating when the output
    is saturated);
  - control gains and the loop period are Kconfig options with documented defaults
    from the first hardware bring-up. The loop period is independent of the
    tacho period measurement, so a slow/tall fan motor that cannot respond
    within 100 ms is stabilised by the controller gains, not by a faster loop.
- **Duty clamps apply in both modes:** the steady/operating duty is clamped to
  **0.05 … 0.90** (`CONFIG_APP_FAN_DUTY_MIN/MAX`), so neither mode can command an
  operating point that would stall the LC/PNP drive or overspeed beyond the
  loop's authority. An open-loop request outside the band is clamped and the
  **applied** value is reported. The clamp bounds the *operating point* only; the
  soft-start ramp (`REQ-009-04`) is exempt and starts from duty 0.
- **Mode changes** take effect at the next 100 ms iteration and are slew-limited
  (`REQ-009-04`); a mode change never produces an instantaneous duty jump.

## REQ-009-04 — Soft start (Must)

- On enable (boot with `CONFIG_APP_FAN_ENABLE`, or after `fan on` / `fan auto` /
  `fan duty <pct>` / `fan <rpm>`),
  duty ramps monotonically from 0 to the operating point over
  `CONFIG_APP_FAN_SOFTSTART_MS` (default ≈1000 ms).
- On a 100 ms sample period the duty may change at most once per 100 ms; the
  soft-start ramp is therefore stepped accordingly (≈10 steps/s, e.g. 10 % per
  step for a 1 s ramp).
- The ramp is interruptible by `fan off`, a mode change, a new duty/setpoint, or a
  stall condition.
- The ramp is exempt from the 0.05 duty minimum: it passes through the band from
  0 to the operating point; the minimum applies only once the ramp has completed
  (`REQ-009-03`).
- **Rationale:** protect L1 (1 mH) and the BD136/BAT54C path from inrush
  (`NFR-000-05`).

## REQ-009-05 — Stall detection and handling (Must)

- Definition: RPM below `CONFIG_APP_FAN_STALL_RPM` (e.g. 50) for longer than
  `CONFIG_APP_FAN_STALL_TIME_MS` (a whole number of 100 ms samples at 10 Hz)
  while duty > `CONFIG_APP_FAN_DUTY_MIN`. Retry delay `CONFIG_APP_FAN_STALL_RETRY_MS`
  (default 2000) and the stall thresholds are Kconfig options (`REQ-011-05`).
- **Closed-loop response — retry forever:** on a confirmed stall the controller
  stops integrating and commands **duty 0**, sets `fan_state = stall`, logs it and
  reports it in `status`. After `CONFIG_APP_FAN_STALL_RETRY_MS` (default
  ≈2000 ms) it restarts the drive: duty 0 → operating point through the normal
  soft-start ramp (`REQ-009-04`), then the PI loop resumes. If the fan stalls
  again the cycle repeats — the retry loop is deliberately **unbounded** (it
  never gives up), because an unattended device must keep attempting to cool.
- A stalled *or absent* tacho signal must never be able to drive duty to 100 %
  (`NFR-000-05`).
- **Open loop:** duty is not a function of RPM, so there is no runaway path. A
  stall is still detected, logged and reported as `fan_state = stall`, but open
  loop does **not** modify the fixed duty in response (documented; the operator
  decides). This also means an absent tacho is not a fault in open loop.

## REQ-009-06 — Mode and setting: exec commands, persisted in NVS (Must)

| Command | Effect | Persisted? |
|---|---|---|
| `fan` | print the stored setting and the live state | — |
| `fan <rpm>` | closed loop with setpoint `<rpm>` | yes: mode `closed` + setpoint |
| `fan auto [<rpm>]` | synonym: closed loop with the given or stored setpoint | yes |
| `fan duty <pct>` | open loop at fixed `<pct>` percent duty | yes: mode `open` + duty |
| `fan open [<pct>]` | synonym: open loop at the given or stored duty | yes |
| `fan on` | (re)enable the drive using the **stored** mode/setting (undoes a runtime `fan off`) | no |
| `fan off` | duty 0, drive stopped | **no** (see below) |

- The setting is **persisted in non-volatile memory (NVS)**: the *mode* and that
  mode's parameter, in namespace `fanconf` as one versioned record (`mode` ∈
  `open`/`closed`, `duty_pct`, `setpoint_rpm`, `version`), committed on every
  accepted change. It survives reboot, power loss and OTA (NVS is untouched by
  OTA), exactly like the keyring (`REQ-004-04`). An unreadable/invalid record is
  treated as *no stored setting* (falls back to the defaults) and is logged; it
  must not prevent boot.
- **First boot default: open loop at 50 % duty cycle** —
  `CONFIG_APP_FAN_DEFAULT_MODE=open` (`CONFIG_APP_FAN_DEFAULT_DUTY_PCT=50`). With
  no valid NVS record (first boot, erased NVS, invalid record) the fan runs in
  **open loop at 50 %** after the soft-start ramp. `CONFIG_APP_FAN_DEFAULT_RPM`
  (500) is *not* the boot default any more; it is only the value used when the
  closed-loop mode is entered without an explicit RPM.
- Argument validation: `fan duty 0` is rejected (use `fan off`); an unknown mode
  keyword or a non-numeric/out-of-range argument is rejected with usage on the
  stderr-equivalent and a non-zero exit status (`REQ-005-04`). A valid duty outside
  the safe band is clamped to it and the **applied** value is reported.
- Reporting: `fan_mode` (`open`/`closed`) and `fan_state`
  (`running`/`off`/`stall`) appear in `status` (`REQ-005-05`) together with
  `fan_duty_pct`, `fan_setpoint_rpm` (closed loop only) and `fan_setting_source`
  (`nvs`/`default`).
- `fan off` is a runtime action and is **never persisted**: after a reboot the
  **stored mode** runs again (open loop at its duty, or closed loop at its
  setpoint), because an unattended device must not stay without cooling due to an
  earlier manual `off` (`NFR-000-03`). The stored setting itself is unaffected.
- The only way to change the setting is the `fan …` exec command (`REQ-005-02`);
  there is no menu (`REQ-005-01`).
- Write policy: NVS is written only when the value actually changes (avoid
  wearing out the NVS partition on repeated setters); the write is synchronous and
  its result is reported (a failed store is an error; the new setting still applies
  at runtime).

**Verification:** QEMU tests 2 and 10 (mode + duty/setpoint survive a restart on
the same flash image) — the setting is readable/reportable even in test builds
where the fan task itself is disabled (`CONFIG_APP_FAN_ENABLE=n`, `REQ-009-07`).

## REQ-009-07 — Task structure and build gating (Must)

- The fan runs in its own task paced by the 10 Hz loop period (task period =
  100 ms), feeding the task watchdog (`REQ-002-06`); it must not block the SSH
  task.
- `CONFIG_APP_FAN_ENABLE=n` builds the task out (used by QEMU test builds,
  because PCNT and the GPIO matrix are not emulated); the module still
  compiles, the persisted mode/duty/setpoint are still loaded/stored/reported,
  and `fan ...`
  commands answer "fan drive disabled in this build" while still accepting the
  setting.
- GPIO pins are still driven to a safe (0 duty) state when the task is disabled.

## REQ-009-08 — Verification (Must)

- QEMU cannot verify either mode (no PCNT, no pin routing). The following are
  **hardware checklist** items: ramp shape on a scope, closed-loop RPM accuracy
  against a reference, the open-loop duty→RPM curve (also used to sanity-check the
  closed-loop gains), stall behaviour with the fan blocked, inrush into L1.
- The control-loop maths must be unit-testable in isolation (pure functions for
  the PI step, clamps and RPM conversion) with the 100 ms sample time as an
  explicit parameter. An **automated host-side unit test** for these functions is
  a required part of this deliverable (runs on the developer host, no fan, no
  target), so the loop logic is verified without hardware. Test vectors must
  cover: proportional-only response, integral windup clamp, the duty/RPM
  conversions, the soft-start ramp and the stall/retry state transitions.
