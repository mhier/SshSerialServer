# SPEC-010 - serial_bridge (UART2 bridge + history)

**Classes:** `UartReader`, `HistoryRing`, `ConsoleBridge`
**Synopsis:** single-owner UART2 RX reader with a line-oriented history ring
and a forwarding path, plus the `console` bridge loop with replay and
client-direction escape.
**Implements:** `REQ-008-01` ... `REQ-008-08`.
**Status:** Implemented (finalised 2026-12-12)

---

## Object lifecycle

- `UartReader`: one statically created task (priority 3, stack 3072 B,
  `SPEC-002`), started at boot step 7, gated by
  `CONFIG_APP_RPI_HISTORY_ENABLE`; it owns UART2 RX from then on and lives
  until reset (`REQ-008-08`). With history disabled the task does not exist
  and `ConsoleBridge` owns RX for its duration only (degraded mode,
  `REQ-008-08`).
- `HistoryRing`: static RAM of `CONFIG_APP_RPI_HISTORY_BYTES` (default 4096);
  filled from boot, cleared on reboot, never written to NVS or flash
  (`REQ-008-07`). Zero RAM cost when the feature is disabled.
- `ConsoleBridge`: transient; lives inside one `console` command, executed in
  the SSH task.

## Dependencies

- External: `esp_driver_uart`, FreeRTOS (static task, mutex).
- Internal: `config` (pins, baud, escape, buffer sizes).
- Dependents: `ssh_commands` (`console`, `qemu_uart_feed`), `ssh_server`
  (session teardown releases the bridge).
- Pure core `src/history_core.hpp` (host-tested): ring/line semantics, no
  ESP-IDF types.

## Public interface description

`header/serial_bridge.hpp`:

- `esp_err_t uart_reader_start()` - boot step 7; warning-only on failure
  (`REQ-002-01`).
- `bool uart_reader_ready()` - true when the history is disabled (degraded
  mode: the bridge owns RX) or the reader task is running; `console` is
  refused with a clear error while it is false, so the session task never
  touches a missing history mutex.
- `void bridge_attach()` / `void bridge_detach()` - a `console` session
  attaches to the reader's forward path instead of creating its own RX
  (`REQ-008-08`: exactly one component reads UART2 at any time).
- `void serial_bridge_run(SshChannel &ch, BridgeResult &out)` - replay +
  bridge loop until escape/EOF/error; returns the reason for the
  `bridge closed (<reason>)` log (`REQ-008-04`).

## History ring semantics (`REQ-008-07`)

- `LF` (0x0A) delimits lines; `CR` alone does not, so CRLF and progress-bar
  tricks stay coherent.
- The buffer keeps as many complete trailing lines as fit the byte budget; on
  overflow the oldest lines are dropped silently.
- An unterminated trailing line (e.g. a prompt without LF) is kept and
  replayed as-is; a single line longer than
  `CONFIG_APP_RPI_HISTORY_MAX_LINE` (default 512) keeps its most recent bytes.
- Bytes are stored and replayed unmodified (CR, LF, ANSI/VT): the replay is
  byte-exact and unlabelled - no marker, separator, prefix or trailing text;
  the client cannot tell replayed from live output (documented limitation).
- Mutex-guarded: the reader task writes, the SSH task takes a snapshot at
  bridge start; the lock is held only for buffer manipulation.
- Replay chunking: 1 kB chunks, no artificial pacing (2026-12-12 decision);
  the amount replayed is bounded by the buffer budget alone.
- Scope: history is shown only by `console`; every other command is
  unaffected; there is deliberately no `tail` command (`REQ-008-07`).

## Forwarding path

Lock-free single-producer/single-consumer ring, 4096 B static (constexpr):
producer = `UartReader`, consumer = `ConsoleBridge`. On overflow the oldest
chunk is dropped and the event logged on UART0 (must not happen at 115200
sustained: ~120 B per 10 ms poll vs 4096 B capacity, `REQ-008-08`).

## Bridge loop (`REQ-008-02`, `REQ-008-03`, `REQ-008-04`)

