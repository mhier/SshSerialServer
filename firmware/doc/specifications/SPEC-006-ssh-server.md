# SPEC-006 - ssh_server (SSH server and authentication)

**Classes:** `SshServer`
**Synopsis:** the single wolfSSH server task: a non-blocking event loop that
multiplexes two fixed session slots (exclusive console bridge slot, command
slot), public-key-only authentication against the keyring, channel-request
routing (shell/exec/scp/subsystem/pty) and leak-free per-session cleanup.
**Implements:** `REQ-003-01` ... `REQ-003-07`, `REQ-010-05`, `REQ-005-01`,
`REQ-003-05`, `REQ-004-06`, `REQ-008-04`.
**Status:** Implemented (finalised 2026-12-29)

---

## Object lifecycle

One statically created FreeRTOS task (priority 7, stack 8192 B, `SPEC-002`),
started at boot step 5 (`REQ-002-01`). It runs the event loop until reset.
Because it starts before the warning-only fan (step 6) and UART reader
(step 7) steps, both modules publish their readiness atomically and serve
commands with safe unavailable results or default snapshots until their init
has completed (`SPEC-011`, `SPEC-010`).
All session state lives in static storage owned by the task: a fixed table of
`kMaxConnections = 4` connection entries, of which at most two hold the two
fixed session slots (`console` and `command`, `REQ-003-05`) and the remaining
entries hold connections in the handshake or waiting for the command slot.
There is no per-session task and no heap use by project code.

The task is the only caller of wolfSSL/wolfSSH; the library stays compiled
`SINGLE_THREADED` (no `WOLFSSL_PTHREADS`, `SPEC-001-04`). A fresh `WOLFSSH_CTX`
is built per connection when the entry enters the handshake, so
`hostkey regen` takes effect from the next connection's handshake; a handshake
in progress keeps the context (and thus the host key) it built
(`REQ-003-02`).

## Dependencies

- External: `wolfssl__wolfssh` (1.6.0), lwIP sockets.
- Internal: `netif` (listen socket, link info), `hostkey` (DER, fingerprint),
  `keyring` (auth match), `ssh_commands`/`ssh_help` (dispatch, banner),
  `ssh_commands_core` (request classification), `ota_scp_sink` (scp routing),
  `serial_bridge` (console bridge step, `console_session_active`/`kill`),
  `rpi_control` (sequence handle), `config`.
- Dependents: none (terminal module; `app_main` only starts it).

## Public interface description

`header/ssh_server.hpp`:

- `esp_err_t ssh_server_start()` - creates the static task and the listen
  socket (via `netif_create_listen_socket(CONFIG_APP_SSH_PORT)`); returns the
  failure so `app_main` aborts the boot (`REQ-002-01` step 5, fatal).

No other API: the module is a self-contained task.

## Internal interface description

The per-connection pipeline is internal to the task. Other modules see these
same-task hooks:

- `ssh_commands` (`SPEC-007`): `ssh_commands_start()`/`ssh_commands_step()`
  are called only for command-slot requests (never for a console request) and
  receive the executing session's own key fingerprint per call (`REQ-004-06`);
  they return the exit status and a `reboot_pending` flag.
- `serial_bridge` (`SPEC-010`): `bridge_begin()`, `bridge_step()`,
  `bridge_end()` drive the console bridge as steps of the event loop;
  `console_session_active()` and `console_session_kill()` are called by the
  command-slot `status` and `console kill` commands (`REQ-003-05`,
  `REQ-005-02`, `REQ-008-04`).
- `ota_scp_sink` (`SPEC-008`): `ota_scp_begin()`/`ota_scp_step()` drive the
  SCP receive session from the command-slot step; a committed update sets the
  command-slot entry's `reboot_pending` flag.

## Private function description

