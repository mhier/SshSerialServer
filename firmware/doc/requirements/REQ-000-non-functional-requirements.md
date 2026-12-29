# REQ-000 — Non-Functional Requirements

**Category:** Non-functional (applies to all functional requirements)
**Priority convention:** Must / Should / May (MoSCoW)
**Status:** Changed (2026-12-29)

> **Changed (2026-12-29):** concurrency rules for two session slots
> (`REQ-003-05`): lockout protection per executing session, resource budget,
> latency and README limitation wording.
>
> NFR IDs are `NFR-000-NN`. Functional requirement IDs are `REQ-<doc>-NN`
> (see `REQ-001` … `REQ-012`). Every functional requirement is additionally
> bound by the NFRs in this document.

---

## NFR-000-01 — Security: remote access is SSH-only and key-only (Must)

- The only remote entry point is the SSH server. There is no telnet, HTTP,
  UDP control channel or unauthenticated UART command interface.
- Authentication is **public key only**. Password and keyboard-interactive
  authentication must be refused, not merely discouraged.
- The device must never store, transport or accept a plaintext password.
- The host private key must never be embedded in the firmware image; it is
  generated on the device and persisted locally.

**Acceptance:** host `ssh -o PreferredAuthentications=password` and
`ssh -o PreferredAuthentications=keyboard-interactive` are refused while a
valid key login succeeds.

## NFR-000-02 — Security: firmware updates are authenticated by transport + integrity check (Must)

- A firmware update is only accepted over the authenticated SSH channel.
- Every uploaded image is integrity-checked by the OTA layer (ESP image magic,
  app descriptor, appended SHA-256) before it is allowed to be booted.
- No eFuse burning, Secure Boot v2 or flash encryption is performed. The
  residual risk (physical flash access, no signed images) is documented.

**Acceptance:** a truncated or corrupted upload is rejected and the running
firmware continues; documented in `firmware/README.md` under "security scope".

## NFR-000-03 — Safety: operation is fail-safe, all keys are equal, lockout is impossible (Must)

- Dual OTA slots plus rollback: a firmware image that does not become healthy
  is rolled back automatically by the bootloader.
- **All authorized keys are equal.** The bootstrap key from Kconfig is a
  *source* of keys (an initial seed), not a privileged key: it is displayed,
  added, removed and counted exactly like a key added at runtime, and `key
  clear` treats it the same way. There is no "root" key with a special status.
- Lockout prevention instead rests on one invariant: **the key that
  authenticated the current session can never be removed by that session**
  (neither by `key remove` nor by `key clear`). Consequently the number of
  usable keys can never reach zero over SSH — removing the last key always
  requires being logged in with a different, still-existing key.
- With the two session slots (`REQ-003-05`), the protected key is the key that
  authenticated the session executing the key command; a key that authenticated
  a concurrently active console session is not protected. The invariant holds
  unchanged, because the executing session's own key cannot be removed and
  therefore at least one key always remains.
- All control actions (RPi power, fan) have fail-safe defaults at boot: the
  RPi power button is released, BOOT_SEL is not asserted, the fan starts with a
  soft-start ramp.

**Acceptance:** logged in with the only configured key, both
`key remove <that key>` and `key clear yes` are refused with an explicit
message and the session keeps working; a deliberately unhealthy image rolls
back (QEMU test 7).

## NFR-000-04 — Reliability: unattended long-term operation (Must)

- The device runs unattended in the fan airflow of the board with no
  local user; it must survive WiFi outages, SSH client disconnects and
  failed/aborted transfers without needing a power cycle.
- A stalled or dead session in one slot must never affect the session in the
  other slot (`REQ-003-05`).
- A task watchdog covers the SSH, network and fan tasks.
- Aborted or partially received updates leave no half-written boot slot
  selected.

**Acceptance:** disconnect an `scp` transfer mid-flight → device still
reachable and running the previous firmware.

## NFR-000-05 — Safety: fan drive protects the board's LC input filter (Must)

- The fan PWM output must never jump from 0 to full duty; a soft-start ramp
  (≈1 s, 0 → operating point, i.e. fixed duty or setpoint) is mandatory to limit
  inrush into L1 (1 mH).
