# REQ-002 — Boot Sequence and System Services

**Category:** System services (boot, storage, persistence, health)
**Status:** Changed (2026-12-29)

> **Changed (2026-12-29):** watchdog and dead-session isolation rules for the
> two session slots (`REQ-003-05`).

---

## REQ-002-01 — Deterministic boot order (Must)

`app_main()` initialises, in this order, before the device is considered up:

1. NVS (`nvs_flash_init()`, erase+retry on `NO_FREE_PAGES`/`NEW_VERSION_FOUND`),
   then the task-watchdog post-mortem store (`REQ-002-06`).
2. LittleFS mount on the data partition.
3. Host key load/create (see `REQ-003`).
4. Network backend bring-up (see `REQ-010`).
5. SSH server task start (see `REQ-003`).
6. Fan task start, gated by `CONFIG_APP_FAN_ENABLE` (see `REQ-009`).
7. UART2 history reader start, gated by `CONFIG_APP_RPI_HISTORY_ENABLE` (see
   `REQ-008-08`) — this begins capturing Pi output immediately, before any
   session exists.
8. Rollback grace timer / health marking (see REQ-002-05).

Failures of steps 1–5 are fatal and are logged with the ESP-IDF error name;
steps 6–7 log a warning and continue (the SSH server must stay reachable).

**Verification:** QEMU test 1 (boot smoke).

## REQ-002-02 — Persistent key/value storage in NVS (Must)

- NVS is used for the authorized-key keyring (namespace `sshkeys`, see
  `REQ-004`), the **fan speed setting** (namespace `fanconf`, see `REQ-009-06`)
  and the task-watchdog post-mortem record (namespace `postmort`, one `record`
  blob, see `REQ-002-06`), plus small counters/flags (e.g. boot-count
  diagnostics).
- NVS must survive OTA updates unchanged; the update path never erases NVS.
- NVS handles are opened lazily and closed when unused (RAII,
  `NFR-000-13`); a single NVS partition is shared by the namespaces.

## REQ-002-03 — LittleFS filesystem (Must)

- A LittleFS instance is mounted at `/littlefs` on the `spiffs`-subtype data
  partition (≈1.31 MB, see `REQ-011`).
- LittleFS holds the SSH host key (and no other persistent data).
- The filesystem is **never** reformatted automatically. A mount failure is
  reported as an explicit error in the boot log and the device continues with an
  in-RAM host key plus a warning (a reformat would silently destroy the stored
  host key and change the host identity). Recovering a corrupt LittleFS is a
  deliberate manual action (erase+reflash), not an automatic one.

**Verification:** QEMU test 2 (host-key/NVS persistence across a re-run on the
same flash image).

## REQ-002-04 — Diagnostics at boot (Must)

At boot the ESP32 logs (UART0 only):

- firmware version + build ID, target, IDF version,
- hostname, SSH port, configured user,
- network backend and IP address once acquired,
- LittleFS mount result and free space,
- fingerprint of the loaded SSH host key (SHA-256, `SHA256:…` Base64),
- number of authorized keys (all equal; origins shown per key in `key list`) — **not** the keys themselves,
- loaded fan setting (mode `open`/`closed` plus duty or setpoint, and whether it
  came from NVS or was defaulted),
- free heap after initialisation,
- a stored task-watchdog post-mortem record from the previous boot (see
  `REQ-002-06`), when one was captured.

**Verification:** QEMU test 1 asserts version, mount result and host-key
fingerprint lines.

## REQ-002-05 — Health marking / rollback grace period (Must)

- With `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`, a freshly booted image is in
  the "pending verify" state.
- The app calls `esp_ota_mark_app_valid_cancel_rollback()` only after it is
  healthy: the SSH server is listening **and** `CONFIG_APP_MARK_VALID_GRACE_MS`
  has elapsed. The network/link state is deliberately **not** a condition: a
  healthy image must not be rolled back because Wi-Fi is down at boot
  (`NFR-000-04`). Link bring-up is best-effort and does not gate health marking.
- `CONFIG_APP_MARK_VALID_DISABLE=y` exists only to let the QEMU test force a
  rollback; it is off in all shipped configurations and its presence must be
  visible in the boot log.

**Verification:** QEMU test 7.

## REQ-002-06 — Task watchdog (Must)

- The IDLE task watchdog and a task watchdog on the SSH, network and fan tasks
  are enabled (`CONFIG_ESP_TASK_WDT_*` plus per-task
  `esp_task_wdt_add()`/`esp_task_wdt_reset()`). Every active SSH session is
  covered.
- A hung SSH session (blocking wolfSSH I/O) must not starve the watchdog: the
  socket receive has a timeout, so a dead peer frees the session instead of
  hanging it forever; a dead or stalled session in one slot must not affect
  the session in the other slot (`REQ-003-05`).
- **A timeout panics and reboots** (`CONFIG_ESP_TASK_WDT_PANIC=y` with
  `CONFIG_ESP_SYSTEM_PANIC_PRINT_REBOOT=y`): a printing-only watchdog leaves a
  hung device unreachable, so the build fails when the panic option is off.
- **Post-mortem record:** the watchdog ISR captures, in RTC no-init memory
  (ISR-safe: no flash, no lock), the uptime, the failing cores, the tasks that
  did not reset the watchdog and the tasks running on both cores. The next
  boot (step 1 of `REQ-002-01`) stores the capture in NVS **only when no
  record is stored yet**, so consecutive crashes and reboots cause no further
  flash writes; `status` presents the record and then clears it
  (`REQ-005-05`), which re-arms the store for the next crash.

**Verification:** QEMU test: kill the client mid-session → device accepts a
new connection within the socket timeout.

## REQ-002-07 — Versioning (Must)

The firmware exposes a single version string, taken from `git describe --dirty`
at build time. There is **no** Kconfig fallback string: the build fails if no
version can be derived. The single exception is the test-only CMake cache
variable `FW_VERSION_OVERRIDE` (2026-12-12 decision), which the QEMU test
helper sets to build a second, distinct image (`REQ-012-01`); it is never set
for shipped builds. The version is:

- printed at boot,
- shown in the interactive banner and in `status`,
- different between the two images used in the update tests (so QEMU tests can
  prove which slot is running).

**Verification:** QEMU tests 5 and 7 read the version string from the console.

## REQ-002-08 — Hostname and addressing (Should)

- `<hostname>` is a Kconfig option (default `esp32serialconsole`). It is used
  in the banner and `status`, and sent as the DHCP client hostname so the
  network's DHCP server can map the device.
- Addressing uses the local network: a DHCP reservation for the device plus a
  DNS record on the operator's DNS server (e.g. a pihole A record), or the raw
  IP address, which is logged at boot and reported in `status`.
- **mDNS is deliberately not used** (2026-12-12 decision): the deployment runs
  a DNS server (pihole), and dropping mDNS removes a component and a boot step.
  The `espressif/mdns` dependency is not declared.
