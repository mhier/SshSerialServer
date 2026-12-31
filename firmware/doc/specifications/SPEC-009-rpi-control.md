# SPEC-009 - rpi_control (Raspberry Pi power control)

**Classes:** `RpiControl`, pure core `rpi_seq`
**Synopsis:** non-blocking RPi power-button / BOOT_SEL sequences, implemented
as power cycles in a dedicated task stepping a pure state machine, plus
immediate runtime-only manual BOOT_SEL control.
**Implements:** `REQ-007-01` ... `REQ-007-08`.
**Status:** Implemented (finalised 2026-12-29)

---

## Object lifecycle

A single static instance. `rpi_control_init()` runs before any other board
function is initialised (`REQ-007-01`): it drives `RPI_PWR` low (button
released) and `RPI_BOOT_SEL` high (released; asserted = low), then creates
the task. The task idles on a notification and runs only while a sequence is
active; the task watchdog is subscribed for the duration of the sequence
(`REQ-002-06`). The instance lives until reset. The manual BOOT_SEL state is
a runtime-only mirror (released after `rpi_control_init()`), so every ESP32
reset releases the line (`REQ-007-01`, `REQ-007-08`).

## Dependencies

- External: `esp_driver_gpio`, FreeRTOS (static task).
- Internal: `config` (GPIO numbers, timings), `util` (logging).
- Dependents: `ssh_commands` (`restart`, `recovery`, `bootsel`).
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
  a sequence can continue in the background after its client disconnected, so
  a later command can still find it active). A value only signals that the
  sequence started; it is a view of the single sequence, not a slot token.
  The command runs in the command slot and holds it for the sequence duration
  (`REQ-003-05`).
- `std::optional<SequenceHandle> rpi_recovery()` - request the recovery
  sequence; same view/start semantics as `rpi_restart()`.
- `esp_err_t rpi_boot_sel_set(bool asserted)` - apply the manual BOOT_SEL
  level immediately (`true` = asserted/drive low, `false` = released/drive
  high); no `RPI_PWR` action and no sequence handle. Returns `ESP_OK` on
  success, `ESP_ERR_INVALID_STATE` while a power sequence is active (manual
  changes are refused; the sequence owns BOOT_SEL until it finishes), or a
  GPIO error if the line could not be driven. The caller checks
  `rpi_control_ready()` first, as for `restart`/`recovery`.
- `bool rpi_boot_sel_asserted()` - current commanded BOOT_SEL state from the
  runtime-only mirror (`false` = released; also `false` after init);
  lock-free read, safe from the SSH task, including while a sequence drives
  the line.
- `SequenceHandle`: `bool done()`, `bool timed_out()`, `bool gpio_failed()` -
  a stateless view of the module's single power sequence (there is only one
  sequence slot, serialised by the single-sequence guard). A handle carries no
  identity or per-slot storage: every handle, including a default-constructed
  one, observes the same singleton status flags, and the methods are atomic
  mirrors of the singleton sequence state (written by the RPi task, read by
  the SSH task without a barrier). `done()` reports whether the singleton
  sequence is inactive, `timed_out()` whether the last sequence was
  force-stopped, and `gpio_failed()` whether a GPIO write of the current or
  last sequence failed; the failure latch clears when the next sequence
  starts. The command-slot connection entry stores a handle in its
  `CommandState`; the SSH event loop's 10 ms tick calls `ssh_commands_step()`,
  which polls the handle and checks that the channel is closed (`is_closed()`,
  not the half-close `is_eof()`) without blocking the task (`REQ-007-04`,
  `SPEC-006`, `SPEC-007`). A half-closed channel still receives the reply;
  only a closed channel or a dead connection lets the sequence run in the
  background. The command's reply is sent only after the sequence completes;
  the event loop feeds the watchdog. A sequence whose GPIO writes failed
  completes with a non-zero exit status and the
  `power sequence GPIO drive failed` error line instead of the completion
  line; the timeout reply keeps its message and adds the failure line when
  the safe-state writes failed too.

User contract: no exceptions; `SequenceHandle` is a stateless value-type view
of the single sequence, so all handles report the same singleton status and
the optional returned by `rpi_restart()`/`rpi_recovery()` only signals whether
a sequence started. `rpi_boot_sel_set` is synchronous and bounded (one GPIO
write and at most one log line); `rpi_boot_sel_asserted` is a lock-free read.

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

## Manual BOOT_SEL control (`REQ-007-08`)

- `bootsel recovery` calls `rpi_boot_sel_set(true)` and asserts
  `RPI_BOOT_SEL` (drive low) immediately; `bootsel normal` calls
  `rpi_boot_sel_set(false)` and releases it (drive high) immediately.
- Neither form touches `RPI_PWR`, starts a power sequence or reboots the Pi;
  there is no automatic power pulse. The intended use is testing and a
  graceful reboot initiated by the operator on the Pi (for example
  `shutdown -r now` on the Pi console).
