// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* test_rpi_seq.cpp - host unit tests for the pure RPi power-cycle state
 * machine (src/rpi_seq.hpp). Vectors per SPEC-012; requirement IDs per
 * REQ-012-04. */
#include "catch.hpp"
#include "rpi_seq.hpp"

#include <vector>

namespace {

struct Event {
    std::uint32_t t_ms;
    char line;   /* 'p' = pwr, 'b' = boot_sel */
    bool level;
};

class RecordingSink : public rpi_seq::GpioSink {
public:
    bool set_pwr(bool pressed) override
    {
        events_.push_back({time_ms, 'p', pressed});
        return !fail_pwr;
    }
    bool set_boot_sel(bool asserted) override
    {
        events_.push_back({time_ms, 'b', asserted});
        return !fail_boot_sel;
    }
    const std::vector<Event> &events() const { return events_; }
    std::uint32_t time_ms = 0;
    bool fail_pwr = false;
    bool fail_boot_sel = false;

private:
    std::vector<Event> events_;
};

constexpr rpi_seq::Timing kTiming = {
    .hard_off_hold_ms = 6000,
    .off_wait_ms = 2000,
    .on_press_ms = 400,
    .settle_ms = 500,
    .boot_sel_hold_ms = 1000,
};

/* Step the machine forward in 10 ms increments until done or the safety
 * limit is hit. */
void run_to_completion(rpi_seq::State &s, RecordingSink &sink, std::uint32_t &now)
{
    for (int i = 0; i < 2000 && rpi_seq::is_active(s); ++i) {
        sink.time_ms = now;
        rpi_seq::step(s, now, kTiming, sink);
        now += 10;
    }
}

} /* anonymous namespace */

TEST_CASE("rpi_seq: restart sequence transition order and timing", "[REQ-007-02][REQ-007-04]")
{
    RecordingSink sink;
    rpi_seq::State s;
    std::uint32_t now = 1000;

    REQUIRE(rpi_seq::start(s, rpi_seq::Kind::Restart, now, sink));
    /* Start: BOOT_SEL released, power button pressed for the hard-off hold. */
    REQUIRE(sink.events().size() == 2);
    REQUIRE(sink.events()[0].line == 'b');
    REQUIRE_FALSE(sink.events()[0].level); /* released */
    REQUIRE(sink.events()[1].line == 'p');
    REQUIRE(sink.events()[1].level);      /* pressed */

    /* Hold boundaries: still pressed at 5990 ms, released at 6000 ms. */
    sink.time_ms = now + 5990;
    rpi_seq::step(s, now + 5990, kTiming, sink);
    REQUIRE(s.phase == rpi_seq::Phase::HardOffHold);
    sink.time_ms = now + 6000;
    rpi_seq::step(s, now + 6000, kTiming, sink);
    REQUIRE(s.phase == rpi_seq::Phase::OffWait);
    now += 6000;

    run_to_completion(s, sink, now);
    REQUIRE_FALSE(rpi_seq::is_active(s));
    REQUIRE(s.phase == rpi_seq::Phase::Done);

    /* Full event sequence: boot_sel release@0, press@0, release@6000,
     * press@8000, release@8400 (settle adds no GPIO events). */
    const auto &e = sink.events();
    REQUIRE(e.size() == 5);
    REQUIRE(e[2].t_ms == 1000 + 6000); /* release after hard-off hold */
    REQUIRE(e[2].level == false);
    REQUIRE(e[3].t_ms == 1000 + 8000); /* power-on press after off-wait */
    REQUIRE(e[3].level == true);
    REQUIRE(e[4].t_ms == 1000 + 8400); /* release after the on-press hold */
    REQUIRE(e[4].level == false);
}