- Context and session setup is inline in `accept_connection()` when the
  entry enters `Handshake`: non-blocking socket, TCP keepalive, `TCP_NODELAY`,
  `wolfSSH_CTX_new(SERVER)`, host key via
  `wolfSSH_CTX_UsePrivateKey_buffer(hostkey_der(), ..., WOLFSSH_FORMAT_ASN1)`
  (a fresh context per connection makes `hostkey regen` take effect from the
  next handshake), `wolfSSH_SetUserAuth(ctx, &public_key_auth_cb)`,
  `wolfSSH_SetUserAuthTypes(ctx, &user_auth_types_cb)`, the channel-request
  callbacks and `wolfSSH_SetScpRecv(ctx, &ota_scp_sink_recv)`.
- `public_key_auth_cb()` - the server user-auth callback registered with
  `wolfSSH_SetUserAuth` (the `wolfSSH_CTX_SetPublicKeyCheck` callback is the
  client-side host-key trust callback and is not used here): only
  `WOLFSSH_USERAUTH_PUBLICKEY` is accepted, username must equal
  `CONFIG_APP_SSH_USER`, and the offered wire-format blob must satisfy
  `keyring_matches()` (decoded-blob comparison, no origin distinction). Every
  rejection logs the offered key type and its SHA256 fingerprint
  (`REQ-003-03`). On success the matched key's fingerprint is stored in the
  connection entry's own `SessionCtx` (`REQ-004-06`).
- `user_auth_types_cb()` - the advertised-auth-methods callback registered
  with `wolfSSH_SetUserAuthTypes`: returns `WOLFSSH_USERAUTH_PUBLICKEY` only
  (`REQ-003-03`, `NFR-000-01`).
- `channel_req_any_cb()` - generic channel-request callback: accepts and
  ignores `pty-req` and `window-change`, returns `WOLFSSH_REQ_UNHANDLED` for
  the rest so the shell/exec/subsystem callbacks decide; records
  `pty_requested` in the connection's `SessionCtx`. Accepting `pty-req`
  matters even without `WOLFSSH_TERM`: the client only puts its local terminal
  into raw mode after a successful PTY allocation, so without it typed
  passwords are echoed locally and Ctrl-C kills the local ssh client instead
  of crossing the bridge.
- `classify_request()` - pure helper in `ssh_commands_core` (host-tested):
  from the shell/pty flags, the exec command or the scp state it returns
  `Console` (shell with PTY, or exec `console`/`serial`) or `Command` (every
  other exec command, shell without PTY, scp); an exec command longer than
  `CONFIG_APP_SSH_CMD_MAX_LEN` is always `Command` so the parser rejects it
  instead of a padded `console`/`serial` opening the bridge; subsystem
  requests are refused by the channel-request callback before classification.
- `start_request(entry)` - after a successful handshake (`REQ-003-04`,
  `REQ-003-05`):
  - console request: if the console slot is free, claim it and start the
    bridge (`bridge_begin()`, entry `Active`, bridge sub-state); if the
    console slot is occupied, send
    `console session already active; use 'console kill' to terminate it` on
    the stderr-equivalent, close with exit status 1 and log the refusal; the
    active bridge is untouched; if `bridge_begin()` fails (the history reader
    is not running, or in degraded mode the UART2 driver install fails), send
    `console unavailable: the UART history reader is not running` on the
    stderr-equivalent and close with exit status 1 (the failure is logged on
    UART0 by `serial_bridge`, `SPEC-010`);
  - command request: if the command slot is free and no reboot is pending,
    claim it and start the request; otherwise put the entry in `Waiting` with
    the request (exec command copied, scp/shell flags stored) and log
    `command queued (command slot busy)`. Every waiting request carries a
    ticket; a new request queues behind every older waiting one (FIFO). A
    waiting request is never refused, but it is not admitted while a reboot is
    pending (`reboot` or a committed scp update);
  - shell without PTY: prints banner + help (`ssh_help`) in the command slot,
    closes the channel with exit status 0 (`REQ-005-01`);
  - `exec` with scp (`scp -t ...`): routed to the SCP step (`SPEC-008`);
  - `exec`, other: `ssh_commands_start()` (`SPEC-007`), with the session's own
    fingerprint; an over-long exec command reaches the parser and is rejected
    there with the length error; `restart`/`recovery` return pending and are
    stepped;
  - `subsystem`: always answered with failure (no SFTP);
  - unknown requests: answered with failure, never left hanging
    (want-reply semantics honoured).
