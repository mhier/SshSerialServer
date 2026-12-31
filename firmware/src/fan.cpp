// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* fan.cpp - two-mode fan control implementation (header/fan.hpp, SPEC-011).
 *
 * LEDC PWM drive (IO21, 25 kHz), PCNT tacho counting on IO13 (both edges,
 * polled with microsecond timestamps and a period estimator), the pure PI
 * control law (src/fan_core.hpp), soft start, stall handling and the
 * NVS-persisted mode/setting. The task paces at the loop period (100 ms =
 * 10 Hz) and never blocks the SSH task. */
#include "fan.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>

#include "config.hpp"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/pulse_cnt.h"
#include "esp_log.h"
#include "esp_private/periph_ctrl.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "fan_core.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hal/ledc_ll.h"
#include "nvs_flash.h"

static const char *TAG = "fan";

namespace {

/* Task model (SPEC-002): priority 5, static stack 4096 B, 100 ms period,
 * task watchdog subscribed. */
constexpr UBaseType_t kTaskPriority = 5;
constexpr std::uint32_t kTaskStackBytes = 4096;

constexpr ledc_mode_t kLedcMode = LEDC_LOW_SPEED_MODE;
constexpr ledc_timer_t kLedcTimer = LEDC_TIMER_0;
constexpr ledc_channel_t kLedcChannel = LEDC_CHANNEL_0;

/* NVS record (REQ-009-06): the layout lives in src/fan_core.hpp, which also
 * holds the decode validation. */
constexpr const char *kRecordName = "conf";

StackType_t s_task_stack[kTaskStackBytes / sizeof(StackType_t)];
StaticTask_t s_task_tcb;

/* Protected by s_mutex (SPEC-002 shared-state table): the whole fan control
 * state - setting, control law (integrator/stall), drive flag and live state
 * - is task-owned by fan_task; the public setters and fan_task hold the same
 * small mutex, so a fan command can never interleave with the control cycle.
 * Static binary semaphore = the mutex (SPEC-000: static-allocation APIs
 * only). */
StaticSemaphore_t s_mutex_buffer;
SemaphoreHandle_t s_mutex = nullptr;

/* Serialises the setter sequences (state update then NVS store) so changes
 * and their persisted order stay deterministic, while s_mutex is released
 * before the blocking NVS operation and fan_task continues to run. Lock
 * order: s_persist_mutex before s_mutex; fan_task and the snapshot readers
 * only take s_mutex. Static binary semaphore (SPEC-000). */
StaticSemaphore_t s_persist_mutex_buffer;
SemaphoreHandle_t s_persist_mutex = nullptr;

FanSetting s_setting = {};
FanLiveState s_live = {};
fan_core::State s_core = {};
fan_core::Config s_cfg = {};
bool s_drive_enabled = false;
bool s_hw_ok = false;

/* Module readiness (CR-04): published with release ordering at the end of
 * fan_init() after the setting is loaded and published and the task exists;
 * every public entry point acquire-loads it before touching s_mutex or the
 * guarded state, so a command racing boot step 6 before fan_init() completes
 * gets a safe unavailable result or default snapshot (SPEC-011). */
std::atomic<bool> s_ready{false};

/* Tacho edge ring: the PCNT poll timer is the single producer and records
 * edge timestamps; the fan task is the single consumer and feeds the period
 * estimator. 64 entries cover ~190 ms at the maximum 5000 RPM edge rate, so
 * a normal 100 ms loop never overflows it. */
constexpr std::size_t kEdgeRingSize = 64;
std::uint64_t s_edge_timestamps[kEdgeRingSize] = {};
std::atomic<std::uint32_t> s_edge_head{0};
std::atomic<std::uint32_t> s_edge_tail{0};
/* Period estimator, owned by the fan task (reset in fan_init()). */
fan_core::TachoEstimator s_tacho;

/* PCNT handles (created once in fan_hw_init; static lifetime) and the poll
 * timer that timestamps edge-count changes. The PCNT driver allocates its
 * handles internally - a documented SPEC-000 exception. */
pcnt_unit_handle_t s_pcnt_unit = nullptr;
pcnt_channel_handle_t s_pcnt_chan = nullptr;
esp_timer_handle_t s_tacho_timer = nullptr;

void tacho_poll_cb(void *);

bool take_lock()
{
    return s_mutex != nullptr && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) == pdTRUE;
}