- Duty is clamped to a safe band (0.05 … 0.90) **in both modes**; the closed-loop
  integrator has anti-windup.
- A stalled fan (0 RPM while duty > 0) must not cause the closed loop to run away;
  in open loop the duty is fixed and cannot run away at all.

**Acceptance:** on hardware, duty ramps monotonically from 0 to the operating point
(setpoint or fixed duty) over the configured soft-start time (fan test in the
hardware checklist).

## NFR-000-06 — Resource budget: fits the board and the partition table (Must)

- Target flash is 4 MB; the app image must fit in the OTA slot of `0x150000`
  bytes (1,376,256 B; ≈1.31 MiB), with two app slots, `otadata`, `nvs` and
  LittleFS.
- No external RAM/PSRAM. Buffers must be small, bounded **and statically
  allocated**: the update path streams, it must **not** buffer a whole ~1.3 MB
  image in RAM (`NFR-000-13`).
- Own code performs **no heap allocation at all** (no `new`, no `malloc`, no
  container that allocates behind our back); the only dynamic allocation in the
  image is inside third-party C libraries (wolfSSL/wolfSSH, lwIP) and must be
    bounded and provably leak-free across connect/update cycles.
  - Long-lived buffers (the Pi-console history ring of `REQ-008-07`) are sized by
    Kconfig and counted against the budget; the default (`REQ-011-05`) must leave
    the image within `NFR-000-06`.
- Init RAM must fit the ESP32-WROOM-32 static DRAM budget with wolfSSL/wolfSSH,
  lwIP and WiFi active.
- The two concurrent session slots (`REQ-003-05`: one console bridge, one
  command) must fit the same budget: the default configuration leaves room for
  both, and the heap returns to the same baseline after concurrent sessions
  end.
- wolfSSL is trimmed through the single `user_settings.h` (no TLS/DTLS,
  Curve25519 KEX, Ed25519, AES-GCM/CTR, HMAC-SHA2, SHA-256/512).

**Acceptance:** `idf.py size` reports app size < 1 310 720 bytes and no
over-sized static allocations; free heap after boot equals free heap after
repeated connect/update cycles and after concurrent bridge + command cycles
(heap is only consumed by the C libraries and returns to its baseline).

## NFR-000-07 — Performance: usable interactive latency and update throughput (Must)

- Serial-console bridge latency (RPi UART → SSH channel, one direction) must be
  ≤ 50 ms for interactive use (`REQ-008-03`).
- An `ssh` session that only prints the help text, or runs `status`/`fan`/`key
  list`, must respond in <= 500 ms on an established connection, also while a
  console bridge session is active; waiting for the command slot behind an RPi
  power sequence (`REQ-003-05`) is exempt.
- The bridge latency target also holds while a command session runs in parallel.
- A firmware upload over WiFi Should complete in the same order of magnitude as
  the link allows; the streaming sink must not become the bottleneck
  (bounded write sizes per callback).
- Tacho RPM is estimated from edge timestamps with the control loop running at
  **10 Hz**: every loop iteration consumes a fresh estimate, and the period
  measurement itself is not quantised to the control period.

**Acceptance:** measured on hardware (bridge latency, upload duration) and
documented in the README as measured values.

## NFR-000-08 — Maintainability: modern C++, one module per concern, all tunables in Kconfig (Must)

- **Language: modern C++** (see `NFR-000-13`) — not plain C. Files are `.cpp`
  (implementation) and `.hpp` (interfaces).
- Source layout is fixed: `firmware/src/` + `firmware/header/` (all public
  headers), no `main/`, and **exactly two** `CMakeLists.txt`
  (project root + `src/`) with source discovery by glob.
- Every module (`netif`, `keyring`, `hostkey`, `ssh_server`, `ssh_help`,
  `ssh_commands`, `ota_scp_sink`, `rpi_control`,
  `serial_bridge`, `ota_update`, `fan`) exposes one header and has no hidden
  cross-module dependencies outside those headers.
- All behaviour that an installer may need to change (WiFi credentials,
  bootstrap key, hostname, port, GPIOs, timings, thresholds) is a Kconfig
  option with a sane default — never a magic number in the code.
