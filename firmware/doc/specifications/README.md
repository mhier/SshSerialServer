# Specifications index - ESP32SerialConsole firmware

Derived design for the requirements in `../requirements/`. Each specification
references the requirement IDs it implements; the requirements stay
behaviour-level, the concrete design lives here. Finalised 2026-12-12 after
the design interview (decisions recorded in the documents and in the
requirements); status `Implemented` means the design is built and covered by
the automated tests of `SPEC-012`, `Not Started` means the design is still
waiting for its implementation session.

| Spec | Implements | Content |
|---|---|---|
| [SPEC-000](SPEC-000-coding-standard.md) | `NFR-000-13`, `NFR-000-08` | coding standard: modern C++, static-storage/heap policy, RAII wrappers, static tasks, interface/failure conventions, style, grep acceptance check; scope note exempts host test code |
| [SPEC-001](SPEC-001-build-and-configuration.md) | `REQ-011-01` ... `REQ-011-10` | build system: the project and component `CMakeLists.txt` plus the `cmake/` modules, directory layout (incl. `test/host/`), pinned dependencies (`wolfssh = 1.6.0`, `wolfssl = 5.9.4`, ESP-IDF 5.5.6), single `user_settings.h`, full Kconfig option list, partition table, `sdkconfig.defaults`, `FW_VERSION_OVERRIDE`, build hygiene, self-contained build directory (dependency lookup and install, managed pytest, `make`/`make test`/`make flash`) |
| [SPEC-002](SPEC-002-architecture.md) | `NFR-000-08`, `NFR-000-09` | architecture: module map, design decisions D1-D13 with justifications, boot/session life cycle, task model, shared state and concurrency, external protocols, static memory budget |
| [SPEC-003](SPEC-003-netif.md) | `REQ-010` | netif: Wi-Fi STA / QEMU OpenCores Ethernet backends behind one ready/socket contract |
| [SPEC-004](SPEC-004-hostkey.md) | `REQ-003-02` | hostkey: Ed25519 host key generation, LittleFS persistence, fingerprint, regen |
| [SPEC-005](SPEC-005-keyring.md) | `REQ-004` | keyring: flat key model, seed import, NVS store, validation, fingerprints, lockout invariant, pure parsing core |
| [SPEC-006](SPEC-006-ssh-server.md) | `REQ-003` | ssh_server: wolfSSH accept loop, public-key-only auth, channel-request routing, leak-free sessions |
| [SPEC-007](SPEC-007-command-interface.md) | `REQ-005`, `REQ-007-08` | command interface: the complete command/protocol reference (incl. manual BOOT_SEL control), parser rules, `status` fields, generated help text |
| [SPEC-008](SPEC-008-ota-update.md) | `REQ-006`, `REQ-002-05` | ota_update + ota_scp_sink: streaming scp into the inactive slot, validation, commit/abort, health marking |
| [SPEC-009](SPEC-009-rpi-control.md) | `REQ-007` | rpi_control: power-cycle `restart`/`recovery` sequences, manual BOOT_SEL control, pure state machine in a dedicated task |
| [SPEC-010](SPEC-010-serial-bridge.md) | `REQ-008` | serial_bridge: single-owner UART2 reader, history ring, console bridge with replay and client-direction escape |
| [SPEC-011](SPEC-011-fan-control.md) | `REQ-009` | fan: LEDC/edge-timed tacho, pure PI loop, soft start, stall handling, persisted two-mode setting, pure control core |
| [SPEC-012](SPEC-012-test-plan.md) | `REQ-012` | test plan: Catch2 host unit tests for the pure cores, QEMU smoke tests QEMU-01...11 + heap loop, traceability, manual BOOT_SEL hardware checklist |