void give_lock()
{
    if (s_mutex != nullptr) {
        xSemaphoreGive(s_mutex);
    }
}

bool take_persist_lock()
{
    return s_persist_mutex != nullptr &&
           xSemaphoreTake(s_persist_mutex, pdMS_TO_TICKS(100)) == pdTRUE;
}

void give_persist_lock()
{
    if (s_persist_mutex != nullptr) {
        xSemaphoreGive(s_persist_mutex);
    }
}

fan_core::Mode setting_mode()
{
    return s_setting.mode == FanMode::Closed ? fan_core::Mode::Closed : fan_core::Mode::Open;
}

bool fan_is_ready()
{
    return s_ready.load(std::memory_order_acquire);
}

void publish_ready()
{
    s_ready.store(true, std::memory_order_release);
}

/* Safe snapshots returned while the module is not ready or the mutex is
 * unavailable (CR-04): no live drive, default setting source. */
FanSetting default_setting_snapshot()
{
    FanSetting s = {};
    s.mode = FanMode::Open;
    s.source = FanSettingSource::Default;
    return s;
}

FanLiveState default_live_snapshot()
{
    return {};
}

/* Publish the safe live snapshot (off, duty 0) under s_mutex. Used on the
 * unavailable initialisation paths before readiness is published (CR-09). */
void publish_safe_live()
{
    if (take_lock()) {
        s_live = default_live_snapshot();
        give_lock();
    }
}

/* --- Hardware (REQ-009-01/02) ---------------------------------------------- */

/* ESP32 LEDC duty-start hazard (IDF 5.5): ledc_update_duty() busy-waits for
 * the hardware duty_start bit to self-clear, with interrupts disabled and no
 * timeout. A CPU reset does not reset the LEDC peripheral, so a bit left set
 * by a previous boot makes fan_init() spin until the interrupt watchdog
 * panics, and that reset keeps the bit set (boot loop). The peripheral is
 * therefore reset before the driver first configures it, and a duty update
 * is only issued while the bit is clear (SPEC-011). */
bool ledc_duty_update_pending()
{
    ledc_dev_t *const hw = LEDC_LL_GET_HW();
    return hw->channel_group[kLedcMode].channel[kLedcChannel].conf1.duty_start != 0;
}

