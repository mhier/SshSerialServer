# REQ-012 — Verification: QEMU Smoke Tests and Hardware Checklist

**Category:** Verification / test
**Status:** Changed (2026-12-29)

> **Changed (2026-12-29):** added QEMU tests 12 and 13 and hardware checklist
> items for concurrent sessions and `console kill` (`REQ-003-05`).
>
> **Changed (2026-12-28):** added manual BOOT_SEL control to the hardware
> checklist (`REQ-007-08`).

---

## REQ-012-01 — Test layer and tooling (Must)

- Automated tests live in `firmware/test/qemu/` and run under **pytest**
  against QEMU. The harness (plain pytest or `pytest-embedded`) is fixed in
  `SPEC-012`.
- Every piece of test tooling (pytest environment, QEMU) is installed by the
  build system into the build directory (`REQ-011-10`); there is no manual
  setup step.
- QEMU is started with `idf.py qemu monitor` (+ `--flash-file <img>`,
  `--qemu-extra-args` for the OpenCores NIC). Emulated features used: CPU,
  UART, NOR flash (+MMU), eFuse, RNG, AES/SHA, timers, LEDC, **OpenCores
  Ethernet**. Emulated-firmware tests therefore never rely on Wi-Fi, the GPIO
  matrix, GPIO edge interrupts, PCNT, RMT, I2C, I2S, SPI or USB.
- Helper scripts build a **second, distinct** firmware image and merge it into
  the other OTA slot (`esptool.py merge_bin`, `parttool.py write_partition`).

## REQ-012-02 — Mandatory test cases (Must)

| # | Test | Method / assertion | Covers |
|---|---|---|---|
| 1 | Boot smoke | QEMU boot: NVS init, LittleFS mount, host-key generation + fingerprint on UART0, SSH listening on emulated Ethernet | REQ-002-01/03/04, REQ-003-02, REQ-010-03 |
| 2 | Persistence | re-run QEMU on the **same** `--flash-file`: identical host-key fingerprint, NVS keys from test 4 still present, and the persisted fan setting (set before the restart, read back after) unchanged | REQ-002-03, REQ-003-02, REQ-004-04, REQ-009-06 |
| 3 | SSH auth (real client) | host `ssh` with the bootstrap key → `help`, `status`, `fan`; wrong key rejected; password auth refused; every former menu action answered by its exec command (`REQ-005-03`) | REQ-003-03, REQ-005 |
| 4 | `key add`/`remove`/`clear` | log in with the only key → `key remove <own>` and `key clear yes` are **refused**; add an Ed25519 key → log in with it → remove the previously used key (allowed) → original key rejected afterwards | REQ-004-05/06 |
| 5 | `scp` → OTA | `scp` an image with a distinct version → assert OTA write, `set_boot_partition`, reboot into v2 (version read from UART0) | REQ-006-01/02/03/04 |
| 6 | Corrupt image | `scp` a truncated/garbage image → `esp_ota_abort()`, v1 keeps running | REQ-006-03 |
| 7 | Rollback | boot a v2 built with `CONFIG_APP_MARK_VALID_DISABLE=y` → bootloader rolls back to v1 (assert rollback lines in the boot log) | REQ-006-04, REQ-002-05 |
| 8 | eFuse sanity (optional) | `idf.py qemu efuse-burn …` / `--efuse-file` — only to sanity-check future secure-boot configuration | board has no secure boot in scope (`REQ-001-04`) |
| 9 | Serial-bridge logic | first try IDF `uart_set_loop_back()`; if the QEMU UART does not implement it, a `CONFIG_APP_QEMU_TEST=y` stub transport feeds the bridge; assert byte-exact round trip over the SSH channel, interactive login (no exec command, automatic PTY) opening the bridge, and clean `Ctrl-]` termination | REQ-005-01, REQ-008-02/04/06 |
| 10 | Fan mode + setting (default + persistence) | on a fresh flash image `fan` reports `fan_mode: open`, `fan_duty_pct: 50`, `fan_setting_source: default`; `fan duty 30` stores open/30 → restart reports `open`/`30` with source `nvs`; `fan 900` stores closed/900 → restart reports `fan_mode: closed`, `fan_setpoint_rpm: 900`; `fan off` then restart reports the **stored** mode again (off is not persisted); `fan duty 0` and `fan duty 99` are rejected/clamped with the applied value reported | REQ-009-03/06 |
| 11 | Serial history replay | with the stub transport (`CONFIG_APP_QEMU_TEST=y`) feed synthetic Pi bytes **before** any session exists → connect `console` → the previously fed bytes arrive first (byte-exact, unlabelled), then live bytes; feed more than the buffer holds → only the newest lines are replayed; `CONFIG_APP_RPI_HISTORY_ENABLE=n` build → `console` starts blank | REQ-008-07/08 |
| 12 | Concurrent sessions | a `console` bridge session (stub transport, as in tests 9/11) stays active while a second SSH connection runs `status`, `fan` and `bootsel`: the commands succeed, the bridge stream stays byte-exact, and the bridge survives a `restart`/`recovery` sequence in the command slot (shortened QEMU timings); a command arriving while the sequence runs waits and then succeeds; `reboot` in the command slot ends the bridge session and restarts the device | REQ-003-05, REQ-007-04, REQ-005-07 |
| 13 | Console slot contention | a second `console` request while a bridge is active is refused actively (non-zero exit status, message naming `console kill`) and the active bridge keeps working; `console kill` ends the active session and frees the slot; a new `console` connects afterwards; `console kill` with no active bridge succeeds and reports that none was active; `status` reports `console_session` and `sessions` correctly | REQ-003-05, REQ-008-02/04, REQ-005-02/05 |

