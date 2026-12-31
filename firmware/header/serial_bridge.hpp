// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* serial_bridge.hpp - UART2 bridge and history (SPEC-010, module
 * "serial_bridge").
 *
 * Single-owner UART2 RX reader (the always-on uart_reader task), a
 * line-oriented history ring replayed on `console` entry (REQ-008-07) and a
 * forwarding path to the console bridge. Exactly one component reads UART2 at
 * any time (REQ-008-08): the bridge attaches to the reader's forward path
 * instead of creating its own RX.
 *
 * The bridge occupies the exclusive console slot (REQ-003-05): one static
 * bridge instance, started by bridge_begin(), stepped by the SSH event loop
 * with bridge_step() and released with bridge_end(). */
#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"
#include "util.hpp"

/* State of the console bridge (REQ-008-04): Running while the session is
 * alive, otherwise why it ended; the reason feeds the
 * "bridge closed (<reason>)" log. */
enum class BridgeEvent : std::uint8_t {
    Running,    /* bridge session alive */
    Escape,     /* CONFIG_APP_BRIDGE_ESCAPE on channel input */
    Eof,        /* channel close/EOF */
    Disconnect, /* SSH disconnect */
    UartError,  /* UART error */
    Killed,     /* `console kill` from the command slot */
};

/* Start the always-on UART2 history reader task (boot step 7); warning-only
 * on failure (REQ-002-01). Gated by CONFIG_APP_RPI_HISTORY_ENABLE. Readiness
 * is published with release ordering only after the mutexes, UART2 driver and
 * task exist; a failed start cleans up the partial state and leaves the
 * reader not ready. */
esp_err_t uart_reader_start();

/* True when the console bridge can run: history disabled (degraded mode, the
 * bridge owns RX) or the reader task is running (acquire-load of the
 * atomically published readiness flag). `console` is refused while this is
 * false, so the session task never touches a missing history mutex. */
bool uart_reader_ready();

/* Start a console bridge session for the console slot: attach to the reader's
 * forward path, take the history snapshot into the static snapshot buffer.
 * Returns false when the reader is unavailable; the console request is then
 * refused by the SSH server (SPEC-006). The snapshot is written to the
 * channel before live bytes, byte-exact and unlabelled. */
bool bridge_begin(util::SshChannel &ch);

/* One event-loop step of the bridge: no delay, bounded work. Drains pending
 * replay bytes into the session's output staging buffer while it has room,
 * drains the pending TX buffer into UART2 without blocking, forwards channel
 * input to the pending TX buffer (checking the escape) in bounded chunks while
 * that buffer has room, forwards live bytes while the staging buffer has room,
 * checks channel EOF and the kill request. Channel EOF does not stop reading:
 * buffered input is read until read_input() returns 0 with EOF indicated, and
 * only the escape latch stops reading (bytes after the escape are ignored).
 * Escape and EOF are reported only once the pending TX buffer has drained. A
 * full TX buffer or UART FIFO is back-pressure, not a blocking wait. Returns
 * Running or the termination reason. */
BridgeEvent bridge_step(util::SshChannel &ch);

/* Release the bridge state, discard any remaining pending TX bytes (the tail
 * is already drained before Escape or Eof), detach from the forward path and
 * log "bridge closed (<reason>)" on UART0 (REQ-008-04). The bridge never
 * flushes UART2. The caller (SPEC-006) sends the session's exit status and
 * frees the console slot. */
void bridge_end(BridgeEvent reason);

/* True while a bridge session is active (between bridge_begin() and
 * bridge_end()); feeds `status: console_session` (SPEC-007). */
bool console_session_active();

/* Called by `console kill` in the command slot: returns whether a console
 * session was active and sets the kill request; the next bridge_step()
 * returns Killed. Both callers are in the single SSH task, so the kill
 * request is a plain flag (REQ-003-05, REQ-008-04). */
bool console_session_kill();

#if CONFIG_APP_QEMU_TEST
/* QEMU-test-only stub transport feed (REQ-008-06, REQ-010-06): accepts
 * synthetic Pi bytes in place of the UART2 driver. Compiled only in test
 * builds; the qemu_uart_feed exec command drives it (SPEC-007). */
bool serial_bridge_qemu_feed(const std::uint8_t *data, std::size_t len);

/* QEMU-test-only stub transport TX drain (REQ-008-02, REQ-010-06): copies up
 * to cap bytes the bridge wrote to UART2 into out and removes them from the
 * stub; returns the number of bytes copied. Compiled only in test builds; the
 * qemu_uart_tx exec command drives it (SPEC-007). */
std::size_t serial_bridge_qemu_tx(std::uint8_t *out, std::size_t cap);
#endif
