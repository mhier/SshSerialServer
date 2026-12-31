// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* serial_bridge.cpp - UART2 bridge and history implementation
 * (header/serial_bridge.hpp, SPEC-010).
 *
 * Exactly one component reads UART2 at any time (REQ-008-08): the always-on
 * uart_reader task owns RX (history + forward path), the console bridge
 * attaches to the forward path. The bridge never opens a second reader and
 * never flushes UART2.
 *
 * The forward ring is mutex-guarded rather than lock-free: drop-oldest
 * overflow needs shared index updates, which a strict SPSC ring cannot do
 * safely. The same mutex also spans the history append and the snapshot, so
 * its hold time covers more than one memcpy; at 115200 sustained (~120 B per
 * 10 ms poll vs 4096 B capacity) the ring must not overflow anyway
 * (REQ-008-08). */
#include "serial_bridge.hpp"

#include <atomic>
#include <cstring>

#include "config.hpp"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "history_core.hpp"

static const char *TAG = "bridge";

namespace {

constexpr int kUartNum = UART_NUM_2;
constexpr std::size_t kIoChunk = 256;
constexpr std::size_t kReplayChunk = 1024; /* replay chunking: 1 kB, no pacing */
/* Bounded pending TX ring between the channel and the UART2 hardware FIFO
 * (power of two). A full buffer is back-pressure: the bridge stops reading
 * channel input until the next step drains it (SPEC-010). */
constexpr std::size_t kTxPendingBytes = 512;

/* --- History ring (REQ-008-07) ----------------------------------------------
 * Filled from boot, cleared on reboot, never written to NVS or flash. The
 * reader task writes, the SSH task takes a snapshot at bridge start; the
 * lock is held only for buffer manipulation. */
#if CONFIG_APP_RPI_HISTORY_ENABLE

std::uint8_t s_history_lines[config::kHistoryBytes];
std::uint8_t s_history_partial[config::kHistoryMaxLine];
history_core::History s_history(s_history_lines, config::kHistoryBytes, s_history_partial,
                                config::kHistoryMaxLine);
StaticSemaphore_t s_history_mutex_buffer;
SemaphoreHandle_t s_history_mutex = nullptr;

void history_append(const std::uint8_t *data, std::size_t len)
{
    xSemaphoreTake(s_history_mutex, portMAX_DELAY);
    s_history.append(data, len);
    xSemaphoreGive(s_history_mutex);
}

#endif /* CONFIG_APP_RPI_HISTORY_ENABLE */

/* --- Forward ring (SPSC: producer = uart_reader, consumer = bridge) -------- */

struct ForwardRing {
    std::uint8_t buf[config::kBridgeRingBytes]; /* power of two */
    std::size_t head = 0;
    std::size_t tail = 0;
};
ForwardRing s_forward;
StaticSemaphore_t s_forward_mutex_buffer;
SemaphoreHandle_t s_forward_mutex = nullptr;
std::atomic<bool> s_bridge_attached{false};
bool s_overflow_logged = false;
/* True once uart_reader_start() succeeded and the reader mutexes, UART2
 * driver and task exist. Published with release ordering after the complete
 * init and acquire-loaded by uart_reader_ready()/bridge_begin(); cleared on
 * any start failure after the partial state is cleaned up, so `console` is
 * refused while it is false (REQ-005-07, REQ-002-01, SPEC-010). */
std::atomic<bool> s_reader_ready{false};

/* Caller holds s_forward_mutex and has checked s_bridge_attached. Returns
 * whether the ring overflowed. */
bool forward_push_locked(const std::uint8_t *data, std::size_t len)
{
    const std::size_t cap = config::kBridgeRingBytes;
    const std::size_t used = s_forward.head - s_forward.tail;
    bool overflow = false;
    if (len >= cap) {
        /* Chunk as large as the ring: keep its most recent bytes. */
        s_forward.tail = s_forward.head;
        overflow = true;
    } else if (used + len > cap) {
        /* On overflow the oldest chunk is dropped (and logged on UART0). */
        const std::size_t drop = used + len - cap;
        s_forward.tail += drop;
        overflow = true;
    }
    for (std::size_t i = 0; i < len; ++i) {
        s_forward.buf[(s_forward.head + i) & (cap - 1)] = data[i];
    }
    s_forward.head += len;
    return overflow;
}

/* History append and forward publication happen in one critical section under
 * s_forward_mutex, the same lock that guards attach/detach and the history
 * snapshot. A byte is therefore either part of the replay snapshot (and not
 * forwarded) or forwarded live (and not in the snapshot), never both, and a
 * chunk accepted while detached can never be published into a later session.
 * Lock order: s_forward_mutex, then s_history_mutex. */
void reader_publish(const std::uint8_t *data, std::size_t len)
{
#if CONFIG_APP_RPI_HISTORY_ENABLE
    bool pushed = false;
    bool overflow = false;
    xSemaphoreTake(s_forward_mutex, portMAX_DELAY);
    history_append(data, len);
    if (s_bridge_attached.load(std::memory_order_acquire)) {
        overflow = forward_push_locked(data, len);
        pushed = true;
    }
    xSemaphoreGive(s_forward_mutex);

    if (pushed) {
        if (overflow && !s_overflow_logged) {
            s_overflow_logged = true;
            ESP_LOGW(TAG, "forward ring overflow; oldest data dropped");
        } else if (!overflow) {
            s_overflow_logged = false;
        }
    }
#else
    (void)data;
    (void)len;
#endif
}

std::size_t forward_pop(std::uint8_t *out, std::size_t cap)
{
    xSemaphoreTake(s_forward_mutex, portMAX_DELAY);
    const std::size_t ring_cap = config::kBridgeRingBytes;
    const std::size_t avail = s_forward.head - s_forward.tail;
    const std::size_t n = (avail < cap) ? avail : cap;
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = s_forward.buf[(s_forward.tail + i) & (ring_cap - 1)];
    }
    s_forward.tail += n;
    xSemaphoreGive(s_forward_mutex);
    return n;
}