bool fan_hw_init()
{
    /* Clear stale LEDC state left by a previous run (SPEC-011). */
    periph_module_reset(PERIPH_LEDC_MODULE);

    /* LEDC: 25 kHz, Kconfig duty resolution, non-inverted (high duty = fan
     * on; the Q2/Q1 chain is non-inverting). */
    ledc_timer_config_t timer = {};
    timer.speed_mode = kLedcMode;
    timer.duty_resolution = static_cast<ledc_timer_bit_t>(config::kFanPwmDutyBits);
    timer.timer_num = kLedcTimer;
    timer.freq_hz = static_cast<uint32_t>(config::kFanPwmHz);
    timer.clk_cfg = LEDC_AUTO_CLK;
    if (ledc_timer_config(&timer) != ESP_OK) {
        ESP_LOGE(TAG, "ledc timer config failed");
        return false;
    }

    ledc_channel_config_t chan = {};
    chan.gpio_num = static_cast<gpio_num_t>(config::kFanPwmGpio);
    chan.speed_mode = kLedcMode;
    chan.channel = kLedcChannel;
    chan.timer_sel = kLedcTimer;
    chan.intr_type = LEDC_INTR_DISABLE;
    chan.duty = 0; /* safe state: duty 0 */
    chan.hpoint = 0;
    if (ledc_channel_config(&chan) != ESP_OK) {
        ESP_LOGE(TAG, "ledc channel config failed");
        return false;
    }

    /* PCNT: hardware edge counting on both edges with a 1 us glitch filter.
     * The hardware filter covers the R3/R7/D2/D3 conditioning; the count is
     * polled by a 1 ms timer, which timestamps each edge without any GPIO
     * interrupt (no CPU interrupt storm on a noisy tacho line). */
    pcnt_unit_config_t unit_cfg = {};
    unit_cfg.low_limit = -32768;
    unit_cfg.high_limit = 32767;
    unit_cfg.intr_priority = 0;
    unit_cfg.flags.accum_count = 0;
    if (pcnt_new_unit(&unit_cfg, &s_pcnt_unit) != ESP_OK) {
        ESP_LOGE(TAG, "pcnt unit create failed");
        return false;
    }
    pcnt_glitch_filter_config_t glitch = {};
    glitch.max_glitch_ns = 1000;
    if (pcnt_unit_set_glitch_filter(s_pcnt_unit, &glitch) != ESP_OK) {
        ESP_LOGE(TAG, "pcnt glitch filter failed");
        return false;
    }
    pcnt_chan_config_t chan_cfg = {};
    chan_cfg.edge_gpio_num = config::kFanTachoGpio;
    chan_cfg.level_gpio_num = -1;
    if (pcnt_new_channel(s_pcnt_unit, &chan_cfg, &s_pcnt_chan) != ESP_OK) {
        ESP_LOGE(TAG, "pcnt channel create failed");
        return false;
    }
    /* Both edges count: the 50 % duty tacho gives two timestamps per pulse. */
    if (pcnt_channel_set_edge_action(s_pcnt_chan, PCNT_CHANNEL_EDGE_ACTION_INCREASE,
                                     PCNT_CHANNEL_EDGE_ACTION_INCREASE) != ESP_OK) {
        ESP_LOGE(TAG, "pcnt edge action failed");
        return false;
    }
    if (pcnt_unit_enable(s_pcnt_unit) != ESP_OK || pcnt_unit_start(s_pcnt_unit) != ESP_OK) {
        ESP_LOGE(TAG, "pcnt start failed");
        return false;
    }
    esp_timer_create_args_t timer_args = {};
    timer_args.callback = &tacho_poll_cb;
    timer_args.name = "fan_tacho";
    if (esp_timer_create(&timer_args, &s_tacho_timer) != ESP_OK) {
        ESP_LOGE(TAG, "tacho poll timer create failed");
        return false;
    }
    if (esp_timer_start_periodic(s_tacho_timer, config::kFanTachoPollUs) != ESP_OK) {
        ESP_LOGE(TAG, "tacho poll timer start failed");
        return false;
    }
    return true;
}

/* Poll the PCNT count at the configured interval. A count change records one
 * edge timestamp; a count larger than one in a poll window means noise or a
 * missed poll and is discarded, so a noisy line cannot corrupt the estimate
 * or starve the CPU. */
void tacho_poll_cb(void *)
{
    int count = 0;
    if (s_pcnt_unit == nullptr || pcnt_unit_get_count(s_pcnt_unit, &count) != ESP_OK) {
        return;
    }
    if (count == 0) {
        return;
    }
    if (pcnt_unit_clear_count(s_pcnt_unit) != ESP_OK || count != 1) {
        return;
    }
    const std::uint64_t now = static_cast<std::uint64_t>(esp_timer_get_time());
    const std::uint32_t head = s_edge_head.load(std::memory_order_relaxed);
    const std::uint32_t next = (head + 1u) & (kEdgeRingSize - 1u);
    if (next == s_edge_tail.load(std::memory_order_acquire)) {
        return; /* ring full: drop the edge rather than corrupt older entries */
    }
    s_edge_timestamps[head] = now;
    s_edge_head.store(next, std::memory_order_release);
}

void tacho_drain_edges()
{
    std::uint32_t tail = s_edge_tail.load(std::memory_order_relaxed);
    for (;;) {
        const std::uint32_t head = s_edge_head.load(std::memory_order_acquire);
        if (tail == head) {
            break;
        }
        const std::uint64_t timestamp = s_edge_timestamps[tail];
        tail = (tail + 1u) & (kEdgeRingSize - 1u);
        s_tacho.on_edge(timestamp);
    }
    s_edge_tail.store(tail, std::memory_order_release);
}

