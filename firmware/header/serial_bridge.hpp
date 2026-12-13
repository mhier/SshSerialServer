/* serial_bridge.hpp - UART2 bridge and history (SPEC-010, module
 * "serial_bridge").
 *
 * Single-owner UART2 RX reader (the always-on uart_reader task), a
 * line-oriented history ring replayed on `console` entry (REQ-008-07) and a
 * forwarding path to the console bridge. Exactly one component reads UART2 at
 * any time (REQ-008-08): the bridge attaches to the reader's forward path
 * instead of creating its own RX. */
#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"
#include "util.hpp"

/* Why a bridge session ended (REQ-008-04); feeds the
 * "bridge closed (<reason>)" log. */
enum class BridgeResult : std::uint8_t {
    Escape,     /* CONFIG_APP_BRIDGE_ESCAPE on channel input */
    Eof,        /* channel close/EOF */
    Disconnect, /* SSH disconnect */
    UartError,  /* UART error */
};

/* Start the always-on UART2 history reader task (boot step 7); warning-only
 * on failure (REQ-002-01). Gated by CONFIG_APP_RPI_HISTORY_ENABLE. */
esp_err_t uart_reader_start();

/* True when the console bridge can run: history disabled (degraded mode, the
 * bridge owns RX) or the reader task is running. `console` is refused while
 * this is false, so the session task never touches a missing history mutex. */
bool uart_reader_ready();

/* A console session attaches to the reader's forward path (REQ-008-08). */
void bridge_attach();
void bridge_detach();

/* Replay the history snapshot, then bridge UART2 <-> channel until
 * escape/EOF/error; returns the reason (REQ-008-04). Runs inside the SSH
 * task. The history snapshot is written before live bytes, byte-exact and
 * unlabelled. The escape is detected only on channel -> UART2 input bytes.
 * The bridge never flushes UART2. */
void serial_bridge_run(util::SshChannel &ch, BridgeResult &out);

#if CONFIG_APP_QEMU_TEST
/* QEMU-test-only stub transport feed (REQ-008-06, REQ-010-06): accepts
 * synthetic Pi bytes in place of the UART2 driver. Compiled only in test
 * builds; the qemu_uart_feed exec command drives it (SPEC-007). */
bool serial_bridge_qemu_feed(const std::uint8_t *data, std::size_t len);
#endif