/* --- Transport abstraction (REQ-008-06, REQ-010-06) -------------------------
 * Read/available/write behind the reader and the bridge: the real
 * implementation wraps the UART2 driver; the stub (CONFIG_APP_QEMU_TEST only)
 * accepts synthetic bytes from the qemu_uart_feed test command. */

class Transport {
public:
    virtual ~Transport() = default;
    /* Non-blocking: returns the bytes read (0 when none pending). */
    virtual std::size_t read(std::uint8_t *out, std::size_t cap) = 0;
    /* Non-blocking UART2 TX: returns the number of bytes accepted (0 when the
     * hardware FIFO is full) or -1 on error. The caller keeps the remainder
     * in its pending TX buffer. */
    virtual int write(const std::uint8_t *data, std::size_t len) = 0;
};

class UartTransport : public Transport {
public:
    std::size_t read(std::uint8_t *out, std::size_t cap) override
    {
        const int n = uart_read_bytes(static_cast<uart_port_t>(kUartNum), out, cap, 0);
        return (n > 0) ? static_cast<std::size_t>(n) : 0;
    }
    int write(const std::uint8_t *data, std::size_t len) override
    {
        return uart_tx_chars(static_cast<uart_port_t>(kUartNum),
                             reinterpret_cast<const char *>(data),
                             static_cast<std::uint32_t>(len));
    }
};

UartTransport s_uart;

#if CONFIG_APP_QEMU_TEST
/* Stub transport: RX is fed by serial_bridge_qemu_feed(); TX is kept in a
 * second static ring and drained by serial_bridge_qemu_tx(), so a QEMU test
 * can assert that channel input reached UART2. Ring semantics like the
 * forward ring (drop oldest, no heap). */