/* Last duty handed to the LEDC (percent); the channel starts at duty 0 from
 * ledc_channel_config() in fan_hw_init(). */
int s_applied_duty = 0;

/* True when the requested duty is active (already applied or written now);
 * false when the write failed or had to be deferred, so the caller retries
 * (SPEC-011). */
bool fan_drive_apply(int duty_pct)
{
    /* Redundant writes are skipped; while the previous duty update is still
     * pending the call is deferred to the next call instead of entering the
     * unbounded wait in ledc_update_duty() (ledc_duty_update_pending()). */
    if (duty_pct == s_applied_duty) {
        return true;
    }
    if (ledc_duty_update_pending()) {
        return false;
    }
    const esp_err_t set = ledc_set_duty(
        kLedcMode, kLedcChannel, fan_core::duty_to_ledc(duty_pct, config::kFanPwmDutyBits));
    if (set != ESP_OK) {
        ESP_LOGE(TAG, "ledc_set_duty(%d%%) failed: %s", duty_pct, esp_err_to_name(set));
        return false;
    }
    const esp_err_t update = ledc_update_duty(kLedcMode, kLedcChannel);
    if (update != ESP_OK) {
        ESP_LOGE(TAG, "ledc_update_duty(%d%%) failed: %s", duty_pct, esp_err_to_name(update));
        return false;
    }
    s_applied_duty = duty_pct;
    return true;
}

/* --- NVS record (REQ-009-06) ------------------------------------------------ */

void encode_record(std::uint8_t out[fan_core::kSettingRecordSize], const FanSetting &s)
{
    const fan_core::SettingRecord record = {
        .mode = (s.mode == FanMode::Closed) ? fan_core::Mode::Closed : fan_core::Mode::Open,
        .duty_pct = s.duty_pct,
        .setpoint_rpm = s.setpoint_rpm,
    };
    fan_core::encode_setting_record(record, out);
}

/* The active operating band: the same configured bounds the setters enforce
 * (fan_set_open, fan_set_closed), so a record written under another
 * configuration - or corrupted - is treated as no stored setting. */
fan_core::SettingBounds active_setting_bounds()
{
    return {
        .duty_min = config::kFanDutyMin,
        .duty_max = config::kFanDutyMax,
        .rpm_min = config::kFanRpmMin,
        .rpm_max = config::kFanRpmMax,
    };
}

bool decode_record(const std::uint8_t *in, std::size_t len, FanSetting &out)
{
    fan_core::SettingRecord record = {};
    if (!fan_core::decode_setting_record(in, len, active_setting_bounds(), record)) {
        return false;
    }
    out.mode = (record.mode == fan_core::Mode::Closed) ? FanMode::Closed : FanMode::Open;
    out.duty_pct = static_cast<std::uint8_t>(record.duty_pct);
    out.setpoint_rpm = record.setpoint_rpm;
    out.source = FanSettingSource::Nvs;
    return true;
}

/* Load the persisted setting into a local value and publish it under s_mutex
 * (CR-04): fan_init() calls this before publishing readiness, and the lock
 * protects the setting load/publication like any other update. */