- `step_connection(entry)` - one bounded event-loop step for one entry, in a
  fixed per-entry state machine:
  - `Handshake`: one `wolfSSH_accept()` call on the non-blocking socket; it
    returns `WS_WANT_READ`/`WS_WANT_WRITE`/`WS_AUTH_PENDING` until the
    handshake and auth are complete, `WS_SUCCESS`/`WS_SCP_INIT` for a
    completed request, or a fatal error. Progress is tracked for the idle
    timeout.
  - `Waiting`: service the socket (`wolfSSH_worker()`) so a channel close or
    disconnect of the waiting client is noticed; the entry is released when
    the peer closes the channel (`channel_closed`) or the connection dies.
    The request runs in FIFO ticket order as soon as the command slot is free,
    but never while a reboot is pending (`reboot` or a committed scp update).
  - `Active`: console sub-state -> one `bridge_step()`; scp sub-state -> one
    `ota_scp_step()`; exec sub-state -> a pending command one
    `ssh_commands_step()` (10 ms tick, polls the RPi sequence handle); a
    command that completed immediately already moved the entry to `Closing`.
  - `Closing`: the exit status and channel close are on the wire. The command
    slot is released as soon as the command finished and its exit status is
    on the wire (`exit_sent`), not held through the closing drain; a waiting
    command is admitted at that point unless a reboot is pending. Drain the
    peer's close with `wolfSSH_worker()` up to `kCloseDrainMs` (2000 ms), then
    release the session, context and socket (RAII guards), free the connection
    entry and log `session closed (<reason>), free heap: <n>`.
- `drain_output(entry)` - flush the entry's stdout/stderr staging buffers
  through `wolfSSH_ChannelSend()`/`wolfSSH_extended_data_send()` without
  blocking: only the bytes accepted are consumed; `WS_WINDOW_FULL` and want
  states leave the remainder staged for the next loop pass; a hard error marks
  the connection dead. There is no `vTaskDelay` retry loop and no nested
  socket service.
- `release_connection(conn, reason)` - RAII release of the connection's
  session, context and socket; on a bridge session `bridge_end()` is called
  first (never flushes UART2), an unfinished scp upload is aborted with
  `ota_scp_abort()`. The `session closed (<reason>), free heap: <n>` log is
  emitted after the guards released the buffers, so the heap figure is
  comparable across sessions and across concurrent sessions (`REQ-003-07`,
  `NFR-000-06`). The non-RAII runtime fields are reset through
  `Connection::reset_runtime()`, shared with the acceptance path so an entry
  returns to the pool and enters a new handshake with the same clean field
  state; the RAII guards (`ctx`, `session`, `channel`) are released or
  detached separately. A pending `reboot_pending` flag triggers
  `reboot_teardown()` after the entry is free.
- `reboot_teardown()` - when the command-slot entry with `reboot_pending`
  (from `reboot` or a committed scp update) has been cleaned up: close every
  other connection entry without running its request (the console bridge
  session and every waiting command connection end with the reboot,
  `REQ-003-05`, `REQ-006-06`), log each close, log
  `reboot requested; restarting`, wait `kRestartPauseMs = 1000` ms for UART0
  and so the QEMU guest can absorb the flash writes of a committed scp update
  before the reset (100 ms made QEMU-07 fail deterministically), then call
  `esp_restart()`.

## Implementation

- **Single task, two slots.** The task's event loop builds a `fd_set` with the
  listen socket and the socket of every used connection entry and calls
  `select()`: timeout 1 s while all entries are free (the accept cadence of
  `REQ-010-05`), 10 ms while any entry is used (this paces the console bridge
  step and the output draining). Every iteration feeds the task watchdog.
  Every wait in the task is either this `select()` with a timeout or a bounded
  step; no wolfSSH call and no command handler blocks, so a stalled or dead
  session can never affect the other slot (`REQ-002-06`, `REQ-003-05`).
  wolfSSL remains `SINGLE_THREADED`; the non-blocking socket usage follows
  wolfSSH's own ESP-IDF multi-session example (`wolfssh_echoserver`).
