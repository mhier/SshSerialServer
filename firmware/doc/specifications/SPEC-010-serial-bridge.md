# SPEC-010 - serial_bridge (UART2 bridge + history)

**Classes:** `UartReader`, `HistoryRing`, `ConsoleBridge`
**Synopsis:** single-owner UART2 RX reader with a line-oriented history ring
and a forwarding path, plus the `console` bridge loop with replay and
client-direction escape.
**Implements:** `REQ-008-01` ... `REQ-008-08`, `REQ-003-05`.
**Status:** Implemented (finalised 2026-12-29)

---

## Object lifecycle

- `UartReader`: one statically created task (priority 3, stack 3072 B,
  `SPEC-002`), started at boot step 7, gated by
  `CONFIG_APP_RPI_HISTORY_ENABLE`; it owns UART2 RX from then on and lives
  until reset (`REQ-008-08`). With history disabled the task does not exist
  and `ConsoleBridge` owns RX for its duration only (degraded mode,
  `REQ-008-08`). `uart_reader_start()` publishes reader readiness with
  release ordering only after the history/forward mutexes, UART2 driver and
  reader task all exist; any failure path deletes an installed driver,
  clears the mutex handles and leaves readiness false, so `console` stays
  refused (`SPEC-006`).
- `HistoryRing`: static RAM of `CONFIG_APP_RPI_HISTORY_BYTES` (default 4096);
  filled from boot, cleared on reboot, never written to NVS or flash
  (`REQ-008-07`). Zero RAM cost when the feature is disabled.
- `ConsoleBridge`: one static instance, because the console slot is
  exclusive (`REQ-003-05`); it lives from `bridge_begin()` to `bridge_end()`
  in the SSH task and is stepped by the SSH event loop (`bridge_step()`), not
  a blocking loop. The bridge session occupies the console slot; a second
  console request is refused by `SPEC-006`.

## Dependencies

- External: `esp_driver_uart`, FreeRTOS (static task, mutex).
- Internal: `config` (pins, baud, escape, buffer sizes).
- Dependents: `ssh_commands` (`console kill`, `status`, `qemu_uart_feed`,
  `qemu_uart_tx`),
  `ssh_server` (drives `bridge_begin()`/`bridge_step()`/`bridge_end()` in the
  console slot; session teardown releases the bridge).
- Pure core `src/history_core.hpp` (host-tested): ring/line semantics, no
  ESP-IDF types.

## Public interface description

`header/serial_bridge.hpp`:

- `esp_err_t uart_reader_start()` - boot step 7; warning-only on failure
  (`REQ-002-01`).
- `bool uart_reader_ready()` - true when the history is disabled (degraded
  mode: the bridge owns RX) or the reader task is running; acquire-loads the
  atomically published readiness flag, so a command arriving before boot step
  7 completes (the SSH server starts at step 5) sees `false` until the
  reader is fully initialised. `console` is refused with
  `console unavailable: the UART history reader is not running` and exit
  status 1 while it is false (`SPEC-006`), so the session task never touches
  a missing history mutex.
- `bool bridge_begin(util::SshChannel &ch)` - start a console bridge session
  for the console slot: check the reader (`uart_reader_ready()`), attach to
  the reader's forward path instead of creating an own RX (`REQ-008-08`),
  take the history snapshot into the static snapshot buffer; returns `false`
  when the reader is unavailable (`uart_reader_ready()` is false) or when
  attaching fails (degraded mode: `uart_driver_install_shared()` fails in
  `bridge_attach()`); the console request is then refused with
  `console unavailable: the UART history reader is not running` and exit
  status 1 by `SPEC-006`.
- `BridgeEvent bridge_step(util::SshChannel &ch)` - one event-loop step of
  the bridge; no delay and bounded work: drain pending replay bytes into the
  session's output staging buffer (1 kB chunks while `stdout_room()` has
  room), drain the pending TX ring into UART2 without blocking, channel input
  -> escape check -> pending TX ring (in bounded chunks while the ring has
  room), forward ring -> output staging (only while `stdout_room()` has room),
  termination check (`is_eof()`, which is true for a peer half-close as well
  as a gone or dead channel), kill-request check. An escape is latched, stops
  channel input reads (bytes after the escape are ignored) and is reported
  once the pending TX ring has drained. EOF does not stop channel input reads:
  the bridge keeps reading buffered channel bytes into the pending ring while
  it has room and reports `Eof` only when the pending ring is empty and a
  `read_input()` call returned 0 with EOF already indicated, so buffered
  channel bytes are never discarded; returns `Running` or the termination
  reason (`Escape`, `Eof`, `Disconnect` when a channel write fails,
  `UartError` when the UART write fails, `Killed`).
