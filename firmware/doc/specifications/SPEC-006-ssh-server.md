# SPEC-006 - ssh_server (SSH server and authentication)

**Classes:** `SshServer`
**Synopsis:** the wolfSSH server task: accept loop, public-key-only
authentication against the keyring, channel-request routing (shell/exec/scp/
subsystem/pty) and leak-free per-session cleanup.
**Implements:** `REQ-003-01` ... `REQ-003-07`, `REQ-010-05`, `REQ-005-01`.
**Status:** Implemented (finalised 2026-12-12)

---

## Object lifecycle

One statically created FreeRTOS task (priority 7, stack 8192 B, `SPEC-002`),
started at boot step 5 (`REQ-002-01`). It runs the accept loop until reset.
Exactly one session is served at a time (wolfSSH is blocking,
`REQ-003-05`); a fresh `WOLFSSH_CTX` is built per session so `hostkey regen`
takes effect from the next handshake.

## Dependencies

- External: `wolfssl__wolfssh` (1.6.0), lwIP sockets.
- Internal: `netif` (listen socket, link info), `hostkey` (PEM, fingerprint),
  `keyring` (auth match), `ssh_commands`/`ssh_help` (dispatch, banner),
  `ota_scp_sink` (scp routing), `serial_bridge` (console command), `config`.
- Dependents: none (terminal module; `app_main` only starts it).

## Public interface description

`header/ssh_server.hpp`:

- `esp_err_t ssh_server_start()` - creates the static task and the listen
  socket (via `netif_create_listen_socket(CONFIG_APP_SSH_PORT)`); returns the
  failure so `app_main` aborts the boot (`REQ-002-01` step 5, fatal).

No other API: the module is a self-contained task.

## Internal interface description

- `void ssh_server_handle_session(int fd)` - the per-connection pipeline
  below; runs in the task, owns the session for its whole duration.

## Private function description

- `setup_ctx()` - `wolfSSH_CTX_new(SERVER)`; host key via
  `wolfSSH_CTX_UsePrivateKey_buffer(hostkey_pem())`;
  `wolfSSH_SetUserAuthTypes(WOLFSSH_USERAUTH_PUBLICKEY)` only
  (`REQ-003-03`, `NFR-000-01`).
- `public_key_check_cb()` - the `wolfSSH_CTX_SetPublicKeyCheck` callback:
  username must equal `CONFIG_APP_SSH_USER`, and the offered wire-format blob
  must satisfy `keyring_matches()` (decoded-blob comparison, no origin
  distinction). Every rejection logs the offered key type and its SHA256
  fingerprint (`REQ-003-03`).
- `channel_req_any_cb()` - generic channel-request callback: accepts and ignores
  `pty-req` and `window-change`, returns `WOLFSSH_REQ_UNHANDLED` for the rest so
  the shell/exec/subsystem callbacks decide; records `pty_requested` in the
  session context. Accepting `pty-req` matters even without `WOLFSSH_TERM`: the
  client only puts its local terminal into raw mode after a successful PTY
  allocation, so without it typed passwords are echoed locally and Ctrl-C kills
  the local ssh client instead of crossing the bridge.
- `request_loop()` - dispatches channel requests (`REQ-003-04`):
  - no exec command + shell / interactive with PTY (`ssh` without a command):
    opens the console bridge (same as `console`, `REQ-005-01`, `REQ-008-02`),
    exit status 0 on clean end;
  - no exec command + shell / interactive without PTY: prints banner + help
    (`ssh_help`), closes the channel with exit status 0 (`REQ-005-01`);
  - `exec` with scp (`scp -t ...`): routed to `ota_scp_run()` (SPEC-008);
    wolfSSH auto-detects the SCP command;
  - `exec`, other: `ssh_commands::dispatch()` (SPEC-007), exit status on
    close;
  - `subsystem`: always answered with failure (no SFTP);
  - `pty-req`: accepted and ignored by `channel_req_any_cb` (no terminal
    emulation; the client terminal is in raw mode and the channel carries raw
    bytes); OpenSSH sends it automatically for a login session (no command) and
    with `-t` for an exec command;
  - unknown: answered with failure, never left hanging (want-reply semantics
    honoured).

- `session_cleanup()` - RAII release of session, context and socket; on a
  bridge session it releases the bridge first (SPEC-010) and never flushes
  UART2. The accept loop logs `session closed (<reason>), free heap: <n>`
  **after** the guards released the buffers, so the heap figure is comparable
  across sessions (the `REQ-003-07` stability check). A `reboot` request is
  executed there as well, after the reply, the exit status and the channel
  close are on the wire (SPEC-007).

## Implementation

- Accept loop: `select()` on the listen fd with a 1 s timeout (`REQ-010-05`);
  on timeout while the link is down it retries without spinning and logs at a
  low rate. The listen backlog is 1 (`SPEC-003`), so a second connection waits
  at TCP level until the first session ends; each accept and each session end
  is logged, which is the `REQ-003-05` "queued/refused" record.
- Session sockets carry a 1 s receive timeout (`SO_RCVTIMEO`): the handshake
  and SCP accept loops retry on `WS_WANT_READ`/`WS_WANT_WRITE` while feeding
  the task watchdog, so a slow peer frees the session instead of hanging the
  task or starving the watchdog (`REQ-002-06`).
- The session channel is re-resolved by channel ID on every operation
  (`wolfSSH_ChannelNext()`); a channel the peer has closed is never
  dereferenced, and connection errors surfaced by worker servicing end the
  bridge loop and the session (`REQ-003-07`, `REQ-008-04`). Channel sends
  loop until all bytes are out, waiting for window space on `WS_WINDOW_FULL`
  instead of truncating or disconnecting.
- Handshake, key-exchange or auth errors close the session and return to the
  accept loop; the task never terminates and never leaks the `WOLFSSH*`
  session, the socket, or the memory of an aborted SCP/OTA transfer
  (`REQ-003-07`).
- A client disconnect at any point (handshake, auth, bridge, upload) leaves
  the device consistent: no slot switch, bridge released, UART2 untouched
  (`REQ-003-07`, `REQ-006-06`).
- The bridge (`console`) is a long-running action inside this task; its loop
  keeps servicing the socket and the watchdog (`REQ-005-07`, SPEC-010).
- The identification string is the stock wolfSSH one (`SSH-2.0-wolfSSH_<ver>`);
  the banner never leaks the PSK, a seed key or any other secret
  (`REQ-003-06`).

## Tests

- QEMU-01/02 (boot, persistence), QEMU-03 (valid key accepted, wrong key and
  password/keyboard-interactive refused, exec dispatch, exit statuses, every
  former menu action answered), QEMU-04 (key commands), QEMU-05/06 (scp
  routing, corrupt image), QEMU-09/11 (bridge sessions), plus the repeated
  connect/disconnect heap-stability loop (`REQ-003-07` acceptance)
  (`SPEC-012`).
