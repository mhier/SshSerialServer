# SPEC-008 - ota_update + ota_scp_sink (firmware update)

**Classes:** `OtaUpdate`, `OtaScpSink`
**Synopsis:** streams an scp upload into the inactive OTA slot with
validation, commit, abort and grace-period health marking.
**Implements:** `REQ-006-01` ... `REQ-006-06`, `REQ-002-05`, `NFR-000-02`,
`NFR-000-04`, `NFR-000-06`.
**Status:** Implemented (finalised 2026-12-12)

---

## Object lifecycle

Both are static singletons. `OtaUpdate` holds the `esp_ota` state machine
(IDLE -> WRITING -> ENDED -> COMMITTED or ABORTED); it is entered on the first
SCP file-open and reset on every close. `OtaScpSink` drives one wolfSSH SCP
receive session, wired to `OtaUpdate`, inside the session that ran the `scp`
command; it does not outlive that session.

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

- `bool ota_scp_run(WOLFSSH &ssh, SshChannel &ch)` - drives the wolfSSH SCP
  receive session for this connection:
  - open: the destination must be `/firmware.bin` (or `firmware.bin`); any
    other path is rejected with a clear SCP error **before any bytes are
    written** (`REQ-006-01`), then `ota_begin()`.
  - write: `ota_write()` per receive callback chunk.
  - complete: `ota_end()` -> on success `ota_commit()` -> send
    "Update successful; rebooting..." and return `true` (`REQ-006-04`); the
    caller then releases the client through the SSH protocol (exit status,
    channel close) and the `ssh_server` task restarts the device after the
    session cleanup - the `reboot` command pattern (`SPEC-007`): without the
    exit status the scp client waits for the connection to die, and the
    reboot kills the guest before the TCP close reaches it. The reboot
    decision is based on the commit having succeeded, not on the SCP return
    code: after the commit the peer may close the channel, which surfaces as
    `WS_FATAL_ERROR` and must not abort an already committed update.
  - any error (short file, wrong magic, SHA mismatch, write error, capacity
    exceeded): `ota_abort()`, clear SCP error, **the current firmware keeps
    running** (`REQ-006-03`, `NFR-000-02`); returns `false`.

## Internal interface description

none beyond the public interfaces (single caller: `ssh_server`).

## Private function description

- `scp_port_hooks()` - the wolfSSH file-I/O hook adapters (open/write/close
  over `OtaUpdate`). The exact hook surface of wolfSSH 1.4.20 is verified
  against the pinned version at implementation time; real `scp` is mandatory
  (`REQ-006-01`), so there is no fallback upload path (the stdin
  `update-firmware` command was removed from the requirements, 2026-11-07).
- `progress_log()` - bytes-received/total at most every 256 kB (`REQ-006-05`).

## Implementation

- Streaming only: no full-image RAM buffer; each callback chunk is written
  immediately and bounded (`NFR-000-06`, `REQ-006-02`). The payload is never
  stored as a file.
- Power loss safety: an interrupted upload leaves `otadata` pointing at the
  old slot, so the device boots the old image (`REQ-006-04`); an aborted
  transfer leaves no half-written slot selected (`NFR-000-04`).
- At most one update runs at a time, guaranteed by the single-session model
  (`REQ-006-06`, `REQ-003-05`).
- The SCP transfer itself provides the client-side progress bar; the device
  adds the low-rate log and the final result (`REQ-006-05`).
- After a successful update the device reboots into the new slot; the new
  image is pending-verify until the grace period elapses (`REQ-006-04`,
  `REQ-002-05`).

## Tests

- QEMU-05 (scp a distinct-version image -> OTA write, `set_boot_partition`,
  reboot into v2 read from UART0), QEMU-06 (truncated/garbage image and a
  wrong destination path -> `ota_abort()`, v1 keeps running), QEMU-07
  (rollback via the `CONFIG_APP_MARK_VALID_DISABLE=y` image) (`SPEC-012`).
- The repeated connect/disconnect heap loop also covers aborted transfers
  (`REQ-003-07`).