- **Accept.** `accept()` on the listen socket; configure the new socket
  non-blocking (`fcntl(F_SETFL, O_NONBLOCK)`), enable `TCP_NODELAY` and
  keep TCP keepalive (30 s idle, 10 s interval, 3 probes); a failing
  `setsockopt()` is logged and the session is still served. If no connection
  entry is free, log
  `connection refused (connection limit)` and close the socket. Otherwise
  allocate the entry, build context and session, enter `Handshake` and log
  `connection accepted from <ip>`. The listen backlog is 4 (`SPEC-003`); the
  four-entry connection table is the bound for concurrent, waiting and
  handshaking connections (`REQ-003-05`).
- **Source admission.** Before an entry is allocated, two per-source checks
  run on the peer address (`source_handshake_count()`,
  `source_rate_allowed()`): at most `kMaxPreauthConnectionsPerSource = 2`
  entries of one source may be in `Handshake`, and at most
  `kMaxSourceConnectionsPerWindow = 4` connections per source connection
  window (`CONFIG_APP_SSH_SOURCE_CONNECTION_WINDOW_MS`, default 1000 ms) are
  admitted from one source. QEMU test builds raise the window to 5000 ms in
  `sdkconfig.defaults.qemu` so a CPU-starved guest completes the admission
  burst before the window expires; the hardware default stays 1 s. The rate
  table holds 16 recent sources; a new
  source uses a free slot, or evicts the least recently seen entry when all
  slots are used (`find_source_rate()`, `find_free_source_rate()`,
  `find_oldest_source_rate()`). A completed handshake (shell, exec or scp)
  deliberately resets that source's rate window
  (`reset_source_rate_after_handshake()`), so authenticated reconnects are
  not charged against the unauthenticated churn limit while sources still in
  the handshake keep their windows. Refusals log `connection refused
  (source handshake limit) from <ip>` or `connection refused (source
  connection rate limit) from <ip>`.
- **Slots.** Two fixed slots: `console` (exclusive; a console request claims
  it and a second console request while it is occupied is refused actively,
  `REQ-003-05`) and `command` (one command at a time). The command slot is
  held until the command finished and its exit status is on the wire
  (`exit_sent`), not through the closing drain; a waiting request is admitted
  as soon as the slot is free, in FIFO ticket order, but never while a reboot
  is pending (`reboot` or a committed scp update). A new command request
  arriving while another request waits gets a higher ticket and therefore
  queues behind the older waiting one. `status` reports the slot occupancy as
  `console_session` and `sessions` (`SPEC-007`).
- **Console refusal.** A second console request while the console slot is
  occupied receives the error naming `console kill` on the stderr-equivalent
  and closes with a non-zero exit status; the active bridge session keeps
  running (`REQ-003-05`, `REQ-008-04`). The refusal is logged on UART0. A
  console request when `bridge_begin()` fails (history reader not running, or
  the degraded-mode UART2 driver install fails in `bridge_attach()`) receives
  `console unavailable: the UART history reader is not running` on the
  stderr-equivalent and closes with exit status 1 (`SPEC-010`).
- **`console kill`.** The command runs in the command slot and calls
  `console_session_kill()`: with an active bridge it sets the kill request and
  the next `bridge_step()` returns `Killed`; the event loop then sends the
  console session's exit status 0, closes its channel and frees the console
  slot; the reply reports that a session was terminated. With no active bridge
  the reply reports that none was active. Both cases exit 0 (`REQ-005-02`).
  The command slot and the console bridge are in the same task, so the kill
  request is a plain flag without cross-task synchronisation.
