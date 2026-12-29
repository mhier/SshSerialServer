# SPEC-002 - Architecture and Application Life Cycle

**Classes:** none (system-level design document; references every module spec)
**Synopsis:** module map, key design decisions with justifications, boot and
runtime life cycle, task model, concurrency model and external protocols.
**Implements:** `NFR-000-08`, `NFR-000-09` (module structure and portability);
design reference for all module specs.
**Status:** Changed (2026-12-28)

---

## Conventions

- "Public interface" in each module spec means that module's `header/*.hpp`
  API, i.e. what other project modules may call. The firmware is not a
  library; there is no externally published API.
- One public header per module (`NFR-000-08`); internal/private headers sit
  next to the `.cpp` files in `src/` and are not exported.
- Pure, ESP-IDF-free logic lives in internal headers (`src/<module>_core.hpp`)
  and is exercised by the host unit tests (`SPEC-012`); module interfaces
  avoid ESP-IDF types where avoidable (`NFR-000-08`).
- Every spec references the requirement IDs it implements and the `SPEC-012`
  test cases that verify it.

## Module map

| Module | Public header | Responsibility | Spec |
|---|---|---|---|
| app | `config.hpp` | boot sequence (`app_main.cpp`), Kconfig/version wrappers | this document |
| util | `util.hpp` | base64, SHA256 fingerprints, tokenising, shared result type | this document |
| netif | `netif.hpp` | network backend (Wi-Fi STA / QEMU Ethernet), listen socket | SPEC-003 |
| hostkey | `hostkey.hpp` | Ed25519 host key: generate, persist, fingerprint | SPEC-004 |
| keyring | `keyring.hpp` | authorized keys: seed import, NVS store, validation | SPEC-005 |
| ssh_server | `ssh_server.hpp` | wolfSSH accept loop, auth, request routing | SPEC-006 |
| ssh_commands | `ssh_commands.hpp` | exec-command parsing and dispatch | SPEC-007 |
| ssh_help | `ssh_help.hpp` | banner + generated help text | SPEC-007 |
| ota_scp_sink | `ota_scp_sink.hpp` | SCP receive session wired to the OTA sink | SPEC-008 |
| ota_update | `ota_update.hpp` | esp_ota lifecycle, health marking | SPEC-008 |
| rpi_control | `rpi_control.hpp` | RPi power-button / BOOT_SEL sequences, manual BOOT_SEL control | SPEC-009 |
| serial_bridge | `serial_bridge.hpp` | UART2 reader, history ring, console bridge | SPEC-010 |
| fan | `fan.hpp` | fan drive, tacho, PI loop, persisted setting | SPEC-011 |

No hidden cross-module dependencies outside these headers
(`NFR-000-08`). `util` is the one shared low-level module (fingerprints,
base64, tokenising, `Result`); every module that needs fingerprints
(keyring, hostkey) uses it, so the format cannot drift.

## Key design decisions

### D1 - wolfSSH as the SSH server

wolfSSH is the only Espressif-managed component providing an SSH *server*
(libssh2 is client-only; libssh/Dropbear have no IDF packaging). It is
blocking, so exactly one session is served at a time (`REQ-003-05`); the
limitation is documented and accepted. Pinned: `wolfssl/wolfssh = 1.6.0`,
`wolfssl/wolfssl = 5.9.4` (`SPEC-001-03`).

### D2 - Exec commands are the only user interface

The numbered menu was removed (2026-11-07 scope change, `REQ-005`): every
action is one `ssh <host> "<command>"` invocation. Sessions are stateless
between commands, every action is scriptable in exactly the way a human uses
it, and there is no prompt loop to maintain. An interactive login (no exec
command with a PTY) opens the Raspberry Pi console bridge; a no-command
session without a PTY prints the help text and closes (`REQ-005-01`).

### D3 - Flat keyring with one lockout invariant

