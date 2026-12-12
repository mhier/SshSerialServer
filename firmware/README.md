# ESP32SerialConsole - firmware

Native ESP-IDF 5.x firmware for the `ESP32SerialConsole` board
(ESP32-WROOM-32): a headless SSH-reachable serial-console front end for a
Raspberry Pi plus a closed/open-loop 3-wire fan controller.

Written in modern C++ (`.cpp`/`.hpp`, C++20, RAII, no heap allocations in
project code) - see `doc/specifications/SPEC-000-coding-standard.md`.

## Status

Implemented and covered by automated tests: boot and logging, Ethernet with
static and DHCP addressing, Ed25519 host key in LittleFS, SSH server with
keyring-based user authentication, the console command set, Raspberry Pi
control, serial bridge, fan control and OTA update over SCP.

Verification has two layers, both driven by CTest (see *Build and test*):
Catch2 host unit tests for the platform-independent cores and the
pytest-embedded QEMU smoke tests, which exercise the firmware over emulated
Ethernet and SSH.

Outstanding: operation on the real board (hardware bring-up).

## Repository layout

| Path | Contents |
| --- | --- |
| `src/` | the firmware component: all application sources (component name `src`) |
| `header/` | the component's public headers |
| `components/wolfssl/` | vendored wolfSSL 5.8.2 ESP-IDF component with the shared `user_settings.h` |
| `components/wolfssh/` | ESP-IDF adapter registering the wolfSSH submodule as a component |
| `external/wolfssh/` | wolfSSH v1.4.20-stable git submodule (upstream sources) |
| `test/host/` | Catch2 host unit tests (standalone build, no ESP-IDF) |
| `test/qemu/` | pytest-embedded QEMU harness, its test images and SSH keys |
| `scripts/check_no_heap.py` | build-time check that project code allocates no heap |
| `doc/` | requirements and specifications |

## Prerequisites

- ESP-IDF 5.5 with the `esp32` toolchain; `IDF_PATH` set by `export.sh`.
- QEMU tests: `python "$IDF_PATH/tools/idf_tools.py" install qemu-xtensa`, and a
  Python environment with `pytest-embedded` (kept separate from the IDF
  Python environment).

## Get the sources

```sh
git clone --recurse-submodules <url>
# or, in an existing clone:
git submodule update --init --recursive
```

The build fails with an explanatory message while `external/wolfssh` is empty.

## Build and test

Everything runs through a single CMake build directory:

```sh
. "$IDF_PATH/export.sh"
idf.py -B build set-target esp32             # once per build directory
cmake --build build                          # build the firmware
ctest --test-dir build --output-on-failure   # host and QEMU test suites
```

The same steps as convenience targets of the build directory:

| Command | Effect |
| --- | --- |
| `cmake --build build` | build the firmware |
| `cmake --build build --target host-tests` | host unit tests only (fast gate) |
| `cmake --build build --target qemu-tests` | QEMU smoke tests only |
| `cmake --build build --target check` | same as `ctest` |
| `cmake --build build --target size` | built image sizes |
| `idf.py -B build -p /dev/ttyUSB0 flash monitor` | flash and monitor via the PROG header |

The QEMU tests need a pytest executable with `pytest-embedded`. Pass it at
configure time, otherwise the build searches `PATH` and falls back to the IDF
Python interpreter:

```sh
cmake -B build -DFW_PYTEST_EXECUTABLE="$HOME/venvs/esp32sc-qemu/bin/pytest"
```

The harness builds its own images under `test/qemu/build/`, so the QEMU suite
takes several minutes. An interactive session with SSH forwarded to host port
2222:

```sh
idf.py -B build qemu --qemu-extra-args "-nic user,model=open_eth,hostfwd=tcp::2222-:22"
```

## Documentation

| Location | Contents |
| --- | --- |
| `doc/requirements/` | What the firmware must do (IDs `REQ-...` and `NFR-000-...`, MoSCoW priority) |
| `doc/requirements/README.md` | Requirements index and ID/traceability conventions |
| `doc/specifications/` | How it is built (IDs `SPEC-...`), each implementing one or more requirements |
| `doc/specifications/README.md` | Specification index |

Start with `doc/requirements/README.md`.

## License

GPLv3 (see the top-level `LICENSE`). The firmware links wolfSSL/wolfSSH
(GPLv3-or-commercial) and therefore is distributed under GPLv3 (`NFR-000-12`).

Copyright (C) 2026 Martin Hierholzer <martin.hierholzer@desy.de>.