- `void bridge_end(BridgeEvent)` - discard any remaining pending TX bytes
  (the tail was already drained before `Escape` or `Eof`), detach from the
  forward path, release the bridge state, log `bridge closed (<reason>)` on
  UART0 (`REQ-008-04`). The caller (`SPEC-006`) sends the session's exit
  status and frees the console slot.
- `bool console_session_active()` - true while a bridge session is active
  (between `bridge_begin()` and `bridge_end()`); feeds `status`
  `console_session` (`SPEC-007`).
- `bool console_session_kill()` - called by `console kill` in the command
  slot: returns whether a console session was active and sets the kill
  request; the next `bridge_step()` returns `Killed`. Both callers are in the
  single SSH task, so the kill request is a plain flag (`REQ-003-05`,
  `REQ-008-04`).
- `bridge_attach()` / `bridge_detach()` are private now; `serial_bridge_run()`
  (the blocking loop) is removed.

## History ring semantics (`REQ-008-07`)

- `LF` (0x0A) delimits lines; `CR` alone does not, so CRLF and progress-bar
  tricks stay coherent.
- The buffer keeps as many complete trailing lines as fit the byte budget; on
  overflow the oldest lines are dropped silently.
- An unterminated trailing line (e.g. a prompt without LF) is kept and
  replayed as-is; a single line longer than
  `CONFIG_APP_RPI_HISTORY_MAX_LINE` (default 512, range 16-32768) keeps its
  most recent bytes. A zero line capacity cannot occur through configuration;
  the history core drops all input in that case.
- Bytes are stored and replayed unmodified (CR, LF, ANSI/VT): the replay is
  byte-exact and unlabelled - no marker, separator, prefix or trailing text;
  the client cannot tell replayed from live output (documented limitation).
- Mutex-guarded: the reader task writes, the SSH task takes a snapshot at
  bridge start; the lock is held only for buffer manipulation. The reader
  appends history and publishes forward bytes in one critical section under
  the pipeline lock (`s_forward_mutex`, then `s_history_mutex`); attach,
  detach and the snapshot take the same pipeline lock, so attachment and
  stream start are atomic against the reader.
- Replay chunking: 1 kB chunks, no artificial pacing (2026-12-12 decision);
  the amount replayed is bounded by the buffer budget alone.
- Scope: history is shown only by `console`; every other command is
  unaffected; there is deliberately no `tail` command (`REQ-008-07`).

## Forwarding path

Mutex-guarded single-producer/single-consumer ring, 4096 B static
(constexpr): producer = `UartReader`, single consumer = the console-slot
`bridge_step()`. The mutex (static semaphore) guards the ring indices and
buffer so the drop-oldest overflow can update both indices consistently; the
same mutex also spans the history append and the snapshot, so its hold time
covers more than one memcpy. Bytes are pushed only while a bridge is attached
(`s_bridge_attached`, guarded by the same mutex); attach clears the ring and
sets the flag, detach clears the flag and the ring, both under that mutex, so
a chunk accepted while detached cannot be published into a later session.
Exactly one bridge exists at a time (`REQ-003-05`).
On overflow the oldest chunk is dropped and the event logged on UART0 (must
not happen at 115200 sustained: ~120 B per 10 ms poll vs 4096 B capacity,
`REQ-008-08`). A stalled bridge peer that stops draining its channel only
stops the consumer; the producer's overflow policy applies and the command
slot is unaffected (`REQ-003-05`).

## Bridge step (`REQ-008-02`, `REQ-008-03`, `REQ-008-04`)

