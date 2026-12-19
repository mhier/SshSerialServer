/* fan_core.hpp - pure fan control law (SPEC-011, host-tested, REQ-009-08).
 *
 * PI step, clamps, RPM conversion, soft-start ramp and the stall state
 * machine - explicit sample-time parameter, no ESP-IDF types. The fan module
 * (src/fan.cpp) drives the hardware through this core; the host unit tests
 * (SPEC-012) exercise it without any target. */
#pragma once

#include <cstdint>

namespace fan_core {

struct Config {
    float kp;                  /* %duty per RPM of error */
    float ki;                  /* %duty per (RPM second) */
    int duty_min;              /* clamp lower bound (percent) */
    int duty_max;              /* clamp upper bound (percent) */
    std::int32_t rpm_min;      /* setpoint lower bound */
    std::int32_t rpm_max;      /* setpoint upper bound */
    std::int32_t stall_rpm;    /* below this RPM counts towards a stall */
    std::uint32_t stall_time_ms;   /* stall detection time */
    std::uint32_t stall_retry_ms;  /* closed-loop retry delay */
    std::uint32_t softstart_ms;    /* ramp duration */
    std::uint32_t window_ms;       /* loop period = tacho window */
    int pulses_per_rev;
};

enum class Mode : std::uint8_t {
    Open,
    Closed,
};

enum class DriveState : std::uint8_t {
    Running,
    Off,
    Stall,
};

struct State {
    Mode mode = Mode::Open;
    std::int32_t setpoint_rpm = 0;   /* closed-loop setpoint */
    int open_duty_pct = 0;           /* open-loop fixed duty */
    float integrator = 0.0f;         /* %duty, clamped to [duty_min, duty_max] */
    int applied_duty_pct = 0;        /* commanded duty (ramp/clamp applied) */
    DriveState state = DriveState::Off;
    bool ramp_active = false;
    std::uint32_t ramp_elapsed_ms = 0;
    std::uint32_t stall_samples = 0;      /* consecutive below-threshold samples */
    std::uint32_t stall_retry_elapsed_ms = 0;
    bool stall_latched = false;   /* closed-loop stall response active */
    std::int32_t last_rpm = 0;
    std::uint16_t tacho_hz = 0;
};

/* --- Conversions (REQ-009-02) ---------------------------------------------- */

/* RPM = pulses * 60000 / (window_ms * pulses_per_rev). */
inline std::int32_t pulses_to_rpm(std::int32_t pulses, std::uint32_t window_ms, int pulses_per_rev)
{
    if (window_ms == 0 || pulses_per_rev <= 0) {
        return 0;
    }
    return static_cast<std::int32_t>(
        (static_cast<std::int64_t>(pulses) * 60000) /
        (static_cast<std::int64_t>(window_ms) * pulses_per_rev));
}

inline std::uint16_t pulses_to_tacho_hz(std::int32_t pulses, std::uint32_t window_ms)
{
    if (window_ms == 0) {
        return 0;
    }
    return static_cast<std::uint16_t>(
        (static_cast<std::int64_t>(pulses) * 1000) / window_ms);
}

/* Percent duty -> LEDC duty register value for the given resolution. */
inline std::uint32_t duty_to_ledc(int duty_pct, int duty_bits)
{
    const std::uint32_t full = (1u << duty_bits) - 1u;
    if (duty_pct <= 0) {
        return 0;
    }
    if (duty_pct >= 100) {
        return full;
    }
    return static_cast<std::uint32_t>(
        (static_cast<std::uint64_t>(duty_pct) * full) / 100u);
}

/* --- Events ---------------------------------------------------------------- */

/* (Re)start the soft-start ramp: duty ramps monotonically from 0 to the
 * operating point over softstart_ms, stepped once per iteration (REQ-009-04).
 * Called on enable (boot, fan on, fan auto, fan duty, fan <rpm>) and on the
 * closed-loop stall retry. */
inline void enable_ramp(State &s)
{
    s.ramp_active = true;
    s.ramp_elapsed_ms = 0;
    s.applied_duty_pct = 0;
}

/* Boot enable (REQ-009-04/06): fresh control state with the drive running
 * and the soft-start ramp active. Every boot resumes the stored/default
 * setting; `fan off` is runtime only. */
inline void boot_start(State &s)
{
    s = State{};
    s.state = DriveState::Running;
    enable_ramp(s);
}

/* fan off: duty 0, drive stopped; runtime only, never persisted. */
inline void stop_drive(State &s)
{
    s.state = DriveState::Off;
    s.ramp_active = false;
    s.ramp_elapsed_ms = 0;
    s.applied_duty_pct = 0;
    s.integrator = 0.0f;
    s.stall_latched = false;
    s.stall_samples = 0;
    s.stall_retry_elapsed_ms = 0;
}

/* --- Control step (REQ-009-03/04/05) ---------------------------------------
 * One iteration of dt_ms (normally the tacho window). mode/setpoint/open_duty
 * are the requested operating point (persisted setting or command); rpm and
 * tacho_hz are the fresh samples of this iteration. No control action
 * without a fresh measurement: the caller supplies both every iteration. */
inline void step(State &s, const Config &cfg, Mode mode, std::int32_t setpoint_rpm,
                 int open_duty_pct, std::int32_t rpm, std::uint16_t tacho_hz,
                 std::uint32_t dt_ms)
{
    s.last_rpm = rpm;
    s.tacho_hz = tacho_hz;

    if (s.state == DriveState::Off) {
        return; /* fan off: nothing to do until re-enabled */
    }

    /* A mode change takes effect at the next iteration through the ramp -
     * never an instantaneous duty jump (REQ-009-03). */
    if (mode != s.mode) {
        s.mode = mode;
        s.integrator = 0.0f;
        enable_ramp(s);
    }
    s.setpoint_rpm = setpoint_rpm;
    s.open_duty_pct = open_duty_pct;

    /* Closed-loop stall response: hold duty 0, then retry through the normal
     * soft-start ramp (unbounded retries - an unattended device must keep
     * attempting to cool, REQ-009-05). */
    if (s.stall_latched) {
        s.stall_retry_elapsed_ms += dt_ms;
        s.applied_duty_pct = 0;
        if (s.stall_retry_elapsed_ms >= cfg.stall_retry_ms) {
            s.stall_latched = false;
            s.stall_retry_elapsed_ms = 0;
            s.stall_samples = 0;
            s.integrator = 0.0f;
            s.state = DriveState::Running;
            enable_ramp(s);
        }
        return;
    }

    /* Closed-loop PI output for this iteration (pure PI, no derivative
     * term; anti-windup: the integrator is clamped to the same band and
     * integration stops when the output is saturated and the error pushes
     * further, REQ-009-03). */
    int target = s.open_duty_pct;
    if (s.mode == Mode::Closed) {
        /* Anti-windup: the integrator is clamped to the same band as the
         * output, and integration stops when the output is saturated and the
         * error pushes further (conditional integration, REQ-009-03). */
        if (s.integrator < static_cast<float>(cfg.duty_min)) {
            s.integrator = static_cast<float>(cfg.duty_min);
        }
        if (s.integrator > static_cast<float>(cfg.duty_max)) {
            s.integrator = static_cast<float>(cfg.duty_max);
        }
        const float e = static_cast<float>(s.setpoint_rpm - rpm);
        float u = cfg.kp * e + s.integrator;
        const bool sat_high = u >= static_cast<float>(cfg.duty_max);
        const bool sat_low = u <= static_cast<float>(cfg.duty_min);
        const bool pushes_further = (sat_high && e > 0.0f) || (sat_low && e < 0.0f);
        if (!pushes_further) {
            s.integrator += cfg.ki * e * (static_cast<float>(dt_ms) / 1000.0f);
            if (s.integrator < static_cast<float>(cfg.duty_min)) {
                s.integrator = static_cast<float>(cfg.duty_min);
            }
            if (s.integrator > static_cast<float>(cfg.duty_max)) {
                s.integrator = static_cast<float>(cfg.duty_max);
            }
            u = cfg.kp * e + s.integrator;
        }
        if (u < static_cast<float>(cfg.duty_min)) {
            u = static_cast<float>(cfg.duty_min);
        }
        if (u > static_cast<float>(cfg.duty_max)) {
            u = static_cast<float>(cfg.duty_max);
        }
        target = static_cast<int>(u);
    }

    /* Soft start: ramp from 0 to the operating point; the ramp is exempt
     * from the duty minimum (it passes through the band from 0). */
    if (s.ramp_active) {
        s.ramp_elapsed_ms += dt_ms;
        if (s.ramp_elapsed_ms >= cfg.softstart_ms) {
            s.ramp_active = false;
            s.ramp_elapsed_ms = 0;
            s.applied_duty_pct = target;
        } else {
            s.applied_duty_pct = static_cast<int>(
                (static_cast<std::int64_t>(target) * s.ramp_elapsed_ms) / cfg.softstart_ms);
        }
    } else {
        s.applied_duty_pct = target;
    }

    /* Stall detection: rpm below the threshold for longer than
     * stall_time_ms (a whole number of samples) while the duty is above the
     * minimum (REQ-009-05). */
    const bool below = rpm < cfg.stall_rpm;
    s.stall_samples = below ? s.stall_samples + 1u : 0u;
    const bool stalled = s.stall_samples * dt_ms > cfg.stall_time_ms &&
                         s.applied_duty_pct > cfg.duty_min;
    if (stalled) {
        if (s.mode == Mode::Closed) {
            /* Stop integrating, command duty 0, report the stall. */
            s.integrator = 0.0f;
            s.ramp_active = false;
            s.ramp_elapsed_ms = 0;
            s.applied_duty_pct = 0;
            s.state = DriveState::Stall;
            s.stall_latched = true;
            s.stall_retry_elapsed_ms = 0;
        } else {
            /* Open loop: detected, logged and reported by the module, but
             * the fixed duty is not modified (the operator decides). */
            s.state = DriveState::Stall;
        }
    } else if (s.state == DriveState::Stall) {
        s.state = DriveState::Running;
        s.stall_samples = 0;
    }
}

} /* namespace fan_core */