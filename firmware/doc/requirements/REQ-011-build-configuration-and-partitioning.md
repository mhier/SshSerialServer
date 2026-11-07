# REQ-011 — Build System, Configuration and Partitioning

**Category:** Build / configuration / memory layout
**Status:** Draft

> **Detail moved (2026-11-07):** the literal build/configuration contents
> (the two `CMakeLists.txt`, directory layout, dependency pinning,
> `user_settings.h` contents, the full Kconfig option list with defaults, the
> partition CSV and the `sdkconfig.defaults` lines) now live in
> [`SPEC-001`](../specifications/SPEC-001-build-and-configuration.md). This
> document keeps the *requirements* on the build; `SPEC-001` is the design that
> implements them. The requirement IDs below are unchanged.

---

## REQ-011-01 — Exactly two `CMakeLists.txt` (Must)

The project uses exactly two `CMakeLists.txt` (project root + `src/`), with
source discovery by `CONFIGURE_DEPENDS` glob so that adding a source file needs
no build-file edit; the C++ standard/language flags are set in the component.
Exact file contents: `SPEC-001-01`.

**Verification:** `idf.py build` succeeds; adding a `.cpp` re-runs CMake.

## REQ-011-02 — Layout (Must)

Sources in `firmware/src/` (`.cpp`), all public headers in `firmware/header/`
(`.hpp`), no `main/`, requirements/specs under `doc/`, QEMU tests under
`test/qemu/`. Exact tree: `SPEC-001-02`.

## REQ-011-03 — Dependency declaration and naming (Must)

Managed components (wolfSSH + wolfSSL, mDNS, LittleFS) are declared in
`src/idf_component.yml` with **pinned** versions, and **one mechanism per
dependency** (no vendored *and* managed copy of the same library). Naming and
the exact validated versions: `SPEC-001-03`.

## REQ-011-04 — Single wolfSSL configuration (Must)

Exactly **one** `user_settings.h` configures wolfSSL/wolfSSH and is used by both
libraries; any additional copy is a defect. The required defines (TLS/DTLS off,
Curve25519 KEX, Ed25519, AES-GCM/CTR, HMAC-SHA2, SHA-256/512, `WOLFSSH_SCP`) are
listed in `SPEC-001-04`. The accepted user-auth key types (`REQ-004-03`) are
bounded by the features enabled here.

## REQ-011-05 — Kconfig tunables (Must)

Everything an installer may need to change (network, SSH, board I/O, fan, RPi,
bridge/history, lifecycle) is a Kconfig option with a sane default — never a
magic number in code (`NFR-000-08`). The complete option list with defaults and
ranges lives in `SPEC-001-05`; other requirements that name a tunable reference
this requirement for its definition.

## REQ-011-06 — Partitioning (Must)

A custom partition table provides two app OTA slots, `otadata`, `nvs` and a
LittleFS data partition on 4 MB flash, meeting `NFR-000-06` (app image below the
slot size). Exact offsets/sizes: `SPEC-001-06`.

## REQ-011-07 — sdkconfig defaults (Must)

`sdkconfig.defaults` (and the QEMU-only `sdkconfig.defaults.qemu`) set flash
size, custom partition table, rollback enable, size optimisation and the
component/feature toggles. Exact lines: `SPEC-001-07`.

## REQ-011-08 — Build hygiene and reproducibility (Must)

`.gitignore` covers build outputs and `managed_components/`; the resolved
`dependencies.lock` is **committed** so a clean checkout builds reproducibly with
the pinned versions; no generated file and no private key is committed. The C++
configuration (standard, `-fno-exceptions -fno-rtti`) is explicit. Details:
`SPEC-001-08`.

## REQ-011-09 — Build success criteria (Must)

`idf.py set-target esp32 && idf.py build` succeeds with no warnings from project
sources; the app size is below the OTA slot (`NFR-000-06`); the build **fails
loudly** on a configuration contradiction (empty bootstrap key, WiFi backend
without an SSID). Details: `SPEC-001-09`.
