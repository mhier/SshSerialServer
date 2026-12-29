# SPEC-008 - ota_update + ota_scp_sink (firmware update)

**Classes:** `OtaUpdate`, `OtaScpSink`
**Synopsis:** streams an scp upload into the inactive OTA slot with
validation, commit, abort and grace-period health marking.
**Implements:** `REQ-006-01` ... `REQ-006-06`, `REQ-002-05`, `NFR-000-02`,
`NFR-000-04`, `NFR-000-06`.
**Status:** Implemented (finalised 2026-12-29)

---

## Object lifecycle

Both are static singletons. `OtaUpdate` holds the `esp_ota` state machine
(IDLE -> WRITING -> ENDED -> COMMITTED or ABORTED); it is entered on the first
SCP file-open and reset on every close. `OtaScpSink` drives one wolfSSH SCP
receive session, wired to `OtaUpdate`, in the command slot: the SSH event
loop steps it non-blockingly (`SPEC-006`); it does not outlive that session.
The per-session state of an upload (session channel and output staging,
`CommandState`, `exit_sent`, `reboot_pending`, the idle timer) lives in an
entry of the static SSH connection table (`SPEC-006`); only the OTA state
machine and the committed flag are module-static, touched solely by the SSH
task. Only the command slot runs `scp`, at most one at a time; a second `scp`
request waits in the SSH connection table (`REQ-006-06`, `REQ-003-05`).

## Dependencies

- External: `esp_ota`, `esp_partition`, `esp_timer` (health-marking one-shot),
  `wolfssl__wolfssh` (SCP receiver + its file-I/O port hooks).
- Internal: `config`, `util`.
- Dependents: `ssh_server` (routes the scp exec request here).

## Public interface description

`header/ota_update.hpp`:

- `esp_err_t ota_begin()` - `esp_ota_get_next_update_partition()` (always the
  inactive slot, `REQ-006-02`) + `esp_ota_begin()` with
  `OTA_WITH_SEQUENTIAL_WRITES` (lazy per-sector erase: no full-slot erase up
  front, no long blocking erase during the transfer); IDLE -> WRITING.
- `esp_err_t ota_write(std::span<const std::uint8_t> data)` - splits the
  chunk into bounded `esp_ota_write()` calls (<= 4096 B each, `REQ-006-02`);
  the slot-capacity check rejects a file as
  soon as the capacity is exceeded, not after the whole transfer
  (`REQ-006-03`); progress logged every 256 kB (`REQ-006-05`).
- `esp_err_t ota_end()` - `esp_ota_end()` validates the image (ESP image
  magic, app descriptor, appended SHA-256, `REQ-006-03`).
- `esp_err_t ota_commit()` - `esp_ota_set_boot_partition()`; only after a
  successful `ota_end()`; the active slot and `otadata` are untouched until
  then (`REQ-006-02`).
- `void ota_abort()` - `esp_ota_abort()`; safe from any WRITING state
  (client disconnect mid-transfer, `REQ-006-06`).
- `const char *ota_state_str()` - maps to `status: ota_state`
  (`valid`/`pending_verify`/`rollback`, `REQ-005-05`).
- `void ota_schedule_health_marking()` - arms the `esp_timer` one-shot
  `CONFIG_APP_MARK_VALID_GRACE_MS` after SSH is listening; the callback calls
  `esp_ota_mark_app_valid_cancel_rollback()`. Link state is deliberately not
  a condition (`REQ-002-05`, `NFR-000-04`). With
  `CONFIG_APP_MARK_VALID_DISABLE=y` the marking is skipped and the state is
  logged loudly at boot (test-only, `REQ-002-05`).

`header/ota_scp_sink.hpp`:

- `void ota_scp_begin()` - start a new SCP receive session in the command
  slot (resets the committed flag).
