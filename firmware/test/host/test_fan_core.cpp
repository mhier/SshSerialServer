// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* test_fan_core.cpp - host unit tests for the pure fan control law
 * (src/fan_core.hpp). Vectors per SPEC-012; requirement IDs per REQ-012-04. */
#include <array>

#include "catch.hpp"
#include "fan_core.hpp"

namespace {

fan_core::Config test_config()
{
    return {
        .kp = 0.05f,          /* 0.05 %duty/RPM */
        .ki = 0.02f,          /* 0.02 %duty/(RPM s) */
        .duty_min = 5,
        .duty_max = 90,
        .rpm_min = 100,
        .rpm_max = 5000,
        .stall_rpm = 50,
        .stall_time_ms = 1000,
        .stall_retry_ms = 2000,
        .softstart_ms = 1000,
        .window_ms = 100,
        .pulses_per_rev = 2,
    };
}

/* A running state with the ramp completed (PI output tests). */
fan_core::State running_open(int duty)
{
    fan_core::State s;
    s.mode = fan_core::Mode::Open;
    s.open_duty_pct = duty;
    s.state = fan_core::DriveState::Running;
    s.ramp_active = false;
    s.applied_duty_pct = duty;
    return s;
}

fan_core::State running_closed(std::int32_t setpoint, float integrator)
{
    fan_core::State s;
    s.mode = fan_core::Mode::Closed;
    s.setpoint_rpm = setpoint;
    s.integrator = integrator;
    s.state = fan_core::DriveState::Running;
    s.ramp_active = false;
    return s;
}

/* The operating band the test configuration enforces (the setters use the
 * same CONFIG_APP_FAN_DUTY_MIN/MAX and CONFIG_APP_FAN_RPM_MIN/MAX bounds). */
fan_core::SettingBounds test_bounds()
{
    const auto cfg = test_config();
    return {
        .duty_min = cfg.duty_min,
        .duty_max = cfg.duty_max,
        .rpm_min = cfg.rpm_min,
        .rpm_max = cfg.rpm_max,
    };
}

/* Build a record from explicit fields in the documented little-endian layout
 * (not through the encoder), so malformed records can be constructed too. */
std::array<std::uint8_t, fan_core::kSettingRecordSize> make_record(std::uint32_t version,
                                                                   std::uint8_t mode,
                                                                   std::uint8_t duty,
                                                                   std::uint16_t setpoint)
{
    return {
        static_cast<std::uint8_t>(version & 0xFFu),
        static_cast<std::uint8_t>((version >> 8) & 0xFFu),
        static_cast<std::uint8_t>((version >> 16) & 0xFFu),
        static_cast<std::uint8_t>((version >> 24) & 0xFFu),
        mode,
        duty,
        static_cast<std::uint8_t>(setpoint & 0xFFu),
        static_cast<std::uint8_t>((setpoint >> 8) & 0xFFu),
    };
}

} /* anonymous namespace */

TEST_CASE("fan: tacho edge-interval conversions", "[REQ-009-02]")
{
    /* Pulse period = 2 * edge interval (both edges are timed). */
    REQUIRE(fan_core::TachoEstimator::edge_interval_to_rpm(30000, 2) == 500);
    REQUIRE(fan_core::TachoEstimator::edge_interval_to_rpm(30000, 1) == 1000);
    REQUIRE(fan_core::TachoEstimator::edge_interval_to_rpm(150000, 2) == 100);
    REQUIRE(fan_core::TachoEstimator::edge_interval_to_rpm(3000, 2) == 5000);
    REQUIRE(fan_core::TachoEstimator::edge_interval_to_rpm(0, 2) == 0);
    REQUIRE(fan_core::TachoEstimator::edge_interval_to_tacho_hz(30000) == 17);
    REQUIRE(fan_core::TachoEstimator::edge_interval_to_tacho_hz(3000) == 167);
    REQUIRE(fan_core::TachoEstimator::edge_interval_to_tacho_hz(0) == 0);
}