bool load_setting()
{
    FanSetting loaded = {};
    bool from_nvs = false;
    nvs_handle_t handle = 0;
    const bool nvs_opened = nvs_open(config::kFanNamespace, NVS_READONLY, &handle) == ESP_OK;
    if (nvs_opened) {
        std::uint8_t buf[fan_core::kSettingRecordSize];
        std::size_t len = sizeof(buf);
        if (nvs_get_blob(handle, kRecordName, buf, &len) == ESP_OK &&
            decode_record(buf, len, loaded)) {
            from_nvs = true;
        }
        nvs_close(handle);
    }

    if (from_nvs) {
        ESP_LOGI(TAG, "loaded fan setting: %s duty %u%% / setpoint %d RPM (nvs)",
                 loaded.mode == FanMode::Closed ? "closed" : "open",
                 static_cast<unsigned>(loaded.duty_pct),
                 static_cast<int>(loaded.setpoint_rpm));
    } else {
        if (nvs_opened) {
            ESP_LOGW(TAG, "fan setting record invalid or out of range; using defaults");
        }

        /* Defaults (first boot): open loop at CONFIG_APP_FAN_DEFAULT_DUTY_PCT
         * percent (REQ-009, 2026-12-12 decision); closed-loop default setpoint.
         * Both are clamped into the configured operating band, so an
         * inconsistent Kconfig combination still yields a setting the setters
         * accept. */
        const fan_core::SettingBounds bounds = active_setting_bounds();
        int duty = config::kFanDefaultDutyPct;
        if (duty < bounds.duty_min) {
            duty = bounds.duty_min;
        }
        if (duty > bounds.duty_max) {
            duty = bounds.duty_max;
        }
        std::int32_t setpoint = config::kFanDefaultSetpointRpm;
        if (setpoint < bounds.rpm_min) {
            setpoint = bounds.rpm_min;
        }
        if (setpoint > bounds.rpm_max) {
            setpoint = bounds.rpm_max;
        }
        loaded.mode = (std::strcmp(config::kFanDefaultMode, "closed") == 0) ? FanMode::Closed
                                                                             : FanMode::Open;
        loaded.duty_pct = static_cast<std::uint8_t>(duty);
        loaded.setpoint_rpm = setpoint;
        loaded.source = FanSettingSource::Default;
        ESP_LOGI(TAG, "fan setting default: %s duty %u%% / setpoint %d RPM",
                 loaded.mode == FanMode::Closed ? "closed" : "open",
                 static_cast<unsigned>(loaded.duty_pct),
                 static_cast<int>(loaded.setpoint_rpm));
    }

    if (!take_lock()) {
        ESP_LOGE(TAG, "fan state lock unavailable during setting load");
        return false;
    }
    s_setting = loaded;
    give_lock();
    return true;
}

/* Persist a snapshot when the value actually changed (write policy,
 * REQ-009-06); the write is synchronous and its result is reported - a failed
 * store is an error, the new setting still applies at runtime. Called with
 * s_mutex released so the blocking flash operation cannot delay fan_task or
 * the other fan commands. */
bool persist_setting(const FanSetting &setting)
{
    nvs_handle_t handle = 0;
    if (nvs_open(config::kFanNamespace, NVS_READWRITE, &handle) != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open(%s) failed", config::kFanNamespace);
        return false;
    }
    std::uint8_t buf[fan_core::kSettingRecordSize];
    encode_record(buf, setting);
    const esp_err_t err = nvs_set_blob(handle, kRecordName, buf, sizeof(buf));
    const esp_err_t commit = (err == ESP_OK) ? nvs_commit(handle) : err;
    nvs_close(handle);
    if (commit != ESP_OK) {
        ESP_LOGE(TAG, "fan setting store failed: %s", esp_err_to_name(commit));
        return false;
    }
    return true;
}

/* --- Task (REQ-009-07) ------------------------------------------------------ */

