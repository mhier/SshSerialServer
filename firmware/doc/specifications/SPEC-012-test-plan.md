# SPEC-012 - Test Plan (host unit tests + script tests + QEMU smoke tests)

**Classes:** none (test executables and the QEMU test harness)
**Synopsis:** the verification layers: Catch2 host unit tests for the pure
cores, pytest regression tests for the build/check helper scripts and pytest
QEMU smoke tests for the integrated firmware.
**Implements:** `REQ-012-01` ... `REQ-012-05`, `NFR-000-10`.
**Status:** Implemented (finalised 2026-12-29)

---

## Host unit tests (`firmware/test/host/`)

- Harness: **Catch2 v2.13.10**, single header, vendored at
  `test/host/catch.hpp` (2026-12-12 decision); built with the system g++
  (C++20) by a small standalone `test/host/CMakeLists.txt`. That file is
  **not** part of the firmware build - the `CMakeLists.txt` rule
  (`REQ-011-01`, `SPEC-001-01`) covers the IDF build only.
- No ESP-IDF anywhere: the include path is limited to the pure cores
  (`src/fan_core.hpp`, `src/keyring_core.hpp`, `src/history_core.hpp`,
  `src/rpi_seq.hpp`, the command-parser core, the help renderer and
  `header/util.hpp`); the build fails if an ESP-IDF header leaks into them
  (`NFR-000-08` portability).
- One test executable `host_tests`; every test case names the requirement IDs
  it covers (`REQ-012-04`). Exit code = pass/fail; runnable in seconds, in
  parallel with the QEMU suite.

### Test areas

| Area | Vectors | Covers |
|---|---|---|
| `fan_core` | proportional-only response; integral windup clamp (conditional integration); edge-interval to RPM/pulse-frequency conversions (both edges, period = 2 * interval, percent -> LEDC duty); tacho estimator (stable and unquantised at constant speed, jitter and duty-cycle asymmetry averaged, glitch filter, 500 ms timeout, gap restart); soft-start ramp (monotonic 0 -> operating point, exempt minimum, interruption by off/mode change/new setpoint/stall); stall FSM (detect -> duty 0 -> retry wait -> soft-start restart, unbounded; open-loop detect-but-no-action); clamps to the configured duty bounds (defaults 5...90) with applied-value reporting; setpoint bounds 100...5000 rejection; NVS setting record codec (round trip of the documented layout; wrong length, unknown version, invalid mode, and duty/setpoint outside the configured bounds rejected, the bounds themselves accepted) | `REQ-009-02/03/04/05/06/08` |
| `keyring_core` | authorized_keys line parsing for every accepted type (`ssh-ed25519`, `ssh-rsa`, `ecdsa-sha2-nistp256/384/521`); explicit rejection of `sk-*`, `ssh-dss` and malformed lines (bad base64, algorithm-string mismatch, bad inner length); fingerprint format (`SHA256:` + unpadded Base64); duplicate detection; NVS-blob encode/decode round trip | `REQ-004-02/03/04/07` |
| command parser | tokenising; case-insensitive verbs; whitespace tolerance; quote stripping for `key add`; length cap (`CONFIG_APP_SSH_CMD_MAX_LEN`) including over-long padded `console`/`serial` verbs rejected with the length error; `parse_uint` overflow rejection (above `INT32_MAX`, including the signed-multiply wrap cases); value-less sub-commands (`fan on`/`fan off`, `console kill`) rejecting extra arguments; `bootsel` forms (bare report, `recovery`/`normal`, unknown sub-command and extra argument rejected); an RSA-4096-length `key add` line within the cap; unknown verb/sub-command -> usage + non-zero status | `REQ-005-02/04/07`, `REQ-007-08` |
| `history_core` | LF-delimited lines (CR alone does not split); overflow drops oldest complete lines; over-long line keeps newest bytes; unterminated trailing line kept as-is; snapshot byte-exact and unlabelled | `REQ-008-07` |
| `ssh_help` | exact help text from non-NUL-terminated `string_view` context fields; PTY rendering identical with CRLF expansion; empty IP omits the address separator; bounded output chunks; over-long fields stay within the 1791 B unexpanded / 3582 B CRLF maximum | `REQ-005-01/06`, `REQ-003-04`, `NFR-000-06` |
| `rpi_seq` | restart/recovery transition order and timing on a fake clock (hard-off hold, off-wait, on-press, settle, BOOT_SEL release); single-sequence guard; sequence start overriding a previously asserted/released manual BOOT_SEL state (restart releases, recovery asserts then releases) | `REQ-007-02/03/04/08` |
| request classification | console request vs command request: exec `console`/`serial` (case-insensitive, whitespace tolerated) at and below the length cap, over-long padded `console`/`serial` at one byte over the cap as command requests, shell with PTY and shell without PTY, other exec commands, scp | `REQ-003-05`, `REQ-005-01`, `REQ-005-07`, `REQ-008-02` |

