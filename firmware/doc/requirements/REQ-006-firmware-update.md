# REQ-006 — Firmware Update (scp → OTA, Validation, Rollback)

**Category:** Update mechanism
**Status:** Changed (2026-12-29)

> **Changed (2026-12-29):** update state and reboot consequences restated for
> the two-slot model (`REQ-003-05`).

---

## REQ-006-01 — Primary update path is a real `scp` (Must)

A firmware image is uploaded with the stock OpenSSH client:

```sh
scp -O -P 22 build/esp32serialconsole.bin console@<host>:/firmware.bin
```

`-O` selects the legacy SCP protocol (OpenSSH 9.0 and later default to SFTP,
which the firmware does not implement). The build provides `make ota` as a
convenience target for the host `pvecon` (configured SSH user and port, default
SSH identity).

The server implements the SCP receiver itself (wolfSSH `WOLFSSH_SCP`, server
side, `scp -t …` exec request). The payload is streamed to the OTA layer
(`REQ-006-02`) and is **not** stored as a file.

- Only the documented destination is accepted: `/firmware.bin` (also
  `firmware.bin`). Any other path is rejected with a clear error before any
  bytes are written, so a mistyped `scp` target cannot silently trigger an
  update.

**Rationale:** no custom client tooling, no Arduino, no web upload endpoint.

## REQ-006-02 — Streaming sink into the inactive OTA slot (Must)

- Received bytes are streamed straight into the inactive OTA partition through
  the SCP receive callback → `ota_update` module → `esp_ota_begin()` /
  `esp_ota_write()` / `esp_ota_end()`.
- **No full-image RAM buffer** (`NFR-000-06`); each callback chunk is written
  immediately and bounded (bounded write size, e.g. ≤ 4 kB per write).
- The target partition is always the *inactive* slot (`esp_ota_get_next_update_partition`),
  so the running image is never overwritten.
- The active slot and `otadata` are not modified until the image is complete and
  valid.

## REQ-006-03 — Validation before switching (Must)

- `esp_ota_end()` must succeed (ESP image magic, app descriptor, appended
  SHA-256) before the boot partition is switched.
- Only then is `esp_ota_set_boot_partition()` called, and the SCP reply is a
  success only after that call succeeded.
- On any error (short file, wrong magic, SHA mismatch, partition write error,
  size > slot capacity) the implementation calls `esp_ota_abort()`, reports a
  clear error to the client and **the current firmware keeps running**
  (`NFR-000-02`).
- A file larger than the slot size is rejected as soon as the capacity is
  exceeded, not after the whole transfer.

## REQ-006-04 — Reboot and rollback (Must)

- After a successful update the device reboots into the new slot; the reboot is
  announced to the client before the channel closes. The post-update reboot
  ends every active session, including a parallel console bridge session
  (`REQ-003-05`).
- `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`; the new image marks itself valid
  only when healthy (`REQ-002-05`), otherwise the bootloader rolls back to the
  previous image which continues to serve.
- `CONFIG_APP_MARK_VALID_DISABLE=y` (test-only) forces the rollback path and is
  logged loudly at boot.
- The update path must be safe against power loss: an interrupted upload leaves
  `otadata` pointing at the *old* slot, so the device boots the old image.

## REQ-006-05 — Progress and reporting (Should)

- The SCP transfer itself provides the client-side progress bar; the device
  additionally logs bytes received / total at a low rate (e.g. every 256 kB) and
  the final result.
- `status` reports the running slot label and OTA state so an operator can
  confirm which image is active after an update.

**Verification:** QEMU test 5 (update to a distinct version, asserted from the
boot log) and test 6 (corrupt image → abort, old image keeps running).

## REQ-006-06 — Update state (Must)

- At most one update may be in progress at a time: the upload runs in the
  command slot (`REQ-003-05`), and a second `scp` request arriving meanwhile
  waits for the slot.
- If the first upload commits, the device reboots (`REQ-006-04`) and the
  waiting session ends with the reboot; if the first upload fails or is
  aborted, the waiting upload proceeds normally.
- A console bridge session (`REQ-008`) may run in parallel to an upload and is
  unaffected until the post-update reboot ends it (`REQ-003-05`).
- If the client disconnects mid-transfer, the OTA handle is aborted and released
  (`esp_ota_abort()`), the device remains fully operational and a parallel
  console bridge session is unaffected.

## REQ-006-07 — Update tooling requirements (Must)

- Images are built by the normal IDF build (`idf.py build`), producing
  `build/esp32serialconsole.bin`; `make ota` uploads it to
  `<user>@pvecon:/firmware.bin` with `scp -O` using the default SSH key.
- The QEMU test helpers must be able to build a **second, distinct** image and
  place it in the other OTA slot (`esptool.py merge_bin` /
  `parttool.py write_partition`) so rollback and slot-switch behaviour can be
  tested without a real `scp` when needed.
