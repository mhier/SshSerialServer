# SPEC-001 - Build System, Configuration and Partitioning

**Implements:** `REQ-011-01` ... `REQ-011-10`.
**Status:** Implemented (finalised 2026-12-29)
**Normative:** yes - the concrete build/configuration contents are fixed here.

---

## SPEC-001-01 - `CMakeLists.txt` layout (REQ-011-01)

- `firmware/CMakeLists.txt` - project only, in this order:
  `cmake_minimum_required`, `include(cmake/fw_bootstrap.cmake)` (resolves the
  SDK and the toolchain and installs what is missing, `SPEC-001-10`), the
  project-wide compile definitions, `EXTRA_COMPONENT_DIRS` pointing at `src/`,
  a deliberately minimal `COMPONENTS` list,
  `include($ENV{IDF_PATH}/tools/cmake/project.cmake)`,
  `project(esp32serialconsole)`, `include(cmake/fw_tests.cmake)` (CTest, the
  test environment and the convenience targets, `SPEC-001-10`). **No source
  lists, no globs.**
- `firmware/cmake/fw_bootstrap.cmake` - the build bootstrap (`SPEC-001-10`):
  host and generator check, ESP-IDF lookup or download, toolchain installation
  and export, the make program and PATH shim of the build directory, wolfSSH
  submodule fetch. It carries no project settings.
- `firmware/cmake/fw_tests.cmake` - enables CTest, declares the host test,
  the script tests, the `qemu-images` setup fixture and one CTest test per
  QEMU test case with their environment, and the `host-tests`, `qemu-tests`
  and `check` targets (`SPEC-001-10`, `SPEC-012`). No project settings either.
- `firmware/src/CMakeLists.txt` - the only place that enumerates project files
  and the place that sets the C++ flags:
  `file(GLOB_RECURSE app_srcs CONFIGURE_DEPENDS "*.cpp")` +
  `idf_component_register(SRCS ${app_srcs} INCLUDE_DIRS "../header" PRIV_REQUIRES ...)`
  with the C++ language level raised here if the IDF default is lower than the
  required one (`NFR-000-13`).
- `firmware/components/wolfssh/CMakeLists.txt` - ESP-IDF adapter that registers
  the wolfSSH submodule sources as the component `wolfssh` (`SPEC-001-03`); it
  contains no project sources and no project settings beyond the submodule
  source/include paths, excludes and `REQUIRES`/`PRIV_REQUIRES`.
- `firmware/components/wolfssl/CMakeLists.txt` - the Espressif CMake
  integration, vendored with the library and adapted where the project
  configuration requires it: it does not require `esp-tls` (no TLS) and its
  `EXCLUDE_SRCS` list holds the sources wolfSSL 5.9.4 includes into `ssl.c`,
  `pk.c` and `asn.c`; it is still not a place for project settings.
- Implementations are `.cpp`, headers are `.hpp` (`SPEC-000`); only
  third-party (vendored/managed) code is C.