class StubTransport : public Transport {
public:
    StubTransport()
    {
        /* A static binary semaphore starts taken; give it once so it behaves
         * like an available mutex. Creation happens in static initialization,
         * before the scheduler runs. */
        if (s_mutex != nullptr) {
            xSemaphoreGive(s_mutex);
        }
    }

    std::size_t read(std::uint8_t *out, std::size_t cap) override
    {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        const std::size_t avail = head_ - tail_;
        const std::size_t n = (avail < cap) ? avail : cap;
        for (std::size_t i = 0; i < n; ++i) {
            out[i] = buf_[(tail_ + i) & (kCap - 1)];
        }
        tail_ += n;
        xSemaphoreGive(s_mutex);
        return n;
    }
    int write(const std::uint8_t *data, std::size_t len) override
    {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        const std::size_t used = tx_head_ - tx_tail_;
        const std::size_t room = kCap - used;
        const std::size_t n = (len < room) ? len : room;
        for (std::size_t i = 0; i < n; ++i) {
            tx_buf_[(tx_head_ + i) & (kCap - 1)] = data[i];
        }
        tx_head_ += n;
        xSemaphoreGive(s_mutex);
        return static_cast<int>(n);
    }

    bool push(const std::uint8_t *data, std::size_t len)
    {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        const std::size_t used = head_ - tail_;
        if (used + len > kCap) {
            tail_ += used + len - kCap; /* drop oldest */
        }
        for (std::size_t i = 0; i < len; ++i) {
            buf_[(head_ + i) & (kCap - 1)] = data[i];
        }
        head_ += len;
        xSemaphoreGive(s_mutex);
        return true;
    }

    std::size_t drain_tx(std::uint8_t *out, std::size_t cap)
    {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        const std::size_t avail = tx_head_ - tx_tail_;
        const std::size_t n = (avail < cap) ? avail : cap;
        for (std::size_t i = 0; i < n; ++i) {
            out[i] = tx_buf_[(tx_tail_ + i) & (kCap - 1)];
        }
        tx_tail_ += n;
        xSemaphoreGive(s_mutex);
        return n;
    }

private:
    static constexpr std::size_t kCap = 4096;
    std::uint8_t buf_[kCap];
    std::size_t head_ = 0;
    std::size_t tail_ = 0;
    std::uint8_t tx_buf_[kCap];
    std::size_t tx_head_ = 0;
    std::size_t tx_tail_ = 0;
    StaticSemaphore_t mutex_buffer_;
    SemaphoreHandle_t s_mutex = xSemaphoreCreateBinaryStatic(&mutex_buffer_);
};

StubTransport s_stub;
#endif /* CONFIG_APP_QEMU_TEST */

Transport &transport()
{
#if CONFIG_APP_QEMU_TEST
    return s_stub;
#else
    return s_uart;
#endif
}

/* --- UART2 driver ----------------------------------------------------------- */

