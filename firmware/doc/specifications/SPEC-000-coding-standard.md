# SPEC-000 — Coding Standard (modern C++, static storage, RAII)

**Implements:** `NFR-000-13` (and supports `NFR-000-08`).
**Status:** Implemented (finalised 2026-12-29)
**Normative:** yes - the rules below are binding for all project-owned code.

---

## Scope

The rules below bind the firmware sources (`firmware/src/`,
`firmware/header/`). Host-side test code (`firmware/test/host/`, `SPEC-012`)
is exempt: it runs on the developer host with the system toolchain and may use
Catch2 (including its allocations). The grep acceptance check scans `src/` and
`header/` only.

---

## Language

- **Modern C++**, at least **C++20**; if the ESP-IDF release's default standard is
  lower it is raised explicitly in the component build (`SPEC-001`). No plain-C
  files except third-party sources.
- Sources are `.cpp`, public headers `.hpp` (`REQ-011-02`).

## Heap policy — static by default

- All project-owned state (buffers, tables, ring buffers, key store, fan
  controller, task stacks/TCBs, UART/OTA/NVS scratch) lives in static/global
  storage or `std::array` with compile-time bounds.
- `new`/`delete`/`malloc`/`free` are not used in project code, and no allocating
  standard container (`std::string`, `std::vector`, `std::map`, …) is used.
- Tools of choice: `constexpr`, `std::array`, `std::span`, `std::string_view`,
  `std::optional`.

## Bounded, documented exceptions

Where a C library or an ESP-IDF API requires a dynamically allocated object
(wolfSSH session/context, lwIP, `esp_ota_*` handles), the allocation is:

- owned by an **RAII wrapper** that releases it in its destructor,
- created in exactly one place, and
- justified in a comment.

A FreeRTOS task created dynamically by a library is likewise wrapped.

## RAII everywhere ownership exists

Thin C++ wrappers with destructors for: the wolfSSH ctx/session, the listening
socket, the OTA handle (abort on destruction unless explicitly committed), the
NVS handle, the LittleFS mount, UART/LEDC/GPIO configuration, and the
console-bridge session.

No manual `cleanup:` labels and no "free everything at the end" paths: early
returns and error paths release automatically.

## Static tasks where practical

FreeRTOS objects created by the firmware use the static-allocation API
(`xTaskCreateStatic`, static queues) so stacks do not come from the heap.

## Interfaces and failure

- No exceptions and no RTTI (ESP-IDF defaults).
- Cable-API boundaries use `extern "C"` where required (`app_main`, callbacks
  registered with C libraries).
- Because constructors cannot throw, a type whose construction can fail is either
  created by a factory returning `std::optional<T>`/a result type, or exposes an
  explicit `init()` and is considered unusable until it returns success.

## Style

- `nullptr`, scoped enums, `const`/`constexpr` by default.
- No C-style casts, no raw owning pointers, no macros where `constexpr`/`inline`
  work.
- `<cstdint>` fixed-width types.

## Acceptance (grep-based check)

Code review plus a grep-based check (CI/README checklist):

```
no  malloc|calloc|realloc|free|new |delete|std::string|std::vector
    in src/ and header/  outside the documented RAII wrappers
```

Free heap must be stable across repeated sessions and across concurrent
console and command sessions (`NFR-000-06`, `REQ-003-05`).
