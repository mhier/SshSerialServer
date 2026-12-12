# SPEC-001 — Build System, Configuration and Partitioning

**Implements:** `REQ-011-01` … `REQ-011-09`.
**Status:** Implemented (finalised 2026-12-12; pinned versions, version
override and tunable list updated per the 2026-12-12 decisions)
**Normative:** yes - the concrete build/configuration contents are fixed here.

---

## SPEC-001-01 — `CMakeLists.txt` layout (REQ-011-01)

- `firmware/CMakeLists.txt` — project only: `cmake_minimum_required`,
  `include($ENV{IDF_PATH}/tools/cmake/project.cmake)`,
  `EXTRA_COMPONENT_DIRS` pointing at `src/`, a deliberately minimal
  `COMPONENTS` list, then `project(esp32serialconsole)`. It also enables CTest
  and defines the build/test targets (`SPEC-001-10`). **No source lists,
  no globs.**
- `firmware/src/CMakeLists.txt` — the only place that enumerates project files
  and the place that sets the C++ flags:
  `file(GLOB_RECURSE app_srcs CONFIGURE_DEPENDS "*.cpp")` +
  `idf_component_register(SRCS ${app_srcs} INCLUDE_DIRS "../header" PRIV_REQUIRES …)`
  with the C++ language level raised here if the IDF default is lower than the
  required one (`NFR-000-13`).
- `firmware/components/wolfssh/CMakeLists.txt` — ESP-IDF adapter that registers
  the wolfSSH submodule sources as the component `wolfssh` (`SPEC-001-03`); it
  contains no project sources and no project settings beyond the submodule
  source/include paths, excludes and `REQUIRES`/`PRIV_REQUIRES`.
- `firmware/components/wolfssl/CMakeLists.txt` — the upstream wolfSSL
  Espressif CMake integration, vendored unmodified with the library and not a
  place for project settings.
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
that adapter is the only permitted extra CMakeLists in the IDF build.

## SPEC-001-02 — Layout (REQ-011-02)

```
firmware/
├── CMakeLists.txt, sdkconfig.defaults, sdkconfig.defaults.qemu
├── partitions.csv, README.md, .gitignore
├── components/
│   ├── wolfssl/       (vendored wolfSSL 5.8.2 + include/user_settings.h)
│   └── wolfssh/       (ESP-IDF adapter CMakeLists.txt for the submodule)
├── external/wolfssh/  (git submodule, v1.4.20-stable; see .gitmodules in the repo root)
├── header/            (*.hpp, one per module + config.hpp)
├── src/               (*.cpp + CMakeLists.txt + idf_component.yml + Kconfig.projbuild)
├── doc/               (requirements/, specifications/)
└── test/
    ├── qemu/          (pytest QEMU smoke tests + helpers)
    └── host/          (Catch2 unit tests for the pure functions, system g++)
```

`Kconfig.projbuild` and `idf_component.yml` must sit in the component directory
(`src/`). `header/` is registered via `INCLUDE_DIRS "../header"`. The
submodule directory holds only upstream files; the adapter component sits next
to it in `components/` (`SPEC-001-03`).

## SPEC-001-03 — Dependency declaration and naming (REQ-011-03)

- Managed components are declared in `src/idf_component.yml`: only
  `joltwallet/littlefs`, pinned to `1.23.4` (2026-12-12). The
  `espressif/mdns` dependency is **not** declared (mDNS dropped,
  `REQ-002-08`).
- wolfSSL 5.8.2 is **vendored** at `components/wolfssl` with the shared
  `user_settings.h` (`SPEC-001-04`). The managed wolfssl component does not
  allow the required wolfSSH configuration (`WOLFSSH_SCP`) and brings its own
  settings template, so it is not used.
- wolfSSH 1.4.20 is a **git submodule** at `external/wolfssh`, pinned to tag
  `v1.4.20-stable` in the repo root's `.gitmodules`. A fresh checkout runs
  `git submodule update --init --recursive`. The submodule carries no
  CMakeLists; `components/wolfssh/CMakeLists.txt` registers its sources as
  component `wolfssh` (`REQUIRES lwip wolfssl`, `EXCLUDE_SRCS src/misc.c`). A
  missing submodule is a fatal configure error with the fetch command in the
  message.
- ESP-IDF: the **latest 5.x release** at implementation time
  (`NFR-000-09`); the exact version is recorded in `dependencies.lock`.
- Naming: manager-installed components are referenced as
  `namespace__name` (`joltwallet__littlefs`); a local component is referenced
  by its bare directory name (`wolfssl`, `wolfssh`). **One mechanism per
  dependency** - mixed vendored/managed/submodule copies of the same library
  are forbidden. `managed_components/` holds no wolfSSL/wolfSSH copy.
- `idf.py reconfigure` after adding/updating managed components or the
  submodule.

