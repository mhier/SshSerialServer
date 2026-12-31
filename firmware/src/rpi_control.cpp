// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* rpi_control.cpp - RPi power control implementation (header/rpi_control.hpp,
 * SPEC-009).
 *
 * The power-cycle sequences run in a dedicated low-priority task stepping the
 * pure state machine (src/rpi_seq.hpp) at 10 ms, so the SSH task stays
 * watchdog-fed and disconnect-aware while a sequence runs (REQ-007-04). The
 * safe GPIO states are driven before any other board function is initialised
 * (REQ-007-01). All timings and GPIO numbers are Kconfig options
 * (REQ-007-05); the GPIO matrix is not emulated in QEMU, so the behaviour is
 * a hardware-checklist item (REQ-007-07). */
#include "rpi_control.hpp"

#include <atomic>
#include <optional>

#include "config.hpp"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "rpi_seq.hpp"

static const char *TAG = "rpi";

namespace {

/* Task model (SPEC-002): priority 6, static stack 3072 B, 10 ms steps while
 * a sequence runs, task watchdog subscribed for the duration only. */
constexpr UBaseType_t kTaskPriority = 6;
constexpr std::uint32_t kTaskStackBytes = 3072;
constexpr std::uint32_t kStepMs = 10;
/* Timeout margin on top of the summed stage durations. */
constexpr std::uint32_t kTimeoutMarginMs = 5000;

StackType_t s_task_stack[kTaskStackBytes / sizeof(StackType_t)];
StaticTask_t s_task_tcb;
TaskHandle_t s_task = nullptr;
bool s_ready = false;

/* Atomic mirrors of the singleton sequence state, read by the SSH task in the
 * handle's 10 ms poll loop while the RPi task writes them: a plain bool could
 * be read stale, making the SSH task wait for the full timeout though the
 * sequence finished. The sequence state itself is task-internal: the SSH task
 * writes it before xTaskNotifyGive() (the notification is the synchronisation
 * point), the RPi task reads it after. */
std::atomic<bool> s_active{false};
std::atomic<bool> s_timed_out{false};
std::atomic<bool> s_gpio_failed{false};

/* Runtime-only mirror of the commanded BOOT_SEL level (REQ-007-08): written
 * by both tasks (manual control from the SSH task, sequences from the RPi
 * task), read by the SSH task without a barrier. No NVS record: every ESP32
 * reset releases the line via rpi_control_init(). */
std::atomic<bool> s_boot_sel{false};

/* The single BOOT_SEL write path is locked: sequences drive it from the RPi
 * task, manual control from the SSH task, and rpi_boot_sel_set() holds the
 * same lock across its ownership check and the write, so a manual write can
 * neither interleave with a sequence write nor slip in while a sequence is
 * still finishing (SPEC-009). Static binary semaphore = the mutex
 * (SPEC-000); created in rpi_control_init(). */
StaticSemaphore_t s_boot_sel_mutex_buffer;
SemaphoreHandle_t s_boot_sel_mutex = nullptr;

struct Slot {
    rpi_seq::State state;
    std::uint32_t start_ms = 0;
};
Slot s_slot;

std::uint32_t now_ms()
{
    return static_cast<std::uint32_t>(esp_timer_get_time() / 1000);
}

rpi_seq::Timing timing()
{
    return {
        .hard_off_hold_ms = config::kPwrHardOffHoldMs,
        .off_wait_ms = config::kPwrOffWaitMs,
        .on_press_ms = config::kPwrHoldMs,
        .settle_ms = config::kPwrSettleMs,
        .boot_sel_hold_ms = config::kBootSelHoldMs,
    };
}

std::uint32_t timeout_ms()
{
    const rpi_seq::Timing t = timing();
    return t.hard_off_hold_ms + t.off_wait_ms + t.on_press_ms +
           (t.settle_ms > t.boot_sel_hold_ms ? t.settle_ms : t.boot_sel_hold_ms) +
           kTimeoutMarginMs;
}

/* GPIO event sink: drives the real lines and logs every transition with a
 * timestamp on UART0 (REQ-007-04). Polarity (REQ-001-03): RPI_PWR drive high
 * = button pressed (Q3 open collector, board pull-up); RPI_BOOT_SEL idle
 * high, asserted = low. */
class GpioSinkImpl : public rpi_seq::GpioSink {
public:
    bool set_pwr(bool pressed) override
    {
        const esp_err_t err =
            gpio_set_level(static_cast<gpio_num_t>(config::kRpiPwrGpio), pressed ? 1 : 0);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "pwr drive failed: %s", esp_err_to_name(err));
            return false;
        }
        ESP_LOGI(TAG, "t=%u ms: pwr %s", static_cast<unsigned>(now_ms()),
                 pressed ? "press" : "release");
        return true;
    }
    /* Single write path for BOOT_SEL (sequences and manual control, SPEC-009):
     * drives the GPIO, updates the runtime mirror and logs the timestamped
     * transition only when the commanded state actually changes; an
     * idempotent request performs no transition and logs nothing. Locked
     * against the manual control path; see drive_boot_sel(). */
    bool set_boot_sel(bool asserted) override
    {
        xSemaphoreTake(s_boot_sel_mutex, portMAX_DELAY);
        const esp_err_t err = drive_boot_sel(asserted);
        xSemaphoreGive(s_boot_sel_mutex);
        return err == ESP_OK;
    }

    /* Drive the line and update the mirror; the caller holds
     * s_boot_sel_mutex. Returns the GPIO driver result (ESP_OK also when an
     * idempotent request needs no drive); on a failure the mirror keeps the
     * last driven level. */
    esp_err_t drive_boot_sel(bool asserted)
    {
        if (s_boot_sel.load(std::memory_order_acquire) == asserted) {
            return ESP_OK;
        }
        const esp_err_t err =
            gpio_set_level(static_cast<gpio_num_t>(config::kRpiBootSelGpio), asserted ? 0 : 1);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "boot_sel drive failed: %s", esp_err_to_name(err));
            return err;
        }
        s_boot_sel.store(asserted, std::memory_order_release);
        ESP_LOGI(TAG, "t=%u ms: boot_sel %s", static_cast<unsigned>(now_ms()),
                 asserted ? "on" : "off");
        return ESP_OK;
    }
};

