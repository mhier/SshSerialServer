# REQ-003 — SSH Server and Authentication

**Category:** Remote access / SSH server
**Status:** Draft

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

## REQ-003-05 — One session at a time (Must, documented limitation)

wolfSSH is blocking, so exactly one SSH session is served at a time; a second
connection is accepted at TCP level only after the first session ends. The
limitation is documented in `firmware/README.md` and must produce a log line
when a connection is queued/refused.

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
- Heap must not grow across repeated connect/disconnect cycles (checked by
  logging free heap after each session in the QEMU tests).

**Verification:** QEMU test 3 plus a repeated-connection loop asserting stable
free heap.