esp_err_t uart_driver_install_shared()
{
    const uart_config_t cfg = {
        .baud_rate = config::kRpiBaud,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .rx_flow_ctrl_thresh = 0,
        .source_clk = UART_SCLK_DEFAULT,
        .flags = {},
    };
    /* TX ring size 0: the bridge writes directly into the 128-byte hardware
     * FIFO with non-blocking uart_tx_chars() from its own pending buffer
     * (SPEC-010), so the driver allocates no TX ring. */
    esp_err_t err = uart_driver_install(static_cast<uart_port_t>(kUartNum),
                                        static_cast<int>(config::kRpiRxBuffer),
                                        0 /* TX ring */, 0 /* queue_size */, nullptr, 0);
    if (err != ESP_OK) {
        return err;
    }
    err = uart_param_config(static_cast<uart_port_t>(kUartNum), &cfg);
    if (err != ESP_OK) {
        uart_driver_delete(static_cast<uart_port_t>(kUartNum));
        return err;
    }
    /* IO16 = ESP RXD2 (RPI_TX), IO17 = ESP TXD2 (RPI_RX), no flow control. */
    const esp_err_t pin_err =
        uart_set_pin(static_cast<uart_port_t>(kUartNum), config::kRpiTxGpio,
                     config::kRpiRxGpio, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (pin_err != ESP_OK) {
        uart_driver_delete(static_cast<uart_port_t>(kUartNum));
    }
    return pin_err;
}

/* --- Reader task (REQ-008-08) ------------------------------------------------ */

StackType_t s_reader_stack[3072 / sizeof(StackType_t)];
StaticTask_t s_reader_tcb;

void uart_reader_task(void *)
{
    esp_task_wdt_add(nullptr);
    std::uint8_t buf[kIoChunk];
    while (true) {
        /* Drain until empty each poll; never blocks, never writes to UART2,
         * never logs to UART2; a UART error is logged on UART0 and the reader
         * recovers without terminating. */
        std::size_t n = transport().read(buf, sizeof(buf));
        while (n > 0) {
            reader_publish(buf, n);
            n = transport().read(buf, sizeof(buf));
        }
        vTaskDelay(pdMS_TO_TICKS(config::kHistoryPollMs));
        esp_task_wdt_reset();
    }
}

/* --- Console bridge state (REQ-003-05, SPEC-010) ------------------------------
 * One static bridge instance: the console slot is exclusive. The SSH event
 * loop steps it; `console kill` from the command slot sets the kill request
 * in the same task, so a plain flag is enough. */
bool s_active = false;         /* between bridge_begin() and bridge_end() */
bool s_kill_requested = false;
bool s_escape_pending = false; /* escape seen; stop reading, wait for TX drain */
bool s_eof_seen = false;       /* EOF indicated; keep reading buffered input */
std::size_t s_replay_offset = 0;
std::size_t s_replay_len = 0;

/* Pending TX ring (channel -> UART2): static RAM, bounded, no heap. The SSH
 * event loop appends channel input and drains it to UART2 on every bridge
 * step with non-blocking transport writes; a full ring is back-pressure. */
std::uint8_t s_tx_pending[kTxPendingBytes];
std::size_t s_tx_head = 0;
std::size_t s_tx_tail = 0;

std::size_t tx_pending_used()
{
    return s_tx_head - s_tx_tail;
}

std::size_t tx_pending_room()
{
    return kTxPendingBytes - tx_pending_used();
}

void tx_pending_reset()
{
    s_tx_head = 0;
    s_tx_tail = 0;
}

/* Caller ensures len <= tx_pending_room(). */
void tx_pending_push(const std::uint8_t *data, std::size_t len)
{
    for (std::size_t i = 0; i < len; ++i) {
        s_tx_pending[(s_tx_head + i) & (kTxPendingBytes - 1)] = data[i];
    }
    s_tx_head += len;
}

/* Drain pending bytes into UART2 without blocking, in order. Stops when the
 * transport accepts nothing more (hardware FIFO full) or reports an error;
 * the remainder stays queued for the next bridge step. */
bool tx_pending_drain()
{
    while (s_tx_head != s_tx_tail) {
        const std::size_t tail = s_tx_tail & (kTxPendingBytes - 1);
        std::size_t n = s_tx_head - s_tx_tail;
        const std::size_t contiguous = kTxPendingBytes - tail;
        if (n > contiguous) {
            n = contiguous;
        }
        const int accepted = transport().write(s_tx_pending + tail, n);
        if (accepted < 0) {
            return false;
        }
        if (accepted == 0) {
            break;
        }
        s_tx_tail += static_cast<std::size_t>(accepted);
    }
    return true;
}
#if CONFIG_APP_RPI_HISTORY_ENABLE
/* The one replay snapshot (console slot exclusive): bytes are taken at bridge
 * start and go out before live bytes. */
std::uint8_t s_snapshot[config::kHistoryBytes + config::kHistoryMaxLine];
#endif

/* A console session attaches to the reader's forward path (REQ-008-08).
 * Returns false when the degraded-mode UART2 driver cannot be installed, so
 * the console request is refused instead of running without a transport. */
bool bridge_attach()
{
#if CONFIG_APP_RPI_HISTORY_ENABLE
    /* Attach, discard any queued bytes and take the history snapshot under
     * the pipeline lock: the reader publishes history and forward bytes under
     * the same lock, so no byte can be both replayed and forwarded. Bytes
     * received during the replay are published after the snapshot and follow
     * it in order (REQ-008-07/08). */
    xSemaphoreTake(s_forward_mutex, portMAX_DELAY);
    s_forward.head = 0;
    s_forward.tail = 0;
    s_bridge_attached.store(true, std::memory_order_release);
    xSemaphoreTake(s_history_mutex, portMAX_DELAY);
    s_replay_len = s_history.snapshot(s_snapshot, sizeof(s_snapshot));
    xSemaphoreGive(s_history_mutex);
    xSemaphoreGive(s_forward_mutex);
    return true;
#else
    /* Degraded mode: the bridge owns RX for its duration only. */
    const esp_err_t err = uart_driver_install_shared();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "UART2 driver install failed: %s", esp_err_to_name(err));
        return false;
    }
    s_bridge_attached.store(true, std::memory_order_release);
    return true;