- `ScpStep ota_scp_step(WOLFSSH &ssh)` - one non-blocking step of the wolfSSH
  SCP receive session, called by the SSH event loop while the session's
  socket is readable or on the 10 ms tick; returns `Running`, `Committed` or
  `Failed`. Each step calls `wolfSSH_SCP_accept()` once on the non-blocking
  session - the documented re-entry point after `WS_SCP_INIT`, not
  `wolfSSH_accept()` - and interprets the want states. `wolfSSH_SCP_accept()`
  can process several file chunks per call, so the work of one step is not
  bounded to a single chunk; accepted trade-off: flash erase/write during an
  upload can exceed the 50 ms bridge latency target (`NFR-000-07`), while the
  bridge stays functional and byte-exact and other commands keep the target
  (`SPEC-010`). The committed flag is checked after every step, so a peer
  closing right after the transfer cannot abort an already committed update.
  The SCP receive callbacks do the work:
  - open: the destination must be `/firmware.bin` (or `firmware.bin`); any
    other path is rejected with a clear SCP error **before any bytes are
    written** (`REQ-006-01`), then `ota_begin()`.
  - write: `ota_write()` per receive callback chunk; each `esp_ota_write()`
    is bounded to 4096 B (a larger callback chunk is split).
  - complete: `ota_end()` -> on success `ota_commit()` -> send
    "Update successful; rebooting..." (SSH extended data, staged in the
    session's output buffer) and report `Committed` (`REQ-006-04`); the
    caller then sends the exit status and closes the channel, sets the
    command-slot entry's `reboot_pending` flag and the SSH event loop
    restarts the device after the session cleanup - the `reboot` command
    pattern (`SPEC-007`): without the exit status the scp client waits for the
    connection to die, and the reboot kills the guest before the TCP close
    reaches it. The reboot decision is based on the commit having succeeded,
    not on the SCP return code: after the commit the peer may close the
    channel, which surfaces as `WS_FATAL_ERROR` and must not abort an already
    committed update.
  - any error (short file, wrong magic, SHA mismatch, write error, capacity
    exceeded): `ota_abort()`, clear SCP error, **the current firmware keeps
    running** (`REQ-006-03`, `NFR-000-02`); returns `Failed`; the caller
    closes with exit status 1 and a clean channel close.
- A client disconnect or an SCP idle timeout (`kIdleTimeoutMs = 120000`, no
  progress, `SPEC-006`) ends the scp step; the caller calls `ota_abort()`, a
  timeout exits with status 1 and a clean channel close, the command slot
  frees and the device stays fully operational (`REQ-006-06`).

## Internal interface description

none beyond the public interfaces (single caller: `ssh_server`).

## Private function description

- `ota_scp_sink_recv()` - the wolfSSH SCP receive callback registered with
  `wolfSSH_SetScpRecv(ctx, ...)` by `ssh_server`; it routes `WOLFSSH_SCP_*`
  states to `OtaUpdate` (open/write/complete/abort) and is invoked from the
  non-blocking `wolfSSH_SCP_accept()` step. `ctx` is the session's
  `SshChannel` for the announcement on stderr. The exact hook surface of
  wolfSSH 1.6.0 is verified against the pinned version at implementation
  time; real `scp` is mandatory (`REQ-006-01`), so there is no fallback
  upload path (the stdin `update-firmware` command was removed from the
  requirements, 2026-11-07).
- `progress_log()` - bytes-received/total at most every 256 kB (`REQ-006-05`).

## Implementation

- Streaming only: no full-image RAM buffer; each callback chunk is written
  immediately through `ota_write()`, which bounds each `esp_ota_write()` to
  4096 B (`NFR-000-06`, `REQ-006-02`). The payload is never stored as a
  file.
- Power loss safety: an interrupted upload leaves `otadata` pointing at the
  old slot, so the device boots the old image (`REQ-006-04`); an aborted
  transfer leaves no half-written slot selected (`NFR-000-04`).
- At most one update runs at a time because only the command slot runs `scp`
  and it runs one command at a time (`REQ-006-06`, `REQ-003-05`). A second
  `scp` request while an upload runs waits in the SSH connection table: if the
  first commit triggers the reboot, the waiting session ends with the reboot;
  if the first upload fails or is aborted, the waiting upload proceeds
  normally. A parallel console bridge session is unaffected until the
  post-update reboot ends it (`REQ-006-06`, `REQ-003-05`). The OTA state is a
  single static instance touched only by the SSH task (same task, no lock).
  A client disconnect mid-transfer (`ota_abort()`) leaves a parallel console
  bridge session unaffected.
- The SCP transfer itself provides the client-side progress bar; the device
  adds the low-rate log and the final result (`REQ-006-05`).
- After a successful update the device reboots into the new slot; the new
  image is pending-verify until the grace period elapses (`REQ-006-04`,
  `REQ-002-05`).

## Tests

- QEMU-05 (scp a distinct-version image -> OTA write, `set_boot_partition`,
  reboot into v2 read from UART0), QEMU-06 (truncated/garbage image and a
  wrong destination path -> `ota_abort()`, v1 keeps running), QEMU-07
  (rollback via the `CONFIG_APP_MARK_VALID_DISABLE=y` image), QEMU-12 (a
  committed upload ends a parallel console bridge and a waiting `scp` session
  with the reboot) (`SPEC-012`).
- The repeated connect/disconnect heap loop and the concurrent heap loop also
  cover aborted transfers (`REQ-003-07`, `REQ-003-05`).
