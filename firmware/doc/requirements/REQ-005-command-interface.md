# REQ-005 — Command Interface (Exec Commands and Help)

**Category:** User interface / CLI
**Status:** Changed (2026-12-29)

**Changed (2026-12-29):** added `console kill` (`REQ-003-05`, `REQ-008-04`);
`sessions` in `status` reports the active session count and `console_session`
the bridge state; commands run in parallel to a console bridge session.

**Changed (2026-12-28):** added `bootsel recovery|normal` for manual BOOT_SEL
control (`REQ-007-08`).

> **Scope change (2026-11-07):** the numbered interactive menu was removed. The
> **exec command interface is the only user interface** for commands. An
> interactive login (`ssh <user>@<device>` without an exec command and with a
> PTY) opens the Raspberry Pi console bridge; the help text is printed by the
> `help` command (or by a shell request without a PTY). Every former menu entry
> is covered by an exec command (see `REQ-005-03`).

---

## REQ-005-01 - Interactive login opens the console; help is a command (Must)

An interactive/shell request with a PTY (a plain `ssh <user>@<device>`): the
client requests a PTY automatically, so the local terminal is raw and the
session bridges the Raspberry Pi console (same as `console`, `REQ-008-02`);
no `-t` option is needed. A shell request without a PTY (non-interactive
script) prints the banner and help text and closes with status 0, and the
`help` / `?` command prints the same text at any time:

```
ESP32 Serial Console — <hostname> <version>  <ip>

Commands (run with: ssh -p <port> <user>@<host> "<command>")
Run ssh without a command for the interactive console (no -t needed).
  console | serial            connect to the Raspberry-Pi serial console (or run ssh without a command)
  console kill                terminate an active console session (one console session at a time)
  restart                     restart the Raspberry Pi
  recovery                    restart the Raspberry Pi into recovery
  bootsel recovery|normal     assert/release BOOT_SEL without rebooting the Pi
  status                      status (fan, network, version)
  fan [<rpm>|auto [<rpm>]]     show/set closed-loop RPM setpoint (persisted)
  fan duty <pct> | open [<pct>]  show/set open-loop fixed duty (persisted)
  fan on | off                 enable from stored setting / stop drive (off: runtime only)
  key list|add|remove|clear   manage authorized SSH keys
  hostkey fp|regen            show/rotate the SSH host key
  reboot                      reboot this device
  exit | quit                 close the session
  help                        this text

Firmware update:
  scp -P <port> <image> <user>@<host>:/firmware.bin
  (the image is validated before it is booted; a bad image is rejected and this
   firmware keeps running)
```

- There is **no menu**, no prompt loop and no line-based command input: each
  command is one `ssh` invocation with an exec command (`REQ-005-02`). This
  keeps the device stateless between commands and makes every action scriptable
  in exactly the same way a human uses it.
- The version banner is printed once; nothing is printed on UART2
  (`NFR-000-11`).
- One console bridge session exists at a time; a second `console` request is
  refused with an error naming `console kill` (`REQ-003-05`).
- `exit` / `quit` are accepted as no-ops that close the channel cleanly with
  status 0, so a human can type them and scripts do not need a special case.

## REQ-005-02 — Command interface is exec-command-only (Must)

Commands are parsed from `wolfSSH_ChannelGetSessionCommand()`:

| `ssh -p <port> <user>@<host> "<cmd>"` | Action |
|---|---|
| `console` / `serial` | bridge UART2 <-> channel until escape/disconnect (`REQ-008`); replays the recent Pi output first (`REQ-008-07`); interactive `ssh` without a command is equivalent (`REQ-005-01`) |
| `console kill` | terminate the active console bridge session and free the console slot; report whether a session was terminated, exit status 0 (`REQ-003-05`, `REQ-008-04`) |
| `restart` | pulse the RPi power button (`REQ-007`) |
| `recovery` | assert BOOT_SEL, pulse power, release (`REQ-007`) |
| `bootsel recovery` / `bootsel normal` | assert / release BOOT_SEL without a power action, for a graceful Pi reboot (`REQ-007-08`) |
| `bootsel` | report the current BOOT_SEL state |
| `status` | version, uptime, link state, IP, RSSI or eth link, fan RPM/duty |
| `fan` | print the stored setting (mode + duty/setpoint) and the live state |
| `fan <rpm>` / `fan auto [<rpm>]` | closed loop with the given or stored RPM setpoint (persisted, `REQ-009-06`) |
| `fan duty <pct>` / `fan open [<pct>]` | open loop at a fixed duty cycle (persisted, `REQ-009-06`) |
| `fan on` / `fan off` | re-enable the drive from the stored setting / stop the drive at runtime (`off` is not persisted) |
| `key list` / `key add …` / `key remove …` / `key clear …` | keyring (`REQ-004`) |
| `hostkey fp` / `hostkey regen` | show / rotate the host key (`REQ-003-02`) |
| `reboot` | reboot the ESP32 after replying |
| `exit` / `quit` | no-op, close the channel with status 0 |
| `help` / `?` / *(empty)* | print the help text from `REQ-005-01` |

- Command matching is case-insensitive on the verb, tolerates surrounding
  whitespace and repeated spaces, and rejects unknown sub-commands explicitly.
- An unknown command prints usage on the stderr-equivalent (SSH extended data)
  and closes with a non-zero exit status (`REQ-005-04`).
- The interface is the *only* one: no command may exist that is reachable any
  other way (no key press on the UART, no HTTP, no menu).

