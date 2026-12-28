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
Catch2 host unit tests for the platform-independent cores and the pytest
QEMU smoke tests, which exercise the firmware over emulated Ethernet and SSH.

Outstanding: operation on the real board (hardware bring-up).

## Repository layout

| Path | Contents |
| --- | --- |
| `CMakeLists.txt` | the project file (no source lists) |
| `cmake/` | build bootstrap and test automation |
| `src/` | the firmware component: all application sources (component name `src`) |
| `header/` | the component's public headers |
| `components/wolfssl/` | vendored wolfSSL 5.9.4 ESP-IDF component with the shared `user_settings.h` |
| `components/wolfssh/` | ESP-IDF adapter registering the wolfSSH submodule as a component |
| `external/wolfssh/` | wolfSSH v1.6.0-stable git submodule (upstream sources) |
| `test/host/` | Catch2 host unit tests (standalone build, no ESP-IDF) |
| `test/qemu/` | pytest QEMU harness, its test images and SSH keys |
| `scripts/check_no_heap.py` | build-time check that project code allocates no heap |
| `doc/` | requirements and specifications |

## Prerequisites

- Linux or macOS, CMake (at least 3.16), GNU make, `git`, and a Python 3 with
  the `venv` module.
- Network access for the first configure of a build directory: it fetches
  whatever is missing (see *Where the dependencies live*).
- No ESP-IDF environment is needed: `export.sh` does not have to be sourced.
  A set `IDF_PATH`/`IDF_TOOLS_PATH` is only the first lookup candidate.

The generator must be `Unix Makefiles`; the build-time environment is provided
by the build directory itself.

## Get the sources

```sh
git clone --recurse-submodules <url>
```

The configure step fetches the wolfSSH submodule itself when it is missing, so
a plain clone works as well.

## Build and test

Everything runs through a single CMake build directory:

```sh
cmake -B build                                  # once per build directory
cmake --build build                             # or: cd build && make
cd build && make test                           # host unit tests + QEMU tests
cd build && make flash ESPPORT=/dev/ttyUSB0     # program the board
cd build && make monitor ESPPORT=/dev/ttyUSB0   # UART0
```

The configure step resolves ESP-IDF and its tools, installs what is missing
under `build/deps/`, fetches the wolfSSH submodule and creates the Python
environment for the QEMU tests. It reports what it found:

```text
-- FW: using ESP-IDF v5.5.6 at /home/user/software/sources/esp-idf
-- FW: using ESP-IDF tools at /home/user/software/tools/espressif
-- FW: compiler /home/user/software/tools/espressif/tools/xtensa-esp-elf/.../xtensa-esp32-elf-gcc
-- FW: using pytest 9.2.0 (build/deps/pyvenv/bin/pytest)
```

The targets of the build directory:

| Command | Effect |
| --- | --- |
| `make` | build the firmware |
| `make test` | host unit tests and all QEMU smoke tests (one CTest entry per case) |
| `make host-tests` | host unit tests only (fast gate) |
| `make qemu-tests` | QEMU smoke tests only |
| `make check` | same as `make test` |
| `make size` | built image sizes |
| `make flash ESPPORT=<port>` | program the board (default port detection when unset) |
| `make monitor ESPPORT=<port>` | UART0 monitor, with backtrace decoding |
| `make ota` | upload the built image to `pvecon:/firmware.bin` over scp (default SSH key; `-O`) |
| `make help` | all targets |

The QEMU suite builds its own images under `test/qemu/build/` with the same
build system. The setup test `qemu-images` builds the shared images, key and
base flash image once; each test case is a separate CTest test (`qemu-01-boot-smoke`,
`qemu-07-rollback`, ...) that depends on it. They can therefore be selected and
rerun individually, for example `ctest -R qemu-07-rollback`, and run in
parallel with `ctest -j$(nproc)`. The port is chosen at flash time with
`ESPPORT`; without it esptool detects the board itself. `ESPBAUD` sets the baud
rate.

## Serial console

Log in without a command. OpenSSH requests a PTY automatically for an
interactive login, which keeps the local terminal in raw mode: no local echo,
password prompts stay hidden, and Ctrl+C is forwarded to the Pi instead of
terminating the local `ssh` client:

```sh
ssh -p 22 console@<device>
```

The `console` exec command (`ssh -p 22 console@<device> console`) gives the
same bridge for scripts; when used interactively it needs `-t` for the raw
terminal behaviour. The bridge ends with `Ctrl-]` or when the SSH channel
closes.

## Field update

An image is transferred over SSH with `scp` to the fixed destination
`/firmware.bin` and then validated and booted (see `REQ-006-firmware-update.md`):

```sh
scp -O build/esp32serialconsole.bin console@<device>:/firmware.bin
```

The convenience target `make ota` runs exactly this for the host `pvecon`
(using the configured SSH user, port and the default SSH identity):

```sh
cd build && make ota
```

`-O` is required with OpenSSH 9.0 and later: those clients use the SFTP
protocol by default, while the wolfSSH server in the firmware has no SFTP
subsystem and rejects the subsystem request. The `-O` flag selects the legacy
SCP protocol.

## Where the dependencies live

Everything the build installs is kept in the build directory and reused on
every later configure, so only the first configure of a build directory needs
network access:

```text
build/
├── deps/
│   ├── esp-idf/   ESP-IDF checkout, created only when none was found
│   ├── tools/     toolchain, QEMU, IDF Python environment
│   └── pyvenv/    Python virtual environment with the pinned pytest
├── fw-make.sh     make program that provides the build-time environment
└── GNUmakefile    same for a make typed in the build directory
```

An existing ESP-IDF and tools installation is reused when it is found: the
build probes `FW_IDF_PATH` and `$IDF_PATH`, then `build/deps/esp-idf`, then
`~/software/sources/esp-idf`, `~/esp/esp-idf`, `~/esp-idf` and
`/opt/esp-idf`; for the tools it probes `FW_IDF_TOOLS_PATH` and
`$IDF_TOOLS_PATH`, then `build/deps/tools`, then `~/.espressif` and
`~/software/tools/espressif`. A candidate is only used when it really works,
and the result is cached, so a second configure repeats neither the probe nor
any download. `cmake -U 'FW_*'` starts the resolution over.

The cache variables below override the resolution:

| Variable | Meaning |
| --- | --- |
| `FW_DEPS_DIR` | root of everything the build installs (default `build/deps`) |
| `FW_IDF_PATH` | ESP-IDF checkout to use |
| `FW_IDF_TOOLS_PATH` | tools directory to use |
| `FW_IDF_VERSION` | ESP-IDF release tag downloaded when none is found (default `v5.5.6`) |
| `FW_PYTEST_VENV` | environment with the pytest for the QEMU suite |
| `FW_PYTEST_EXECUTABLE` | pytest to run instead of the managed one |

## Accepted exceptions in the source tree

Four things live in the source tree because the tool that owns them requires
it; all are generated and none is committed:

| Path | Owner |
| --- | --- |
| `managed_components/` | the IDF component manager, which has no override for its location |
| `external/wolfssh/` | git, which materialises submodules only at their recorded path |
| `sdkconfig`, `sdkconfig.old` | ESP-IDF, which keeps the generated configuration in the project directory |
| `test/qemu/build/`, `test/qemu/run/` | the test harness: per-image builds and the ephemeral client key |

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
