// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* fan.hpp - two-mode fan control (SPEC-011, module "fan").
 *
 * LEDC PWM drive, PCNT both-edge tacho, pure PI closed loop, soft start, stall handling
 * and the NVS-persisted mode/setting. A single static instance; the control
 * law is the pure, host-tested core src/fan_core.hpp. */
#pragma once

#include <cstdint>
#include <optional>

#include "esp_err.h"
#include "util.hpp"

enum class FanMode : std::uint8_t {
    Open,   /* fixed duty (first-boot default) */
    Closed, /* PI closed loop */
};

enum class FanDriveState : std::uint8_t {
    Running,
    Off,   /* fan off: duty 0, drive stopped (runtime only, never persisted) */
    Stall, /* stall detected (REQ-009-05) */
};

enum class FanSettingSource : std::uint8_t {
    Nvs,
    Default,
};

/* Persisted setting snapshot (mutex-guarded for the SSH task). */
struct FanSetting {
    FanMode mode;
    std::uint8_t duty_pct;        /* open loop: stored fixed-duty target */
    std::int32_t setpoint_rpm;    /* closed loop: the setpoint */
    FanSettingSource source;      /* nvs/default */
};

/* Live drive state snapshot (mutex-guarded). The member defaults make a
 * zero-initialised snapshot safe: off at duty 0, not running. */
struct FanLiveState {
    FanDriveState state = FanDriveState::Off;
    std::uint8_t duty_pct = 0;    /* live commanded duty */
    std::int32_t rpm = 0;         /* last tacho measurement */
    std::uint16_t tacho_hz = 0;
};

/* Load the persisted setting (invalid/unreadable -> defaults + log, never
 * blocks boot), drive the GPIO to the safe state (duty 0) and start the task
 * only when CONFIG_APP_FAN_ENABLE=y. Boot step 6 (REQ-002-01). Module
 * readiness is published atomically with release ordering only after the
 * setting is loaded and published and the task exists; every public entry
 * point acquire-checks it before touching the mutex or guarded state. Before
 * readiness, fan_setting()/fan_live_state() return safe default snapshots
 * (open loop, source default; live state off, duty 0) and the setters and
 * drive calls report "fan control unavailable". */
esp_err_t fan_init();

FanSetting fan_setting();
FanLiveState fan_live_state();

/* Closed loop with the given or stored setpoint; validates against
 * CONFIG_APP_FAN_RPM_MIN/MAX (out-of-range is rejected, not clamped,
 * 2026-12-12 decision), persists mode closed + setpoint, restarts the drive
 * through the soft-start ramp. */
util::Result fan_set_closed(std::optional<std::int32_t> rpm);

/* Open loop at a fixed integer percent duty; 0 is rejected (use fan off);
 * values outside CONFIG_APP_FAN_DUTY_MIN/MAX (defaults 5/90) are clamped and
 * the applied value is reported (REQ-009-03/06); persists mode open + duty;
 * soft start. */
util::Result fan_set_open(std::optional<int> pct);

/* Runtime only, never persisted (REQ-009-06, NFR-000-03); on resumes the
 * stored setting. off reports an error when duty 0 cannot be applied yet; the
 * drive is already disabled and the control loop retries duty 0. With
 * CONFIG_APP_FAN_ENABLE=n the drive calls report "fan drive disabled in this
 * build" while the setting is still accepted, persisted and reported
 * (REQ-009-07). */
util::Result fan_drive_on();
util::Result fan_drive_off();