TEST_CASE("fan: tacho estimator is stable and not quantised to the sample window",
          "[REQ-009-02]")
{
    /* 500 RPM with 2 pulses/rev and both edges: an edge every 30 ms. Sample
     * at 100 ms like the control loop: the old pulse counting toggled
     * between 300 and 600 RPM; the period estimate stays at 500. */
    fan_core::TachoEstimator tacho;
    tacho.reset();
    std::uint64_t next_edge_us = 0;
    std::uint64_t now_us = 0;
    for (int sample = 0; sample < 10; ++sample) {
        now_us += 100000;
        while (next_edge_us <= now_us) {
            tacho.on_edge(next_edge_us);
            next_edge_us += 30000;
        }
        const auto estimate = tacho.estimate(now_us, 2);
        if (sample > 0) {
            REQUIRE(estimate.rpm == 500);
            REQUIRE(estimate.hz == 17);
        }
    }
}

TEST_CASE("fan: tacho estimator averages jittered edge intervals", "[REQ-009-02]")
{
    fan_core::TachoEstimator tacho;
    tacho.reset();
    std::uint64_t now_us = 0;
    for (int i = 0; i < 200; ++i) {
        tacho.on_edge(now_us);
        now_us += (i % 2 == 0) ? 29000 : 31000;
    }
    const auto estimate = tacho.estimate(now_us, 2);
    REQUIRE(estimate.rpm >= 495);
    REQUIRE(estimate.rpm <= 505);
}

TEST_CASE("fan: tacho estimator uses both edges and tolerates duty asymmetry",
          "[REQ-009-02]")
{
    /* A 45 % duty pulse: 27 ms high and 33 ms low still have a 60 ms pulse
     * period; using both edges must give 500 RPM without a duty-weighted
     * bias. */
    fan_core::TachoEstimator tacho;
    tacho.reset();
    std::uint64_t now_us = 0;
    for (int i = 0; i < 200; ++i) {
        tacho.on_edge(now_us);
        now_us += (i % 2 == 0) ? 27000 : 33000;
    }
    const auto estimate = tacho.estimate(now_us, 2);
    REQUIRE(estimate.rpm >= 495);
    REQUIRE(estimate.rpm <= 505);
}

TEST_CASE("fan: tacho estimator rejects glitches", "[REQ-009-02]")
{
    fan_core::TachoEstimator tacho;
    tacho.reset();
    REQUIRE_FALSE(tacho.on_edge(0));
    REQUIRE(tacho.on_edge(30000));
    /* A spike 500 us after an edge is shorter than the 1 ms filter. */
    REQUIRE_FALSE(tacho.on_edge(30500));
    REQUIRE(tacho.on_edge(60000));
    const auto estimate = tacho.estimate(60000, 2);
    REQUIRE(estimate.rpm == 500);
}

TEST_CASE("fan: tacho estimator times out when edges stop", "[REQ-009-02]")
{
    fan_core::TachoEstimator tacho;
    tacho.reset();
    tacho.on_edge(0);
    tacho.on_edge(30000);
    REQUIRE(tacho.estimate(30000, 2).rpm == 500);
    REQUIRE(tacho.estimate(30000 + fan_core::TachoEstimator::kSignalTimeoutUs, 2).rpm == 500);
    REQUIRE(tacho.estimate(30000 + fan_core::TachoEstimator::kSignalTimeoutUs + 1, 2).rpm == 0);
}

TEST_CASE("fan: tacho estimator restarts after a long gap", "[REQ-009-02]")
{
    fan_core::TachoEstimator tacho;
    tacho.reset();
    tacho.on_edge(0);
    tacho.on_edge(30000);
    /* Fan stopped and restarted after 2 s: the gap is not a period. */
    REQUIRE_FALSE(tacho.on_edge(2000000));
    REQUIRE(tacho.estimate(2000000, 2).rpm == 0);
    REQUIRE(tacho.on_edge(2030000));
    REQUIRE(tacho.estimate(2030000, 2).rpm == 500);
}

TEST_CASE("fan: duty percent to LEDC register conversion", "[REQ-009-01]")
{
    REQUIRE(fan_core::duty_to_ledc(0, 10) == 0);
    REQUIRE(fan_core::duty_to_ledc(50, 10) == 511); /* 50 * 1023 / 100 */
    REQUIRE(fan_core::duty_to_ledc(100, 10) == 1023);
    REQUIRE(fan_core::duty_to_ledc(25, 8) == 63); /* 25 * 255 / 100 */
}