All authorized keys are equal; the Kconfig seed is only the empty-keyring
recovery source (`REQ-004-01`). Lockout is prevented solely by "the key that
authenticated the current session cannot be removed by that session"
(`REQ-004-06`, `NFR-000-03`). One rule, one code path, no privileged key.

### D4 - Streaming scp into the inactive OTA slot

The SCP receiver streams into `esp_ota_*` through the wolfSSH file hooks; no
full-image RAM buffer (`NFR-000-06`), no file on LittleFS (the data partition
is smaller than the image anyway). Destination is validated before the first
byte is written (`REQ-006-01`). The stdin fallback upload path was dropped
from the requirements (2026-11-07): real `scp` is mandatory.

### D5 - Dual OTA with grace-period health marking

`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`; the image marks itself valid only
after SSH is listening plus `CONFIG_APP_MARK_VALID_GRACE_MS` (`REQ-002-05`).
Link state is deliberately not a health condition: a healthy image must not
roll back because Wi-Fi is down (`NFR-000-04`).

### D6 - Backend abstraction via one socket contract

`netif_is_ready()`, `netif_get_ip_str()`, `netif_create_listen_socket()` are
the whole contract (`REQ-010-04`); no SSH/SCP code knows the backend. The
build-time Kconfig choice compiles only the selected backend.

### D7 - Fan: two persisted modes, pure PI closed loop

Open loop (fixed duty) is the first-boot default; closed loop is a PI
controller at 10 Hz, sampling the continuously updated tacho period estimate
(`REQ-009-03`). No derivative term (2026-12-12 decision): the derivative of a
2-pulse-per-rev tacho estimate is noise-dominated, and pure PI keeps the
host-testable core minimal. Gains are placeholders tuned at hardware bring-up.

### D8 - UART2: one reader, two rings

Exactly one component reads UART2 at any time (`REQ-008-08`): the always-on
`UartReader` task owns RX, appends to the line-oriented history ring (replay
on `console` entry, `REQ-008-07`) and forwards to an active bridge through a
lock-free single-producer/single-consumer ring. The bridge therefore never
opens a second reader and never flushes UART2.

### D9 - RPi control: power-cycle sequences in their own task

`restart`/`recovery` are power cycles (2026-12-12 decision, `REQ-007-02/03`):
hard power-off, wait, power-on. They run in a dedicated low-priority task
stepping a pure state machine at 10 ms, so the SSH task stays watchdog-fed
and disconnect-aware while a sequence runs (`REQ-007-04`). Rationale: a short
press only shuts a running Pi down; the power cycle also recovers a hung Pi
and works from any Pi state. Accepted trade-off: no clean shutdown (SD wear).
Manual BOOT_SEL control (`bootsel recovery|normal`, `REQ-007-08`) is not a
sequence: the command drives the line immediately from the SSH task and
keeps the state runtime-only (released at boot); `restart`/`recovery`
override it, and manual changes are refused while a sequence is active.

### D10 - Static storage, RAII, static tasks

Per `SPEC-000`: no heap in project code, RAII wrappers for the unavoidable
C-library allocations, FreeRTOS static-allocation APIs. Task stacks and TCBs
are static; buffers are `std::array` with compile-time bounds.

### D11 - No mDNS (2026-12-12 decision)

The deployment runs a DNS server (pihole). Addressing uses a DHCP reservation
plus a DNS A record, or the raw IP logged at boot (`REQ-002-08`). The
`espressif/mdns` dependency is not declared; one boot step and a component
disappear.

### D12 - Version from git, test-only override

Version = `git describe --dirty`; the test-only CMake cache variable
`FW_VERSION_OVERRIDE` exists solely so the QEMU helper can build a second,
distinct image (`REQ-002-07`, `SPEC-001-08`).

### D13 - QEMU-first verification, explicit hardware checklist

Everything emulatable (boot, persistence, SSH, keys, OTA, rollback, bridge
logic with a stub transport, fan command surface with the task disabled) is
covered by QEMU tests (`SPEC-012`); everything not emulatable (Wi-Fi, GPIO
matrix, fan/tacho GPIO timing, real pin behaviour) is an explicit hardware-checklist item
(`REQ-012-03`). Pure cores are unit-tested on the host without any target
(`REQ-009-08`).