- The state is runtime-only (the boolean mirror, no NVS record);
  `rpi_control_init()` drives BOOT_SEL released at every ESP32 reset, so a
  manual assertion never survives a reset.
- `restart` and `recovery` override the manual state: `restart` starts by
  driving BOOT_SEL released; `recovery` asserts it at start, holds it across
  the power-on event and releases it at the end; a sequence timeout forces
  both lines to their safe states (BOOT_SEL released). `bootsel` runs in the
  command slot and is therefore serialised with a running power sequence
  (`REQ-003-05`, `REQ-007-08`).
- A manual change is refused (`ESP_ERR_INVALID_STATE`) while a power sequence
  is active. `restart`/`recovery` can continue in the background after the
  requesting client disconnects (`REQ-007-04`), and the sequence owns
  BOOT_SEL until it completes; the runtime mirror follows the sequence, so
  the bare `bootsel` query always reports the current commanded level.
- Every actual transition of the line is logged with a timestamp (`boot_sel
  on/off`) on UART0, like the sequences (`REQ-007-04`); an idempotent request
  that asks for the current level performs no transition and logs nothing.
- Manual control writes the GPIO from the calling (SSH) task (command slot):
  one non-blocking write with no sequence wait and no watchdog subscription.

## Internal interface description

- `void rpi_seq_step(rpi_seq::State &, std::uint32_t now_ms, GpioSink &)` -
  the pure step function (host-tested); `GpioSink` exposes the two lines
  (`bool set_pwr(bool)`, `bool set_boot_sel(bool)`) so tests run without
  hardware. A false result is latched as the sequence's first GPIO failure in
  `State::gpio_failed`; the sequence still runs to completion and drives the
  safe states.
- `GpioSink::set_boot_sel(bool)` is the single write path for the line (both
  sequences and manual control): it drives the GPIO, updates the runtime
  mirror and logs the timestamped `boot_sel on/off` transition when the
  commanded state changes. `set_pwr()` probes `gpio_set_level()` and logs a
  failure instead of the transition.

## Private function description

- `task_loop()` - 10 ms pacing while a sequence is active; idle otherwise;
  feeds the task watchdog; transitions drive `GpioSink` and the log.
- `subscribe_wdt()` / `unsubscribe_wdt()` - `esp_task_wdt_add()`/
  `esp_task_wdt_remove()` around the active sequence only.

## Implementation

- Sequences run in the command slot: a `restart`/`recovery` holds the slot
  for its duration (seconds); a command arriving meanwhile waits in the SSH
  connection table (`REQ-003-05`, `REQ-007-04`). A parallel console bridge
  session (`SPEC-010`) is unaffected and not interrupted from the ESP32 side:
  the bridged Pi output simply stops and resumes with the power cycle; the
  sequence task and the bridge step run in different tasks/slots without
  touching each other's state.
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
- Manual BOOT_SEL control (`REQ-007-08`) is a direct GPIO write from the
  SSH command handler through the same sink, not a sequence: no task
  round-trip, runtime-only state, and the single-sequence guard keeps a
  sequence's BOOT_SEL ownership deterministic. The operator triggers the
  Pi reboot (for example `shutdown -r now`); the firmware never pulses power
  for `bootsel`.
- All timings and GPIO numbers are Kconfig options (`REQ-007-05`,
  `SPEC-001-05`); the GPIO matrix is not emulated in QEMU, so power-sequence
  and manual-BOOT_SEL behaviour are hardware-checklist items
  (`REQ-007-07`, `REQ-007-08`).

## Tests

- Host (`SPEC-012`): `rpi_seq` transition and timing vectors on a fake clock
  (hold/wait/settle boundaries, ordering, single-sequence guard); a sequence
  start overrides a previously asserted/released manual BOOT_SEL state
  (`restart` releases, `recovery` asserts and then releases)
  (`REQ-007-02/03/04/08`); GPIO write failures are latched per sequence and
  cleared by the next start, while phases and safe states continue.
- QEMU: the GPIO matrix is not emulated; QEMU-12 exercises the command path
  (`bootsel` succeeds and reports the state) and the sequence waiting and
  parallel-bridge behaviour with shortened QEMU timings (`REQ-003-05`,
  `SPEC-012`). The electrical line levels remain hardware-checklist items.
- Hardware checklist: pulse lengths, actual Pi reaction (restart, recovery
  bootloader entry), idle levels, manual BOOT_SEL control
  (`bootsel recovery`/`normal` levels and no power pulse, graceful Pi reboot
  into recovery/normal, release after an ESP32 reset) and `restart`/`recovery`
  while a console bridge session stays alive (`REQ-007-07/08`,
  `REQ-003-05`, `REQ-012-03`).