#endif
}

void bridge_detach()
{
#if CONFIG_APP_RPI_HISTORY_ENABLE
    /* Clearing the attachment flag and the ring under the pipeline lock makes
     * detach atomic against the reader: after this critical section no chunk
     * accepted for the old console can be published, so nothing leaks into the
     * next session. History still captures bytes received while detached; the
     * next attach snapshots them before starting a fresh forward stream. */
    xSemaphoreTake(s_forward_mutex, portMAX_DELAY);
    s_bridge_attached.store(false, std::memory_order_release);
    s_forward.head = 0;
    s_forward.tail = 0;
    xSemaphoreGive(s_forward_mutex);
#else
    s_bridge_attached.store(false, std::memory_order_release);
    uart_driver_delete(static_cast<uart_port_t>(kUartNum));
#endif
}

/* Name of a bridge termination reason for the "bridge closed (<reason>)"
 * log (REQ-008-04). Exhaustive over BridgeEvent so adding or reordering an
 * enumerator cannot silently change the log text; the fallback covers a
 * value outside the enum. */
const char *bridge_event_name(BridgeEvent reason)
{
    switch (reason) {
    case BridgeEvent::Running:
        return "running";
    case BridgeEvent::Escape:
        return "escape";
    case BridgeEvent::Eof:
        return "eof";
    case BridgeEvent::Disconnect:
        return "disconnect";
    case BridgeEvent::UartError:
        return "uart error";
    case BridgeEvent::Killed:
        return "killed";
    }
    return "unknown";
}

} /* anonymous namespace */

esp_err_t uart_reader_start()
{
#if !CONFIG_APP_RPI_HISTORY_ENABLE
    /* Degraded mode: no task, no RAM cost; the console bridge owns RX for its
     * duration only (REQ-008-08). */
    return ESP_OK;
#else
    s_reader_ready.store(false, std::memory_order_release);
    s_history_mutex = xSemaphoreCreateBinaryStatic(&s_history_mutex_buffer);
    s_forward_mutex = xSemaphoreCreateBinaryStatic(&s_forward_mutex_buffer);
    if (s_history_mutex == nullptr || s_forward_mutex == nullptr) {
        ESP_LOGE(TAG, "history mutex creation failed");
        s_history_mutex = nullptr;
        s_forward_mutex = nullptr;
        return ESP_FAIL;
    }
    /* Static binary semaphores start taken; give them once so they behave
     * like available mutexes. */
    xSemaphoreGive(s_history_mutex);
    xSemaphoreGive(s_forward_mutex);

    const esp_err_t err = uart_driver_install_shared();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "UART2 driver install failed: %s", esp_err_to_name(err));
        s_history_mutex = nullptr;
        s_forward_mutex = nullptr;
        return err;
    }

    if (xTaskCreateStatic(&uart_reader_task, "uart_reader",
                          sizeof(s_reader_stack) / sizeof(StackType_t), nullptr, 3,
                          s_reader_stack, &s_reader_tcb) == nullptr) {
        ESP_LOGE(TAG, "uart_reader task creation failed");
        uart_driver_delete(static_cast<uart_port_t>(kUartNum));
        s_history_mutex = nullptr;
        s_forward_mutex = nullptr;
        return ESP_FAIL;
    }
    s_reader_ready.store(true, std::memory_order_release);
    ESP_LOGI(TAG, "UART2 history reader started (%u B history, %u ms poll)",
             static_cast<unsigned>(config::kHistoryBytes),
             static_cast<unsigned>(config::kHistoryPollMs));
    return ESP_OK;