## Application life cycle

### Boot (`app_main`, boot step order per `REQ-002-01`)

The RPi control GPIO safe states and task are set up before any other board
function is initialised (`REQ-007-01`; SPEC-009). The safe states include
BOOT_SEL released, so the manual BOOT_SEL state never survives an ESP32
reset (`REQ-007-08`). Then, in order:

1. NVS init (erase+retry on `NO_FREE_PAGES`/`NEW_VERSION_FOUND`), then keyring
   load / seed import when empty (`REQ-004-01`; SPEC-005).
1. LittleFS mount (never auto-reformat; failure -> in-RAM host key, `REQ-002-03`).
1. Host key load/create (`hostkey_init`, SPEC-004).
1. Network backend bring-up (`netif_init`, SPEC-003; failure fatal).
1. SSH server task start (`ssh_server_start`, SPEC-006; failure fatal).
1. Fan init + task start, gated by `CONFIG_APP_FAN_ENABLE` (SPEC-011; warning
   on failure).
1. UART2 history reader start, gated by `CONFIG_APP_RPI_HISTORY_ENABLE`
   (SPEC-010; warning on failure).
1. Rollback grace timer / health marking (`ota_update`, SPEC-008).

Steps 1-5 failures are fatal and logged with the ESP-IDF error name; steps
6-7 log a warning and continue (the SSH server must stay reachable). Boot
diagnostics per `REQ-002-04` are emitted on UART0 only.

### Steady state

The SSH server task blocks in its accept loop; all other tasks idle on
notifications or run at their fixed periods. UART2 RX is drained continuously
by the reader task (history exists before any session). The device survives
Wi-Fi outages, client disconnects and aborted transfers without a power cycle
(`NFR-000-04`).

### Session life cycle

accept -> per-session `WOLFSSH_CTX` (host key re-read, so `hostkey regen`
takes effect from the next handshake) -> auth (public key only, keyring
match) -> one of: shell (banner+help, close), exec (one command, exit
status, close), scp (OTA sink, reboot on success), subsystem (refused) ->
cleanup via RAII, "session closed (reason), free heap: N" log (`REQ-003-07`).

### Termination

There is no graceful shutdown path: `reboot` and the post-update reboot call
`esp_restart()`; a hang is resolved by the task watchdog, which panics and
reboots (`CONFIG_ESP_TASK_WDT_PANIC`, `REQ-002-06`). Power loss at any point
is safe: the keyring uses a write-then-compact protocol, `otadata` switches
only on commit, and the fan record is a single NVS blob (`REQ-004-04`,
`REQ-006-04`, `REQ-009-06`).

### Task-watchdog post-mortem

When the task watchdog fires, `esp_task_wdt_isr_user_handler()` (`src/postmortem.cpp`,
weak IDF hook) runs in the WDT ISR just before the panic: it records the uptime,
the failing cores, the tasks that did not reset the watchdog and the tasks
running on both cores into an `RTC_NOINIT_ATTR` struct (no flash, no lock; the
magic word is written last). The reboot preserves RTC memory. On the next boot
`postmortem_boot()` (inside boot step 1, after NVS init) copies the capture
into the `postmort`, `record` NVS blob only when none is stored (write-once, no
flash wear on repeated crashes) and clears the capture; `status` presents the
record and then erases the NVS entry (`REQ-002-06`, `REQ-005-05`).

## Task model

| Task | Priority | Stack (static) | Pacing | Watchdog |
|---|---|---|---|---|
| `app_main` | IDF main | IDF | boot only, then returns | no |
| `ssh_server` | 7 | 8192 B | event-driven; accept `select` timeout 1 s | yes |
| `rpi_control` | 6 | 3072 B | event-driven; 10 ms steps while a sequence runs | yes, while active |
| `fan` | 5 | 4096 B | 100 ms period | yes |
| `uart_reader` | 3 | 3072 B | 10 ms poll | yes |