- Entry (`bridge_begin()`): attaching to the forward path, discarding queued
  forward bytes and taking the history snapshot happen atomically under the
  pipeline lock, so each byte is either replayed from the snapshot or
  forwarded live, never both (no duplicate output); bytes received during the
  replay are buffered in the forward ring after the snapshot (never lost) and
  follow the replay. The snapshot goes into the one static snapshot buffer
  (console slot exclusive) and is written to the channel staging buffer in
  1 kB chunks before live bytes, so the session never starts with a blank
  screen.
- Step (`bridge_step()`, called by the SSH event loop): the event loop's
  `select()` timeout is 10 ms while any session is active (`SPEC-006`), which
  provides the same 10 ms pacing the blocking loop had; the step itself never
  delays and does bounded work: drain pending replay bytes into the session's
  output staging buffer while `stdout_room()` has room, drain the pending TX
  ring to UART2, channel input -> scan for the escape -> append to the pending
  TX ring -> drain again (the input read is bounded by the pending ring room
  per step), forward ring -> output staging while `stdout_room()` has room,
  peer half-close check (`is_eof()`), disconnect check, kill-request check. An
  escape is latched, stops channel input reads (bytes after the escape are
  ignored) and is reported only once the pending TX ring has drained. EOF does
  not stop reading: `is_eof()` only indicates that the peer sent EOF while
  wolfSSH may still buffer channel data, so the bridge keeps reading it into
  the bounded pending ring while it has room and reports `Eof` only when the
  pending ring is empty and a `read_input()` call returned 0 with EOF already
  indicated, so buffered channel bytes are never discarded. The SSH task feeds
  the watchdog every loop iteration. One-way latency <= 50 ms
  (`NFR-000-07`) also while a command session runs in parallel; no byte drops
  at 115200 sustained (pending TX ring + immediate drain, `REQ-008-01/08`).
  Accepted trade-off: during an scp upload the flash erase/write in the
  command-slot step (`SPEC-008`) can stall the SSH task beyond the 50 ms
  target; the bridge stays functional and byte-exact and other commands keep
  the target.
- TX path: channel input is never written to UART2 with a blocking call. A
  bounded static pending TX ring (512 B, no heap) queues channel input in
  order, and every `bridge_step()` drains it with the non-blocking
  `uart_tx_chars()` into the 128-byte hardware FIFO; the driver is installed
  with no TX ring (`tx_buffer_size = 0`). If the hardware FIFO is full the
  unsent remainder stays queued for the next step. If the pending ring itself
  is full, channel input is not read until the next step frees room: that is
  back-pressure on the channel, not a blocking wait in the shared event loop,
  and it preserves byte order. On escape or EOF the pending tail is drained
  before the termination is reported, so no queued channel bytes are lost; for
  EOF the channel's already buffered input is drained first (read until
  `read_input()` returns 0 with EOF indicated), so no buffered channel byte is
  dropped either. On the other terminations (disconnect, kill, UART error)
  bytes still queued in the pending ring are discarded. The bridge never
  flushes UART2 and never waits for TX completion.
- Escape: `CONFIG_APP_BRIDGE_ESCAPE` (default Ctrl-], 0x1D) is detected
  **only on channel -> UART2 input bytes** (2026-12-12 decision): replayed
  and live Pi output is never scanned, so a 0x1D inside the history simply
  displays and cannot end the session. On escape the bridge latches the
  escape, stops reading channel input (bytes after the escape are ignored) and
  terminates once the pending TX tail has drained, so bytes before
  the escape in the same chunk reach UART2 in order before the termination is
  reported; the session then exits like any finished exec command. Every
  other input byte, including Ctrl-C (0x03), is forwarded
  unchanged to UART2; `ssh -t` keeps the client terminal raw so these bytes
  arrive instead of acting locally.
- Operator termination: `console kill` from a parallel command session sets
  the kill request (`console_session_kill()`); the next `bridge_step()`
  returns `Killed` immediately, discarding any pending TX tail and freeing the
  console slot (`REQ-003-05`, `REQ-005-02`, `REQ-008-04`).
- Other terminations: peer half-close (`is_eof()`; reading continues until
  `read_input()` returns 0 with EOF indicated, then `Eof` is reported once the
  pending TX tail has drained, so buffered channel bytes are not lost),
  channel close/connection death (`is_closed()`), UART error (`REQ-008-04`).