#endif
}

bool uart_reader_ready()
{
#if CONFIG_APP_RPI_HISTORY_ENABLE
    return s_reader_ready.load(std::memory_order_acquire);
#else
    /* Degraded mode: no reader exists by design; the bridge owns RX for its
     * duration only (REQ-008-08). */
    return true;
#endif
}

bool bridge_begin(util::SshChannel &ch)
{
    (void)ch;
    if (s_active) {
        /* One bridge at a time: the console slot is exclusive (REQ-003-05). */
        return false;
    }
    if (!uart_reader_ready()) {
        /* The history mutexes do not exist when the reader never started
         * (boot step 7 failed); the console request is refused (SPEC-006). */
        ESP_LOGW(TAG, "console requested but the history reader is not running");
        return false;
    }

    /* Attach and take the history snapshot atomically: bytes received during
     * the replay are published after the snapshot and follow it in order
     * (never lost, never duplicated; REQ-008-07/08). */
    if (!bridge_attach()) {
        return false;
    }
    s_kill_requested = false;
    s_escape_pending = false;
    s_eof_seen = false;
    s_replay_offset = 0;
    tx_pending_reset();
#if !CONFIG_APP_RPI_HISTORY_ENABLE
    s_replay_len = 0;
#endif
    s_active = true;
    return true;
}