Ordering constraint: `uart_reader` is lower priority than `ssh_server`
(`REQ-008-08`). Priorities are compile-time constants (not installer
tunables); WDT timeout 9 s (2026-12-12 decision).

## Shared state and concurrency

| State | Producer | Consumer | Protection |
|---|---|---|---|
| keyring table | SSH task (key commands) | SSH task (auth) | none needed (single session, single task) |
| fan setting, control state (PI, drive flag) and live state | fan task (control), SSH task (fan commands) | fan task (control), SSH task (status) | small mutex over all three |
| tacho edge timestamps | tacho poll timer (PCNT, 1 ms) | fan task | lock-free SPSC ring (64 entries) |
| history ring | uart_reader task | SSH task (replay at bridge start) | mutex, held only for buffer manipulation |
| bridge forward ring | uart_reader task | SSH task (bridge loop) | lock-free SPSC, fixed 4096 B |
| BOOT_SEL runtime state | rpi_control task (sequences), SSH task (`bootsel`) | SSH task (`bootsel`) | atomic bool mirror; manual changes refused while a sequence is active |
| host key PEM | SSH task (`hostkey regen`) | SSH task (session start) | none needed (same task) |

Only the SSH task touches wolfSSH objects; the bridge runs inside the SSH
task. No task ever blocks indefinitely: every wait has a timeout
(`REQ-002-06`).

## External protocols

- **SSH**: RFC 4251/4253/4254 subset via wolfSSH; public-key user auth only;
  exec, shell, scp channel requests; exit status on channel close.
- **SCP**: OpenSSH `scp -t` receiver (server side), destination restricted to
  `/firmware.bin` (`REQ-006-01`).
- **Key material**: SSH wire-format key blobs; fingerprints = SHA256 over the
  decoded blob, Base64 without padding, `SHA256:` prefix (`REQ-004-07`),
  matching `ssh-keygen -lf` on the host.
- **NVS records**: namespace `sshkeys` (`key/<n>` blobs, SPEC-005),
  `fanconf` (one versioned record, SPEC-011) and `postmort` (`record`, one
  task-watchdog post-mortem record, `REQ-002-06`).
- **Flash layout**: partition table in `SPEC-001-06`.

## Static memory budget (counted against NFR-000-06)

| Item | Size |
|---|---|
| UART2 driver RX ring | 2048 B (`CONFIG_APP_RPI_RX_BUFFER`) |
| history ring | 4096 B (`CONFIG_APP_RPI_HISTORY_BYTES`) |
| bridge forward ring | 4096 B (constexpr) |
| keyring table | 16 entries, worst case ~12 KB (RSA-4096 blobs + comments) |
| task stacks + TCBs | ~19.5 KB |
| fan/OTA/control state | ~1 KB (tacho edge ring 512 B) |
| post-mortem capture | 152 B (RTC no-init memory, outside the DRAM budget) |

App image must stay below 1 310 720 B (`NFR-000-06` acceptance, `SPEC-001-09`);
init RAM fits the ESP32 DRAM budget with wolfSSL/wolfSSH and lwIP active
(verified at the first build via `idf.py size` and the boot-log free heap).

## Failure and logging conventions

- ESP logging (`ESP_LOG*`) with one tag per module; UART0 only, never UART2
  (`NFR-000-11`).
- Fatal vs warn-and-continue split as fixed by `REQ-002-01`.
- Rejected auth attempts log the offered key type and SHA256 fingerprint
  (`REQ-003-03`); key operations log acting and affected fingerprints
  (`REQ-004-06`); every session end logs the reason and free heap
  (`REQ-003-07`).
- No exceptions, no RTTI; construction failure surfaces through `init()` /
  `std::optional` factories (`SPEC-000`).

## Tests

All module specs reference `SPEC-012`; the architecture-level acceptance is
the QEMU suite (boot smoke through rollback) plus the host unit tests of the
pure cores.