- Entry: the bridge attaches to the forward path **before** the history
  snapshot is written, so bytes received during the replay are buffered in
  the forward ring (never lost) and follow the replay; the snapshot is then
  written to the channel before live bytes, so the session never starts with
  a blank screen.
- Loop (10 ms polling, i.e. one tick at the 100 Hz tick rate; short
  timeouts, never blocking): channel input -> scan for the escape -> write
  to UART2; forward ring -> channel send; channel EOF check; watchdog feed.
  The pacing delay must block for at least one tick: a sub-tick value such
  as 5 ms rounds to 0 ticks, `vTaskDelay(0)` only yields to the same
  priority, and the loop starves the idle task and the UART reader (the
  task watchdog would then panic). One-way latency <= 50 ms (`NFR-000-07`);
  no byte drops at 115200 sustained (driver ring + immediate drain,
  `REQ-008-01/08`).
- Escape: `CONFIG_APP_BRIDGE_ESCAPE` (default Ctrl-], 0x1D) is detected
  **only on channel -> UART2 input bytes** (2026-12-12 decision): replayed
  and live Pi output is never scanned, so a 0x1D inside the history simply
  displays and cannot end the session. On escape the bridge terminates and
  the session exits like any finished exec command. Every other input byte,
  including Ctrl-C (0x03), is forwarded unchanged to UART2; `ssh -t` keeps the
  client terminal raw so these bytes arrive instead of acting locally.
- Other terminations: channel close/EOF, SSH disconnect, UART error,
  watchdog condition (`REQ-008-04`).
- Exit: log `bridge closed (<reason>)` on UART0 (never UART2); the bridge
  never flushes UART2 - the continuous reader keeps draining it; the bridge
  lock is released; UART2 TX returns to idle-high (`REQ-008-05`).
- Raw transparency: no CR/LF translation, no echo, no line editing, no
  banner injected into the bridged stream (`REQ-008-02`).
- UART2 parameters: IO16 (RPI_TX -> ESP RXD2) / IO17 (ESP TXD2 -> RPI_RX),
  115200 8N1, no flow control; all Kconfig defaults
  (`CONFIG_APP_RPI_BAUD` etc., `REQ-008-01`). The driver RX ring
  (`CONFIG_APP_RPI_RX_BUFFER`, default 2048) plus the hardware FIFO absorb
  bursts; it is transient (drop-on-overflow) and distinct from the history
  ring.
- UART0 remains the ESP32 log console and is never routed into the bridge
  (`NFR-000-11`, `REQ-008-01/05`).

## QEMU transport (`REQ-008-06`, `REQ-010-06`)

- A small transport abstraction (read/available/write) sits behind the
  reader and the bridge; the real implementation wraps the UART2 driver, the
  stub (`CONFIG_APP_QEMU_TEST=y` only) accepts synthetic bytes.
- Test path 1: IDF `uart_set_loop_back()` if the QEMU UART model supports it
  (proves framing/byte transparency through the UART path).
- Test path 2 (fallback): the stub transport, fed by the test-only
  `qemu_uart_feed <hex>` exec command (SPEC-007); the hook is compiled only
  in test builds and its active state is logged loudly at boot.

## Reader robustness (`REQ-008-08`)

- Polls every `CONFIG_APP_RPI_HISTORY_POLL_MS` (default 10 ms), drains the
  driver until empty each poll, never blocks, never writes to UART2, never
  logs to UART2, yields between polls; lower priority than the SSH task.
- A UART error or a detected driver-ring overrun is logged on UART0 and the
  reader recovers without terminating.

## Tests

- Host (`SPEC-012`): history-core vectors - LF splitting, overflow drops
  oldest lines, max-line truncation keeps newest bytes, unterminated trailing
  line, snapshot byte-exactness.
- QEMU-09 (byte-exact round trip over the SSH channel, clean Ctrl-]
  termination), QEMU-11 (replay before any session exists, overflow -> newest
  lines only, `CONFIG_APP_RPI_HISTORY_ENABLE=n` -> blank start) (`SPEC-012`).
- Real Pi console timing/baud/electrical levels and idle history on real
  hardware: hardware checklist (`REQ-008-06`, `REQ-012-03`).
