# REQ-007 — Raspberry Pi Control (Power Button, BOOT_SEL)

**Category:** Actuation / RPi control
**Status:** Changed (2026-12-29)

> **Changed (2026-12-29):** sequences run in the command slot and in parallel
> to a console bridge session (`REQ-003-05`).
>
> **Changed (2026-12-28):** added manual BOOT_SEL control for testing and
> graceful reboots (`bootsel recovery|normal`).

---

## REQ-007-01 — Signal polarity and pins (Must)

- `RPI_PWR` = IO26 (Kconfig `CONFIG_APP_RPI_PWR_GPIO`, default 26): Q3 BC548
  open collector. The ESP32 drives it **high = button pressed**; the board
  supplies the pull-up. Idle and boot state = driven low (released).
- `RPI_BOOT_SEL` = IO27 (Kconfig `CONFIG_APP_RPI_BOOT_GPIO`, default 27) via
  2.7 kΩ: **drive low = BOOT_SEL asserted**. Boot state (after an ESP32 reset) =
  released (high-impedance/not asserted); at runtime it can be asserted
  manually via `bootsel recovery` (`REQ-007-08`).
- Both pins are configured as outputs and driven to their safe state
  **before** any other board function is initialised.

**Rationale:** prevents an unintended RPi reset/shutdown during ESP32 boot or a
firmware glitch.

## REQ-007-02 — `restart` sequence (Must)

`restart` is a **power cycle** (decision 2026-12-12), so it also recovers a
hung Pi and works from any Pi state. The cost is that the Pi is never cleanly
shut down by this command - the accepted trade-off, documented per
`REQ-007-06`.

1. Ensure BOOT_SEL is not asserted.
1. Assert the power button (drive `RPI_PWR` high) for
   `CONFIG_APP_PWR_HARD_OFF_HOLD_MS` (default 6000 ms; a Raspberry Pi 5
   hardwired hard power-off triggers after about 5 s of holding).
1. Release the button; wait `CONFIG_APP_PWR_OFF_WAIT_MS` (default 2000 ms) so
   the rails actually drop - the ESP32 has no power-state feedback.
1. Assert the power button again for `CONFIG_APP_PWR_HOLD_MS` (default 400 ms):
   with the Pi off-but-powered, a short press powers it back on.
1. Release the button; wait for the RPi to act (`CONFIG_APP_PWR_SETTLE_MS`).
1. Reply with what was done and the hold times used.

If the Pi is already off or halted, step 2 is harmless and step 4 starts it.
If the Pi is running healthy, this still forces a hard power-off - that is the
accepted trade-off for hang recovery.

## REQ-007-03 — `recovery` sequence (Must)

1. Assert BOOT_SEL (drive low).
1. Assert the power button for `CONFIG_APP_PWR_HARD_OFF_HOLD_MS` (hard
   power-off; harmless if the Pi is already off/halted).
1. Release the power button; wait `CONFIG_APP_PWR_OFF_WAIT_MS`.
1. Assert the power button for `CONFIG_APP_PWR_HOLD_MS`: the power-on happens
   while BOOT_SEL is still asserted, so the boot samples it (recovery boot).
1. Release the power button; release BOOT_SEL (`CONFIG_APP_BOOT_SEL_HOLD_MS`
   after power release).

Order matters: BOOT_SEL must be asserted across the power-on event so the
bootloader samples it. The power-cycle form (2026-12-12) is used because a
single short press on a running Pi only shuts it down and cannot reach the
recovery boot.

## REQ-007-04 — Non-blocking, bounded sequences (Must)

- Both sequences are implemented as a state machine driven from a periodic
  timer/task step (e.g. every 10 ms), **not** with blocking `vTaskDelay` inside
  the SSH handler.
- Rationale: the session must keep feeding the task watchdog (`REQ-002-06`)
  and notice a client disconnect (channel EOF) while a sequence runs; the
  command's reply is sent only after the sequence completes. The sequence runs
  in the command slot (`REQ-003-05`) and holds it for its duration (seconds); a
  command arriving meanwhile waits, while a parallel console bridge session
  (`REQ-008`) is unaffected.
- RPi control commands (`restart`, `recovery`, `bootsel`) may run in parallel
  to an active console bridge session; the bridge session is not interrupted
  from the ESP32 side (the Pi's console output simply stops and resumes with
  the power cycle).
- Every transition is logged with timestamps (`press`, `release`, `boot_sel on/off`).

## REQ-007-05 — Configuration (Must)

All timings and GPIO numbers are Kconfig options:
`CONFIG_APP_PWR_HARD_OFF_HOLD_MS`, `CONFIG_APP_PWR_OFF_WAIT_MS`,
`CONFIG_APP_PWR_HOLD_MS` (the power-on press), `CONFIG_APP_PWR_SETTLE_MS`,
`CONFIG_APP_BOOT_SEL_HOLD_MS`, `CONFIG_APP_RPI_PWR_GPIO`,
`CONFIG_APP_RPI_BOOT_GPIO`.

## REQ-007-06 — Documented uncertainty (Must)

The README must state that the press semantics are device-specific and that
the defaults are tunable. For the assumed Raspberry Pi 5: a short press
initiates a clean OS-level shutdown, holding the button for about 5 s forces a
hardwired PMIC power-off, and a press while the Pi is off-but-powered starts it
again; the `RPI_PWR_BTN` connector attaches across the Pi's power-button pads
(Pi 5: the J2 pads, parallel to the onboard button). The power-cycle sequences
(`REQ-007-02/03`) cut power without a clean shutdown - SD-card wear risk, the
accepted trade-off for hang recovery. The expected behaviour table for the
assumed Pi model goes into the README (`REQ-001-07`).

## REQ-007-07 — Verification (Must document the gap)

The GPIO matrix/IOMUX is **not emulated in QEMU**, so these behaviours cannot be
smoke-tested. They therefore require a **hardware checklist item**:
with a scope/logic analyser or by observing the Pi, confirm the pulse length and
that recovery actually enters the recovery bootloader (e.g. Pi boots from USB/
SD with the expected indication). Requirement is satisfied by the checklist
procedure in `REQ-012`, executed on a real board.

## REQ-007-08 — Manual BOOT_SEL control (Must)

`bootsel recovery` asserts `RPI_BOOT_SEL` (drive low) immediately and
`bootsel normal` releases it (not asserted) immediately.

- Neither action touches `RPI_PWR` and neither reboots the Raspberry Pi.
- `bootsel` without an argument reports the current state.
- Intended for testing and for graceful reboots: the operator selects recovery
  or normal, then triggers a graceful reboot on the Pi (e.g. `shutdown -r now`
  on the Pi console); the firmware does not issue an automatic power pulse.
- The state is runtime-only: a manual assertion does not persist across an
  ESP32 reset, because BOOT_SEL is released at boot (`REQ-007-01`).
- The `restart` and `recovery` sequences override any manual state as specified
  in `REQ-007-02` and `REQ-007-03` (`restart` ensures released; `recovery`
  asserts and then releases BOOT_SEL itself).
- `bootsel recovery|normal` runs in the command slot and is therefore serialised
  with a running power sequence (`REQ-003-05`).
- Every transition is logged with timestamps (`boot_sel on/off`), like the
  automated sequences (`REQ-007-04`).
- **Verification:** hardware-only checklist item (`REQ-012-03`); QEMU does not
  emulate the GPIO matrix.