Test 8 is optional and is **not** part of the pass/fail gate; tests 1-7 and 9-13
are mandatory.

Plus: a repeated connect/disconnect loop asserting stable free heap and no
session leak (`REQ-003-07`), and a concurrent loop holding a bridge session
active while command sessions connect and disconnect (free heap returns to the
same baseline after the bridge ends).

## REQ-012-03 — Hardware-only checklist (Must)

Not emulatable, therefore verified manually on a real board and recorded in the
README/issue tracker:

- Wi-Fi association, reconnect after AP loss, RSSI accuracy.
- RPi power-button pulse length and actual Pi reaction (restart, recovery
  bootloader entry) — `REQ-007`.
- Manual BOOT_SEL control: `bootsel recovery` / `bootsel normal` changes the
  BOOT_SEL level without a power pulse; with BOOT_SEL in recovery a graceful Pi
  reboot (`shutdown -r now` on the Pi console) enters the recovery bootloader,
  and with normal it returns to the normal OS; after an ESP32 reset BOOT_SEL is
  released — `REQ-007-08`.
- Fan PWM to tacho: closed-loop RPM accuracy against a reference, tacho RPM
  stability at constant open-loop speed (both edges, no 10 Hz/300 RPM
  quantisation), the open-loop duty to RPM curve, soft-start ramp on a scope,
  stall detection with the fan blocked, inrush into L1 - `REQ-009`.
- Real `scp` over Wi-Fi and the resulting boot of the new image.
- Real RPi console baud timing / electrical levels through `RPI_CONSOLE`, and
  interactive use (`ssh` without a command, automatic PTY; also
  `ssh -t ... console`): no local echo of passwords and Ctrl-C reaches the Pi
  instead of terminating the local ssh client.
- Serial history on real hardware: Pi output produced while nobody is connected
  (e.g. a reboot) is still visible in the first seconds of a later `console`
  session; sustained Pi output while idle does not overflow the driver ring
  (`REQ-008-07/08`).
- Concurrent access on real hardware: a `console` bridge session to the Pi plus
  a parallel `status`/`fan` command keeps the bridge interactive within
  `NFR-000-07`; `restart`/`recovery` in the command slot restarts the Pi while
  the bridge session survives; a second `console` is refused with the
  `console kill` hint and `console kill` ends a forgotten session.
- Flash flow over the `PROG` header with a 3.3 V adapter (`EN←RTS`, `IO0←DTR`),
  `make flash` and `make monitor`.

## REQ-012-04 — Traceability and reporting (Must)

- Every requirement in `REQ-001` … `REQ-011` states its verification method
  ("QEMU test n" or "hardware checklist"); the mapping is kept in this document
  and kept up to date when tests change.
- Test output must name the requirement IDs it covers, so a failing test
  identifies the affected requirements.

## REQ-012-05 — Test robustness (Should)

- Tests must not depend on a specific host IP beyond QEMU's user-mode network
  configuration; the device IP is either fixed by the QEMU network arguments or
  discovered from the boot log.
- Tests must not require manual steps or interactive typing at all: every test
  action is an exec command (`REQ-005-02`), and tests clean up their flash image
  per run unless the test explicitly checks persistence.
- Timing assertions are generous enough for slow CI hosts (e.g. ≥5 s boot
  timeout), with longer timeouts only for the `scp`/rollback cases.
