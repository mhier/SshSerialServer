# SPEC-007 - ssh_commands + ssh_help (command interface)

**Classes:** `SshCommands`, `SshHelp`
**Synopsis:** the exec-command parser/dispatcher and the single generated help
text; this document is the authoritative command/protocol reference.
**Implements:** `REQ-005-01` ... `REQ-005-07`, command surfaces of `REQ-004-05`,
`REQ-009-06`, `REQ-003-02`, `REQ-007-08`, `REQ-003-05`, `REQ-008-04`.
**Status:** Implemented (finalised 2026-12-29)

---

## Object lifecycle

Both are static: the command table, the parser (pure functions over a static
command buffer of `CONFIG_APP_SSH_CMD_MAX_LEN` bytes) and the help generator
hold no runtime state beyond that buffer. All commands run in the command
slot inside the single SSH task (`SPEC-006`), one command at a time; the
module-scope reply buffer is therefore single-caller safe. The
`console` bridge is started and stepped by the SSH event loop in the console
slot and lives in `serial_bridge` (SPEC-010); `console kill` and `status`
reach it through `serial_bridge`'s `console_session_kill()` and
`console_session_active()`. The `bootsel` command adds no command-layer state:
the BOOT_SEL level and its runtime-only mirror live in `rpi_control`
(SPEC-009), so an ESP32 reset releases the line (`REQ-007-08`). Per-session
state (the authenticated key fingerprint, the RPi `SequenceHandle` while a
command waits) lives in the SSH connection entry, not in this module.

## Dependencies

- Internal: `util` (tokenising, `Result`), `keyring`, `hostkey`, `fan`,
  `rpi_control`, `serial_bridge`, `config`; `ssh_server` supplies the channel
  abstraction. `ssh_help` renders its help entries from the static command
  table, which centralises the help text only; parsing and dispatch are
  separate and must be kept synchronised manually with the table
  (`REQ-005-06`).