Subsystem refusal is not part of `classify_request()`: it happens in the SSH
channel-request callback (`channel_req_subsys_cb`, `SPEC-006`), so it is
integration-level and has no host-test vector. QEMU-03 asserts the refusal
(an `ssh -s ... sftp` request fails cleanly, the connection closes and the
device keeps serving, `REQ-003-04`).

## Script tests (`firmware/test/scripts/`)

- Harness: **pytest** with the managed interpreter (`SPEC-001-10` step 8),
  running from the `firmware/` working directory through the CTest test
  `script-tests` (`SPEC-001-10` step 9). No ESP-IDF environment is needed.
- `test_check_no_heap.py` covers the `check_no_heap.py` exemptions: the
  `heap-allow` marker is recognised only inside a `//` or block comment (not
  in a string literal), and reported line numbers are preserved across block
  comments, line comments and an unterminated block comment at EOF.
- `test_qemu_restart_logic.py` covers the restart/fallback logic of the QEMU
  harness without launching QEMU (reset-cause classification and the strict
  fallback re-wait reporting).

## QEMU smoke tests (`firmware/test/qemu/`)

- Harness: **pytest** driving `idf.py qemu` through a plain subprocess
  (`conftest.QemuDevice`): UART0 is read by a background pump thread into the
  run log and a line buffer, and the tests wait for regex line patterns. The
  pytest-embedded-qemu wiring was the other option (`REQ-012-01`); the plain
  harness was chosen because it needs no plugin-specific device API for the
  power cycle and the port forwarding.
- The ESP32 machine of Espressif's QEMU does not fully reset the emulated
  interrupt/timer state across a software reset: the second-stage bootloader
  intermittently stalls, and the boot after a software reset can crash in
  ESP-IDF startup (Guru Meditation) before app_main, crash-looping until the
  board is power-cycled. Only this emulated failure is recovered: when a boot
  that started from `rst:0xc (SW_CPU_RESET)` stalls, crashes or stays
  incomplete, the harness power-cycles the same flash image. `QemuDevice.reboot()`
  first waits strictly for the device's own reboot marker (a stale "boot
  complete" line of an earlier boot cannot match); a firmware that never
  restarts fails that wait and the power cycle never masks it.
  `wait_after_restart()` strictly awaits the expected line again on the
  fallback boot and reports its absence as an explicit fallback-boot failure
  with the fallback boot log. A completed fallback boot has already printed
  every boot-time line, so the re-wait is bounded by a 10 s settle timeout
  (`FALLBACK_SETTLE_TIMEOUT_S`) instead of the full restart timeout; the
  missing line still raises `FallbackBootMissed`. Ordinary tests do not catch
  that failure, so a firmware that never prints the expected line fails; only
  test_rollback catches it for the known emulator false rollback, after
  checking that the fallback boot really runs the rolled-back app0 image, and
  then retries the update. `test_rollback` also carries a wall-clock budget
  shorter than the 600 s CTest timeout, so an overloaded run reports its own
  failure (and stops QEMU) before CTest kills the test. A crashed first boot
  of an updated image also makes the bootloader roll back correctly (the
  image never marked itself valid): the fixture-based tests run on a
  rollback-disabled base image, while test_rollback exercises the rollback
  state machine with v1/v2r.