void fan_task(void *)
{
    esp_task_wdt_add(nullptr);
    TickType_t last = xTaskGetTickCount();
    fan_core::DriveState last_state = fan_core::DriveState::Off;

    while (true) {
        vTaskDelayUntil(&last, pdMS_TO_TICKS(config::kFanWindowMs));

        /* One fresh estimate per iteration from the edges received since the
         * last iteration; the period estimator runs on every edge. Draining
         * before sampling the clock keeps every fed timestamp <= now_us. */
        tacho_drain_edges();
        const std::uint64_t now_us = static_cast<std::uint64_t>(esp_timer_get_time());
        const fan_core::TachoEstimator::Estimate estimate =
            s_tacho.estimate(now_us, config::kFanPulsesPerRev);
        const std::int32_t rpm = estimate.rpm;
        const std::uint16_t hz = estimate.hz;

        /* One locked section per iteration: read the setting and drive flag,
         * step the control law, apply the duty and publish the live state,
         * so the mutex guards the whole control state and a fan command can
         * never interleave with the control cycle (SPEC-002, SPEC-011). */
        bool drive_on = false;
        fan_core::DriveState now_state = fan_core::DriveState::Off;
        FanLiveState live = {};
        live.rpm = rpm;
        live.tacho_hz = hz;
        if (take_lock()) {
            drive_on = s_drive_enabled;
            if (drive_on) {
                fan_core::step(s_core, s_cfg, setting_mode(), s_setting.setpoint_rpm,
                               s_setting.duty_pct, rpm, hz, config::kFanWindowMs);
            }
            /* Also when the drive is off: a deferred or failed duty update is
             * retried here, so `fan off` cannot be lost (SPEC-011). */
            const bool applied = fan_drive_apply(drive_on ? s_core.applied_duty_pct : 0);
            now_state = s_core.state;
            if (drive_on) {
                live.state = static_cast<FanDriveState>(s_core.state);
            } else {
                /* Do not report Off while duty 0 is still only pending/failed:
                 * the last applied duty is still on the output. */
                live.state = applied ? FanDriveState::Off : FanDriveState::Running;
            }
            live.duty_pct = static_cast<std::uint8_t>(s_applied_duty);
            s_live = live;
            give_lock();
        } else {
            /* take_lock() can fail on its 100 ms timeout while a command holds
             * s_mutex. Skip this control iteration; s_live keeps the last
             * published live state instead of reporting the drive as off. */
            ESP_LOGW(TAG, "fan state lock unavailable; skipping control iteration");
        }

        if (drive_on) {
            if (now_state != last_state) {
                if (now_state == fan_core::DriveState::Stall) {
                    ESP_LOGW(TAG, "fan stall detected (rpm %d < %d)", static_cast<int>(rpm),
                             static_cast<int>(config::kFanStallRpm));
                } else if (last_state == fan_core::DriveState::Stall) {
                    ESP_LOGI(TAG, "fan stall cleared/retried (rpm %d)", static_cast<int>(rpm));
                }
                last_state = now_state;
            }
        }

        esp_task_wdt_reset();
    }
}

/* Reset the controller for a new operating point under s_mutex. */
void restart_drive_locked()
{
    if (s_hw_ok) {
        s_core.integrator = 0.0f;
        s_core.stall_latched = false;
        s_core.stall_samples = 0;
        s_core.state = static_cast<fan_core::DriveState>(FanDriveState::Running);
        s_drive_enabled = true;
        fan_core::enable_ramp(s_core); /* soft start */
    }
}

} /* anonymous namespace */

