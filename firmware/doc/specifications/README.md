# Specifications index - ESP32SerialConsole firmware

Derived design for the requirements in `../requirements/`. Each specification
references the requirement IDs it implements; the requirements stay
behaviour-level, the concrete design lives here. Finalised 2026-12-12 after
the design interview (decisions recorded in the documents and in the
requirements); status `Implemented` means the design is built and covered by
the automated tests of `SPEC-012`, `Not Started` means the design is still
waiting for its implementation session.

**Concurrent sessions (finalised 2026-12-29):** the specifications describe the
two concurrent SSH session slots (`REQ-003-05`): a single multiplexing SSH task
with a non-blocking event loop (design decision D1 in `SPEC-002`), the console
and command slots with the waiting-command FIFO, `console kill`, the new
`status` fields, and QEMU tests 12/13 plus the concurrent heap loop. All
specification documents are `Implemented` and covered by the automated tests
of `SPEC-012`.

| Spec | Implements | Content |
|---|---|---|
| [SPEC-000](SPEC-000-coding-standard.md) | `NFR-000-13`, `NFR-000-08` | coding standard: modern C++, static-storage/heap policy, RAII wrappers, static tasks, interface/failure conventions, style, grep acceptance check (incl. concurrent-session heap stability); scope note exempts host test code |
| [SPEC-001](SPEC-001-build-and-configuration.md) | `REQ-011-01` ... `REQ-011-10` | build system: the project and component `CMakeLists.txt` plus the `cmake/` modules, directory layout (incl. `test/host/`), pinned dependencies (`wolfssh = 1.6.0`, `wolfssl = 5.9.4`, ESP-IDF 5.5.6), single `user_settings.h` (`SINGLE_THREADED` retained), full Kconfig option list, partition table, `sdkconfig.defaults`, `FW_VERSION_OVERRIDE`, build hygiene, self-contained build directory (dependency lookup and install, managed pytest, `make`/`make test`/`make flash`) |
| [SPEC-002](SPEC-002-architecture.md) | `NFR-000-08`, `NFR-000-09` | architecture: module map, design decisions D1-D13 with justifications (D1: one multiplexing SSH task, two fixed session slots, static connection table), boot/session life cycle, task model, shared state and concurrency, external protocols, static memory budget |
| [SPEC-003](SPEC-003-netif.md) | `REQ-010` | netif: Wi-Fi STA / QEMU OpenCores Ethernet backends behind one ready/socket contract; backlog 4 for the SSH connection table |
| [SPEC-004](SPEC-004-hostkey.md) | `REQ-003-02` | hostkey: Ed25519 host key generation, LittleFS persistence, fingerprint, regen (concurrent handshake sees old or new key) |
| [SPEC-005](SPEC-005-keyring.md) | `REQ-004` | keyring: flat key model, seed import, NVS store, validation, fingerprints, lockout invariant per executing session, pure parsing core |
| [SPEC-006](SPEC-006-ssh-server.md) | `REQ-003` | ssh_server: single non-blocking event loop with two fixed slots (exclusive console bridge, FIFO command), 4-entry connection table, refusal/hint and `console kill`, per-session state and output staging, public-key-only auth, leak-free sessions, README updates |
| [SPEC-007](SPEC-007-command-interface.md) | `REQ-005`, `REQ-007-08` | command interface: the complete command/protocol reference (incl. `console kill` and manual BOOT_SEL control), request classification, parser rules, event-loop stepped sequence waits, `status` fields (`sessions`, `console_session`), generated help text, README command reference |
| [SPEC-008](SPEC-008-ota-update.md) | `REQ-006`, `REQ-002-05` | ota_update + ota_scp_sink: non-blocking SCP step in the command slot, waiting upload, parallel console bridge, streaming into the inactive slot, validation, commit/abort, health marking |
| [SPEC-009](SPEC-009-rpi-control.md) | `REQ-007` | rpi_control: power-cycle `restart`/`recovery` sequences holding the command slot in parallel to a console bridge, manual BOOT_SEL control, pure state machine in a dedicated task |
| [SPEC-010](SPEC-010-serial-bridge.md) | `REQ-008` | serial_bridge: single-owner UART2 reader, history ring, single console bridge stepped by the SSH event loop with replay, client-direction escape and `console kill` termination |
| [SPEC-011](SPEC-011-fan-control.md) | `REQ-009` | fan: LEDC/edge-timed tacho, pure PI loop, soft start, stall handling, persisted two-mode setting, pure control core |
| [SPEC-012](SPEC-012-test-plan.md) | `REQ-012` | test plan: Catch2 host unit tests for the pure cores (incl. request classification), pytest script tests for the build/check helper scripts, QEMU smoke tests QEMU-01...13 + heap loops, traceability, concurrent-access and manual BOOT_SEL hardware checklist |