- Prerequisites: the ESP-IDF checkout and the tools directory the build
  resolves or installs itself (`SPEC-001-10`); QEMU is the `qemu-xtensa`
  `on_request` tool of that installation and is added by the build when it is
  missing. Neither has to be exported in the shell.
- Emulated features used: CPU, UART, NOR flash (+MMU), eFuse, RNG, AES/SHA,
  timers, LEDC, OpenCores Ethernet. Never relied on: Wi-Fi, GPIO matrix,
  GPIO edge interrupts, PCNT, RMT, I2C, I2S, SPI, USB (`REQ-012-01`).

### Test environment and entry points

- Entry points, all from the build directory: `make test` runs the host
  tests, the script tests and all QEMU test cases, `make host-tests` and
  `make qemu-tests` run one layer (`SPEC-001-10` step 9). Each QEMU test
  case is its own CTest test, with the fixture setup `qemu-images`; a case
  can be rerun alone with for
  example `ctest -R qemu-07-rollback`, and `ctest -j` runs cases in parallel.
  The QEMU CTest names are `qemu-01-boot-smoke`, `qemu-02-persistence`,
  `qemu-03-ssh-auth`, `qemu-04-key-commands`,
  `qemu-04-key-remove-parallel-console`,
  `qemu-04-key-clear-parallel-console`, `qemu-05-scp-ota`,
  `qemu-06-corrupt-image`, `qemu-07-rollback`,
  `qemu-09-bridge-round-trip`, `qemu-09-shell-console`,
  `qemu-09-bridge-input-before-escape`, `qemu-10-fan-setting`,
  `qemu-11-history-replay`, `qemu-11-history-disabled`,
  `qemu-12-concurrent-sessions`, `qemu-12-bridge-survives-sequence`,
  `qemu-12-command-waits`, `qemu-12-waiting-disconnect`,
  `qemu-12-scp-wait-reboot`, `qemu-12-reboot-ends-bridge`,
  `qemu-12-scp-wait-failed`, `qemu-12-scp-wait-aborted`,
  `qemu-12-connection-limit`, `qemu-12-stalled-handshake`,
  `qemu-12-handshake-deadline`, `qemu-12-source-handshake-limit`,
  `qemu-12-reconnect-rate-limit`, `qemu-12-source-admission-per-source`,
  `qemu-12-stalled-command`, `qemu-12-hostkey-regen-bridge`,
  `qemu-12-hostkey-regen-handshake`, `qemu-12-command-fifo`,
  `qemu-12-slot-freed-at-exit`, `qemu-12-queued-restart-reboot`,
  `qemu-13-console-slot`, `qemu-13-console-kill`,
  `qemu-13-console-kill-none`, `qemu-heap-stability`,
  `qemu-heap-concurrent`. One requirement test case can be split into
  several CTests (QEMU-04 has three, QEMU-09 has three, QEMU-11 has two,
  QEMU-12 has twenty, QEMU-13 has three; the table below keeps the
  requirement-level grouping).
  The setup test builds the shared key, images and base flash image once; the
  cases run with `QEMU_USE_PREBUILT=1` and do not write shared artefacts.
  `qemu-12-reconnect-rate-limit` and `qemu-12-source-admission-per-source`
  are marked `RUN_SERIAL` because their admission checks measure wall-clock
  rates against the configured source connection window (5000 ms in the
  QEMU images; the hardware default is 1000 ms), which a parallel run would
  skew.
