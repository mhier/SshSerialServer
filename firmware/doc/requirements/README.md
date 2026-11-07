# Requirements index — ESP32SerialConsole firmware

One document per category. IDs: `NFR-000-NN` (non-functional) and
`REQ-<doc>-NN` (functional). Priority: MoSCoW (Must / Should / May).
Sources are the board's schematic (`ESP32SerialConsole.kicad_sch`) for hardware
facts and the project `README.md` for intent;
where a requirement is a new refinement it is marked as such in the document.

| Doc | Category | Highlights |
|---|---|---|
| [REQ-000](REQ-000-non-functional-requirements.md) | Non-functional | security (SSH, key-only, integrity-checked OTA), fail-safe operation + equal keys + lockout prevention, resource budget (<1.31 MB app, no heap in project code), **modern C++ / RAII (NFR-000-13; rules in [SPEC-000](../specifications/SPEC-000-coding-standard.md))**, maintainability, portability/QEMU, testability, licensing, documentation |
| [REQ-001](REQ-001-scope-and-environment.md) | Scope / environment | pure ESP-IDF CMake project in modern C++, ESP32-WROOM-32 on the existing board, pin map, deployment context, usage scenarios, hardware assumptions to verify |
| [REQ-002](REQ-002-boot-and-system-services.md) | Boot / system services | boot order, NVS, LittleFS, boot diagnostics, health marking + rollback grace, task watchdog, versioning, mDNS |
| [REQ-003](REQ-003-ssh-server-and-authentication.md) | SSH server | wolfSSH, generated Ed25519 host key in LittleFS, public-key-only auth, channel/exec/scp/subsystem requests, single session, robustness |
| [REQ-004](REQ-004-authorized-key-management.md) | Keyring | flat key model — every key equal (Kconfig seed + NVS), validation, fingerprints, origins as display only, `key add/list/remove/clear`, lockout prevention = the session's own key cannot be removed |
| [REQ-005](REQ-005-command-interface.md) | Command interface | **no menu** — exec commands are the only UI, a bare `ssh` prints help, former menu entries coverage table (incl. fan speed), scriptability/exit status, `status` content, help content, parser robustness |
| [REQ-006](REQ-006-firmware-update.md) | Firmware update | real `scp` server-side, streaming into the inactive OTA slot, validation before boot, reboot + rollback, corrupt-image abort |
| [REQ-007](REQ-007-raspberry-pi-control.md) | RPi control | PWR/BOOT_SEL polarity and pins, `restart` / `recovery` sequences, non-blocking state machine, tunables, hardware-only verification |
| [REQ-008](REQ-008-serial-console-bridge.md) | Serial bridge | UART2 115200 8N1 on IO16/17, raw bidirectional transparency, polling loop, `Ctrl-]` escape, RPi console stays clean; **continuous RX drain + recent-output history replayed on `console` entry** (Kconfig-sized, RAM-only) |
| [REQ-009](REQ-009-fan-control.md) | Fan control | 25 kHz LEDC on IO21, PCNT tacho on IO13 at 10 Hz, **two modes: open loop (fixed duty) and closed loop (PI(D), anti-windup)**, duty clamps 0.05–0.90, soft-start, stall handling, **mode + duty/setpoint persisted in NVS, first boot = open loop at 50 % duty** |
| [REQ-010](REQ-010-network-backends.md) | Network backends | Wi-Fi STA (hardware) vs OpenCores Ethernet (QEMU), uniform socket contract, retry/failure handling, inert test hooks |
| [REQ-011](REQ-011-build-configuration-and-partitioning.md) | Build / config / partitions | two CMakeLists + `*.cpp` globs, C++ standard/exceptions-RTTI setting, layout, pinned managed components and naming, single `user_settings.h`, Kconfig contents, partition table, sdkconfig defaults, build hygiene — **contents in [SPEC-001](../specifications/SPEC-001-build-and-configuration.md)** |
| [REQ-012](REQ-012-verification-and-tests.md) | Verification | QEMU/pytest-embedded smoke tests 1–9, hardware-only checklist, traceability, test robustness |

## Next step

The derived design lives in `doc/specifications/` (index in
[`specifications/README.md`](../specifications/README.md)). Started: `SPEC-000`
(coding standard, implements `NFR-000-13`) and `SPEC-001` (build/configuration,
implements `REQ-011`). Still to write: module/interface specs (`SPEC-002+`), the
protocol/command reference and the test-plan detail. Each specification
references the requirement IDs it implements.