BridgeEvent bridge_step(util::SshChannel &ch)
{
    if (!s_active) {
        /* Defensive: no bridge session to step. */
        return BridgeEvent::Eof;
    }
    if (s_kill_requested) {
        return BridgeEvent::Killed;
    }

    /* Replay: the history snapshot goes out before live bytes, so the session
     * never starts with a blank screen. Byte-exact and unlabelled - no
     * marker, separator, prefix or trailing text (documented limitation). */
#if CONFIG_APP_RPI_HISTORY_ENABLE
    while (s_replay_offset < s_replay_len) {
        const std::size_t room = ch.stdout_room();
        if (room == 0) {
            break; /* the next step continues the replay */
        }
        std::size_t n = s_replay_len - s_replay_offset;
        if (n > kReplayChunk) {
            n = kReplayChunk;
        }
        if (n > room) {
            n = room;
        }
        const char *const data =
            reinterpret_cast<const char *>(s_snapshot + s_replay_offset);
        if (!ch.write_stdout(std::string_view(data, n))) {
            return BridgeEvent::Disconnect;
        }
        s_replay_offset += n;
    }
#endif

    /* Drain buffered channel input to UART2 without blocking; a full hardware
     * FIFO leaves the remainder queued for the next step. */
    if (!tx_pending_drain()) {
        return BridgeEvent::UartError;
    }

    /* Channel input -> pending TX buffer -> UART2. The escape is detected only
     * on these bytes (2026-12-12 decision): replayed and live Pi output is
     * never scanned, so a 0x1D inside the history simply displays. Every other
     * input byte, including Ctrl-C, is forwarded unchanged. EOF does not stop
     * reading: wolfSSH signals EOF while already buffered channel bytes remain
     * readable, so input is read in bounded chunks while the pending buffer
     * has room; only the escape latch stops further reads (bytes after the
     * escape are ignored). A full pending buffer is back-pressure and leaves
     * the rest in the channel, preserving byte order. */
    if (ch.is_eof()) {
        s_eof_seen = true;
    }
    bool input_exhausted = false;
    if (!s_escape_pending) {
        bool tx_pushed = false;
        while (!s_escape_pending && tx_pending_room() > 0) {
            std::uint8_t in[kIoChunk];
            std::size_t cap = sizeof(in);
            const std::size_t tx_room = tx_pending_room();
            if (cap > tx_room) {
                cap = tx_room;
            }
            const std::size_t n = ch.read_input(in, cap);
            if (n == 0) {
                input_exhausted = true;
                break;
            }
            std::size_t forward = 0;
            while (forward < n && in[forward] != config::kBridgeEscape) {
                ++forward;
            }
            /* Bytes before the escape in the same chunk still belong to the
             * Pi. */
            if (forward > 0) {
                tx_pending_push(in, forward);
                tx_pushed = true;
            }
            if (forward < n) {
                s_escape_pending = true;
            }
        }
        if (tx_pushed && !tx_pending_drain()) {
            return BridgeEvent::UartError;
        }
    }

    /* Pi output -> channel: at most one 256 B chunk per step, and only while
     * the staging buffer has room. History-enabled mode takes the forward
     * ring (the reader task fills it); degraded mode reads UART2 directly -
     * the bridge owns RX for its duration (REQ-008-08). */
    const std::size_t room = ch.stdout_room();
    if (room > 0) {
        std::uint8_t fwd[kIoChunk];
        std::size_t cap = sizeof(fwd);
        if (cap > room) {
            cap = room;
        }
#if CONFIG_APP_RPI_HISTORY_ENABLE
        const std::size_t m = forward_pop(fwd, cap);
#else
        const std::size_t m = transport().read(fwd, cap);
#endif
        if (m > 0 &&
            !ch.write_stdout(std::string_view(reinterpret_cast<const char *>(fwd), m))) {
            return BridgeEvent::Disconnect;
        }
    }

    /* Other terminations: channel close/EOF, SSH disconnect. An escape or EOF
     * is reported only after the pending TX tail has drained; EOF additionally
     * requires a read_input() call that returned 0 with EOF already indicated,
     * so no buffered channel byte is discarded. */
    if (s_escape_pending) {
        if (tx_pending_used() == 0) {
            return BridgeEvent::Escape;
        }
        return BridgeEvent::Running;
    }
    if (s_eof_seen && input_exhausted) {
        if (tx_pending_used() == 0) {
            return BridgeEvent::Eof;
        }
        return BridgeEvent::Running;
    }
    return BridgeEvent::Running;
}

void bridge_end(BridgeEvent reason)
{
    if (!s_active) {
        return;
    }
    /* Exit: log on UART0 (never UART2); the bridge never flushes UART2 - the
     * continuous reader keeps draining it; UART2 TX returns to idle-high via
     * the driver. */
    bridge_detach();
    s_active = false;
    s_kill_requested = false;
    s_escape_pending = false;
    s_eof_seen = false;
    s_replay_offset = 0;
    s_replay_len = 0;
    /* Escape and EOF are only reported after the pending TX tail drained; on
     * any other exit the queued remainder is discarded. The bridge never
     * flushes UART2 or blocks on a stalled peer (SPEC-010). */
    tx_pending_reset();
    ESP_LOGI(TAG, "bridge closed (%s)", bridge_event_name(reason));
}

bool console_session_active()
{
    return s_active;
}

bool console_session_kill()
{
    if (!s_active) {
        return false;
    }
    s_kill_requested = true;
    return true;
}

#if CONFIG_APP_QEMU_TEST
bool serial_bridge_qemu_feed(const std::uint8_t *data, std::size_t len)
{
    return s_stub.push(data, len);
}

std::size_t serial_bridge_qemu_tx(std::uint8_t *out, std::size_t cap)
{
    return s_stub.drain_tx(out, cap);
}
#endif
