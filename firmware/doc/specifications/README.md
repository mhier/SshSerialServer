# Specifications index — ESP32SerialConsole firmware

Derived design for the requirements in `../requirements/`. Each specification
references the requirement IDs it implements; the requirements stay
behaviour-level, the concrete design lives here.

| Spec | Implements | Content |
|---|---|---|
| [SPEC-000](SPEC-000-coding-standard.md) | `NFR-000-13`, `NFR-000-08` | coding standard: modern C++, static-storage/heap policy, RAII wrappers, static tasks, interface/failure conventions, style, grep acceptance check |
| [SPEC-001](SPEC-001-build-and-configuration.md) | `REQ-011-01` … `REQ-011-09` | build system: the two `CMakeLists.txt`, directory layout, dependency pinning, single `user_settings.h`, full Kconfig option list, partition table, `sdkconfig.defaults`, build hygiene |

Planned (not yet written): module/interface specs (`SPEC-002+`), the
protocol/command reference, and the test-plan detail referenced from `REQ-012`.