## REQ-005-03 — Full coverage of the former menu entries (Must)

The removed menu must not leave any action unreachable. Proof of coverage:

| Former menu entry | Exec command |
|---|---|
| 1) Connect to Raspberry-Pi serial console | `console` (alias `serial`) |
| 2) Restart Raspberry Pi | `restart` |
| 3) Restart Raspberry Pi into recovery (BOOT_SEL + power) | `recovery` |
| 4) Status (fan, network, version) | `status` |
| 5) Set fan speed (persisted) | `fan <rpm>` (closed loop) / `fan duty <pct>` (open loop) / `fan on` / `fan off` |
| 6) Manage authorized SSH keys (list / add / remove) | `key list` / `key add` / `key remove` / `key clear` |
| 7) Help / firmware update instructions | `help` (or a no-command session without a PTY, `REQ-005-01`); the `scp` line is part of the help text |
| 0) Quit | `exit` / `quit`, or simply ending the `ssh` invocation |

Additional commands that had no menu entry: `hostkey fp`, `hostkey regen`,
`reboot`.

**Acceptance:** every row above is exercised by the QEMU tests (`REQ-012`) in its
exec-command form; a review checklist confirms no requirement elsewhere in this
document set refers to a menu entry.

## REQ-005-04 — Scriptability (Must)

- Exit status: `0` on success, non-zero on failure. Implemented by closing the
  channel with the corresponding SSH exit status (so `ssh … 'key remove 9'`
  fails visibly from a shell).
- Machine-readable output for automation: `status` prints `key: value` lines
  (one per line) so `ssh … status | grep '^fan_rpm:'` works. Human-readable
  extras (headers) go to a documented form or are omitted.
- Unknown command → usage on stderr-equivalent (SSH extended data) plus non-zero
  exit status.
- One command per `ssh` invocation is the supported scripting model; multi-line
  piped input is deliberately not interpreted (`REQ-005-01`).
- `console` is an exception to "clean output for scripts" in one documented way:
  it prepends the recent Pi output (`REQ-008-07`), unlabelled. A script that only
  wants new data must tolerate/discard that prefix; no command is provided to
  suppress it (design decision, 2026-11-07).

## REQ-005-05 — Status content (Must)

`status` reports at least:

- `version`, `build`, `uptime_s`, `reset_reason`,
- `net_backend`, `ip`, `hostname`, and `rssi` (WiFi) or `eth_link`
  (QEMU/Ethernet),
- `fan_mode` (`open`/`closed`), `fan_state` (`running`/`off`/`stall`),
  `fan_duty_pct` (commanded duty; in open loop this is the fixed duty),
  `fan_setpoint_rpm` (closed loop only), `fan_setting_source` (`nvs`/`default`),
  `fan_rpm`, `fan_tacho_hz`,
- `keys` (count of authorized keys, all equal), `sessions` (number of active
  sessions, 0-2), `console_session` (`active`/`none`),
- `ota_slot` (running partition label), `ota_state`
  (`valid`/`pending_verify`/`rollback`),
- `postmortem` (`present`/`none`): the task-watchdog post-mortem record of the
  previous boot (`REQ-002-06`). When a record is stored, `status` reports
  `postmortem_uptime_s`, `postmortem_failed_cores` (bitmask, bit 0 = CPU 0),
  `postmortem_running_core0`, `postmortem_running_core1` and one
  `postmortem_task<n>` line per task that did not reset the watchdog, with
  its CPU; the record is cleared after it has been presented, so the next
  crash stores fresh data.

## REQ-005-06 — Help text content (Must)

The single help text (`REQ-005-01`) is the entry point for a human and must
therefore contain:

- the banner (hostname, version, IP) and the `ssh` invocation form,
- every command with a one-line description, in the order of `REQ-005-02`,
  including the hint to invoke the interactive console with `ssh -t` and the
  note that only one console session exists at a time (`console kill` ends it),
- the exact `scp` command line for the current port/user/hostname, with the
  notes that updates are validated and that the device keeps running if the
  image is rejected,
- a hint to verify the host key fingerprint via `hostkey fp` and out of band.

The help text is generated from one table so it cannot drift from the actual
command set (`NFR-000-08`).

## REQ-005-07 — Robustness of the parser (Must)

> **Changed (2026-12-13):** the Kconfig default was raised from 512 B to
> 1024 B - a full RSA-4096 `authorized_keys` line (about 740 characters) did
> not fit 512 B although `ssh-rsa` is an accepted key type (`REQ-004-03`), so
> runtime addition of such keys was impossible.

- The exec command string length is bounded (Kconfig, default 1024 B for key
  lines); an over-long command is rejected with a clear error instead of
  overflowing buffers. The bound must accommodate a full RSA-4096
  `authorized_keys` line (about 740 characters, plus the `key add` prefix and
  a comment), because `ssh-rsa` is an accepted key type (`REQ-004-03`).
- No command may leave the session unusable: a rejected action (e.g. an aborted
  `key add`) closes the channel cleanly with a non-zero status and does not
  affect later sessions.
- All command handlers are non-blocking; a running command occupies only the
  command slot (`REQ-003-05`) and never blocks or disturbs a parallel console
  bridge session. The bridge is the documented long-running action, with an
  escape sequence, `console kill` and a keep-alive that still services the
  socket; the RPi power sequences hold the command slot for seconds
  (`REQ-007-04`).

**Verification:** QEMU tests 3 (exec dispatch, no-command help output, exit
status), 4 (key commands) and 10 (fan commands).