GpioSinkImpl s_gpio;

void task_loop(void *)
{
    while (true) {
        /* Idle on the notification until a sequence is requested. */
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        if (!rpi_seq::is_active(s_slot.state)) {
            continue;
        }

        esp_task_wdt_add(nullptr);
        const std::uint32_t limit = timeout_ms();
        rpi_seq::Phase last_phase = s_slot.state.phase;

        while (rpi_seq::is_active(s_slot.state)) {
            const std::uint32_t now = now_ms();
            if (now - s_slot.start_ms > limit) {
                /* Bounded wait: force the GPIOs to the safe states. */
                rpi_seq::latch_gpio_result(s_slot.state, s_gpio.set_pwr(false));
                rpi_seq::latch_gpio_result(s_slot.state, s_gpio.set_boot_sel(false));
                s_slot.state.active = false;
                s_slot.state.phase = rpi_seq::Phase::Done;
                s_gpio_failed.store(s_slot.state.gpio_failed, std::memory_order_release);
                s_timed_out.store(true, std::memory_order_release);
                ESP_LOGE(TAG, "sequence timed out after %u ms; GPIOs at safe states%s",
                         static_cast<unsigned>(now - s_slot.start_ms),
                         s_slot.state.gpio_failed ? " (GPIO drive failed)" : "");
                break;
            }
            rpi_seq::step(s_slot.state, now, timing(), s_gpio);
            if (s_slot.state.phase != last_phase) {
                ESP_LOGI(TAG, "sequence %s: phase -> %u",
                         s_slot.state.kind == rpi_seq::Kind::Restart ? "restart" : "recovery",
                         static_cast<unsigned>(s_slot.state.phase));
                last_phase = s_slot.state.phase;
            }
            esp_task_wdt_reset();
            vTaskDelay(pdMS_TO_TICKS(kStepMs));
        }

        s_gpio_failed.store(s_slot.state.gpio_failed, std::memory_order_release);
        s_active.store(false, std::memory_order_release);
        esp_task_wdt_delete(nullptr);
        ESP_LOGI(TAG, "sequence finished");
    }
}

} /* anonymous namespace */

bool SequenceHandle::done() const
{
    return !s_active.load(std::memory_order_acquire);
}

bool SequenceHandle::timed_out() const
{
    return s_timed_out.load(std::memory_order_acquire);
}