- No `main/` directory; `app_main()` is defined in `src/app_main.cpp` with
  `extern "C"` linkage (ESP-IDF's entry point) and the component is named `src`
  (its directory name), so C and C++ sources in it are compiled and linked with
  the C++ standard library available.
- `CONFIGURE_DEPENDS` is mandatory so that adding/removing a source file
  re-runs CMake (plain IDF `SRC_DIRS` globbing does not).

**Rationale:** IDF evaluates each component's CMakeLists in a separate script
pass, so a glob computed in the project file cannot be handed down to components.
The rule covers the firmware (IDF) build only; the standalone host-test build
under `test/host/` (`SPEC-012`) has its own CMakeLists and is never part of
the IDF build. A third-party library the IDF cannot use directly (wolfSSH,
whose repository has no component build) needs its own registering component;
that adapter is the only permitted extra CMakeLists in the IDF build. The two
`cmake/` modules are build machinery: no sources, no compile definitions, no
tunables.

## SPEC-001-02 - Layout (REQ-011-02)

```
firmware/
├── CMakeLists.txt, sdkconfig.defaults, sdkconfig.defaults.qemu
├── partitions.csv, README.md, .gitignore
├── cmake/             (fw_bootstrap.cmake, fw_tests.cmake; SPEC-001-10)
├── components/
│   ├── wolfssl/       (vendored wolfSSL 5.9.4 + include/user_settings.h)
│   └── wolfssh/       (ESP-IDF adapter CMakeLists.txt for the submodule)
├── external/wolfssh/  (git submodule, v1.6.0-stable; see .gitmodules in the repo root)
├── header/            (*.hpp, one per module + config.hpp)
├── src/               (*.cpp + CMakeLists.txt + idf_component.yml + Kconfig.projbuild)
├── doc/               (requirements/, specifications/)
├── scripts/           (check_no_heap.py, check_qemu_test_registry.py,
│                       esp32_monitor.py)
└── test/
    ├── qemu/          (pytest QEMU smoke tests + helpers)
    ├── scripts/       (pytest tests for the helper scripts)
    └── host/          (Catch2 unit tests for the pure functions, system g++)
```

`Kconfig.projbuild` and `idf_component.yml` must sit in the component directory
(`src/`). `header/` is registered via `INCLUDE_DIRS "../header"`. The
submodule directory holds only upstream files; the adapter component sits next
to it in `components/` (`SPEC-001-03`).

## SPEC-001-03 - Dependency declaration and naming (REQ-011-03)

- Managed components are declared in `src/idf_component.yml`: only
  `joltwallet/littlefs`, pinned to `1.23.4` (2026-12-12). The
  `espressif/mdns` dependency is **not** declared (mDNS dropped,
  `REQ-002-08`).
- wolfSSL 5.9.4 is **vendored** at `components/wolfssl` with the shared
  `user_settings.h` (`SPEC-001-04`). The managed wolfssl component does not
  allow the required wolfSSH configuration (`WOLFSSH_SCP`) and brings its own
  settings template, so it is not used.
- wolfSSH 1.6.0 is a **git submodule** at `external/wolfssh`, pinned to tag
  `v1.6.0-stable` in the repo root's `.gitmodules`. The configure step fetches
  it when it is missing (`SPEC-001-10`); the submodule carries no CMakeLists,
  `components/wolfssh/CMakeLists.txt` registers its sources as component
  `wolfssh` (`REQUIRES lwip wolfssl`, `EXCLUDE_SRCS src/misc.c`). A still
  missing submodule is a fatal configure error with the fetch command in the
  message.
- ESP-IDF: pinned to `v5.5.6` (`NFR-000-09`, validated 2026-12-13) through
  `FW_IDF_VERSION`, the tag that is downloaded when no installation is found; a
  located installation is used as it is (`SPEC-001-10`) and its version is
  reported at configure time.
- Naming: manager-installed components are referenced as
  `namespace__name` (`joltwallet__littlefs`); a local component is referenced
  by its bare directory name (`wolfssl`, `wolfssh`). **One mechanism per
  dependency** - mixed vendored/managed/submodule copies of the same library
  are forbidden. `managed_components/` holds no wolfSSL/wolfSSH copy.
- `managed_components/` (and its `dependencies.lock`) stays in the project
  directory: IDF 5.5 derives both from the project directory and offers no
  override (`SPEC-001-10`, accepted exception).
- A re-configure (`cmake <source>` again) after adding or updating managed
  components or the submodule.

## SPEC-001-04 - Single wolfSSL configuration (REQ-011-04)

- Exactly **one** `user_settings.h` exists in the project, at
  `components/wolfssl/include/user_settings.h`; it is the only place that
  configures wolfSSL/wolfSSH and is used by both libraries.
- It must: define `WOLFSSL_ESPIDF`/`WOLFSSL_USER_SETTINGS`-style config,
  disable TLS/DTLS and unneeded RSA/ECC, disable SHA-1 (MACs, SHA-1 DH groups,
  ssh-rsa SHA-1 signatures) and AES-CBC via `NO_SHA` and `NO_AES_CBC` (wolfSSH
  derives `WOLFSSH_NO_SHA1`/`WOLFSSH_NO_AES_CBC`, compiling the implementations
  out), enable Curve25519 KEX, Ed25519, AES-GCM/CTR, HMAC-SHA2, SHA-256/512,
  enable `WOLFSSH_SCP` (no `WOLFSSH_SFTP`), and trim debugging.
- `WOLFSSH_NO_SHA1_SOFT_DISABLE` and `WOLFSSH_NO_AES_CBC_SOFT_DISABLE` must
  **not** be defined: their meaning is inverted and they re-advertise the weak
  algorithms. The offered algorithm set (curve25519-sha256,
  ecdh-sha2-nistp256/384/521, diffie-hellman-group14-sha256, group16-sha512,
  group-exchange-sha256, AES-GCM/CTR, hmac-sha2-256/512, ssh-ed25519 host key,
  user keys ssh-ed25519, rsa-sha2-256/512 and ecdsa-sha2-*) interoperates
  with OpenSSH 9.6 and newer.
- `SINGLE_THREADED` stays defined and wolfSSL threading hooks
  (`WOLFSSL_PTHREADS` and mutex/condition callbacks) are not enabled: the
  SSH server multiplexes both session slots non-blockingly in one task
  (`SPEC-002` D1, `SPEC-006`).
- Any additional wolfSSL copy anywhere in the tree is a defect.
- The set of accepted user-auth key types (`REQ-004-03`) is bounded by the
  algorithm features enabled here.

## SPEC-001-05 - Kconfig tunables (REQ-011-05)

`src/Kconfig.projbuild` defines, with defaults:

- network: backend choice, Wi-Fi SSID/PSK, hostname;
- SSH: port (22), username (`console`), `CONFIG_APP_SSH_ROOT_KEY`
  (non-empty enforced at build time), `CONFIG_APP_SSH_CMD_MAX_LEN` (default
  1024; sized for a full RSA-4096 `authorized_keys` line, `REQ-005-07`),
  `CONFIG_APP_SSH_SOURCE_CONNECTION_WINDOW_MS` (default 1000 ms, range 100 to
  600000; per-source connection rate window);
- board I/O: fan PWM/tacho GPIO + frequency + duty-bit resolution
  (`CONFIG_APP_FAN_PWM_DUTY_BITS`, default 10) + mode/duty/RPM defaults
  (**first boot: open loop at 50 % duty** (`CONFIG_APP_FAN_DEFAULT_MODE=open`,
  `CONFIG_APP_FAN_DEFAULT_DUTY_PCT=50`); closed-loop default 500 RPM) + PI
  gains (`CONFIG_APP_FAN_KP`, `CONFIG_APP_FAN_KI`; no derivative term,
  2026-12-12) + clamps (`CONFIG_APP_FAN_DUTY_MIN/MAX`) + setpoint bounds
  (`CONFIG_APP_FAN_RPM_MIN/MAX`, defaults 100/5000) + soft-start
  (`CONFIG_APP_FAN_SOFTSTART_MS`) + stall thresholds
  (`CONFIG_APP_FAN_STALL_RPM`, `CONFIG_APP_FAN_STALL_TIME_MS`) + stall retry
  delay (`CONFIG_APP_FAN_STALL_RETRY_MS`, default 2000), NVS namespace names,
  `CONFIG_APP_FAN_ENABLE`;
- RPi: PWR/BOOT_SEL GPIO + power-cycle timings
  (`CONFIG_APP_PWR_HARD_OFF_HOLD_MS` default 6000, `CONFIG_APP_PWR_OFF_WAIT_MS`
  default 2000, `CONFIG_APP_PWR_HOLD_MS` default 400 = the power-on press,
  `CONFIG_APP_PWR_SETTLE_MS`, `CONFIG_APP_BOOT_SEL_HOLD_MS`);
- bridge: baud, escape character, buffer sizes, and the Pi-console history:
  `CONFIG_APP_RPI_HISTORY_ENABLE` (default `y`),
  `CONFIG_APP_RPI_HISTORY_BYTES` (default 4096, range 512–32768),
  `CONFIG_APP_RPI_HISTORY_MAX_LINE` (default 512, range 16-32768),
  `CONFIG_APP_RPI_HISTORY_POLL_MS` (default 10),
  `CONFIG_APP_RPI_RX_BUFFER` (driver RX ring, default 2048);
- lifecycle: `CONFIG_APP_MARK_VALID_GRACE_MS`, `CONFIG_APP_MARK_VALID_DISABLE`,
  `CONFIG_APP_QEMU_TEST`, log level.

No magic number in the code may shadow a tunable listed here (`NFR-000-08`).

## SPEC-001-06 - Partition table (REQ-011-06)

```
# Name,   Type, SubType, Offset,   Size,     Flags
nvs,      data, nvs,     0x9000,   0x5000,
otadata,  data, ota,     0xe000,   0x2000,
app0,     app,  ota_0,   0x10000,  0x150000,
app1,     app,  ota_1,   0x160000, 0x150000,
littlefs, data, spiffs,  0x2B0000, 0x150000,
```

- Sums to 0x400000 (4 MB); app slots ≈1.31 MB each (1,376,256 B); LittleFS
  ≈1.31 MB on the `spiffs` subtype (mounted by LittleFS, `REQ-002-03`).
- The table is a checked-in `partitions.csv` referenced from
  `sdkconfig.defaults` via `CONFIG_PARTITION_TABLE_CUSTOM`.

## SPEC-001-07 - sdkconfig defaults (REQ-011-07)

`sdkconfig.defaults` sets: 4 MB flash, custom partition table,
`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`,
`CONFIG_COMPILER_OPTIMIZATION_SIZE=y`, Bluetooth disabled, SD/SPI-FFat
disabled/not linked, WiFi softAP and WPA-Enterprise support disabled, mbedTLS
certificate bundle disabled (no TLS; mbedTLS itself remains because
esp_wifi/wpa_supplicant need its crypto), LittleFS enabled, task
watchdog enabled with `CONFIG_ESP_TASK_WDT_PANIC=y` and
`CONFIG_ESP_SYSTEM_PANIC_PRINT_REBOOT=y` (a timeout panics and reboots,
`REQ-002-06`). The component build fails when `CONFIG_ESP_TASK_WDT_PANIC` is
off.

`sdkconfig.defaults.qemu` (test builds only) sets:
`CONFIG_APP_NET_BACKEND_QEMU_ETH=y`, `CONFIG_ETH_USE_OPENETH=y`,
`CONFIG_APP_FAN_ENABLE=n`, `CONFIG_APP_SSH_SOURCE_CONNECTION_WINDOW_MS=5000`
(the source connection rate window is raised from the 1000 ms hardware
default for CPU-load stability in the emulated guest), and - only for the
rollback test image - `CONFIG_APP_MARK_VALID_DISABLE=y`.

## SPEC-001-08 - Build hygiene and reproducibility (REQ-011-08)

- `.gitignore` covers `build/`, `sdkconfig`, `sdkconfig.old`,
  `managed_components/`, `test/qemu/**/build/`, `test/host/build/` and
  `test/qemu/run/`. Everything the build installs lives under the build
  directory (`SPEC-001-10`), so it is never committed by construction.
- The resolved `dependencies.lock` **is committed**, so a clean checkout builds
  reproducibly with the pinned component versions; the wolfSSH submodule pin
  is committed in `.gitmodules` and the gitlink.
- No generated file and no private key is committed.
- Version derivation: `git describe --dirty` at configure time; the test-only
  CMake cache variable `FW_VERSION_OVERRIDE` (`REQ-002-07`, set by the
  `test/qemu/` helpers for the second, distinct image) takes precedence when
  set. The build fails if neither yields a version.
- C++ configuration is explicit in `sdkconfig.defaults`: the required C++
  standard (`CONFIG_COMPILER_CXX_*`/language-level setting), **exceptions and
  RTTI disabled** (IDF default, kept), and no C++ streams/global constructors
  where avoidable (`-fno-exceptions -fno-rtti`, no iostream). The build must
  fail loudly if a source uses an allocating standard container in project code
  (`SPEC-000` acceptance check).

## SPEC-001-09 - Build success criteria (REQ-011-09)

- `cmake <source>` in an empty directory followed by `make` succeeds with no
  warnings from project sources, in a shell that has not sourced an ESP-IDF
  environment and has no `IDF_PATH`, `IDF_TOOLS_PATH` or toolchain in `PATH`
  (`SPEC-001-10`); re-configuring an existing directory needs no network.
- `make test` (equivalently `ctest` in the build directory) passes the host,
  script and QEMU layers (`SPEC-001-10`, `SPEC-012`).
- App size < the OTA slot (1,310,720 B budget / 1,376,256 B slot, `NFR-000-06`);
  the size is reported by the tests.
- The build uses the required C++ standard with exceptions/RTTI off, and the
  C++ interoperability with the C components (wolfSSH/wolfSSL, lwIP, NVS, OTA)
  compiles without `extern "C"`-related warnings.
- The build fails loudly (not silently) if the bootstrap key is empty or if a
  configuration contradiction is detected (e.g. WiFi backend without an SSID).

## SPEC-001-10 - Self-contained build directory (REQ-011-10)

The build directory is the only place where dependencies live. `cmake <source>`
in an empty directory obtains everything it needs and records the result in the
CMake cache; `make`, `make test`, `make flash` and `make monitor` then work from
any environment, including one that has never sourced an ESP-IDF environment and
has neither `IDF_PATH`, `IDF_TOOLS_PATH` nor the toolchain in `PATH`. `idf.py`
and `export.sh` are no longer entry points; the QEMU harness still sources
`export.sh` internally (`SPEC-012`). Verified on the reference host (Linux
x86_64, CMake 3.28.3, GNU make 4.3, Python 3.12, ESP-IDF 5.5.6, xtensa-esp-elf
14.2.0) on 2026-12-13: an empty environment (`env -i PATH=/usr/bin:/bin`)
configured, built and ran the host tests.

### Entry points

```sh
cmake -B build .            # once per build directory; needs network only if
                            # something has to be fetched (step 3, step 4)
cmake --build build         # or: cd build && make
cd build && make test       # host unit tests + script tests + QEMU smoke tests
cd build && make flash      # program the board
cd build && make monitor    # UART0
cd build && make ota        # upload the image to pvecon:/firmware.bin
```

`make help` lists the IDF targets plus the project targets `host-tests`,
`qemu-tests`, `ota` and `size`.

### Generated layout and cache variables

```
<build>/
    deps/
        esp-idf/    ESP-IDF checkout, created only when none was found
        tools/      IDF_TOOLS_PATH: toolchain, QEMU, IDF Python environment
        pyvenv/     Python virtual environment with pytest
    fw-make.sh      make program carrying the build-time environment (step 6)
    GNUmakefile     the same for a make typed in the build directory
```

| Variable | Default | Meaning |
|---|---|---|
| `FW_DEPS_DIR` | `<build>/deps` | root of everything the build installs |
| `FW_IDF_PATH` | empty | ESP-IDF checkout; empty: probe, then download |
| `FW_IDF_TOOLS_PATH` | empty | tools directory; empty: probe, then install |
| `FW_IDF_VERSION` | `v5.5.6` | tag downloaded when no installation is found |
| `FW_PYTEST_VENV` | `<deps>/pyvenv` | managed pytest environment |
| `FW_PYTEST_EXECUTABLE` | `<deps>/pyvenv/bin/pytest` | pytest to run instead |

Every lookup result is written back into the cache, so later configures repeat
neither the probe order nor any download; `cmake -U 'FW_*'` or a fresh build
directory restarts the resolution.

### Step 1 - Host and generator

`CMAKE_HOST_SYSTEM_NAME` must be `Linux` or `Darwin`, and the generator must be
`Unix Makefiles`; both checks stop configure with the detected value and the
remedy (step 6 gives the reason for the generator).

### Step 2 - Host Python

`find_program(FW_PYTHON3 NAMES python3 python)`; a missing interpreter is fatal
(`FW: no python3 found in PATH ...`). Python version requirements are enforced
by the IDF scripts, which report their own message.

### Step 3 - ESP-IDF lookup order

The first usable candidate wins:

1. `FW_IDF_PATH` from the cache, when not empty;
1. `$ENV{IDF_PATH}`;
1. `<FW_DEPS_DIR>/esp-idf` (an earlier download of this build directory);
1. `$ENV{HOME}/software/sources/esp-idf` (convention of the reference host);
1. `$ENV{HOME}/esp/esp-idf`, `$ENV{HOME}/esp-idf`, `/opt/esp-idf` (Espressif's
   documented installation locations).

Usable means that `tools/idf.py`, `tools/cmake/project.cmake` and
`components/esp_system/CMakeLists.txt` exist; the version is
`git -C <candidate> describe --tags` (a source tarball may carry `version.txt`
instead) and is reported: `-- FW: using ESP-IDF v5.5.6 at <path>`.

When no candidate is usable, `<FW_DEPS_DIR>/esp-idf` is removed if it exists but
is incomplete, and the pinned release is downloaded:

```sh
git clone --branch v5.5.6 --depth 1 --recurse-submodules --shallow-submodules \
    https://github.com/espressif/esp-idf.git <deps>/esp-idf
```

A failed clone is fatal and names the command, the URL, the tag and the fact
that the first configure needs network access.

### Step 4 - Tools directory lookup order

1. `FW_IDF_TOOLS_PATH` from the cache, when not empty;
1. `$ENV{IDF_TOOLS_PATH}`;
1. `<FW_DEPS_DIR>/tools` (an earlier install of this build directory);
1. `$ENV{HOME}/.espressif` (Espressif's default);
1. `$ENV{HOME}/software/tools/espressif` (convention of the reference host).

Usability is tested, not assumed: running `idf_tools.py export --format
key-value` from the candidate's ESP-IDF with `IDF_TOOLS_PATH` set to the
candidate must exit 0 and must report an `IDF_PYTHON_ENV_PATH` whose
`bin/python` exists. The probe clears `IDF_PYTHON_ENV_PATH` and
`IDF_DEACTIVATE_FILE_PATH` first, because `idf_tools.py export` omits
`IDF_PYTHON_ENV_PATH` when the calling shell already has it set, so a shell
with an environment of its own would otherwise hide the answer. A `~/.espressif` that only holds the component cache
therefore fails the test (exit status 1) and the next candidate is tried, so an
existing complete installation in one of the listed locations is reused instead
of downloading 1-2 GB again.

When no candidate is usable, everything is installed into `<deps>/tools`:

```sh
IDF_TOOLS_PATH=<deps>/tools <python3> <idf>/tools/idf_tools.py --non-interactive \
    install --targets=esp32
IDF_TOOLS_PATH=<deps>/tools <python3> <idf>/tools/idf_tools.py --non-interactive \
    install qemu-xtensa
IDF_TOOLS_PATH=<deps>/tools <python3> <idf>/tools/idf_tools.py --non-interactive \
    install-python-env --features=+core
```

`--targets=esp32` is what `install.sh esp32` does (the esp32 toolchain only),
`qemu-xtensa` is an `on_request` tool that plain `install` does not cover
(`SPEC-012`), and `install-python-env` creates the IDF Python environment; its
directory name (`python_env/idf5.5_py3.12_env`) is derived by that script from
the checkout, never by the bootstrap. QEMU is also installed into a reused tools
directory when `<qemu bin>/qemu-system-xtensa` is missing from the exported
`PATH`, because `make test` needs it; that is the only write into a located
installation.

### Step 5 - Exported environment

One call `<python3> <idf>/tools/idf_tools.py export --format key-value` with
`IDF_TOOLS_PATH` set, parsed line by line:

- `PATH`: the value ends in `:$PATH`; that literal element is dropped and the
  remaining directories (toolchain, QEMU, IDF Python environment, `<idf>/tools`)
  are prepended to `$ENV{PATH}`;
- `IDF_DEACTIVATE_FILE_PATH` is ignored (temporary file used by `export.sh`);
- every other key is exported with `set(ENV{<key>} <value>)`: in particular
  `IDF_PYTHON_ENV_PATH`, `ESP_ROM_ELF_DIR`, `OPENOCD_SCRIPTS`,
  `ESP_IDF_VERSION`.

`set(ENV{IDF_PATH} <idf>)` and `set(ENV{IDF_TOOLS_PATH} <tools>)` follow, then
`set(PYTHON "<IDF_PYTHON_ENV_PATH>/bin/python" CACHE FILEPATH "" FORCE)` and a
`find_program(... xtensa-esp32-elf-gcc)` that fails when the export silently
lacks the toolchain.

`PYTHON` is essential: IDF uses it for Kconfig, the component manager, esptool
and `idf_monitor`; left to its default it is a bare `python` from `PATH`, and the
build stops with `/bin/sh: 1: python: not found`. The compiler is not set here:
IDF's toolchain file resolves `xtensa-esp32-elf-gcc` through the exported
`PATH`, and CMake stores the absolute path in
`CMakeFiles/<cmake-version>/CMakeCCompiler.cmake`, so compiling and linking never
need the environment again.

### Step 6 - Build-time environment

One build step is a nested CMake configure that runs at build time:
`<idf>/components/bootloader/project_include.cmake` configures the bootloader
subproject through `ExternalProject_Add` with only `-DSDKCONFIG`, `-DIDF_PATH`,
`-DIDF_TARGET` and `-DPYTHON`, so that child resolves `xtensa-esp32-elf-gcc`
from `PATH`. Without the toolchain in `PATH` the build stops with an error
saying that the C compiler `xtensa-esp32-elf-gcc` is not a full path and was not
found in `PATH`. A cache variable cannot help (the IDF toolchain file sets the
compiler name unconditionally) and the arguments of that sub-configure belong to
IDF, so the bootstrap provides the exported directories to every recipe
through two artefacts of the build directory, each rewritten only when its
content changes:

- `<build>/fw-make.sh` - the make program recorded in `CMAKE_MAKE_PROGRAM`. It
  puts the directories into `PATH` and executes the real make with the given
  arguments. `cmake --build <build>` calls the recorded make program as
  `<make> -f Makefile`, which bypasses `GNUmakefile`, so this is the artefact
  that reaches that entry point;
- `<build>/GNUmakefile` - GNU make prefers it over `Makefile`, so a `make`
  typed in the build directory gets the same environment; it includes the
  generated `Makefile` unchanged, keeping all IDF targets and the default goal
  (`all`).

Both cover the nested bootloader configure and the recursive sub-makes, because
the environment of a recipe is inherited by every child process. This is why
`Unix Makefiles` is required: Ninja has no equivalent hook and is not the build
tool of this workflow. `make -f Makefile` bypasses both and then needs the
toolchain in `PATH`.

Serial port: `flash` and `monitor` run `run_serial_tool.cmake`, which reads
`ESPPORT` and `ESPBAUD` from the environment at build time. GNU make exports
variables given on its command line to the recipes, so
`make flash ESPPORT=/dev/ttyUSB0` (and `ESPBAUD=921600`) selects the port;
without `ESPPORT` esptool's own detection applies. `make monitor` decodes
backtraces only when `xtensa-esp32-elf-addr2line` is in `PATH` and prints `??`
otherwise, but always shows UART0.

### Step 7 - wolfSSH submodule

Before `project()`: when `<source>/external/wolfssh/wolfssh/ssh.h` is missing,
`git -C <source> submodule update --init --recursive` runs; a failure is fatal
with that command in the message. The submodule is the one download that goes
into the source tree, because git materialises submodules only at their recorded
path. `components/wolfssh/CMakeLists.txt` keeps its own check
(`SPEC-001-03`) as the second line of defence.

### Step 8 - Python test environment

Unless `FW_PYTEST_EXECUTABLE` is set explicitly, `<FW_PYTEST_VENV>` is created
once, at configure time:

```sh
<python3> -m venv <deps>/pyvenv
<deps>/pyvenv/bin/pip install --disable-pip-version-check pytest==9.2.0
```

`pytest` is pinned (9.2.0, the version validated on 2026-12-13); the harness
needs no plugin (`SPEC-012`). Reuse test: `<venv>/bin/pytest --version` succeeds.
A failure (no network, `python3-venv` not installed) is fatal with the failing
command and three remedies: install `python3 -m venv` support, provide network,
or pass `-DFW_PYTEST_EXECUTABLE=<existing pytest>`, which skips the venv
entirely.

### Step 9 - Tests and their environment

`firmware/cmake/fw_tests.cmake` declares the host test, the script tests, the
QEMU fixture setup and one CTest test per QEMU test case, with timeouts,
working directories and the convenience targets:

- `script-tests` (a CTest test, not a Make target) runs
  `<FW_PYTEST_EXECUTABLE> <source>/test/scripts -v` with `firmware/` as the
  working directory; the helper-script tests need no environment;
- `qemu-images` runs `<FW_PYTEST_EXECUTABLE> <source>/test/qemu/test_prepare.py -v`
  as the CTest fixture setup (`FIXTURES_SETUP qemu_images`): it builds the
  client key, the test images and the shared base flash image once;
- every QEMU test case (for example `qemu-07-rollback`) runs its own pytest
  node (`test_ota.py::test_rollback`) with `QEMU_USE_PREBUILT=1` and the fixture
  requirement `FIXTURES_REQUIRED qemu_images`. A selected test therefore pulls
  in the setup test automatically, and the cases can be run in parallel with
  `ctest -j`;
- at configure time the registry is checked against the pytest test functions
  in `test/qemu/test_*.py`: a test function without a registry entry (or a
  registry entry without a test function) fails the configure, with
  `test_prepare.py` covered by the `qemu-images` setup test;
- the test environment is built from the resolved values instead of the
  configuring shell: `IDF_PATH=<idf>`, `IDF_TOOLS_PATH=<tools>`,
  `IDF_PYTHON_ENV_PATH=<env python env>`, `FW_DEPS_DIR=<deps>`,
  `PATH=<exported directories>:<PATH>` and, when
  `<tools>/qemu-libs/usr/lib/x86_64-linux-gnu` exists,
  `LD_LIBRARY_PATH=<that directory>:<LD_LIBRARY_PATH>` (Espressif's QEMU links
  against the system libslirp, `SPEC-012`). The harness passes the generator
  `Unix Makefiles` and `FW_DEPS_DIR` on to the image builds, so these share the
  installed pytest environment instead of creating one of their own;
- the `qemu-tests` target runs all tests labelled `qemu` (`ctest -L qemu`).

`include(CTest)` provides the `test` target, so `make test` runs the host test,
the script tests, the setup fixture and every QEMU test case; `host-tests`
and `script-tests` need no environment.

### Step 10 - Idempotence and repair

Every artefact is tested by its content before it is used (a checkout by
`tools/idf.py`, a tools directory by a successful `export` plus the IDF Python
environment, a virtual environment by `pytest --version`), and every resolution
is cached. A re-configure - including the automatic one `make` triggers -
therefore completes in seconds without network access. A half-finished state is
detected and repaired with a status message: an unusable `<deps>/esp-idf` is
removed and cloned again, and a tools directory that lacks QEMU or the IDF
Python environment is completed in place. Nothing else is ever deleted.

### Step 11 - Failure messages

| Situation | Configure or build stops with |
|---|---|
| other host | `FW: this build supports Linux and macOS only (host: <name>)` |
| other generator | the required generator, and the `cmake -G "Unix Makefiles"` retry in an empty build directory |
| no `python3` | `FW: no python3 found in PATH; install Python 3 and re-run cmake` |
| clone failed | the `git clone` command, the URL, the tag, and that the first configure needs network access |
| install failed | the failing `idf_tools.py` command line, plus `delete <deps> and re-run cmake to start over` |
| export failed, no compiler | the tools directory that was tried and the `idf_tools.py install` command for it |
| venv or pip failed | the failing command and the three remedies of step 8 |
| submodule failed | `git -C <source> submodule update --init --recursive` |

### Step 12 - Accepted exceptions

- `firmware/managed_components/` (the managed components, `SPEC-001-03`) stays
  in the project directory: IDF 5.5's component manager derives it as
  `<project>/managed_components`, and the CMake glue passes only
  `--project_dir` and `--lock_path`, so the path cannot be redirected. A symlink
  into the build directory was rejected: it would couple two build directories
  and dangle once the build directory is deleted. The component manager's
  download cache follows `IDF_TOOLS_PATH` and therefore does live under the
  build directory when the tools are installed there.
- `firmware/sdkconfig` is IDF's generated configuration and stays where IDF
  expects it (project directory, gitignored); it is generated output, not an
  installed dependency. Test images override it per build (`SPEC-012`).
- `firmware/external/wolfssh/` (step 7).
- `firmware/test/qemu/build/` and `firmware/test/qemu/run/` are build artefacts
  and keys of the test harness (`SPEC-012`), not installed dependencies.

### Step 13 - Acceptance

- `cmake <source>` in an empty directory, in a shell without an ESP-IDF
  environment, configures and reports the resolved SDK, tools directory,
  compiler and pytest;
- `make` builds, also after `rm -rf <build>/bootloader`, and touching a project
  file re-configures without network;
- `make test` runs the host tests, the script tests and every QEMU test case
  with the managed pytest (one CTest entry per case, parallelisable with
  `ctest -j`);
- `make flash ESPPORT=<port>` programs the board, `make monitor` shows UART0 and
  `make ota` uploads the image to `pvecon:/firmware.bin` with `scp -O`;
- a second, empty build directory configures offline from the located
  installation.