esp_err_t fan_init()
{
    s_ready.store(false, std::memory_order_release);
    s_mutex = xSemaphoreCreateBinaryStatic(&s_mutex_buffer);
    if (s_mutex == nullptr) {
        ESP_LOGE(TAG, "mutex creation failed");
        return ESP_FAIL;
    }
    /* A static binary semaphore starts taken; give it once so it behaves
     * like an available mutex. */
    xSemaphoreGive(s_mutex);
    s_persist_mutex = xSemaphoreCreateBinaryStatic(&s_persist_mutex_buffer);
    if (s_persist_mutex == nullptr) {
        ESP_LOGE(TAG, "persist mutex creation failed");
        return ESP_FAIL;
    }
    xSemaphoreGive(s_persist_mutex);

    s_cfg = {
        .kp = config::kFanKp,
        .ki = config::kFanKi,
        .duty_min = config::kFanDutyMin,
        .duty_max = config::kFanDutyMax,
        .rpm_min = config::kFanRpmMin,
        .rpm_max = config::kFanRpmMax,
        .stall_rpm = config::kFanStallRpm,
        .stall_time_ms = config::kFanStallTimeMs,
        .stall_retry_ms = config::kFanStallRetryMs,
        .softstart_ms = config::kFanSoftStartMs,
        .window_ms = config::kFanWindowMs,
        .pulses_per_rev = config::kFanPulsesPerRev,
    };

    /* The persisted setting loads even when the drive is disabled: the
     * setting is still accepted, persisted and reported (REQ-009-07). */
    if (!load_setting()) {
        return ESP_FAIL;
    }

#if CONFIG_APP_FAN_ENABLE
    s_edge_head.store(0);
    s_edge_tail.store(0);
    s_tacho.reset();
    if (!fan_hw_init()) {
        /* Boot step 6 is warning-only: the SSH server must stay reachable. */
        ESP_LOGW(TAG, "fan hardware init failed; fan control unavailable");
        publish_safe_live();
        publish_ready();
        return ESP_OK;
    }
    fan_drive_apply(0); /* safe state: duty 0 */

    /* Create the control task before reporting the drive as available: without
     * the task there is no control loop and no tacho sampling, so a failure
     * leaves the output at duty 0 and the API reporting the hardware as
     * unavailable. Boot step 6 is warning-only: the SSH server must stay
     * reachable. */
    if (xTaskCreateStatic(&fan_task, "fan", kTaskStackBytes / sizeof(StackType_t), nullptr,
                          kTaskPriority, s_task_stack, &s_task_tcb) == nullptr) {
        ESP_LOGW(TAG, "fan task creation failed; fan control unavailable");
        if (s_tacho_timer != nullptr && esp_timer_stop(s_tacho_timer) != ESP_OK) {
            ESP_LOGW(TAG, "tacho poll timer stop failed");
        }
        fan_drive_apply(0);
        s_hw_ok = false;
        publish_safe_live();
        publish_ready();
        return ESP_OK;
    }
    s_hw_ok = true;

    /* Boot enables the drive with the loaded/stored setting (REQ-009-04/06):
     * the first iterations ramp from 0 to the operating point. `fan off` is
     * runtime only, so every reboot resumes the stored mode. */
    if (take_lock()) {
        s_drive_enabled = true;
        fan_core::boot_start(s_core);
        give_lock();
    }
#else
    /* No task; IO21 driven to the safe low state (REQ-009-07). */
    gpio_config_t io = {};
    io.pin_bit_mask = 1ULL << config::kFanPwmGpio;
    io.mode = GPIO_MODE_OUTPUT;
    gpio_config(&io);
    gpio_set_level(static_cast<gpio_num_t>(config::kFanPwmGpio), 0);
    ESP_LOGI(TAG, "fan drive disabled in this build");
#endif

    publish_ready();
    return ESP_OK;
}

FanSetting fan_setting()
{
    if (!fan_is_ready()) {
        return default_setting_snapshot();
    }
    FanSetting s = default_setting_snapshot();
    if (take_lock()) {
        s = s_setting;
        give_lock();
    }
    return s;
}

FanLiveState fan_live_state()
{
    if (!fan_is_ready()) {
        return default_live_snapshot();
    }
    FanLiveState s = default_live_snapshot();
    if (take_lock()) {
        s = s_live;
#if !CONFIG_APP_FAN_ENABLE
        /* No control task in this build: there is no live commanded duty, so
         * report the stored open-loop setting (REQ-009-07); otherwise status
         * would disagree with 'fan' and with the persisted value. */
        if (s_setting.mode == FanMode::Open) {
            s.duty_pct = s_setting.duty_pct;
        }
#endif
        give_lock();
    }
    return s;
}

util::Result fan_set_closed(std::optional<std::int32_t> rpm)
{
    if (!fan_is_ready()) {
        return {util::ResultCode::ErrStorage, "fan control unavailable"};
    }
    if (!take_persist_lock()) {
        return {util::ResultCode::ErrStorage, "fan state lock unavailable"};
    }
    if (!take_lock()) {
        give_persist_lock();
        return {util::ResultCode::ErrStorage, "fan state lock unavailable"};
    }
    const std::int32_t setpoint = rpm.value_or(s_setting.setpoint_rpm);
    if (setpoint < config::kFanRpmMin || setpoint > config::kFanRpmMax) {
        give_lock();
        give_persist_lock();
        return {util::ResultCode::ErrUsage, "setpoint out of range"};
    }

    const FanSetting previous = s_setting;
    FanSetting updated = previous;
    updated.mode = FanMode::Closed;
    updated.setpoint_rpm = setpoint;
    updated.source = FanSettingSource::Nvs;
    s_setting = updated;
    restart_drive_locked();
    const bool changed = std::memcmp(&previous, &updated, sizeof(updated)) != 0;
    give_lock();

    /* The runtime update is already visible; the blocking store runs outside
     * s_mutex and its failure is reported without undoing the update. */
    const bool store_failed = changed && !persist_setting(updated);
    give_persist_lock();

    if (store_failed) {
        return {util::ResultCode::ErrStorage, "setting applied; NVS store failed"};
    }
    return {util::ResultCode::Ok, "closed loop"};
}