- The parser/dispatch core is ESP-IDF-free (host-testable): commands act
  through a small `SshChannel` abstraction (`write_stdout`, `write_stderr`,
  `is_eof`, `is_closed`, `read_input`, `stdout_room`) implemented over the
  wolfSSH channel by `ssh_server` (`header/util.hpp`). `is_eof()` is the peer
  half-close (the bridge ends on it); `is_closed()` means the peer closed the
  channel or the connection is dead and is what a command or sequence step
  checks for a gone client; `stdout_room()` is the non-blocking staging
  contract (bytes the session's staging buffer still accepts).

## Public interface description

`header/ssh_commands.hpp`:

- `struct CommandOutcome { int exit_status; bool done; bool reboot_pending; }`
  - result of one command step.
- `CommandOutcome ssh_commands_start(std::string_view command, SshChannel
  &ch, std::string_view session_fingerprint, CommandState &state)` - parse
  and dispatch one exec command for the executing (command-slot) session;
  `session_fingerprint` is that session's own key (`REQ-004-06`) and replaces
  the module-global fingerprint. Immediate commands return `done = true` with
  the SSH exit status (`REQ-005-04`); `restart`/`recovery` start the RPi
  sequence, store the `SequenceHandle` in `state` and return `done = false`;
  `reboot` sets `reboot_pending` (`REQ-003-05`).
- `CommandOutcome ssh_commands_step(CommandState &state, SshChannel &ch)` -
  advance a pending command (poll the sequence handle, check that the channel
  is closed via `is_closed()`, not the half-close `is_eof()`) and return
  `done = true` with the reply and exit status when the sequence ends or the
  client is gone; called by the SSH event loop on its 10 ms tick
  (`REQ-007-04`).
- `CommandState` - public plain-data per-connection state (the stored
  `SequenceHandle`, `sequence_kind` and `waiting_sequence`), not opaque,
  placed in the SSH connection entry; no heap.
- `ssh_commands_reboot_pending()` and `ssh_commands_set_session_fingerprint()`
  are removed; the flag travels in `CommandOutcome` and the fingerprint in the
  call.

`header/ssh_help.hpp`:

- `void ssh_help_render(SshChannel &ch, const HelpContext &ctx)` - banner +
  help text (including the `console kill` row whose description carries the
  one-console-session note) + the exact `scp` line for the current
  port/user/hostname + the host-key verification hint (`REQ-005-06`);
  `HelpContext` carries hostname, version, IP, port, user. Its `string_view`
  fields are length-delimited and need not be NUL-terminated; only IP may be
  empty. The renderer streams bounded chunks (128 B stack buffer) into the
  session's staging buffer (`SPEC-006`) with no module-scope scratch buffer
  and no full-text copy, applying PTY CRLF expansion while streaming and
  capping the unexpanded text at 1791 B (at most 3582 B with CRLF).

## Command table (the reference)

One static table centralises the help entries only; it does not drive parsing
or dispatch, which must be kept synchronised manually with it. Verb matching
is case-insensitive; surrounding/repeated whitespace is tolerated
(`REQ-005-02`).

| Verb (aliases) | Argument | Effect | Exit status | Spec |
|---|---|---|---|---|
| `console` (`serial`) | none | claim the exclusive console slot, replay history, then bridge UART2 <-> channel until escape/peer half-close (`is_eof()`)/disconnect/`console kill` (`REQ-008`); interactive login (`ssh ...` without a command) also runs this bridge automatically with a PTY; the exec command needs `-t` for the same raw terminal (no local password echo, Ctrl-C forwarded); while the console slot is occupied the request is refused with an error naming `console kill` and a non-zero status (`REQ-003-05`) | 0 on clean end; non-zero when refused | SPEC-010 |
| `console kill` (`serial kill`) | none | terminate the active console bridge session and free the console slot; reply reports whether a session was terminated (`console session terminated` / `no active console session`); same-task flag, ended by the bridge step (`REQ-003-05`, `REQ-008-04`) | 0 in both cases | SPEC-010 |
| `restart` | none | RPi power cycle (`REQ-007-02`); holds the command slot for the sequence duration and is stepped by the event loop | 0; non-zero on GPIO error | SPEC-009 |
| `recovery` | none | RPi recovery boot, power-cycle form (`REQ-007-03`); holds the command slot and is stepped like `restart` | 0; non-zero on GPIO error | SPEC-009 |
| `bootsel recovery` / `bootsel normal` | mandatory `recovery` or `normal` | assert (drive low) / release (drive high) BOOT_SEL immediately; no `RPI_PWR` action, no reboot; reply `bootsel: <resulting state>`; runtime-only; refused while a power sequence is active; `restart`/`recovery` override the manual state (`REQ-007-08`) | 0; non-zero when unavailable or a sequence is active | SPEC-009 |
| `bootsel` | none | report the current BOOT_SEL state as `bootsel: recovery` (asserted) or `bootsel: normal` (released) (`REQ-007-08`) | 0; non-zero when `rpi_control` is unavailable | SPEC-009 |
| `status` | none | `key: value` lines per `REQ-005-05` (no `mdns` field) | 0 | below |
| `fan` | none | print stored setting + live state (`REQ-009-06`), with `fan_duty_pct` as the live commanded duty and `fan_setting_duty_pct` as the stored open-loop target (same meanings as in `status`) | 0 | SPEC-011 |
| `fan <rpm>` / `fan auto [<rpm>]` | optional RPM | closed loop, given or stored setpoint; persisted; out of 100...5000 (Kconfig bounds) rejected | 0 / non-zero | SPEC-011 |
| `fan duty <pct>` / `fan open [<pct>]` | optional integer percent | open loop fixed duty; persisted; clamped to `CONFIG_APP_FAN_DUTY_MIN/MAX` (defaults 5...90) with the applied value reported; `duty 0` rejected (use `fan off`) | 0 / non-zero | SPEC-011 |
| `fan on` | none | re-enable drive from the stored setting (not persisted) | 0 | SPEC-011 |
| `fan off` | none | duty 0, drive stopped (runtime only, never persisted); non-zero when the duty update fails or is deferred (drive still disabled and retried) | 0 / non-zero | SPEC-011 |
| `key list` | none | index / origin / type / comment / `SHA256:` table (`REQ-004-05`) | 0 | SPEC-005 |
| `key add <line>` | rest of command = authorized_keys line | validate, reject duplicates, store; surrounding quotes stripped (ssh CLI quoting) | 0 / non-zero with reason | SPEC-005 |
| `key remove <index or SHA256:fp>` | index or fingerprint | remove any key; refuse the session's own key (`REQ-004-06`) | 0 / non-zero | SPEC-005 |
| `key clear yes` | mandatory `yes` | remove all except the session key | 0 / non-zero | SPEC-005 |
| `hostkey fp` | none | print the host-key SHA256 fingerprint (`REQ-003-02`) | 0 | SPEC-004 |
| `hostkey regen` | none | rotate the host key, warn about `known_hosts`; a key that could not be persisted stays live as an ephemeral key | 0; non-zero when generation or persistence fails | SPEC-004 |
| `reboot` | none | reply, close the channel with status 0, then the SSH task ends all other sessions (console bridge, waiting commands) and calls `esp_restart()` once the session is released | 0 | SPEC-002, SPEC-006 |
| `exit` / `quit` | none | no-op, close cleanly with 0 (`REQ-005-01`) | 0 | - |
| `help` / `?` / empty | none | the help text (`REQ-005-01`, `REQ-005-06`) | 0 | below |
| `qemu_uart_feed <hex>` | hex bytes | QEMU-test-only stub transport feed (SPEC-010); compiled only under `CONFIG_APP_QEMU_TEST`, active state logged loudly at boot (`REQ-010-06`) | 0 | SPEC-010 |
| `qemu_uart_tx` | none | QEMU-test-only drain of up to 64 pending stub transport TX bytes as `tx: <hex>` (SPEC-010); compiled only under `CONFIG_APP_QEMU_TEST` | 0 | SPEC-010 |

Coverage proof: every former menu entry has a row above (`REQ-005-03`); no
command is reachable by any other route (no UART keys, no HTTP, no menu,
`REQ-005-02`).

Request classification (pure helper in `ssh_commands_core`, host-tested): a
console request is a shell request with a PTY or an exec `console`/`serial`;
every other exec command, a shell request without a PTY (help text) and an
scp upload are command requests. The `CONFIG_APP_SSH_CMD_MAX_LEN` bound is
enforced before classification: an exec command longer than the cap is a
command request (never the bridge), so even a padded bare `console`/`serial`
reaches the parser and is rejected as too long. The SSH server uses the
classification to claim the console slot or to queue for the command slot
(`SPEC-006`); `ssh_commands_start()` is never called for a console request.
Subsystem requests are refused by the SSH channel-request callback before
classification (integration-level, not part of `classify_request()`; see
`SPEC-006` and `SPEC-012`).

## Parser rules (`REQ-005-02`, `REQ-005-07`)

- Command length bounded by `CONFIG_APP_SSH_CMD_MAX_LEN` (default 1024 B);
  an over-long command is rejected with a clear error, never overflowing. The
  bound is enforced before request classification and at the session command
  buffer, which keeps one byte beyond the cap so an over-long padded verb is
  rejected by the parser instead of being truncated into a valid command.
- Value-less sub-commands (`fan on`/`fan off`, `key list`, `console kill` /
  `serial kill`) reject extra arguments like every other sub-command.
- `console kill` (also accepted via the `serial` alias as `serial kill`)
  takes no argument; an extra argument is rejected with usage on the
  stderr-equivalent and a non-zero exit status.
- `bootsel` takes no argument (report) or exactly one sub-command, `recovery`
  or `normal` (case-insensitive like every sub-command); any other
  sub-command or an extra argument is rejected with
  `usage: bootsel [recovery|normal]` on the stderr-equivalent and a non-zero
  exit status.
- Unknown verb or sub-command: usage on the stderr-equivalent (SSH extended
  data) + non-zero exit status.
- `key add` takes the remainder of the command verbatim as the line; a
  surrounding single/double quote pair is stripped so the normal
  `ssh host "key add 'ssh-ed25519 AAAA... c'"` form works.
- A rejected action closes the channel cleanly with non-zero status and does
  not affect later sessions.
- All handlers are non-blocking with respect to the SSH task: a command
  completes in one event-loop step, except `restart`/`recovery`, which return
  pending and are stepped in 10 ms ticks while polling the `rpi_control`
  sequence handle (checking that the channel is closed via `is_closed()`, not
  the half-close `is_eof()`; the event loop feeds the watchdog,
  `REQ-007-04`). A running command occupies only the command slot and never
  blocks or disturbs a parallel console bridge session (`REQ-003-05`). The
  bridge is the documented long-running action, stepped by the SSH event loop
  with escape, `console kill` and a keep-alive that still services the socket
  (`SPEC-010`).
- Key commands run only in the command slot and receive the executing
  session's own key fingerprint per call: a parallel console session's key is
  not protected (`REQ-004-06`).

## `status` output (`REQ-005-05`)

Pure `key: value` lines, one per line, no headers (2026-12-12 decision), so
`ssh ... status | grep '^fan_rpm:'` works:

`version`, `build`, `uptime_s`, `reset_reason`, `net_backend`, `ip`,
`hostname`, `rssi` (WiFi) or `eth_link` (QEMU/Ethernet), `wifi_retry` (WiFi
only), `fan_mode`, `fan_state`, `fan_duty_pct`, `fan_setting_duty_pct` (open
loop only), `fan_setpoint_rpm` (closed loop only), `fan_setting_source`,
`fan_rpm`, `fan_tacho_hz`, `keys`, `sessions`, `console_session`, `ota_slot`,
`ota_state`, `postmortem`.

- `fan_duty_pct`: the live commanded duty from `FanLiveState`; both `status`
  and `fan` report it with this meaning (0 when the drive is stopped, the
  ramped or closed-loop duty while running).
- `fan_setting_duty_pct`: the stored open-loop target duty from `FanSetting`
  in open loop only; both `status` and `fan` report it with this meaning. In
  closed loop the stored parameter is `fan_setpoint_rpm` instead.

- `sessions`: the active session count: 1 for the command session running
  `status` plus 1 when the console slot is active (`console_session: none`
  -> 1, `console_session: active` -> 2); waiting connections are not
  sessions.
- `console_session`: `active` while the console bridge slot is occupied,
  otherwise `none`, from `console_session_active()` (`SPEC-010`).
- `wifi_retry`: WiFi only (`net_backend: wifi`): `pending` while no IP is held
  and a reconnect attempt is armed or waiting to be rearmed, otherwise `idle`,
  from `LinkInfo::retry_pending` (`SPEC-003`).

`postmortem: none` when no task-watchdog post-mortem record is stored
(`REQ-002-06`); otherwise `postmortem: present` followed by the record fields:
`postmortem_uptime_s`, `postmortem_failed_cores` (`0x` bitmask, bit 0 = CPU 0),
`postmortem_running_core0`, `postmortem_running_core1` and one
`postmortem_task<n>` line per task that did not reset the watchdog, as
`<task> (CPU 0|1|0/1)`. Presenting the record clears it, so a later `status`
reports `postmortem: none` and the next crash stores fresh data.

## `bootsel` output and state (`REQ-007-08`)

- `bootsel` prints one `key: value` line, `bootsel: recovery` when
  `RPI_BOOT_SEL` is asserted (driven low) or `bootsel: normal` when released
  (driven high), and exits with status 0.
- `bootsel recovery` / `bootsel normal` apply the requested level immediately
  (one GPIO write, no power pulse, no reboot), then print the resulting
  `bootsel: ...` line with exit status 0. An idempotent request that leaves
  the level unchanged is accepted and prints the same line.
- The state is runtime-only: it is not persisted in NVS and is released by
  `rpi_control_init()` at every ESP32 reset (`REQ-007-01`, `REQ-007-08`).
  `status` is unchanged (`REQ-005-05`); the bare `bootsel` command is the
  query interface for this state.
- A manual change is refused with an error on the stderr-equivalent and a
  non-zero status while a `restart`/`recovery` power sequence is active: a
  sequence can continue in the background after a client disconnect
  (`REQ-007-04`) and owns BOOT_SEL until it finishes. The sequences override
  any manual state (`restart` ensures released; `recovery` asserts and then
  releases it); the bare `bootsel` query reports the current level.
- If `rpi_control` is unavailable (initialisation failed), all three forms
  answer with the same unavailable error as `restart`/`recovery` and exit
  non-zero.

## Help text (`REQ-005-01`, `REQ-005-06`)

Generated from the command table: the banner (hostname, version, IP) and the
`ssh` invocation form, the interactivity hint of the `REQ-005-01` block
(`Run ssh without a command for the interactive console (no -t needed).`),
every command with a one-line description in table order, the exact `scp`
command line for the current port/user/hostname with the validated/rejected
notes, and the hint to verify the host key via `hostkey fp` out of band. The
literal banner/help wording is fixed by `REQ-005-01`/`REQ-005-06`; the
generator must reproduce it. In particular the line `console kill` follows
`console | serial` and precedes `restart`, the single line
`bootsel recovery|normal` follows `recovery` and precedes `status`; the bare
reporting form is the same verb without a sub-command and has no separate
help line (`REQ-005-01`). The note that only one console session exists at a
time is conveyed by the `console kill` row description (`terminate an active
console session (one console session at a time)`); there is no separate help
line for it (`REQ-005-06`).

Rendering is length-aware over the `HelpContext` views, streams bounded chunks
into the session's output staging buffer (no static help scratch buffer, no
extra full copy) and keeps the former maximum output: at most 1791 bytes of
unexpanded text and at most 3582 bytes with PTY CRLF expansion, which fits the
4096 B staging buffer (`SPEC-006`). A segment that does not fit the remaining
budget is omitted as a whole.

User documentation: the implementation must update `firmware/README.md` with
the command reference including `console kill`, the `status` fields
`sessions`/`console_session`, the parallel-session behaviour and the
limitation text of `SPEC-006`.

## Tests

- Host (`SPEC-012`): tokenising, case-insensitive verbs, whitespace
  tolerance, quote stripping for `key add`, length cap, unknown sub-command,
  `console kill` argument rejection, `bootsel` forms (bare report,
  `recovery`/`normal`, unknown sub-command and extra argument rejected),
  request classification (console vs command, shell with/without PTY, scp).
- QEMU-03 (help output, `status`, exit statuses, every former menu action in
  exec form, pty-req accepted with `ssh -tt`), QEMU-04 (key commands), QEMU-10
  (fan commands), QEMU-12/13 (parallel commands including `bootsel` command
  path, `console kill`, `status` session fields). QEMU-12 exercises the
  `bootsel` command path only (the command succeeds and reports the state);
  the electrical BOOT_SEL level is a hardware-checklist item (`REQ-007-08`,
  `REQ-012-03`).
