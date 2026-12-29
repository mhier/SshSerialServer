# REQ-008 — Raspberry Pi Serial Console Bridge

**Category:** Data path / UART bridge
**Status:** Changed (2026-12-29)

> **Changed (2026-12-29):** the bridge occupies the exclusive console slot;
> command sessions run in parallel (`REQ-003-05`); `console kill` ends a bridge
> session (`REQ-005-02`).

---

## REQ-008-01 — UART2 parameters (Must)

- UART2 on `RPI_TX` = IO16 (RPi TX → ESP32 RX; ESP RXD2), `RPI_RX` = IO17
  (ESP32 TX → RPi RX; ESP TXD2); both are Kconfig options. The nets are named
  from the Raspberry Pi's side (`README.md` pin map).
- 115200 baud, 8 data bits, no parity, 1 stop bit, no flow control (defaults
  configurable via Kconfig, since a Pi console could be configured differently).
- An RX ring buffer (driver level, bounded, e.g. 2–4 kB,
  `CONFIG_APP_RPI_RX_BUFFER`) plus hardware FIFO absorbs bursts. It is transient
  (drop-on-overflow) and **distinct** from the line-oriented history ring of
  `REQ-008-07`.
- UART0 (IO1/IO3) remains the ESP32 log console and is **never** routed into the
  bridge (`NFR-000-11`).

## REQ-008-02 — `console` / `serial` command (Must)

- The primary interactive form is `ssh -p <port> <user>@<host>` with no
  command: OpenSSH automatically requests a PTY for a login session, keeps
  the local terminal in raw mode and the shell request opens the bridge
  (`REQ-005-01`). The `console` / `serial` exec command is equivalent for
  scripts (`ssh -p <port> <user>@<host> console`); when used interactively it
  needs `-t` (otherwise the local terminal echoes typed characters and Ctrl-C
  terminates the local `ssh` process instead of reaching the Pi). The bridge
  runs in both directions until the escape sequence or channel close.
- Raw byte transparency: no CR/LF translation, no echo, no line editing, no
  banner injected into the bridged stream (the user's Pi console output is what
  the client sees).
- On entry, the buffered recent output (`REQ-008-07`) is written to the channel
  **before** live bytes, so the session never starts with a blank screen. That
  replay is unlabelled — no marker, no separator, no prefix (`REQ-008-07`).
