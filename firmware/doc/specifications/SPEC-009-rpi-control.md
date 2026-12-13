# SPEC-009 - rpi_control (Raspberry Pi power control)

**Classes:** `RpiControl`, pure core `rpi_seq`
**Synopsis:** non-blocking RPi power-button / BOOT_SEL sequences, implemented
as power cycles in a dedicated task stepping a pure state machine.
**Implements:** `REQ-007-01` ... `REQ-007-07`.
**Status:** Implemented (finalised 2026-12-12)

---

## Object lifecycle

A single static instance. `rpi_control_init()` runs before any other board
function is initialised (`REQ-007-01`): it drives `RPI_PWR` low (button
released) and `RPI_BOOT_SEL` high (released; asserted = low), then creates
the task. The task idles on a notification and runs only while a sequence is
active; the task watchdog is subscribed for the duration of the sequence
(`REQ-002-06`). The instance lives until reset.

## Dependencies

- External: `esp_driver_gpio`, FreeRTOS (static task).
- Internal: `config` (GPIO numbers, timings), `util` (logging).
- Dependents: `ssh_commands` (`restart`, `recovery`).
- Pure core `src/rpi_seq.hpp` (host-tested): the state machine over an
  injected clock and an injected GPIO event sink; no ESP-IDF types.

## Public interface description

`header/rpi_control.hpp`:

- `esp_err_t rpi_control_init()` - GPIO safe states + task creation.
- `bool rpi_control_ready()` - false when initialisation failed (GPIO config
  or task creation); `restart`/`recovery` answer with an error text instead
  of notifying a missing task.
- `std::optional<SequenceHandle> rpi_restart()` - request the restart
  sequence; empty if one is already running (only one sequence at a time;
  the exec-only model means there is no concurrent command to refuse).
- `std::optional<SequenceHandle> rpi_recovery()` - request the recovery
  sequence.
- `SequenceHandle`: `bool done()`, `bool timed_out()` - atomic mirrors of the
  sequence state (written by the RPi task, read by the SSH task without a
  barrier); the SSH task polls the handle in a 10 ms loop while feeding the
  watchdog and checking the channel EOF (`REQ-007-04`); the command's reply
  is sent only after the sequence completes.

User contract: no exceptions; handles are value types into a static slot.

## Sequences (power-cycle form, `REQ-007-02/03` as revised 2026-12-12)

`restart`:

1. ensure BOOT_SEL is released;
1. `RPI_PWR` high for `CONFIG_APP_PWR_HARD_OFF_HOLD_MS` (default 6000 ms; a
   Raspberry Pi 5 hardwired hard power-off triggers after ~5 s of holding);
1. release, wait `CONFIG_APP_PWR_OFF_WAIT_MS` (default 2000 ms) so the rails
   drop - the ESP32 has no power-state feedback;
1. `RPI_PWR` high for `CONFIG_APP_PWR_HOLD_MS` (default 400 ms): a short
   press powers the Pi back on (off-but-powered / halted state);
1. release, wait `CONFIG_APP_PWR_SETTLE_MS`; reply with the timings used.

`recovery`:

1. `RPI_BOOT_SEL` low (asserted);
1. `RPI_PWR` high for `CONFIG_APP_PWR_HARD_OFF_HOLD_MS` (harmless if the Pi
   is already off/halted);
1. release PWR, wait `CONFIG_APP_PWR_OFF_WAIT_MS`;
1. `RPI_PWR` high for `CONFIG_APP_PWR_HOLD_MS` - the power-on happens while
   BOOT_SEL is still asserted, so the boot samples it (recovery boot);
1. release PWR; release BOOT_SEL `CONFIG_APP_BOOT_SEL_HOLD_MS` after power
   release.

Every transition is logged with a timestamp (`press`, `release`, `boot_sel
on/off`) on UART0 (`REQ-007-04`).

## Internal interface description

- `void rpi_seq_step(rpi_seq::State &, std::uint32_t now_ms, GpioSink &)` -
  the pure step function (host-tested); `GpioSink` is a one-method interface
  (`set_pwr(bool)`, `set_boot_sel(bool)`) so tests run without hardware.

## Private function description

- `task_loop()` - 10 ms pacing while a sequence is active; idle otherwise;
  feeds the task watchdog; transitions drive `GpioSink` and the log.
- `subscribe_wdt()` / `unsubscribe_wdt()` - `esp_task_wdt_add()`/
  `esp_task_wdt_remove()` around the active sequence only.

## Implementation

- Rationale for the power-cycle form (2026-12-12 decision): a short press on
  a running Pi only initiates a clean OS-level shutdown and cannot reach the
  recovery boot; the power cycle also recovers a hung Pi and works from any
  Pi state. Accepted trade-off: power is cut without a clean shutdown
  (SD-card wear), documented per `REQ-007-06`.
- Pi 5 facts behind the defaults: ~5 s hold = hardwired PMIC hard power-off;
  a press while the Pi is off-but-powered starts it; the `RPI_PWR_BTN`
  connector attaches across the Pi's power-button pads (Pi 5: the J2 pads,
  electrically parallel to the onboard button, `REQ-001-05`).
- `RPI_BOOT_SEL` idle is driven high (deterministic release, asserted =
  low); the hardware checklist verifies the idle level against the Pi's input
  biasing (`REQ-001-07`).
- All timings and GPIO numbers are Kconfig options (`REQ-007-05`,
  `SPEC-001-05`); the GPIO matrix is not emulated in QEMU, so behaviour is a
  hardware-checklist item (`REQ-007-07`).

## Tests

- Host (`SPEC-012`): `rpi_seq` transition and timing vectors on a fake clock
  (hold/wait/settle boundaries, ordering, single-sequence guard).
- QEMU: none (no GPIO matrix).
- Hardware checklist: pulse lengths, actual Pi reaction (restart, recovery
  bootloader entry), idle levels (`REQ-007-07`, `REQ-012-03`).
