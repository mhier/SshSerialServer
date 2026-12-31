// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* fan_core.hpp - pure fan control law (SPEC-011, host-tested, REQ-009-08).
 *
 * PI step, clamps, RPM conversion, soft-start ramp and the stall state
 * machine - explicit sample-time parameter, no ESP-IDF types. The fan module
 * (src/fan.cpp) drives the hardware through this core; the host unit tests
 * (SPEC-012) exercise it without any target. */
#pragma once

#include <cstddef>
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

/* --- Tacho measurement (REQ-009-02) ----------------------------------------
 * The tachometer signal is a 50 % duty square wave. Both edges are timed, so
 * every edge ends a half pulse period; averaging consecutive edge intervals
 * yields the pulse period without depending on the exact duty cycle. The
 * period comes from microsecond timestamps (not from counting whole pulses in
 * a sample window), so the RPM is neither quantised to the window nor
 * fluctuates between adjacent counts at a constant fan speed. */

class TachoEstimator {
public:
    /* Smoothing time constant of the edge-interval average: about 500 ms of
     * edges, independent of the fan speed. */
    static constexpr std::uint32_t kAveragingTauUs = 500000;
    /* No edge for this long means the fan is stopped / the tacho is absent. */
    static constexpr std::uint32_t kSignalTimeoutUs = 500000;
    /* Glitch filter: 1 ms is 6 times shorter than a 5000 RPM half period. */
    static constexpr std::uint32_t kMinEdgeIntervalUs = 1000;
    /* A longer gap is a stop and restart; the old average is discarded. */
    static constexpr std::uint32_t kMaxEdgeIntervalUs = 1000000;

    struct Estimate {
        std::int32_t rpm;
        std::uint16_t hz; /* tacho pulse frequency */
    };

    void reset();
    /* Feed the timestamp (microseconds, monotonic) of either tacho edge.
     * Returns true when the edge was accepted as the end of a valid interval. */
    bool on_edge(std::uint64_t now_us);
    /* Current estimate; zero when no valid interval exists or the signal
     * timed out. */
    Estimate estimate(std::uint64_t now_us, int pulses_per_rev) const;

    /* Both conversions use the interval between consecutive edges: pulse
     * period = 2 * edge interval (REQ-009-02). */
    static std::int32_t edge_interval_to_rpm(std::uint32_t edge_interval_us,
                                             int pulses_per_rev);
    static std::uint16_t edge_interval_to_tacho_hz(std::uint32_t edge_interval_us);

private:
    bool have_edge_ = false;
    bool have_interval_ = false;
    std::uint64_t last_edge_us_ = 0;
    float averaged_edge_interval_us_ = 0.0f;
};

inline void TachoEstimator::reset()
{
    have_edge_ = false;
    have_interval_ = false;
    last_edge_us_ = 0;
    averaged_edge_interval_us_ = 0.0f;
}

inline bool TachoEstimator::on_edge(std::uint64_t now_us)
{
    if (!have_edge_) {
        have_edge_ = true;
        last_edge_us_ = now_us;
        return false;
    }
    const std::uint64_t delta = now_us - last_edge_us_;
    if (delta < kMinEdgeIntervalUs) {
        return false; /* glitch: keep the last accepted edge as reference */
    }
    last_edge_us_ = now_us;
    if (delta > kMaxEdgeIntervalUs) {
        have_interval_ = false; /* stopped fan restarted: start a fresh average */
        return false;
    }
    const float interval = static_cast<float>(delta);
    if (!have_interval_) {
        averaged_edge_interval_us_ = interval;
        have_interval_ = true;
    } else {
        /* Weight by the average interval, not the current one: a shorter
         * duty-cycle half period must not get less weight than a longer one,
         * otherwise the alternating high/low intervals bias the average. */
        float alpha = averaged_edge_interval_us_ / static_cast<float>(kAveragingTauUs);
        if (alpha > 1.0f) {
            alpha = 1.0f;
        }
        averaged_edge_interval_us_ += alpha * (interval - averaged_edge_interval_us_);
    }
    return true;
}

inline TachoEstimator::Estimate TachoEstimator::estimate(std::uint64_t now_us,
                                                         int pulses_per_rev) const
{
    if (!have_interval_ || now_us < last_edge_us_ ||
        now_us - last_edge_us_ > kSignalTimeoutUs) {
        return {0, 0};
    }
    std::uint32_t interval_us = static_cast<std::uint32_t>(averaged_edge_interval_us_ + 0.5f);
    if (interval_us < kMinEdgeIntervalUs) {
        interval_us = kMinEdgeIntervalUs;
    }
    return {edge_interval_to_rpm(interval_us, pulses_per_rev),
            edge_interval_to_tacho_hz(interval_us)};
}

