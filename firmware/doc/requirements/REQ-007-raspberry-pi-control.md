# REQ-007 — Raspberry Pi Control (Power Button, BOOT_SEL)

**Category:** Actuation / RPi control
**Status:** Draft

---

## REQ-007-01 — Signal polarity and pins (Must)

- `RPI_PWR` = IO26 (Kconfig `CONFIG_APP_RPI_PWR_GPIO`, default 26): Q3 BC548
  open collector. The ESP32 drives it **high = button pressed**; the board
  supplies the pull-up. Idle and boot state = driven low (released).
- `RPI_BOOT_SEL` = IO27 (Kconfig `CONFIG_APP_RPI_BOOT_GPIO`, default 27) via
  2.7 kΩ: **drive low = BOOT_SEL asserted**. Idle and boot state = released
  (high-impedance/not asserted).
- Both pins are configured as outputs and driven to their safe state
  **before** any other board function is initialised.

**Rationale:** prevents an unintended RPi reset/shutdown during ESP32 boot or a
firmware glitch.

## REQ-007-02 — `restart` sequence (Must)

1. Ensure BOOT_SEL is not asserted.
2. Assert the power button (drive `RPI_PWR` high) for
   `CONFIG_APP_PWR_HOLD_MS` (default ≈400 ms).
3. Release the button; wait for the RPi to act (`CONFIG_APP_PWR_SETTLE_MS`).
4. Reply with what was done and the hold time used.

## REQ-007-03 — `recovery` sequence (Must)

1. Assert BOOT_SEL (drive low).
2. Assert the power button for the hold time.
3. Release the power button.
4. Release BOOT_SEL (`CONFIG_APP_BOOT_SEL_HOLD_MS` after power release).

Order matters: BOOT_SEL must be asserted *while* the power button is pressed so
the bootloader samples it.

## REQ-007-04 — Non-blocking, bounded sequences (Must)

- Both sequences are implemented as a state machine driven from a periodic
  timer/task step (e.g. every 10 ms), **not** with blocking `vTaskDelay` inside
  the SSH handler.
- Rationale: the SSH task must keep feeding the task watchdog (`REQ-002-06`)
  and notice a client disconnect (channel EOF) while a sequence runs; the
  command's reply is sent only after the sequence completes. There is no
  concurrent command to service or refuse — the interface is exec-only, one
  command per session, one session at a time (`REQ-005-01`, `REQ-003-05`).
- Every transition is logged with timestamps (`press`, `release`, `boot_sel on/off`).

## REQ-007-05 — Configuration (Must)

All timings and GPIO numbers are Kconfig options:
`CONFIG_APP_PWR_HOLD_MS`, `CONFIG_APP_PWR_SETTLE_MS`,
`CONFIG_APP_BOOT_SEL_HOLD_MS`, `CONFIG_APP_RPI_PWR_GPIO`,
`CONFIG_APP_RPI_BOOT_GPIO`.

## REQ-007-06 — Documented uncertainty (Must)

The README must state that the press semantics are device-specific (e.g.
Raspberry Pi 5: short press = clean shutdown, long press = hard power off;
recovery strap timing) and that the defaults are tunable, with the expected
behaviour table for the assumed Pi model
(`REQ-001-07`).

## REQ-007-07 — Verification (Must document the gap)

The GPIO matrix/IOMUX is **not emulated in QEMU**, so these behaviours cannot be
smoke-tested. They therefore require a **hardware checklist item**:
with a scope/logic analyser or by observing the Pi, confirm the pulse length and
that recovery actually enters the recovery bootloader (e.g. Pi boots from USB/
SD with the expected indication). Requirement is satisfied by the checklist
procedure in `REQ-012`, executed on a real board.