- The interpreter is the managed one: `<build>/deps/pyvenv` with the pinned
  `pytest==9.2.0` (`SPEC-001-10` step 8). `-DFW_PYTEST_EXECUTABLE=...` replaces
  it, which is the escape hatch when no virtual environment can be created. A
  `pytest` found on `PATH` is not used implicitly, so the version the suite ran
  with is the version the build installed.
- No pytest plugin is needed: the harness drives `idf.py` through
  `subprocess` (`REQ-012-01`), so the plugin set of the virtual environment is
  irrelevant.
- CTest hands the suite the resolved values rather than the configuring shell:
  `IDF_PATH`, `IDF_TOOLS_PATH`, `IDF_PYTHON_ENV_PATH`, `PATH` with the
  exported toolchain and QEMU directories, and `LD_LIBRARY_PATH` with the
  tools directory's local libslirp copy when it exists (`SPEC-001-10` step 9).
  `make qemu-tests` therefore works in a shell without an ESP-IDF environment.
- The harness reads `IDF_PATH`, `IDF_TOOLS_PATH` and `FW_DEPS_DIR` from the
  environment and sources `<idf>/export.sh` before every `idf.py` and
  `esptool.py` call, and prepends the local libslirp copy itself. It passes
  `-G "Unix Makefiles"` and `FW_DEPS_DIR` on to the image builds, which
  therefore use the generator the project requires (`SPEC-001-10` step 6) and
  share the installed pytest environment instead of creating one per image.
  The tools
  directory must therefore be a complete installation that `idf_tools.py
  export` can describe - the property the build tests before it caches a
  candidate (`SPEC-001-10` step 4), and the reason a bare `~/.espressif`
  holding only the component cache is never handed to the suite.
- Working directory and artefacts are as before: `firmware/` is the CTest
  working directory, and the per-image builds and the ephemeral client key
  stay in `test/qemu/build/` and `test/qemu/run/` (accepted exceptions,
  `SPEC-001-10` step 12).

### Images and helpers

- All QEMU images override the source connection rate window to 5000 ms
  (`CONFIG_APP_SSH_SOURCE_CONNECTION_WINDOW_MS` in
  `sdkconfig.defaults.qemu`) for CPU-load stability; the hardware default
  stays 1000 ms. The two rate-limit tests derive their wait from this
  configured value.
- v1 = default build (`sdkconfig.defaults`).
- v1norollback = default build with
  `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=n`; the base flash image for the
  fixture-based tests so a QEMU soft-reset crash before the post-update boot
  marks the image valid cannot cause a false rollback (QEMU-07 covers the
  rollback state machine with v1/v2r).
- v2 = build with `FW_VERSION_OVERRIDE=v2-test` (`REQ-002-07`), so the version
  string differs and the running slot is provable.
- v2r = rollback-test image (`sdkconfig.defaults.qemu` +
  `CONFIG_APP_MARK_VALID_DISABLE=y`).
- nohist = build with `CONFIG_APP_RPI_HISTORY_ENABLE=n` (QEMU-11 blank start).
- conc = build with shortened power-sequence timings (`CONFIG_APP_PWR_*`:
  `CONFIG_APP_PWR_HARD_OFF_HOLD_MS=1000`, `CONFIG_APP_PWR_OFF_WAIT_MS=1000`,
  `CONFIG_APP_PWR_HOLD_MS=400`, `CONFIG_APP_PWR_SETTLE_MS=500`,
  `CONFIG_APP_BOOT_SEL_HOLD_MS=500`) for the concurrent-session cases
  (QEMU-12); `restart`/`recovery` still hold the command slot for seconds,
  short enough for the concurrent tests.
- Helper scripts merge a second image into the other OTA slot
  (`esptool.py merge_bin`, `parttool.py write_partition`) and produce the
  per-test flash image (`REQ-006-07`, `REQ-012-01`).
