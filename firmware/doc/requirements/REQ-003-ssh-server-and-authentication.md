# REQ-003 — SSH Server and Authentication

**Category:** Remote access / SSH server
**Status:** Changed (2026-12-29)

> **Changed (2026-12-29):** replaced the single-session limitation with two
> concurrent session slots (one console bridge slot, one command slot), added
> `console kill`, and clarified per-session key identity and host-key
> concurrency.

---

## REQ-003-01 — SSH server implementation (Must)

The SSH server is implemented with **wolfSSH** (managed ESP-IDF component
`wolfssl/wolfssh`, pinned version, with `wolfssl/wolfssl` ≥ 5.7.4), configured
through the single project-wide `user_settings.h`. It runs as its own FreeRTOS
task and accepts TCP connections on the configured port (`CONFIG_APP_SSH_PORT`,
default 22).

**Rationale:** wolfSSH is the only Espressif-managed component that provides an
SSH *server* (libssh2 is client-only, libssh/Dropbear have no IDF packaging).

## REQ-003-02 — Host key generation and persistence (Must)

- At first boot an **Ed25519** host key is generated on the device and stored in
  LittleFS as `/littlefs/ssh_host_ed25519_key` (PEM, private key only,
  file mode 0600 semantics).
- The same host key is loaded on every subsequent boot; its fingerprint is
  stable across reboots and across OTA updates.
- No private key material is ever compiled into the image.
- `hostkey fp` prints the SHA-256 fingerprint; `hostkey regen` generates a new
  key, persists it, logs a warning about clients' `known_hosts` entries, and
  applies it to the next handshake.
- A handshake running in the other session slot (`REQ-003-05`) while `hostkey
  regen` runs completes with either the old or the new host key, never with a
  partial or inconsistent key; active sessions are not interrupted.

**Verification:** QEMU tests 1, 2 (persistence), and the `hostkey regen`
round trip.

## REQ-003-03 — Public-key-only authentication (Must)

- Only `WOLFSSH_USERAUTH_PUBLICKEY` is advertised; password and
  keyboard-interactive authentication are refused (`NFR-000-01`).
- A key is accepted only if the offered SSH wire-format blob matches an
  authorized key — a bootstrap seed key (from Kconfig) or a keyring entry —
  with **no priority or privilege difference between them** (see `REQ-004`).
- The configured username (`CONFIG_APP_SSH_USER`, default `console`) is
  enforced; other usernames are rejected.
- Key comparison is over the decoded blob, not over the base64 text.
- Every rejection logs the offered key type and its SHA-256 fingerprint.

**Verification:** QEMU test 3 (valid key accepted, wrong key and password
refused; the bootstrap key logs in without being identified as special).

## REQ-003-04 — Session and channel handling (Must)

The server supports, on the session channel:

| Request | Behaviour |
|---|---|
| none + shell / interactive | with a PTY (interactive `ssh` without a command): opens the Raspberry Pi console bridge (`REQ-005-01`, `REQ-008-02`); without a PTY: prints banner/help and closes |
| `exec` | parses the command string from the channel request and dispatches it (`REQ-005-02`) — the only user interface |
| `scp` (`scp -t …`) | routed to the SCP→OTA sink (`REQ-006`) |
| `subsystem` | always refused cleanly (no SFTP); answered with failure |
| `pty-req` | accepted and ignored (no terminal emulation, but the client keeps its local terminal in raw mode so passwords are not echoed locally and Ctrl-C is forwarded as a byte, not sent to the local ssh process); OpenSSH requests it automatically for an interactive login without a command |

Request-want-reply semantics are honoured: an unknown/unsupported request is
answered with failure, never left hanging.

A bridge session (`console`/`serial`, or a shell request with a PTY) occupies
the console slot; every other request occupies the command slot (`REQ-003-05`).

## REQ-003-05 - Two concurrent session slots: one console, one command (Must)

Two SSH sessions are served concurrently in two fixed slots:

| Slot | Session | Occupied from | Until |
|---|---|---|---|
| console | the Raspberry Pi console bridge (`console`/`serial`, or a shell request with a PTY, `REQ-008-02`) | bridge start | bridge end (escape, channel close, disconnect, `console kill`, `REQ-008-04`) |
| command | every other session: `exec` command, shell request without a PTY (help text), `scp` (`REQ-003-04`) | request accepted | command finished and exit status sent |

- The slots are independent: a running bridge session never prevents a command
  session from running, and a running command never blocks, interrupts or ends
  the bridge session - except `reboot` and a committed `scp` update, which
  restart the device and therefore end all sessions (`REQ-006`, `REQ-007`).
- The command slot executes one command at a time. A command request that
  arrives while the command slot is busy waits until the slot is free and then
  runs normally; it is never refused. The wait lasts as long as the running
  command: normally milliseconds, seconds for the RPi power sequences
  (`restart`, `recovery`, `REQ-007`) and until the end of a firmware upload
  (`scp`, `REQ-006`), whose reboot then ends the waiting session.
- The console slot is exclusive: a second bridge request while the console slot
  is occupied is refused actively - an explicit error naming the reason and the
  `console kill` command is sent on the stderr-equivalent channel and the
  session closes with a non-zero exit status; the active bridge session is
  unaffected. `console kill` (`REQ-005-02`) terminates the active bridge
  session and frees the slot.
- Both sessions authenticate independently under the same rules
  (`REQ-003-03`), and each session carries its own authenticated key identity
  (`REQ-004-06`).
- Connections waiting for a slot are bounded; a connection beyond the bound is
  refused. Every accepted, waiting and refused connection produces a log line
  on UART0.
- The limits (one console bridge session, one command at a time) are
  documented in `firmware/README.md`.

**Verification:** QEMU tests 12 and 13 (bridge session active while a command
session runs `status`/`fan`; refused second `console`; `console kill`; a command
waiting behind a control sequence) and the concurrent heap loop (`REQ-012`).

## REQ-003-06 — Banner and server identification (Should)

The SSH identification string is identifiable (e.g. `SSH-2.0-wolfSSH_<ver>`),
and the interactive banner is the same text a shell request prints, i.e. the
single help text of `REQ-005-06` (banner + help + exit). The device must not
leak its WiFi PSK, the bootstrap key blob or other secrets in the banner.

## REQ-003-07 — Robustness (Must)

- Handshake, key exchange or authentication errors close the session and return
  to the accept loop; the task must not terminate and must not leak the
  `WOLFSSH*` session (freed via `wolfSSH_free`), the socket, or the memory of an
  aborted SCP/OTA transfer.
- A client that disconnects at any point (handshake, auth, bridge, upload)
  leaves the device in a consistent state: no slot switch, bridge released,
  UART2 flushed.
- Cleanup and leak rules hold per session and also for concurrent sessions: an
  ending session (normal, aborted or killed) releases only its own resources
  and never disturbs the session in the other slot (`REQ-003-05`).
- Heap must not grow across repeated connect/disconnect cycles, also with
  bridge and command sessions overlapping (checked by logging free heap after
  each session in the QEMU tests).

**Verification:** QEMU test 3 plus the repeated-connection and
concurrent-session heap loops asserting stable free heap.