TEST_CASE("fan: proportional response of the PI loop", "[REQ-009-03]")
{
    const auto cfg = test_config();
    /* e = 200 RPM, integrator pre-set in band: u = 0.05*200 + 30 = 40;
     * integration adds 0.02*200*0.1 = 0.4 -> u = 40.4 -> 40. */
    auto s = running_closed(300, 30.0f);
    fan_core::step(s, cfg, fan_core::Mode::Closed, 300, 50, 100, 0, 100);
    REQUIRE(s.applied_duty_pct == 40);
}

TEST_CASE("fan: integral windup clamp with conditional integration", "[REQ-009-03]")
{
    const auto cfg = test_config();
    /* Huge error (rpm above the stall threshold so stall detection does not
     * interfere): the output saturates at duty_max and the integrator must
     * not run away while the error pushes further into saturation. */
    auto s = running_closed(5000, 0.0f);
    for (int i = 0; i < 100; ++i) {
        fan_core::step(s, cfg, fan_core::Mode::Closed, 5000, 50, 3000, 0, 100);
    }
    REQUIRE(s.applied_duty_pct == 90);
    REQUIRE(s.integrator <= 90.0f);

    /* The integrator stays clamped to the [duty_min, duty_max] band even
     * when pre-set out of band. */
    auto s2 = running_closed(300, 200.0f);
    fan_core::step(s2, cfg, fan_core::Mode::Closed, 300, 50, 100, 0, 100);
    REQUIRE(s2.integrator <= 90.0f);
    REQUIRE(s2.applied_duty_pct <= 90);
}

TEST_CASE("fan: closed-loop output clamps to 5...90", "[REQ-009-03]")
{
    const auto cfg = test_config();
    /* Overspeed: strongly negative error -> output at the minimum. */
    auto s = running_closed(100, 5.0f);
    fan_core::step(s, cfg, fan_core::Mode::Closed, 100, 50, 5000, 0, 100);
    REQUIRE(s.applied_duty_pct == 5);
}

TEST_CASE("fan: soft-start ramp is monotonic from 0 to the operating point",
          "[REQ-009-04]")
{
    const auto cfg = test_config();
    auto s = running_open(50);
    fan_core::enable_ramp(s);
    REQUIRE(s.applied_duty_pct == 0);

    int previous = 0;
    for (int i = 1; i <= 10; ++i) {
        fan_core::step(s, cfg, fan_core::Mode::Open, 500, 50, 1000, 0, 100);
        REQUIRE(s.applied_duty_pct >= previous); /* monotonic */
        previous = s.applied_duty_pct;
        if (i < 10) {
            REQUIRE(s.applied_duty_pct < 50); /* still ramping */
        }
    }
    REQUIRE(s.applied_duty_pct == 50); /* reached the operating point */
    REQUIRE_FALSE(s.ramp_active);
}

TEST_CASE("fan: boot starts the drive with a soft-start ramp",
          "[REQ-009-04][REQ-009-06]")
{
    const auto cfg = test_config();
    /* State left over from a previous off state must not carry over into
     * the boot start. */
    fan_core::State s;
    s.state = fan_core::DriveState::Off;
    s.applied_duty_pct = 40;
    s.integrator = 20.0f;

    fan_core::boot_start(s);
    REQUIRE(s.state == fan_core::DriveState::Running);
    REQUIRE(s.ramp_active);
    REQUIRE(s.applied_duty_pct == 0);
    REQUIRE(s.integrator == 0.0f);

    for (int i = 0; i < 10; ++i) {
        fan_core::step(s, cfg, fan_core::Mode::Open, 500, 50, 1000, 0, 100);
    }
    REQUIRE(s.applied_duty_pct == 50);
    REQUIRE_FALSE(s.ramp_active);
}