/* RPM = 60000000 / (2 * edge_interval_us * pulses_per_rev). */
inline std::int32_t TachoEstimator::edge_interval_to_rpm(std::uint32_t edge_interval_us,
                                                         int pulses_per_rev)
{
    if (edge_interval_us == 0 || pulses_per_rev <= 0) {
        return 0;
    }
    const std::uint64_t denom = static_cast<std::uint64_t>(edge_interval_us) *
                                static_cast<std::uint64_t>(pulses_per_rev) * 2ULL;
    return static_cast<std::int32_t>((60000000ULL + denom / 2ULL) / denom);
}

/* Tacho pulse frequency = 1000000 / (2 * edge_interval_us). */
inline std::uint16_t TachoEstimator::edge_interval_to_tacho_hz(std::uint32_t edge_interval_us)
{
    if (edge_interval_us == 0) {
        return 0;
    }
    const std::uint64_t hz = (1000000ULL + edge_interval_us) /
                             (2ULL * static_cast<std::uint64_t>(edge_interval_us));
    return static_cast<std::uint16_t>(hz > 65535ULL ? 65535ULL : hz);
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

/* --- Persisted setting record (REQ-009-06) ---------------------------------
 * One versioned record: [u32 version = 1][u8 mode][u8 duty_pct]
 * [u16 setpoint_rpm], all little-endian. The duty and the setpoint are
 * validated against the configured operating band - the same
 * CONFIG_APP_FAN_DUTY_MIN/MAX and CONFIG_APP_FAN_RPM_MIN/MAX bounds the
 * setters enforce - so a record written by another configuration, or a
 * corrupted one, can never load an operating point the setters would reject.
 * Such a record is rejected as a whole and the module falls back to the
 * Kconfig defaults (REQ-009-06). */

inline constexpr std::uint32_t kSettingRecordVersion = 1;
inline constexpr std::size_t kSettingRecordSize = 8;

struct SettingRecord {
    Mode mode;
    int duty_pct;
    std::int32_t setpoint_rpm;
};

/* Operating band a persisted setting must lie in. */
struct SettingBounds {
    int duty_min;
    int duty_max;
    std::int32_t rpm_min;
    std::int32_t rpm_max;
};

inline void encode_setting_record(const SettingRecord &record,
                                  std::uint8_t out[kSettingRecordSize])
{
    out[0] = static_cast<std::uint8_t>(kSettingRecordVersion & 0xFFu);
    out[1] = static_cast<std::uint8_t>((kSettingRecordVersion >> 8) & 0xFFu);
    out[2] = static_cast<std::uint8_t>((kSettingRecordVersion >> 16) & 0xFFu);
    out[3] = static_cast<std::uint8_t>((kSettingRecordVersion >> 24) & 0xFFu);
    out[4] = (record.mode == Mode::Closed) ? 1 : 0;
    out[5] = static_cast<std::uint8_t>(record.duty_pct);
    out[6] = static_cast<std::uint8_t>(record.setpoint_rpm & 0xFF);
    out[7] = static_cast<std::uint8_t>((record.setpoint_rpm >> 8) & 0xFF);
}

/* Reject a wrong length, an unknown version, an invalid mode, or a duty /
 * setpoint outside `bounds`; `out` is written only on success. */
inline bool decode_setting_record(const std::uint8_t *in, std::size_t len,
                                  const SettingBounds &bounds, SettingRecord &out)
{
    if (in == nullptr || len != kSettingRecordSize) {
        return false;
    }
    const std::uint32_t version = static_cast<std::uint32_t>(in[0]) |
                                  (static_cast<std::uint32_t>(in[1]) << 8) |
                                  (static_cast<std::uint32_t>(in[2]) << 16) |
                                  (static_cast<std::uint32_t>(in[3]) << 24);
    if (version != kSettingRecordVersion || in[4] > 1) {
        return false;
    }
    const int duty = static_cast<int>(in[5]);
    if (duty < bounds.duty_min || duty > bounds.duty_max) {
        return false;
    }
    const std::uint16_t raw_setpoint = static_cast<std::uint16_t>(in[6] | (in[7] << 8));
    const std::int32_t setpoint = (raw_setpoint <= 0x7FFFu)
                                      ? static_cast<std::int32_t>(raw_setpoint)
                                      : static_cast<std::int32_t>(raw_setpoint) - 65536;
    if (setpoint < bounds.rpm_min || setpoint > bounds.rpm_max) {
        return false;
    }
    out.mode = (in[4] == 1) ? Mode::Closed : Mode::Open;
    out.duty_pct = duty;
    out.setpoint_rpm = setpoint;
    return true;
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