- **Waiting connections.** Handshake, authentication and request capture
  complete in `Handshake` before the entry enters `Waiting`; the entry then
  occupies one of the four connection entries and keeps its socket serviced.
  Waiting has no idle timeout (a command behind an scp upload or a power
  sequence may wait for a long time and is never refused, `REQ-003-05`). A
  waiting client that
  closes the channel or whose connection dies releases its entry and is
  logged. A waiting request is admitted in FIFO ticket order when the command
  slot frees, but never while a reboot is pending (`reboot` or a committed scp
  update), which tears down all connections instead. A second `scp` request
  while an upload runs waits and runs when the slot frees; if the first upload
  commits, the reboot ends the waiting session (`REQ-006-06`).
- **Timeouts.** Sockets are non-blocking; `SO_RCVTIMEO` is no longer used.
  Per connection, an idle timeout `kIdleTimeoutMs = 120000` applies to
  `Handshake` and to the SCP sub-state, measured from the last byte received
  or state transition (closes with `handshake-timeout`/`scp-timeout`). The
  `Closing` drain is bounded by `kCloseDrainMs = 2000`. The console bridge
  and waiting connections have no idle timeout: an idle Pi console is normal,
  and TCP keepalive covers a vanished peer in every state. A peer that stops
  reading fills its staging buffer; the bridge then stops popping the forward
  ring (its overflow policy applies, `SPEC-010`) and the closing drain
  deadline frees the session, without touching the other slot.
- **Output staging and scratch buffers.** Each connection entry owns a static
  stdout staging buffer (4096 B) and a stderr staging buffer (256 B)
  with head/tail indices; `SshChannel::write_stdout()`/`write_stderr()` append
  to them and `drain_output()` sends incrementally. The largest synchronous
  command outputs fit (help with CRLF expansion about 3 KB, `status` under
  1 KB, a full key list about 1.3 KB); an append overflow is a session error
  and logged (it must not occur for those bounded outputs). The bridge
  produces at most 256 B per step and is only fed while the staging buffer has
  room. The help renderer streams bounded 128 B stack chunks into the staging
  buffer and keeps no module-scope scratch buffer. Module-scope scratch
  buffers that exist in the sources (`s_line` in `ssh_commands`, the 4608 B
  bridge replay snapshot in `serial_bridge`, the QEMU feed buffer) stay
  module-scope: the single SSH task steps one connection at a time, so two
  renders never interleave, and the replay snapshot is unique because the
  console slot is exclusive.
- **Per-session state.** All state that was a local variable or a module
  global is in the connection entry: `SessionCtx` (shell/pty flags, exec
  command copied into a `CONFIG_APP_SSH_CMD_MAX_LEN` buffer plus one byte so
  over-long input stays recognisable, authenticated key
  fingerprint and `have_session_key`), request kind and sub-state, the RPi
  `SequenceHandle` while waiting on a sequence, SCP state, `reboot_pending`,
  `exit_sent`, the FIFO ticket, the idle/closing timers and the output staging
  buffers. An scp upload passes each receive callback chunk to `ota_write()`,
  which bounds every `esp_ota_write()` to 4096 B (`SPEC-008`). The authenticated
  key fingerprint is passed to `ssh_commands_start()` per call (no module
  global), and the reboot flag is returned by the command outcome (no module
  global). The lockout rule therefore applies to the executing session's own
  key; a key used by a parallel console session is not protected
  (`REQ-004-06`).
- **Channel handling.** The `util::SshChannel` abstraction (`SPEC-007`)
  exposes `write_stdout()`/`write_stderr()`, `is_eof()` (peer half-close; the
  bridge ends on it), `is_closed()` (peer closed the channel or the connection
  is dead; used to detect a gone client while a command or sequence runs),
  `read_input()` and `stdout_room()` (non-blocking staging contract: bytes the
  staging buffer still accepts). The session channel is re-resolved by channel
  ID on every operation (`wolfSSH_ChannelNext()`); a channel the peer has
  closed is never dereferenced; connection errors surfaced by the worker close
  only that connection entry (`REQ-003-07`, `REQ-008-04`). Channel sends never
  block the task; unsent staged bytes are retried on the next pass. Handshake,
  key-exchange or auth errors close the connection and return it to the pool;
  the task never terminates and never leaks the `WOLFSSH*` session, the
  context, the socket or the memory of an aborted SCP/OTA transfer
  (`REQ-003-07`). A client disconnect at any point (handshake, waiting, exec,
  bridge, upload) leaves the device consistent: no slot switch, bridge
  released, UART2 untouched (`REQ-003-07`, `REQ-006-06`).