TEST_CASE("rpi_seq: recovery sequence asserts BOOT_SEL through the power-on",
          "[REQ-007-03][REQ-007-04]")
{
    RecordingSink sink;
    rpi_seq::State s;
    std::uint32_t now = 0;

    REQUIRE(rpi_seq::start(s, rpi_seq::Kind::Recovery, now, sink));
    /* Start: BOOT_SEL asserted (low), power button pressed. */
    REQUIRE(sink.events()[0].line == 'b');
    REQUIRE(sink.events()[0].level); /* asserted */
    REQUIRE(sink.events()[1].line == 'p');
    REQUIRE(sink.events()[1].level);

    run_to_completion(s, sink, now);
    REQUIRE_FALSE(rpi_seq::is_active(s));

    const auto &e = sink.events();
    /* press@0 ... release@6000, press@8000, release@8400, boot_sel release
     * @8400+1000. BOOT_SEL stays asserted across the power-on press. */
    REQUIRE(e.size() == 6);
    REQUIRE(e[2].line == 'p');
    REQUIRE_FALSE(e[2].level); /* hard-off release @6000 */
    REQUIRE(e[2].t_ms == 6000);
    REQUIRE(e[3].line == 'p');
    REQUIRE(e[3].level); /* power-on press @8000 */
    REQUIRE(e[3].t_ms == 8000);
    REQUIRE(e[4].line == 'p');
    REQUIRE_FALSE(e[4].level); /* power release @8400 */
    REQUIRE(e[4].t_ms == 8400);
    REQUIRE(e[5].line == 'b');
    REQUIRE_FALSE(e[5].level); /* boot_sel released at the end */
    REQUIRE(e[5].t_ms == 8400 + 1000);
    /* No boot_sel change between start and the end: it was asserted through
     * the whole power-on. */
    REQUIRE(e[0].t_ms == 0);
    REQUIRE(e[1].t_ms == 0);
}

TEST_CASE("rpi_seq: single-sequence guard", "[REQ-007-04]")
{
    RecordingSink sink;
    rpi_seq::State s;
    std::uint32_t now = 0;

    REQUIRE(rpi_seq::start(s, rpi_seq::Kind::Restart, now, sink));
    REQUIRE_FALSE(rpi_seq::start(s, rpi_seq::Kind::Recovery, now, sink));
    REQUIRE_FALSE(rpi_seq::start(s, rpi_seq::Kind::Restart, now + 10, sink));
    REQUIRE(s.kind == rpi_seq::Kind::Restart); /* the first sequence wins */

    run_to_completion(s, sink, now);
    /* After completion a new sequence may start. */
    REQUIRE(rpi_seq::start(s, rpi_seq::Kind::Recovery, now, sink));
}

TEST_CASE("rpi_seq: restart overrides a previously asserted manual BOOT_SEL",
          "[REQ-007-08]")
{
    RecordingSink sink;
    /* Manual state: `bootsel recovery` asserted the line before the sequence. */
    sink.set_boot_sel(true);
    REQUIRE(sink.events().size() == 1);

    rpi_seq::State s;
    std::uint32_t now = 500;
    sink.time_ms = now;
    REQUIRE(rpi_seq::start(s, rpi_seq::Kind::Restart, now, sink));
    /* The sequence's first event releases the manual assertion. */
    const auto &e = sink.events();
    REQUIRE(e.size() == 3);
    REQUIRE(e[1].line == 'b');
    REQUIRE_FALSE(e[1].level); /* released */
    REQUIRE(e[1].t_ms == 500);
    REQUIRE(e[2].line == 'p');
    REQUIRE(e[2].level); /* power button pressed for the hard-off hold */

    run_to_completion(s, sink, now);
    REQUIRE_FALSE(rpi_seq::is_active(s));
    /* Every boot_sel event the sequence itself drives stays released. */
    for (auto it = sink.events().cbegin() + 1; it != sink.events().cend(); ++it) {
        if (it->line == 'b') {
            REQUIRE_FALSE(it->level);
        }
    }
}

TEST_CASE("rpi_seq: recovery overrides a previously released manual BOOT_SEL",
          "[REQ-007-08]")
{
    RecordingSink sink;
    /* Manual state: `bootsel normal` released the line before the sequence. */
    sink.set_boot_sel(false);
    REQUIRE(sink.events().size() == 1);

    rpi_seq::State s;
    std::uint32_t now = 500;
    sink.time_ms = now;
    REQUIRE(rpi_seq::start(s, rpi_seq::Kind::Recovery, now, sink));
    /* The sequence asserts BOOT_SEL at its start ... */
    const auto &e = sink.events();
    REQUIRE(e.size() == 3);
    REQUIRE(e[1].line == 'b');
    REQUIRE(e[1].level); /* asserted */
    REQUIRE(e[1].t_ms == 500);
    REQUIRE(e[2].line == 'p');
    REQUIRE(e[2].level);

    run_to_completion(s, sink, now);
    REQUIRE_FALSE(rpi_seq::is_active(s));
    /* ... and releases it at the end (the last event overall). */
    const auto &all = sink.events();
    REQUIRE(all.back().line == 'b');
    REQUIRE_FALSE(all.back().level);
}