TEST_CASE("fan: ramp is exempt from the duty minimum", "[REQ-009-04]")
{
    const auto cfg = test_config();
    /* A target below duty_min: the ramp passes through sub-minimum values
     * (it is not clamped up to duty_min while ramping). */
    auto s = running_open(50);
    fan_core::enable_ramp(s);
    s.open_duty_pct = 3;
    fan_core::step(s, cfg, fan_core::Mode::Open, 500, 3, 1000, 0, 100);
    REQUIRE(s.applied_duty_pct == 0); /* 3 * 100 / 1000 = 0, below duty_min */
    fan_core::step(s, cfg, fan_core::Mode::Open, 500, 3, 1000, 0, 100);
    REQUIRE(s.applied_duty_pct == 0); /* 3 * 200 / 1000 = 0 */
    for (int i = 0; i < 8; ++i) {
        fan_core::step(s, cfg, fan_core::Mode::Open, 500, 3, 1000, 0, 100);
    }
    REQUIRE(s.applied_duty_pct == 3); /* ramp complete at the target */
    REQUIRE_FALSE(s.ramp_active);
}

TEST_CASE("fan: ramp interrupted by fan off, mode change and new setpoint",
          "[REQ-009-04]")
{
    const auto cfg = test_config();

    /* fan off interrupts the ramp. */
    auto s = running_open(50);
    fan_core::enable_ramp(s);
    fan_core::step(s, cfg, fan_core::Mode::Open, 500, 50, 1000, 0, 100);
    REQUIRE(s.applied_duty_pct > 0);
    fan_core::stop_drive(s);
    REQUIRE(s.applied_duty_pct == 0);
    REQUIRE(s.state == fan_core::DriveState::Off);
    fan_core::step(s, cfg, fan_core::Mode::Open, 500, 50, 1000, 0, 100);
    REQUIRE(s.applied_duty_pct == 0); /* stays off until re-enabled */

    /* A mode change takes effect through a new ramp, never as a jump. */
    auto s2 = running_open(50);
    fan_core::enable_ramp(s2);
    fan_core::step(s2, cfg, fan_core::Mode::Open, 500, 50, 1000, 0, 100);
    const int mid = s2.applied_duty_pct;
    fan_core::step(s2, cfg, fan_core::Mode::Closed, 5000, 50, 1000, 0, 100);
    REQUIRE(s2.mode == fan_core::Mode::Closed);
    REQUIRE(s2.ramp_active); /* new ramp started */
    REQUIRE(s2.applied_duty_pct <= mid + 90); /* never an instantaneous jump */
}

TEST_CASE("fan: stall FSM - closed loop detect, duty 0, retry, unbounded",
          "[REQ-009-05]")
{
    const auto cfg = test_config();
    auto s = running_closed(500, 20.0f);

    /* 10 samples below the threshold: 10*100 = 1000 ms, not yet "longer
     * than" stall_time_ms. */
    for (int i = 0; i < 10; ++i) {
        fan_core::step(s, cfg, fan_core::Mode::Closed, 500, 50, 0, 0, 100);
        REQUIRE(s.state == fan_core::DriveState::Running);
    }
    /* The 11th sample crosses the threshold. */
    fan_core::step(s, cfg, fan_core::Mode::Closed, 500, 50, 0, 0, 100);
    REQUIRE(s.state == fan_core::DriveState::Stall);
    REQUIRE(s.applied_duty_pct == 0); /* duty commanded to 0 */
    REQUIRE(s.integrator == 0.0f);    /* integration stopped */
    REQUIRE(s.stall_latched);

    /* Hold duty 0 through the retry delay ... */
    for (int i = 0; i < 19; ++i) {
        fan_core::step(s, cfg, fan_core::Mode::Closed, 500, 50, 0, 0, 100);
        REQUIRE(s.applied_duty_pct == 0);
    }
    /* ... then restart through the soft-start ramp. */
    fan_core::step(s, cfg, fan_core::Mode::Closed, 500, 50, 0, 0, 100);
    REQUIRE_FALSE(s.stall_latched);
    REQUIRE(s.state == fan_core::DriveState::Running);
    REQUIRE(s.ramp_active);

    /* The retry loop is unbounded: stall again after the fan stops turning. */
    for (int i = 0; i < 30; ++i) {
        fan_core::step(s, cfg, fan_core::Mode::Closed, 500, 50, 0, 0, 100);
    }
    REQUIRE(s.state == fan_core::DriveState::Stall);
}