- QEMU start: the harness launches `qemu-system-xtensa` directly with the
  same arguments `idf.py qemu` would use (`-M esp32 -m 4M`, the flash image,
  a per-device eFuse copy, `-nographic -serial mon:stdio` and the user-mode
  OpenCores NIC with host forwarding of a free host port to guest port 22).
  Calling QEMU directly avoids an implicit make in a shared build directory,
  so several QEMU tests can run in parallel (`REQ-010-03`).
- Client keys: the `qemu-images` setup test generates an ephemeral Ed25519
  keypair with `ssh-keygen` into the run directory (a direct pytest run does
  this on demand per session); the test images are built with
  `CONFIG_APP_SSH_ROOT_KEY` = the generated public line. Every boot of a fresh
  flash image generates a new host key, and host ports are reused, so the
  harness does not pin the host identity
  (`-o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no`); the host
  key itself is covered by `hostkey fp` and the persistence test. No private
  key is ever committed (`SPEC-001-08`).
- Run log: the log file is appended across restarts and pytest runs. A test
  that counts lines marks its position first (`QemuDevice.log_mark` /
  `log_since`), so earlier boots or runs never contaminate the assertion (the
  heap loops rely on this).
- `qemu_uart_feed` is an exec command and therefore limited to
  `CONFIG_APP_SSH_CMD_MAX_LEN` bytes, hex-encoded; the bridge tests feed in
  240-byte chunks. `qemu_uart_tx` drains up to 64 pending stub TX bytes per
  call and replies `tx: <hex>`.
- Host precondition for the per-source admission test (`QEMU-12`): a distinct
  non-loopback local IPv4 address is required for the second QEMU source
  forward. Without one the test is skipped (`pytest.skip`); the skip is a
  coverage gap for the per-source handshake and connection-rate limits, not
  evidence that they are covered.
- Timing: boot timeout >= 5 s, longer only for scp/rollback and concurrent
  cases (`REQ-012-05`); fresh flash image per run unless the test checks
  persistence; no manual steps, no fixed host IP beyond the QEMU user-mode
  network (`REQ-012-05`).

### Test cases