- Module boundaries keep a later move to host-based unit tests cheap
  (no ESP-IDF types in the module interfaces where avoidable).

**Acceptance:** code review checklist; adding a new source file requires no
build-file edit.

## NFR-000-09 — Portability/emulation: runs on real hardware and in QEMU (Must)

- A build-time switch selects the network backend: real WiFi STA for hardware,
  the emulated OpenCores Ethernet driver under QEMU. Both hand the same
  socket/netif object to the SSH server, so SSH/SCP code is identical.
- Emulation-only switchgear (`CONFIG_APP_QEMU_TEST`,
  `CONFIG_APP_MARK_VALID_DISABLE`) must be off by default and must not
  change real-hardware behaviour. Any behaviour that can only be emulated
  (no Wi-Fi, no GPIO matrix, no fan/tacho GPIO timing) must be explicitly listed as
  hardware-only verification.
- Target framework is ESP-IDF 5.x (not Arduino); managed component versions
  are pinned.

**Acceptance:** the same `src/` builds for `IDF_TARGET=esp32` in both
configurations; the list of hardware-only items is complete and matches
`REQ-012`.

## NFR-000-10 — Testability: automated QEMU smoke tests plus a hardware checklist (Must)

- Boot, persistence, SSH login, key management, `scp`-to-OTA, corrupt-image
  rejection and rollback logic are covered by automated tests under
  `firmware/test/qemu/`.
- Tests must be repeatable and must not depend on the developer's machine
  (no fixed IP assumptions beyond the QEMU user-mode network, no manual steps).
- Every requirement marked "QEMU-testable" in `REQ-001` … `REQ-012` has a
  corresponding test case; everything else is on the hardware checklist.

**Acceptance:** `pytest` in `firmware/test/qemu/` runs green on a machine with
ESP-IDF + `qemu-xtensa` installed; each test's mapping to requirement IDs is
recorded in `REQ-012`.

## NFR-000-11 — Operability: everything needed for out-of-band verification is logged (Must)

- ESP32 log output stays on UART0 at the IDF console baud rate and must
  **never** be emitted on UART2 (the Raspberry Pi console) while bridging.
- Host-key fingerprint and the SSH listen address/port are printed on UART0 at
  boot so a user can verify the host key out of band.
- Rejected authentication attempts are logged together with the offered key
  fingerprint.
- The `status` command reports version, uptime, link state, IP/RSSI, fan RPM
  and duty.

**Acceptance:** boot log contains both fingerprints; a failed login leaves a
log line naming the offered fingerprint.

## NFR-000-12 — Licensing and documentation (Must)

- GPLv3 is acceptable for the firmware. wolfSSH is GPLv3-or-commercial; the
  firmware inherits GPLv3 when distributed. The license and the exact
  component versions are documented in `firmware/README.md`.
- `firmware/README.md` documents: toolchain install, build/flash, key
  handling/rotation, interactive and exec command reference, tunables,
  QEMU test invocation, measured limitations (one console bridge session at a
  time plus one command session, `REQ-003-05`) and the hardware verification
  checklist.

**Acceptance:** a user with no prior knowledge can go from a clean machine to a
running, SSH-reachable device using only the README.

## NFR-000-13 — Implementation language: modern C++ with minimal heap and RAII (Must)

- The firmware is written in **modern C++** (at least C++20, raised explicitly in
  the component build if the IDF default is lower) and follows the project coding
  standard: **static storage by default, no heap in project-owned code, RAII for
  the few unavoidable C-library allocations, no exceptions/RTTI, no allocating
  standard containers, no plain-C files except third-party sources.**
- The full, normative rules — heap policy, the list of RAII wrappers, static
  tasks, interface/failure conventions and style — are in
  [`SPEC-000`](../specifications/SPEC-000-coding-standard.md).

**Acceptance:** code review plus the grep-based check defined in `SPEC-000`
(no `malloc|calloc|realloc|free|new |delete|std::string|std::vector` in
`src/`/`header/` outside the documented RAII wrappers); free heap stable across
repeated sessions (`NFR-000-06`).
