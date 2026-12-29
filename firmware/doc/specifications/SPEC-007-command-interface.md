# SPEC-007 - ssh_commands + ssh_help (command interface)

**Classes:** `SshCommands`, `SshHelp`
**Synopsis:** the exec-command parser/dispatcher and the single generated help
text; this document is the authoritative command/protocol reference.
**Implements:** `REQ-005-01` ... `REQ-005-07`, command surfaces of `REQ-004-05`,
`REQ-009-06`, `REQ-003-02`, `REQ-007-08`.
**Status:** Changed (2026-12-28)

---

## Object lifecycle

Both are static: the command table, the parser (pure functions over a static
command buffer of `CONFIG_APP_SSH_CMD_MAX_LEN` bytes) and the help generator
hold no runtime state beyond that buffer. The `console` command's bridge is
the only long-running action and lives in `serial_bridge` (SPEC-010). The
`bootsel` command adds no command-layer state: the BOOT_SEL level and its
runtime-only mirror live in `rpi_control` (SPEC-009), so an ESP32 reset
releases the line (`REQ-007-08`).

## Dependencies

- Internal: `util` (tokenising, `Result`), `keyring`, `hostkey`, `fan`,
  `rpi_control`, `serial_bridge`, `config`; `ssh_server` supplies the channel
  abstraction. `ssh_help` reads the same command table as `ssh_commands`
  (help cannot drift from the command set, `REQ-005-06`).
- The parser/dispatch core is ESP-IDF-free (host-testable): commands act
  through a small `SshChannel` abstraction
  (`write_stdout`, `write_stderr`, `is_eof`) implemented over the wolfSSH
  channel by `ssh_server`.

## Public interface description

`header/ssh_commands.hpp`:

- `int ssh_commands_dispatch(std::string_view command, SshChannel &ch)` -
  parse and dispatch one exec command; returns the SSH exit status
  (`REQ-005-04`).

`header/ssh_help.hpp`:

- `void ssh_help_render(SshChannel &ch, const HelpContext &ctx)` - banner +
  help text + the exact `scp` line for the current port/user/hostname + the
  host-key verification hint (`REQ-005-06`); `HelpContext` carries hostname,
  version, IP, port, user.

## Command table (the reference)

One static table drives both dispatch and help generation. Verb matching is
case-insensitive; surrounding/repeated whitespace is tolerated
(`REQ-005-02`).

| Verb (aliases) | Argument | Effect | Exit status | Spec |
|---|---|---|---|---|
| `console` (`serial`) | none | replay history, then bridge UART2 <-> channel until escape/EOF (`REQ-008`); interactive login (`ssh ...` without a command) also runs this bridge automatically with a PTY; the exec command needs `-t` for the same raw terminal (no local password echo, Ctrl-C forwarded) | 0 on clean end | SPEC-010 |
| `restart` | none | RPi power cycle (`REQ-007-02`) | 0; non-zero on GPIO error | SPEC-009 |
| `recovery` | none | RPi recovery boot, power-cycle form (`REQ-007-03`) | 0; non-zero on GPIO error | SPEC-009 |
| `bootsel recovery` / `bootsel normal` | mandatory `recovery` or `normal` | assert (drive low) / release (drive high) BOOT_SEL immediately; no `RPI_PWR` action, no reboot; reply `bootsel: <resulting state>`; runtime-only; refused while a power sequence is active; `restart`/`recovery` override the manual state (`REQ-007-08`) | 0; non-zero when unavailable or a sequence is active | SPEC-009 |
| `bootsel` | none | report the current BOOT_SEL state as `bootsel: recovery` (asserted) or `bootsel: normal` (released) (`REQ-007-08`) | 0; non-zero when `rpi_control` is unavailable | SPEC-009 |
| `status` | none | `key: value` lines per `REQ-005-05` (no `mdns` field) | 0 | below |
| `fan` | none | print stored setting + live state (`REQ-009-06`) | 0 | SPEC-011 |
| `fan <rpm>` / `fan auto [<rpm>]` | optional RPM | closed loop, given or stored setpoint; persisted; out of 100...5000 (Kconfig bounds) rejected | 0 / non-zero | SPEC-011 |
| `fan duty <pct>` / `fan open [<pct>]` | optional integer percent | open loop fixed duty; persisted; clamped to 5...90 with the applied value reported; `duty 0` rejected (use `fan off`) | 0 / non-zero | SPEC-011 |
| `fan on` | none | re-enable drive from the stored setting (not persisted) | 0 | SPEC-011 |
| `fan off` | none | duty 0, drive stopped (runtime only, never persisted) | 0 | SPEC-011 |
| `key list` | none | index / origin / type / comment / `SHA256:` table (`REQ-004-05`) | 0 | SPEC-005 |
| `key add <line>` | rest of command = authorized_keys line | validate, reject duplicates, store; surrounding quotes stripped (ssh CLI quoting) | 0 / non-zero with reason | SPEC-005 |
| `key remove <index or SHA256:fp>` | index or fingerprint | remove any key; refuse the session's own key (`REQ-004-06`) | 0 / non-zero | SPEC-005 |
| `key clear yes` | mandatory `yes` | remove all except the session key | 0 / non-zero | SPEC-005 |
| `hostkey fp` | none | print the host-key SHA256 fingerprint (`REQ-003-02`) | 0 | SPEC-004 |
| `hostkey regen` | none | rotate the host key, warn about `known_hosts` | 0 | SPEC-004 |
| `reboot` | none | reply, close the channel with status 0, then the SSH task calls `esp_restart()` once the session is released | 0 | SPEC-002, SPEC-006 |
| `exit` / `quit` | none | no-op, close cleanly with 0 (`REQ-005-01`) | 0 | - |
| `help` / `?` / empty | none | the help text (`REQ-005-01`, `REQ-005-06`) | 0 | below |
| `qemu_uart_feed <hex>` | hex bytes | QEMU-test-only stub transport feed (SPEC-010); compiled only under `CONFIG_APP_QEMU_TEST`, active state logged loudly at boot (`REQ-010-06`) | 0 | SPEC-010 |