| # | Test | Method / assertions | Covers |
|---|---|---|---|
| QEMU-01 | Boot smoke | fresh image: NVS init, LittleFS mount, host-key generation + fingerprint on UART0, SSH listening on the emulated Ethernet; boot log shows the warning-only fan setting marker before the UART history reader marker and `boot complete` after both (`REQ-002-01` steps 6-7) | `REQ-002-01/03/04`, `REQ-003-02`, `REQ-010-03` |
| QEMU-02 | Persistence | re-run QEMU on the **same** flash file: identical host-key fingerprint, NVS keys from QEMU-04 still present, fan setting (set before the restart, e.g. `fan duty 30`) read back unchanged | `REQ-002-03`, `REQ-003-02`, `REQ-004-04`, `REQ-009-06` |
| QEMU-03 | SSH auth (real client) | host `ssh` with the bootstrap key -> `help`, `status`, `fan`; wrong key rejected; `PreferredAuthentications=password`/`keyboard-interactive` refused; every former menu action answered by its exec command; `ssh -tt` pty-req accepted (no PTY allocation failure); subsystem request (`ssh -s ... sftp`) refused with failure and a clean close; exit statuses; exec command length boundary including over-long padded `console`/`serial` rejected as too long; `hostkey fp`/`hostkey regen` round trip | `REQ-003-03/04/06`, `REQ-005` |
| QEMU-04 | Key commands | log in with the only key -> `key remove <own>` and `key clear yes` **refused**; add an Ed25519 key -> log in with it -> remove the previously used key (allowed) -> the original key is rejected afterwards; with a parallel console session authenticated with key B, a command session authenticated with key A removes B (allowed), cannot remove A, and `key clear yes` removes B while keeping A | `REQ-004-05/06`, `REQ-003-05` |
| QEMU-05 | scp -> OTA | `scp` the v2 image -> OTA write, `set_boot_partition`, reboot into v2 (version `v2-test` read from UART0) | `REQ-006-01/02/03/04` |
| QEMU-06 | Corrupt image + wrong path | `scp` a truncated/garbage image -> `esp_ota_abort()`, v1 keeps running; `scp` to a path other than `/firmware.bin` -> rejected before any bytes are written | `REQ-006-01/03` |
| QEMU-07 | Rollback | boot v2r (`CONFIG_APP_MARK_VALID_DISABLE=y`, logged loudly) -> bootloader rolls back to v1 (rollback lines in the boot log); a false rollback on an emulator fallback boot is detected after the bounded 10 s settle re-wait and retried under a wall-clock budget below the CTest timeout | `REQ-006-04`, `REQ-002-05` |
| QEMU-08 | eFuse sanity (optional, not pass/fail) | `idf.py qemu efuse-burn ...` / `--efuse-file` - future secure-boot configuration only | out of scope (`REQ-001-04`) |
| QEMU-09 | Serial-bridge logic | first try `uart_set_loop_back()`; if the QEMU UART does not implement it, the stub transport (`CONFIG_APP_QEMU_TEST=y`) feeds the bridge via `qemu_uart_feed`; assert byte-exact round trip over the SSH channel (including Ctrl-C input), an interactive login (no exec command, PTY) opening the bridge, clean Ctrl-] termination, and input bytes before Ctrl-] in the same chunk ending the bridge cleanly without echo and reaching the stub UART2 TX (drained with `qemu_uart_tx`) | `REQ-003-04`, `REQ-005-01`, `REQ-008-02/04/06` |
| QEMU-10 | Fan mode + setting (`CONFIG_APP_FAN_ENABLE=n` build) | fresh image: `fan` reports `fan_mode: open`, `fan_duty_pct: 50`, `fan_setting_source: default`; `fan duty 30` -> restart -> `open`/`30`/`nvs`; `fan 900` -> restart -> `closed`/`fan_setpoint_rpm: 900`; `fan off` + restart -> the **stored** mode again; `fan duty 0` rejected; `fan duty 99` clamped to 90 with the applied value reported | `REQ-009-06/07` |
| QEMU-11 | Serial history replay | stub transport: feed synthetic Pi bytes **before** any session exists -> `console` -> the fed bytes arrive first (byte-exact, unlabelled), then live bytes; feed more than the buffer holds -> only the newest lines are replayed; `CONFIG_APP_RPI_HISTORY_ENABLE=n` build -> `console` starts blank | `REQ-008-07/08` |
| QEMU-12 | Concurrent sessions | a `console` bridge session (stub transport, as in tests 9/11) stays active while a second SSH connection runs `status`, `fan` and `bootsel`: the commands succeed, `status` reports `sessions: 2` and `console_session: active`, the bridge stream stays byte-exact; the bridge survives a `restart`/`recovery` sequence in the command slot (shortened QEMU timings); a command arriving while the sequence runs waits and then succeeds (FIFO order for two queued commands); a waiting client that disconnects before admission is released without running its command and its entry is freed; a second `scp` waiting while the first commits ends with the reboot, while a first upload that fails or is aborted lets the waiting upload proceed; `reboot` in the command slot ends the bridge session and restarts the device, and a command queued behind a committing upload is not admitted while the reboot is pending; the four-entry table refuses a fifth connection with a log line while active sessions continue, and a stalled handshake or stalled command session leaves the other slot running; the per-source handshake cap and connection-rate limit reject a flooded source while a second source is admitted independently; `hostkey regen` during an active bridge or an in-progress handshake leaves existing sessions undisturbed and the handshake completes with the old or new key consistently; a queued command starts as soon as the exit status is sent, not after the 2 s closing drain | `REQ-003-02/05`, `REQ-002-06`, `REQ-007-04`, `REQ-005-05`, `REQ-006-04/06` |
| QEMU-13 | Console slot contention | a second `console` request while a bridge is active is refused actively (non-zero exit status, message naming `console kill`) and the active bridge keeps working; `console kill` ends the active session and frees the slot; a new `console` connects afterwards; `console kill` with no active bridge exits 0 and reports that none was active; `status` reports `console_session` and `sessions` correctly (`none`/1 vs `active`/2) | `REQ-003-05`, `REQ-008-02/04`, `REQ-005-02/05` |
| Heap loop | Session stability | repeated connect/disconnect, then an aborted scp; every session end logs the free heap after the session released its buffers, and the current run's figures must not drift (a leak, or heap not recovered after the aborted transfer, fails) | `REQ-003-07`, `NFR-000-06` |
| Concurrent heap loop | Concurrent session stability | a console bridge session stays active while command sessions connect and disconnect repeatedly (including `status`/`fan` and an aborted scp); every session end log is read with log marks, the figures must not drift, and after the bridge ends the free heap is back at the same baseline as before the bridge started | `REQ-003-05`, `REQ-003-07`, `NFR-000-06` |