- Direction 1: bytes received on the SSH channel are written to UART2 (also
  makes keystrokes work for the Pi's login prompt). Every byte except the
  escape is forwarded unchanged, including Ctrl-C (0x03) and Ctrl-D (0x04).
- Direction 2: bytes from UART2 are sent on the channel.
- One bridge session exists at a time: the bridge occupies the console slot
  (`REQ-003-05`). A second console request is refused actively with an error
  naming `console kill`; `console kill` terminates the active bridge session
  (`REQ-005-02`).

## REQ-008-03 — Non-blocking event loop (Must)

- The bridge is a polling loop (e.g. 5–10 ms) servicing both directions with
  short timeouts; it must not use blocking reads that prevent servicing the
  socket or the watchdog. UART2 RX is obtained from the single always-running
  reader of `REQ-008-08`; the bridge never opens a second reader.
- Latency target: ≤ 50 ms one-way for interactive use
  (`NFR-000-07`).
- Throughput: must not drop bytes at 115200 baud sustained (ring buffer +
  immediate drain).

## REQ-008-04 — Escape and termination (Must)

- `Ctrl-]` (0x1D, Kconfig `CONFIG_APP_BRIDGE_ESCAPE`, default `ctrl-]`)
  terminates the bridge and returns to the (now idle) session, which then exits
  like any finished exec command.
- Operator termination via `console kill` from a parallel command session
  (`REQ-005-02`, `REQ-003-05`) terminates the bridge like the escape does and
  frees the console slot.
- Channel close/EOF, SSH disconnect, UART error or a watchdog condition also
  terminate the bridge cleanly.
- On exit: the bridge never flushes UART2 - the continuous RX reader (which
  owns the RX path) is the only thing that drains it; the bridge lock is
  released and the ESP32 logs "bridge closed (reason)" - never on UART2.
- While the bridge is active, other exec commands on the same session are not
  dispatched (documented). Other SSH sessions run in the command slot
  (`REQ-003-05`) in parallel to the bridge and must not disturb the bridged
  byte stream: their output goes to their own channel only, and no ESP32 log
  text is written to UART2 (`REQ-008-05`).

## REQ-008-05 — RPi console stays clean (Must)

- No ESP32 log output, progress or debug text is ever written to UART2, idle or
  bridged; the UART2 **TX** line is driven by nothing but the bridge, so the Pi's
  console is never polluted.
- UART2 **RX** is drained continuously from boot by the history reader
  (`REQ-008-08`), even while no SSH session exists — this is what makes the
  history of `REQ-008-07` possible. Reading never writes to the Pi.
- At boot the ESP32 leaves UART2 TX idle-high and does not transmit anything on
  it until the `console` command is used, so a connected Pi does not receive
  stray characters.

## REQ-008-06 — Verification (Must)

- QEMU cannot route IO16/IO17 (no GPIO matrix), so the test uses either IDF's
  internal `uart_set_loop_back()` (proving framing/byte transparency through the
  bridge) or, if unsupported by the QEMU UART model, a
  `CONFIG_APP_QEMU_TEST=y`-only stub transport that feeds the bridge with
  synthetic bytes. The test asserts byte-exact round-trip through the SSH
  channel and clean escape handling (`REQ-012`, QEMU test 9).
- Real Pi console timing/baud accuracy and electrical levels remain a
  **hardware checklist** item.
- The history replay is covered by QEMU test 11 (`REQ-012-02`) and by a hardware
  checklist item (real Pi output before connecting).

## REQ-008-07 — Recent Raspberry Pi output is replayed on `console` entry (Must)

**Motivation:** with a pure pass-through bridge the client stares at a blank
screen until the Pi happens to emit something new. Boot messages, the login
prompt and the tail of the previous session are already gone by then.

- **Continuous capture:** UART2 RX is drained from boot and the most recent output
  is kept in a line-oriented ring buffer, so history exists even if no SSH
  session was ever opened (`REQ-008-08`).
- **Replay on entry:** when a `console` session starts, the buffered history is
  written to the channel first, followed by live bytes.
- **Byte-exact and unlabelled:** the replay is emitted exactly as captured, with
  no marker, separator, prefix or trailing text — this keeps the raw transparency
  of `REQ-008-02` literally true. Consequently the client **cannot** tell replayed
  from live output; this is a documented limitation, not a defect.
- **Raw content:** bytes are stored and replayed unmodified, including `CR`, `LF`
  and ANSI/VT escape sequences, so colours, cursor moves and the login prompt
  render as they did on the wire. No CR/LF translation, no re-wrapping.
- **Line orientation and overflow:** `LF` (0x0A) delimits lines (`CR` alone does
  not, so `CRLF` and progress-bar tricks stay coherent). The buffer keeps as many
  *complete trailing* lines as fit `CONFIG_APP_RPI_HISTORY_BYTES`; on overflow the
  oldest lines are dropped silently. An unterminated trailing line (e.g. a prompt
  without `LF`) is kept and replayed as-is. A single line longer than
  `CONFIG_APP_RPI_HISTORY_MAX_LINE` keeps its most recent bytes.
- **Replay chunking:** the replay is written to the channel in window-sized
  chunks (`REQ-003`); the amount replayed is bounded by the buffer budget alone.
- **Scope:** history is shown **only** by `console`. `status`, `help`, a bare
  `ssh` and every other command are unaffected; there is deliberately no `tail`
  command (`REQ-005-03`).
- **Lifetime:** the buffer lives in **static RAM** (`NFR-000-06`), is cleared on
  reboot and is never written to NVS or flash (chatty data, no wear, no space
  cost in `nvs`). There is no history from before the current boot.
- **Configurable:** enable/disable and size are Kconfig options (`REQ-011-05`).
  With `CONFIG_APP_RPI_HISTORY_ENABLE=n` the buffer does not exist at all (zero
  RAM cost) and `console` starts blank exactly as before.
- **Scripting implication:** a non-interactive consumer (e.g. `ssh … console >
  log`) receives the buffered tail before new data. This is intended and is
  called out in the help text (`REQ-005-06`).

## REQ-008-08 — Continuous UART2 drain (Must)

- **Single owner:** one always-running reader, started at boot (`REQ-002-01`),
  owns UART2 RX. It appends every received byte to the history ring
  (`REQ-008-07`) and, while the bridge session is active (at most one,
  `REQ-003-05`), additionally forwards the bytes to the SSH channel.
  **Exactly one component reads UART2 at any time** —
  the bridge attaches to this reader instead of creating its own.
- **Non-blocking:** the reader polls (default `CONFIG_APP_RPI_HISTORY_POLL_MS`,
  10 ms) with short reads, never blocks, never writes to UART2, never logs to
  UART2, and yields between polls. It must be lower priority than the SSH server
  task and must not spin.
- **No byte loss at 115200 sustained:** the driver RX ring
  (`CONFIG_APP_RPI_RX_BUFFER`) must exceed the bytes arriving per poll period
  (~12 B/ms ⇒ ~120 B at 10 ms) with ample margin, and every poll drains the
  driver until empty. The *history* ring may drop old lines on overflow; the
  *driver* ring must not overflow at 115200 continuous input.
- **Degraded mode:** with `CONFIG_APP_RPI_HISTORY_ENABLE=n` the reader is not
  started at boot; UART2 RX is then read only while a bridge is active, exactly
  as before this requirement.
- **Robustness:** a UART error or a detected driver-ring overrun is logged on
  UART0 (never UART2) and the reader recovers without terminating.
