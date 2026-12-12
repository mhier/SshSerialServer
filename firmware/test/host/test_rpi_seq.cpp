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
    void set_pwr(bool pressed) override { events_.push_back({t_, 'p', pressed}); }
    void set_boot_sel(bool asserted) override { events_.push_back({t_, 'b', asserted}); }
    const std::vector<Event> &events() const { return events_; }
    std::uint32_t t_ = 0;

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
        sink.t_ = now;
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
    sink.t_ = now + 5990;
    rpi_seq::step(s, now + 5990, kTiming, sink);
    REQUIRE(s.phase == rpi_seq::Phase::HardOffHold);
    sink.t_ = now + 6000;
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

TEST_CASE("rpi_seq: step is a no-op while idle", "[REQ-007-04]")
{
    RecordingSink sink;
    rpi_seq::State s;
    rpi_seq::step(s, 0, kTiming, sink);
    REQUIRE(sink.events().empty());
    REQUIRE_FALSE(rpi_seq::is_active(s));
}