Coverage proof: every former menu entry has a row above (`REQ-005-03`); no
command is reachable by any other route (no UART keys, no HTTP, no menu,
`REQ-005-02`).

## Parser rules (`REQ-005-02`, `REQ-005-07`)

- Command length bounded by `CONFIG_APP_SSH_CMD_MAX_LEN` (default 1024 B);
  an over-long command is rejected with a clear error, never overflowing.
- Value-less sub-commands (`fan on`/`fan off`, `key list`) reject extra
  arguments like every other sub-command.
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
- All handlers are non-blocking with respect to the SSH task except
  `console` (documented long-running, escape + socket servicing) and
  `restart`/`recovery`, which wait bounded on the `rpi_control` sequence
  handle in 10 ms steps, feeding the watchdog and checking channel EOF
  (`REQ-007-04`).

## `status` output (`REQ-005-05`)

Pure `key: value` lines, one per line, no headers (2026-12-12 decision), so
`ssh ... status | grep '^fan_rpm:'` works:

`version`, `build`, `uptime_s`, `reset_reason`, `net_backend`, `ip`,
`hostname`, `rssi` (WiFi) or `eth_link` (QEMU/Ethernet), `fan_mode`,
`fan_state`, `fan_duty_pct`, `fan_setpoint_rpm` (closed loop only),
`fan_setting_source`, `fan_rpm`, `fan_tacho_hz`, `keys`, `sessions`,
`ota_slot`, `ota_state`, `postmortem`.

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
`ssh` invocation form, the hint that `ssh` without a command opens the
interactive console, every command with a one-line description in table
order, the exact `scp` command line for the current port/user/hostname with
the validated/rejected notes, and the hint to verify the host key via
`hostkey fp` out of band. The literal banner/help wording is fixed by
`REQ-005-01`/`REQ-005-06`; the generator must reproduce it. In particular
the single line `bootsel recovery|normal` follows `recovery` and precedes
`status`; the bare reporting form is the same verb without a sub-command and
has no separate help line (`REQ-005-01`).

## Tests

- Host (`SPEC-012`): tokenising, case-insensitive verbs, whitespace
  tolerance, quote stripping for `key add`, length cap, unknown sub-command,
  `bootsel` forms (bare report, `recovery`/`normal`, unknown sub-command and
  extra argument rejected).
- QEMU-03 (help output, `status`, exit statuses, every former menu action in
  exec form, pty-req accepted with `ssh -tt`), QEMU-04 (key commands), QEMU-10
  (fan commands). `bootsel` has no QEMU case (GPIO matrix not emulated) and
  is a hardware-checklist item (`REQ-007-08`, `REQ-012-03`).