Mandatory pass/fail gate: QEMU-01...07, QEMU-09...13 and both heap loops.
QEMU-08 is optional (`REQ-012-02`).

The concurrent cases QEMU-12/13 and the concurrent heap loop run two `ssh`
clients as separate subprocesses against the same device, with their own
channel streams and log marks so the assertions of the two sessions do not
contaminate each other.

Review-gap coverage added: parallel console key lockout (QEMU-04); a waiting
upload behind a failed or aborted upload, connection-limit refusal,
stalled-session isolation, per-source admission limits checked from two
source addresses when the host provides a distinct non-loopback local IPv4
address (otherwise the test is skipped and the per-source limits remain a
coverage gap, see above), host-key regeneration during a parallel handshake and
active sessions, FIFO admission order, release of the command slot at the
exit status, blocked admission while a reboot is pending and release of a
waiting client that disconnects before admission (QEMU-12); input before the
escape in the same chunk asserted to reach UART2 (QEMU-09); and the
subsystem-refusal assertion in QEMU-03 (see Host unit tests).

Manual BOOT_SEL control (`REQ-007-08`): QEMU-12 exercises the command path
only (the command succeeds and reports the state); the electrical BOOT_SEL
levels are not emulated (`REQ-012-01`) and are verified by the hardware
checklist (`REQ-012-03`).

## Traceability and reporting (`REQ-012-04`)

- Every test case names the requirement IDs it covers; the mapping is kept in
  `REQ-012` and updated when tests change.
- A failing test therefore identifies the affected requirements directly.
- Hardware-only items (Wi-Fi, RPi GPIO behaviour, fan PWM/tacho, real scp
  over Wi-Fi, console electrical levels, real-history overflow, concurrent
  access on real hardware, flash flow) are the checklist in `REQ-012-03`,
  recorded in `firmware/README.md`.
- Hardware checklist item for concurrent access (`REQ-003-05`, `REQ-012-03`):
  a `console` bridge session plus a parallel `status`/`fan` command keeps the
  bridge interactive within `NFR-000-07`; `restart`/`recovery` in the command
  slot restarts the Pi while the bridge session survives; a second `console`
  is refused with the `console kill` hint and `console kill` ends a forgotten
  session.
- Hardware checklist item for manual BOOT_SEL control (`REQ-007-08`,
  `REQ-012-03`): `bootsel recovery` / `bootsel normal` change the BOOT_SEL
  level without a power pulse; bare `bootsel` reports `bootsel: recovery` /
  `bootsel: normal`; transitions are logged with timestamps on UART0; with
  BOOT_SEL in recovery a graceful Pi reboot (`shutdown -r now` on the Pi
  console) enters the recovery bootloader and with normal it returns to the
  normal OS; after an ESP32 reset BOOT_SEL is released; `restart`/`recovery`
  override the manual state.