- Exit (`bridge_end()`): log `bridge closed (<reason>)` on UART0 (never
  UART2) with `escape`, `eof`, `disconnect`, `uart error` or `killed`; the
  reason name comes from an exhaustive `switch` over `BridgeEvent` with an
  `unknown` fallback, so adding or reordering an enumerator cannot silently
  change the log text; any pending TX tail was already drained before
  `escape`/`eof`, otherwise the remaining pending TX bytes are discarded; the
  bridge never flushes UART2 - the continuous reader keeps draining it; the
  bridge is detached; UART2 TX returns to idle-high (`REQ-008-05`).
- Parallel command sessions: a command slot session runs between bridge steps
  in the same SSH task; its output goes only to its own channel staging
  buffer, it never writes UART2, and it does not touch the bridge state,
  snapshot, forward ring or history (`REQ-008-04`, `REQ-008-05`). The bridged
  byte stream stays byte-exact.
- Raw transparency: no CR/LF translation, no echo, no line editing, no
  banner injected into the bridged stream (`REQ-008-02`).
- UART2 parameters: IO16 (RPI_TX -> ESP RXD2) / IO17 (ESP TXD2 -> RPI_RX),
  115200 8N1, no flow control; all Kconfig defaults
  (`CONFIG_APP_RPI_BAUD` etc., `REQ-008-01`). The driver RX ring
  (`CONFIG_APP_RPI_RX_BUFFER`, default 2048) plus the hardware FIFO absorb
  bursts; it is transient (drop-on-overflow) and distinct from the history
  ring. TX has no driver ring; the bridge drives the hardware FIFO directly
  through the pending TX ring described above.
- UART0 remains the ESP32 log console and is never routed into the bridge
  (`NFR-000-11`, `REQ-008-01/05`).

## QEMU transport (`REQ-008-06`, `REQ-010-06`)

- A small transport abstraction (read/available/write) sits behind the
  reader and the bridge; the real implementation wraps the UART2 driver. The
  write side is non-blocking in both implementations: it returns the bytes
  accepted (0 when the destination is full) or -1 on error. The stub
  (`CONFIG_APP_QEMU_TEST=y` only) accepts synthetic RX bytes (drop-oldest ring)
  and keeps its TX bytes in a static ring that accepts as many bytes as fit
  (back-pressure, no heap allocation) instead of discarding them.
- Test path 1: IDF `uart_set_loop_back()` if the QEMU UART model supports it
  (proves framing/byte transparency through the UART path).
- Test path 2 (fallback): the stub transport, fed by the test-only
  `qemu_uart_feed <hex>` exec command and drained through the test-only
  `qemu_uart_tx` exec command (pending TX bytes as `<hex>`, up to 64 bytes
  per call; SPEC-007). The `qemu_uart_tx` path lets a test assert that channel
  input actually reached UART2; both hooks are compiled only in test builds
  and the active state is logged loudly at boot.

## Reader robustness (`REQ-008-08`)

- Polls every `CONFIG_APP_RPI_HISTORY_POLL_MS` (default 10 ms), drains the
  driver until empty each poll, never blocks, never writes to UART2, never
  logs to UART2, yields between polls; lower priority than the SSH task.
  The reader never depends on which sessions exist: history and forward ring
  run continuously from boot, and attaching/detaching a bridge only toggles
  the forward push.
- A UART error or a detected driver-ring overrun is logged on UART0 and the
  reader recovers without terminating.

## Tests

- Host (`SPEC-012`): history-core vectors - LF splitting, overflow drops
  oldest lines, max-line truncation keeps newest bytes, unterminated trailing
  line, snapshot byte-exactness.
- QEMU-09 (byte-exact round trip over the SSH channel, clean Ctrl-]
  termination, input before the escape asserted to reach UART2), QEMU-11
  (replay before any session exists, overflow -> newest lines only,
  `CONFIG_APP_RPI_HISTORY_ENABLE=n` -> blank start), QEMU-12
  (bridge byte-exact with parallel commands, survives `restart`/`recovery`,
  ends on `reboot`), QEMU-13 (`console kill` ends the bridge, second console
  refused), concurrent heap loop (`SPEC-012`).
- Real Pi console timing/baud/electrical levels and idle history on real
  hardware: hardware checklist (`REQ-008-06`, `REQ-012-03`).