TEST_CASE("fan: stall in open loop is detected but the duty is not modified",
          "[REQ-009-05]")
{
    const auto cfg = test_config();
    auto s = running_open(50);
    for (int i = 0; i < 11; ++i) {
        fan_core::step(s, cfg, fan_core::Mode::Open, 500, 50, 0, 0, 100);
    }
    REQUIRE(s.state == fan_core::DriveState::Stall);
    REQUIRE(s.applied_duty_pct == 50); /* fixed duty unchanged */
    REQUIRE_FALSE(s.stall_latched);    /* no retry machinery */

    /* Recovery: the tacho comes back, the state returns to running. */
    fan_core::step(s, cfg, fan_core::Mode::Open, 500, 50, 1000, 0, 100);
    REQUIRE(s.state == fan_core::DriveState::Running);
}

TEST_CASE("fan: no stall detection at or below the duty minimum", "[REQ-009-05]")
{
    const auto cfg = test_config();
    /* Target below duty_min (the ramp passes through it): rpm 0 must not
     * count as a stall while the duty stays at or below the minimum. */
    auto s = running_open(50);
    fan_core::enable_ramp(s);
    s.open_duty_pct = 3;
    for (int i = 0; i < 20; ++i) {
        fan_core::step(s, cfg, fan_core::Mode::Open, 500, 3, 0, 0, 100);
        REQUIRE(s.state != fan_core::DriveState::Stall);
    }
    REQUIRE(s.applied_duty_pct == 3);
}

TEST_CASE("fan: setpoint bounds are honoured by the caller contract",
          "[REQ-009-03][REQ-012-04]")
{
    /* The core accepts any setpoint; the module rejects out-of-range values
     * (fan_set_closed, REQ-009-06). Here: the bounds themselves produce
     * sane control output. */
    const auto cfg = test_config();
    auto s = running_closed(100, 5.0f); /* lower bound */
    fan_core::step(s, cfg, fan_core::Mode::Closed, 100, 50, 100, 0, 100);
    REQUIRE(s.applied_duty_pct >= 5);
    auto s2 = running_closed(5000, 5.0f); /* upper bound */
    fan_core::step(s2, cfg, fan_core::Mode::Closed, 5000, 50, 0, 0, 100);
    REQUIRE(s2.applied_duty_pct <= 90);
}

TEST_CASE("fan: persisted setting record round trip", "[REQ-009-06][REQ-012-04]")
{
    const auto bounds = test_bounds();
    std::uint8_t buf[fan_core::kSettingRecordSize] = {};
    fan_core::SettingRecord decoded = {};

    /* The encoded bytes are the documented layout. */
    const fan_core::SettingRecord open = {
        .mode = fan_core::Mode::Open,
        .duty_pct = 30,
        .setpoint_rpm = 500,
    };
    fan_core::encode_setting_record(open, buf);
    REQUIRE(buf[0] == 1); /* u32 version = 1, little-endian */
    REQUIRE(buf[1] == 0);
    REQUIRE(buf[2] == 0);
    REQUIRE(buf[3] == 0);
    REQUIRE(buf[4] == 0); /* mode open */
    REQUIRE(buf[5] == 30);
    REQUIRE(buf[6] == 0xF4); /* 500 little-endian */
    REQUIRE(buf[7] == 0x01);
    REQUIRE(fan_core::decode_setting_record(buf, sizeof(buf), bounds, decoded));
    REQUIRE(decoded.mode == fan_core::Mode::Open);
    REQUIRE(decoded.duty_pct == 30);
    REQUIRE(decoded.setpoint_rpm == 500);

    const fan_core::SettingRecord closed = {
        .mode = fan_core::Mode::Closed,
        .duty_pct = 90,
        .setpoint_rpm = 1234,
    };
    fan_core::encode_setting_record(closed, buf);
    REQUIRE(buf[4] == 1); /* mode closed */
    REQUIRE(fan_core::decode_setting_record(buf, sizeof(buf), bounds, decoded));
    REQUIRE(decoded.mode == fan_core::Mode::Closed);
    REQUIRE(decoded.duty_pct == 90);
    REQUIRE(decoded.setpoint_rpm == 1234);
}

