# ESP32SerialConsole — firmware

Native **ESP-IDF 5.x** firmware for the `ESP32SerialConsole` board
(ESP32-WROOM-32): a headless SSH-reachable serial-console front end for a
Raspberry Pi plus a closed/open-loop 3-wire fan controller.

Written in **modern C++** (`.cpp`/`.hpp`, C++20, RAII, no heap in project code) —
see `doc/specifications/SPEC-000-coding-standard.md`.

This firmware is **documentation-first**: the requirements and specifications are
complete before the implementation. There is no buildable source tree yet (see
*Status*).

## Documentation

| Location | Contents |
|---|---|
| `doc/requirements/` | What the firmware must do (IDs `REQ-…`, `NFR-000-…`, MoSCoW priority) |
| `doc/requirements/README.md` | Requirements index and ID/traceability conventions |
| `doc/specifications/` | How it is built (IDs `SPEC-…`), each implementing one or more requirements |
| `doc/specifications/README.md` | Specification index |

Start with `doc/requirements/README.md`.

## Status

- Requirements and specifications: in progress (Draft).
- Source code (`src/`, `header/`), `CMakeLists.txt`, `partitions.csv`,
  `sdkconfig.defaults` and the Kconfig options: **not yet created**.
- No ESP-IDF/xtensa toolchain is required to read the documentation.

## Build (planned)

Once the source tree exists:

```sh
idf.py set-target esp32
idf.py build
idf.py -p <port> flash monitor          # via the PROG header, 3.3 V adapter
```

Emulated smoke tests run under QEMU (see `REQ-012`), e.g.
`idf.py qemu monitor` or the pytest harness in `test/qemu/`.

Build configuration (partition table, `user_settings.h`, Kconfig) is specified
in `doc/specifications/SPEC-001-build-and-configuration.md`.

## License

GPLv3 (see the top-level `LICENSE`). The firmware links wolfSSL/wolfSSH
(GPLv3-or-commercial) and therefore is distributed under GPLv3 (`NFR-000-12`).

Copyright (C) 2026 Martin Hierholzer <martin.hierholzer@desy.de>.