bool SequenceHandle::gpio_failed() const
{
    return s_gpio_failed.load(std::memory_order_acquire);
}

esp_err_t rpi_control_init()
{
    /* Safe states before anything else touches the board (REQ-007-01):
     * RPI_PWR low (button released), RPI_BOOT_SEL high (released). */
    gpio_config_t io = {};
    io.pin_bit_mask = (1ULL << config::kRpiPwrGpio) | (1ULL << config::kRpiBootSelGpio);
    io.mode = GPIO_MODE_OUTPUT;
    io.pull_up_en = GPIO_PULLUP_DISABLE;
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io.intr_type = GPIO_INTR_DISABLE;
    const esp_err_t err = gpio_config(&io);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gpio_config failed: %s", esp_err_to_name(err));
        return err;
    }
    gpio_set_level(static_cast<gpio_num_t>(config::kRpiPwrGpio), 0);
    gpio_set_level(static_cast<gpio_num_t>(config::kRpiBootSelGpio), 1);
    s_boot_sel.store(false, std::memory_order_release);

    s_boot_sel_mutex = xSemaphoreCreateBinaryStatic(&s_boot_sel_mutex_buffer);
    if (s_boot_sel_mutex == nullptr) {
        ESP_LOGE(TAG, "BOOT_SEL mutex creation failed");
        return ESP_FAIL;
    }
    /* A static binary semaphore starts taken; give it once so it behaves
     * like an available mutex. */
    xSemaphoreGive(s_boot_sel_mutex);

    s_task = xTaskCreateStatic(&task_loop, "rpi_control",
                               kTaskStackBytes / sizeof(StackType_t), nullptr, kTaskPriority,
                               s_task_stack, &s_task_tcb);
    if (s_task == nullptr) {
        ESP_LOGE(TAG, "task creation failed");
        return ESP_FAIL;
    }
    s_ready = true;
    return ESP_OK;
}

bool rpi_control_ready()
{
    return s_ready;
}

esp_err_t rpi_boot_sel_set(bool asserted)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_boot_sel_mutex, portMAX_DELAY);
    /* A power sequence owns BOOT_SEL until it finishes (SPEC-009): the check
     * and the write share the write-path lock, so the RPi task cannot clear
     * the ownership or drive the line in between. Manual control stays a
     * direct GPIO write from the calling (SSH) task: no task round-trip, no
     * watchdog subscription (REQ-007-08). */
    const bool owned = s_active.load(std::memory_order_acquire);
    const esp_err_t err = owned ? ESP_ERR_INVALID_STATE : s_gpio.drive_boot_sel(asserted);
    xSemaphoreGive(s_boot_sel_mutex);
    return err;
}

bool rpi_boot_sel_asserted()
{
    return s_boot_sel.load(std::memory_order_acquire);
}

std::optional<SequenceHandle> rpi_restart()
{
    if (s_task == nullptr || s_active.load(std::memory_order_acquire)) {
        return std::nullopt; /* control missing, or only one sequence at a time */
    }
    s_timed_out.store(false, std::memory_order_relaxed);
    s_gpio_failed.store(false, std::memory_order_relaxed);
    s_slot.start_ms = now_ms();
    if (!rpi_seq::start(s_slot.state, rpi_seq::Kind::Restart, s_slot.start_ms, s_gpio)) {
        return std::nullopt;
    }
    s_gpio_failed.store(s_slot.state.gpio_failed, std::memory_order_release);
    s_active.store(true, std::memory_order_release);
    xTaskNotifyGive(s_task);
    return SequenceHandle{};
}

std::optional<SequenceHandle> rpi_recovery()
{
    if (s_task == nullptr || s_active.load(std::memory_order_acquire)) {
        return std::nullopt; /* control missing, or only one sequence at a time */
    }
    s_timed_out.store(false, std::memory_order_relaxed);
    s_gpio_failed.store(false, std::memory_order_relaxed);
    s_slot.start_ms = now_ms();
    if (!rpi_seq::start(s_slot.state, rpi_seq::Kind::Recovery, s_slot.start_ms, s_gpio)) {
        return std::nullopt;
    }
    s_gpio_failed.store(s_slot.state.gpio_failed, std::memory_order_release);
    s_active.store(true, std::memory_order_release);
    xTaskNotifyGive(s_task);
    return SequenceHandle{};
}