- **Bridge and command steps.** The console bridge (`SPEC-010`) is stepped
  from the event loop (`bridge_step()`) with the same 10 ms cadence the
  blocking loop had; command handlers (`SPEC-007`) run in one step except
  `restart`/`recovery`, which are stepped in 10 ms ticks while polling the
  RPi sequence handle (`SPEC-009`). Command output goes only to the command
  session's channel; nothing writes to UART2 or into the bridged stream
  (`REQ-008-04`, `REQ-008-05`).
- **Heap logging.** Every session end logs
  `session closed (<reason>), free heap: <n>` after that entry's wolfSSH
  session, context and socket were released and the entry is free; the format
  and the point in time are unchanged, so figures stay comparable. Concurrent
  sessions each produce their own line; after the last of them ends the free
  heap is back at the baseline (`NFR-000-06`). Refused connections, waiting
  clients that disconnect and sessions ended by a reboot log their close line
  as well. Every accepted, waiting and refused connection produces a UART0
  log line (`REQ-003-05`).
- **Watchdog.** The SSH task subscribes to the task watchdog at start and
  resets it every loop iteration. Every session (handshake, waiting, command,
  scp, bridge, closing) is covered by this one task (`REQ-002-06`); a hang of
  the task still panics and reboots.
- **Reboot and scp commit.** `reboot` sets `reboot_pending` on the
  command-slot entry and returns 0; a committed scp update sets the same flag
  after the announcement and exit status are staged (`SPEC-008`). The command
  slot is released at `exit_sent`, but no waiting request is admitted while
  `reboot_pending` is set. The reply, exit status and channel close are on the
  wire and the owning session is cleaned up before `reboot_teardown()` closes
  all other connections (console bridge, waiting commands) and restarts the
  device; restarting earlier would strand the client (`REQ-003-05`,
  `REQ-006-04`).
- **Identification string.** Stock wolfSSH one
  (`SSH-2.0-wolfSSH_<ver>`); the banner never leaks the PSK, a seed key or any
  other secret (`REQ-003-06`).
- **User documentation.** The implementation must update `firmware/README.md`:
  the "Serial console" section and the limitations text state that two SSH
  sessions are served concurrently (one console bridge session at a time plus
  one command session), that a second `console` request is refused with an
  error naming `console kill`, that `console kill` ends an active bridge
  session, that commands (`status`, `fan`, `restart`, `recovery`, `bootsel`,
  `scp`) run in parallel to an active bridge, that further command requests
  wait for the command slot, and that `reboot` and a committed `scp` update
  end all sessions (`REQ-003-05`, `NFR-000-08`). Any single-session
  limitation wording is replaced.

## Tests

- Host (`SPEC-012`): request classification (console vs command requests,
  shell with/without PTY, exec `console`/`serial` case-insensitive, scp).
- QEMU-01/02 (boot, persistence), QEMU-03 (valid key accepted, wrong key and
  password/keyboard-interactive refused, exec dispatch, exit statuses, every
  former menu action answered), QEMU-04 (key commands), QEMU-05/06 (scp
  routing, corrupt image), QEMU-09/11 (bridge sessions), QEMU-12 (concurrent
  console and command sessions, bridge surviving a power sequence, command
  waiting behind a sequence, `reboot` ending the bridge), QEMU-13 (second
  console refused, `console kill`, `status` session fields), plus the
  repeated connect/disconnect heap loop and the concurrent heap loop
  (`REQ-003-07`, `REQ-003-05` acceptance) (`SPEC-012`).