TEST_CASE("rpi_seq: latches a start GPIO failure and still runs to completion",
          "[REQ-007-04]")
{
    RecordingSink sink;
    sink.fail_boot_sel = true;
    rpi_seq::State s;
    std::uint32_t now = 0;

    REQUIRE(rpi_seq::start(s, rpi_seq::Kind::Recovery, now, sink));
    REQUIRE(s.gpio_failed);
    REQUIRE(rpi_seq::is_active(s));

    /* Later successful writes do not clear the latched failure. */
    sink.fail_boot_sel = false;
    run_to_completion(s, sink, now);
    REQUIRE_FALSE(rpi_seq::is_active(s));
    REQUIRE(s.phase == rpi_seq::Phase::Done);
    REQUIRE(s.gpio_failed);
    /* The sequence still drove the final safe BOOT_SEL release. */
    REQUIRE(sink.events().back().line == 'b');
    REQUIRE_FALSE(sink.events().back().level);
}

TEST_CASE("rpi_seq: latches a power GPIO failure and continues the phases",
          "[REQ-007-04]")
{
    RecordingSink sink;
    rpi_seq::State s;
    std::uint32_t now = 0;

    REQUIRE(rpi_seq::start(s, rpi_seq::Kind::Restart, now, sink));
    REQUIRE_FALSE(s.gpio_failed);

    sink.fail_pwr = true;
    sink.time_ms = now + 6000;
    rpi_seq::step(s, now + 6000, kTiming, sink);
    REQUIRE(s.gpio_failed);
    REQUIRE(s.phase == rpi_seq::Phase::OffWait);

    sink.fail_pwr = false;
    now += 6000;
    run_to_completion(s, sink, now);
    REQUIRE_FALSE(rpi_seq::is_active(s));
    REQUIRE(s.phase == rpi_seq::Phase::Done);
    REQUIRE(s.gpio_failed);
}

TEST_CASE("rpi_seq: latches a BOOT_SEL release failure at the end of recovery",
          "[REQ-007-03][REQ-007-04]")
{
    RecordingSink sink;
    rpi_seq::State s;
    std::uint32_t now = 0;

    REQUIRE(rpi_seq::start(s, rpi_seq::Kind::Recovery, now, sink));
    sink.time_ms = 6000;
    rpi_seq::step(s, 6000, kTiming, sink);
    REQUIRE(s.phase == rpi_seq::Phase::OffWait);
    sink.time_ms = 8000;
    rpi_seq::step(s, 8000, kTiming, sink);
    REQUIRE(s.phase == rpi_seq::Phase::OnPressHold);
    sink.time_ms = 8400;
    rpi_seq::step(s, 8400, kTiming, sink);
    REQUIRE(s.phase == rpi_seq::Phase::BootSelHold);
    REQUIRE_FALSE(s.gpio_failed);

    sink.fail_boot_sel = true;
    sink.time_ms = 9400;
    rpi_seq::step(s, 9400, kTiming, sink);
    REQUIRE_FALSE(rpi_seq::is_active(s));
    REQUIRE(s.phase == rpi_seq::Phase::Done);
    REQUIRE(s.gpio_failed);
}

TEST_CASE("rpi_seq: a new start clears the latched GPIO failure", "[REQ-007-04]")
{
    RecordingSink sink;
    sink.fail_pwr = true;
    rpi_seq::State s;
    std::uint32_t now = 0;

    REQUIRE(rpi_seq::start(s, rpi_seq::Kind::Restart, now, sink));
    REQUIRE(s.gpio_failed);
    sink.fail_pwr = false;
    run_to_completion(s, sink, now);

    REQUIRE(rpi_seq::start(s, rpi_seq::Kind::Restart, now, sink));
    REQUIRE_FALSE(s.gpio_failed);
}

TEST_CASE("rpi_seq: step is a no-op while idle", "[REQ-007-04]")
{
    RecordingSink sink;
    rpi_seq::State s;
    rpi_seq::step(s, 0, kTiming, sink);
    REQUIRE(sink.events().empty());
    REQUIRE_FALSE(rpi_seq::is_active(s));
}