TEST_CASE("fan: persisted setting record rejects malformed and out-of-range records",
          "[REQ-009-06][REQ-012-04]")
{
    const auto bounds = test_bounds();
    const auto record = [](std::uint8_t mode, std::uint8_t duty, std::uint16_t setpoint) {
        return make_record(fan_core::kSettingRecordVersion, mode, duty, setpoint);
    };
    const auto decodes = [](const auto &rec, const fan_core::SettingBounds &band,
                            fan_core::SettingRecord &out) {
        return fan_core::decode_setting_record(rec.data(), rec.size(), band, out);
    };
    fan_core::SettingRecord decoded = {};

    /* Reference record: closed loop, duty 30, setpoint 900. */
    const auto ok = record(1, 30, 900);
    REQUIRE(decodes(ok, bounds, decoded));
    REQUIRE(decoded.mode == fan_core::Mode::Closed);
    REQUIRE(decoded.duty_pct == 30);
    REQUIRE(decoded.setpoint_rpm == 900);

    /* Wrong length: truncated and over-long records, and no buffer at all. */
    REQUIRE_FALSE(fan_core::decode_setting_record(ok.data(), ok.size() - 1, bounds, decoded));
    std::array<std::uint8_t, fan_core::kSettingRecordSize + 1> longer = {};
    for (std::size_t i = 0; i < ok.size(); ++i) {
        longer[i] = ok[i];
    }
    REQUIRE_FALSE(
        fan_core::decode_setting_record(longer.data(), longer.size(), bounds, decoded));
    REQUIRE_FALSE(
        fan_core::decode_setting_record(nullptr, fan_core::kSettingRecordSize, bounds, decoded));

    /* Unknown version (0, 2) and an invalid mode (2). */
    REQUIRE_FALSE(decodes(make_record(0, 1, 30, 900), bounds, decoded));
    REQUIRE_FALSE(decodes(make_record(2, 1, 30, 900), bounds, decoded));
    REQUIRE_FALSE(decodes(record(2, 30, 900), bounds, decoded));

    /* Duty outside the configured band: 0 (never a persisted operating point),
     * one below the minimum, one above the maximum. */
    REQUIRE_FALSE(decodes(record(0, 0, 500), bounds, decoded));
    REQUIRE_FALSE(decodes(record(0, 4, 500), bounds, decoded));
    REQUIRE_FALSE(decodes(record(0, 91, 500), bounds, decoded));

    /* Setpoint outside the configured band, including a negative one. */
    REQUIRE_FALSE(decodes(record(1, 30, 99), bounds, decoded));
    REQUIRE_FALSE(decodes(record(1, 30, 5001), bounds, decoded));
    REQUIRE_FALSE(decodes(record(1, 30, 0xFFFF), bounds, decoded));

    /* A rejected record leaves the output untouched. */
    decoded = {.mode = fan_core::Mode::Closed, .duty_pct = 42, .setpoint_rpm = 777};
    REQUIRE_FALSE(decodes(record(1, 30, 5001), bounds, decoded));
    REQUIRE(decoded.mode == fan_core::Mode::Closed);
    REQUIRE(decoded.duty_pct == 42);
    REQUIRE(decoded.setpoint_rpm == 777);

    /* The configured band is the active one, not fixed literals: the same
     * record is accepted under one configuration and rejected under another
     * (duty 1...50, setpoint 200...2000). */
    const fan_core::SettingBounds narrow = {
        .duty_min = 1,
        .duty_max = 50,
        .rpm_min = 200,
        .rpm_max = 2000,
    };
    const auto duty60 = record(0, 60, 900);
    REQUIRE(decodes(duty60, bounds, decoded));
    REQUIRE_FALSE(decodes(duty60, narrow, decoded));
    const auto rpm150 = record(1, 30, 150);
    REQUIRE(decodes(rpm150, bounds, decoded));
    REQUIRE_FALSE(decodes(rpm150, narrow, decoded));

    /* The bounds themselves are accepted. */
    REQUIRE(decodes(record(1, 1, 200), narrow, decoded));
    REQUIRE(decoded.duty_pct == 1);
    REQUIRE(decoded.setpoint_rpm == 200);
    REQUIRE(decodes(record(0, 50, 2000), narrow, decoded));
    REQUIRE(decoded.duty_pct == 50);
    REQUIRE(decoded.setpoint_rpm == 2000);
}