## SPEC-001-04 — Single wolfSSL configuration (REQ-011-04)

- Exactly **one** `user_settings.h` exists in the project, at
  `components/wolfssl/include/user_settings.h`; it is the only place that
  configures wolfSSL/wolfSSH and is used by both libraries.
- It must: define `WOLFSSL_ESPIDF`/`WOLFSSL_USER_SETTINGS`-style config,
  disable TLS/DTLS and unneeded RSA/ECC, enable Curve25519 KEX, Ed25519,
  AES-GCM/CTR, HMAC-SHA2, SHA-256/512, enable `WOLFSSH_SCP`
  (no `WOLFSSH_SFTP`), and trim debugging.
- Any additional wolfSSL copy anywhere in the tree is a defect.
- The set of accepted user-auth key types (`REQ-004-03`) is bounded by the
  algorithm features enabled here.

## SPEC-001-05 — Kconfig tunables (REQ-011-05)

`src/Kconfig.projbuild` defines, with defaults:

- network: backend choice, Wi-Fi SSID/PSK, hostname;
- SSH: port (22), username (`console`), `CONFIG_APP_SSH_ROOT_KEY`
  (non-empty enforced at build time), `CONFIG_APP_SSH_CMD_MAX_LEN` (default
  512);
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
  `CONFIG_APP_RPI_HISTORY_MAX_LINE` (default 512),
  `CONFIG_APP_RPI_HISTORY_POLL_MS` (default 10),
  `CONFIG_APP_RPI_RX_BUFFER` (driver RX ring, default 2048);
- lifecycle: `CONFIG_APP_MARK_VALID_GRACE_MS`, `CONFIG_APP_MARK_VALID_DISABLE`,
  `CONFIG_APP_QEMU_TEST`, log level.

No magic number in the code may shadow a tunable listed here (`NFR-000-08`).

## SPEC-001-06 — Partition table (REQ-011-06)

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

## SPEC-001-07 — sdkconfig defaults (REQ-011-07)

`sdkconfig.defaults` sets: 4 MB flash, custom partition table,
`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`,
`CONFIG_COMPILER_OPTIMIZATION_SIZE=y`, Bluetooth disabled, SD/SPI-FFat
disabled/not linked, LittleFS enabled, task watchdog enabled.

`sdkconfig.defaults.qemu` (test builds only) sets:
`CONFIG_APP_NET_BACKEND_QEMU_ETH=y`, `CONFIG_ETH_USE_OPENETH=y`,
`CONFIG_APP_FAN_ENABLE=n`, and — only for the rollback test image —
`CONFIG_APP_MARK_VALID_DISABLE=y`.

## SPEC-001-08 — Build hygiene and reproducibility (REQ-011-08)

- `.gitignore` covers `build/`, `sdkconfig`, `sdkconfig.old`,
  `managed_components/`, `test/qemu/**/build/`, `test/host/build/` and
  `test/qemu/run/`.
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

## SPEC-001-09 — Build success criteria (REQ-011-09)

- `idf.py set-target esp32 && idf.py build` succeeds with no warnings from
  project sources, and `idf.py qemu monitor` reuses the same build.
- `ctest` in the build directory passes both the host and the QEMU layers
  (`SPEC-001-10`, `SPEC-012`).
- App size < the OTA slot (1,310,720 B budget / 1,376,256 B slot, `NFR-000-06`);
  the size is reported by the tests.
- The build uses the required C++ standard with exceptions/RTTI off, and the
  C++ interoperability with the C components (wolfSSH/wolfSSL, lwIP, NVS, OTA)
  compiles without `extern "C"`-related warnings.
- The build fails loudly (not silently) if the bootstrap key is empty or if a
  configuration contradiction is detected (e.g. WiFi backend without an SSID).

## SPEC-001-10 — Build and test automation (REQ-011-01, REQ-012-01)

One CMake build directory drives everything; there is no wrapper `Makefile`.

- `cmake --build <dir>` builds the firmware (native IDF targets);
  `--target flash|monitor|size` work unchanged.
- `ctest --test-dir <dir> --output-on-failure` runs two tests:
  - `host-tests` - the standalone `test/host` project, configured and built
    on demand with `ctest --build-and-test` (system g++, no ESP-IDF);
  - `qemu-tests` - the pytest harness in `test/qemu/`, which builds its own
    images and starts QEMU itself.
- The custom targets `host-tests`, `qemu-tests` and `check` (both tests) wrap
  the matching `ctest` invocations for interactive use.
- The cache variable `FW_PYTEST_EXECUTABLE` (file path) selects the pytest of
  a virtual environment; when empty, `pytest` from `PATH` or the IDF Python
  interpreter is used. `IDF_PATH` and `IDF_TOOLS_PATH` from the configuring
  environment are passed to the QEMU test.