util::Result fan_set_open(std::optional<int> pct)
{
    if (!fan_is_ready()) {
        return {util::ResultCode::ErrStorage, "fan control unavailable"};
    }
    if (!take_persist_lock()) {
        return {util::ResultCode::ErrStorage, "fan state lock unavailable"};
    }
    if (!take_lock()) {
        give_persist_lock();
        return {util::ResultCode::ErrStorage, "fan state lock unavailable"};
    }
    int duty = pct.value_or(s_setting.duty_pct);
    bool clamped = false;
    if (duty == 0) {
        give_lock();
        give_persist_lock();
        return {util::ResultCode::ErrUsage, "use 'fan off' to stop the drive"};
    }
    if (duty < config::kFanDutyMin) {
        duty = config::kFanDutyMin;
        clamped = true;
    }
    if (duty > config::kFanDutyMax) {
        duty = config::kFanDutyMax;
        clamped = true;
    }

    const FanSetting previous = s_setting;
    FanSetting updated = previous;
    updated.mode = FanMode::Open;
    updated.duty_pct = static_cast<std::uint8_t>(duty);
    updated.source = FanSettingSource::Nvs;
    s_setting = updated;
    restart_drive_locked();
    const bool changed = std::memcmp(&previous, &updated, sizeof(updated)) != 0;
    give_lock();

    const bool store_failed = changed && !persist_setting(updated);
    give_persist_lock();

    if (store_failed) {
        return {util::ResultCode::ErrStorage, "setting applied; NVS store failed"};
    }
    static char reply[64];
    if (clamped) {
        std::snprintf(reply, sizeof(reply), "open loop duty clamped to %d%% (applied)", duty);
    } else {
        std::snprintf(reply, sizeof(reply), "open loop duty %d%%", duty);
    }
    return {util::ResultCode::Ok, std::string_view(reply, std::strlen(reply))};
}

util::Result fan_drive_on()
{
    if (!fan_is_ready()) {
        return {util::ResultCode::ErrStorage, "fan control unavailable"};
    }
#if !CONFIG_APP_FAN_ENABLE
    return {util::ResultCode::Ok, "fan drive disabled in this build"};
#else
    if (!s_hw_ok) {
        return {util::ResultCode::ErrStorage, "fan hardware unavailable"};
    }
    if (!take_lock()) {
        return {util::ResultCode::ErrStorage, "fan state lock unavailable"};
    }
    s_core.integrator = 0.0f;
    s_core.stall_latched = false;
    s_core.stall_samples = 0;
    s_core.state = static_cast<fan_core::DriveState>(FanDriveState::Running);
    s_drive_enabled = true;
    fan_core::enable_ramp(s_core); /* resume the stored setting via soft start */
    give_lock();
    return {util::ResultCode::Ok, "fan drive enabled"};
#endif
}

util::Result fan_drive_off()
{
    if (!fan_is_ready()) {
        return {util::ResultCode::ErrStorage, "fan control unavailable"};
    }
#if !CONFIG_APP_FAN_ENABLE
    return {util::ResultCode::Ok, "fan drive disabled in this build"};
#else
    if (!s_hw_ok) {
        return {util::ResultCode::ErrStorage, "fan hardware unavailable"};
    }
    if (!take_lock()) {
        return {util::ResultCode::ErrStorage, "fan state lock unavailable"};
    }
    s_drive_enabled = false;
    fan_core::stop_drive(s_core); /* duty 0; runtime only, never persisted */
    /* Keep the timer running for an instant restart. On failure the drive is
     * already disabled, so the control loop retries duty 0 every iteration. */
    const bool applied = fan_drive_apply(0);
    give_lock();
    if (!applied) {
        return {util::ResultCode::ErrStorage, "fan drive stop failed; retrying"};
    }
    return {util::ResultCode::Ok, "fan drive stopped"};
#endif
}