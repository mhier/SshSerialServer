// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* rpi_seq.hpp - pure RPi power-cycle state machine (SPEC-009, host-tested).
 *
 * The state machine over an injected clock and an injected GPIO event sink;
 * no ESP-IDF types. The rpi_control module (src/rpi_control.cpp) drives the
 * real GPIOs and the 10 ms task pacing through it; the host unit tests
 * (SPEC-012) verify the transition and timing vectors on a fake clock. */
#pragma once

#include <cstdint>

namespace rpi_seq {

enum class Kind : std::uint8_t {
    Restart,  /* power cycle (REQ-007-02) */
    Recovery, /* power cycle with BOOT_SEL asserted at power-on (REQ-007-03) */
};

enum class Phase : std::uint8_t {
    Idle,         /* no sequence running */
    HardOffHold,  /* RPI_PWR pressed: hard power-off hold */
    OffWait,      /* released, waiting for the rails to drop */
    OnPressHold,  /* RPI_PWR pressed again: the power-on press */
    Settle,       /* restart: wait after the power-on press */
    BootSelHold,  /* recovery: BOOT_SEL held after the power release */
    Done,         /* finished; GPIOs at the safe states */
};

struct Timing {
    std::uint32_t hard_off_hold_ms; /* ~5 s hold = hardwired hard power-off */
    std::uint32_t off_wait_ms;      /* rails drop */
    std::uint32_t on_press_ms;      /* short press powers the Pi back on */
    std::uint32_t settle_ms;
    std::uint32_t boot_sel_hold_ms;
};

/* GPIO event sink: one method per line, implemented by the module over the
 * GPIO driver and by the tests over a fake (SPEC-012). */
class GpioSink {
public:
    virtual ~GpioSink() = default;
    /* true = button pressed (drive high; the board supplies the pull-up);
     * false when the line could not be driven (the implementing sink logs
     * the failure). */
    virtual bool set_pwr(bool pressed) = 0;
    /* true = BOOT_SEL asserted (drive low; idle is driven high); false when
     * the line could not be driven (the implementing sink logs the
     * failure). */
    virtual bool set_boot_sel(bool asserted) = 0;
};

struct State {
    Kind kind = Kind::Restart;
    Phase phase = Phase::Idle;
    std::uint32_t phase_start_ms = 0;
    bool active = false;
    bool gpio_failed = false; /* first drive failure latched until restart */
};

inline bool is_active(const State &s)
{
    return s.active;
}

/* Latch a sink result: the first failure sticks for the rest of this
 * sequence; later successful writes do not clear it. */
inline void latch_gpio_result(State &s, bool ok)
{
    if (!ok) {
        s.gpio_failed = true;
    }
}

/* Start a sequence. Returns false when one is already running (the
 * single-sequence guard, SPEC-012). Drives the safe initial states:
 * restart ensures BOOT_SEL released, recovery asserts it; the power button
 * is pressed for the hard power-off hold. */
inline bool start(State &s, Kind kind, std::uint32_t now_ms, GpioSink &sink)
{
    if (s.active) {
        return false;
    }
    s.kind = kind;
    s.phase = Phase::HardOffHold;
    s.phase_start_ms = now_ms;
    s.active = true;
    s.gpio_failed = false;
    /* 1. ensure the BOOT_SEL state for this sequence ... */
    latch_gpio_result(s, sink.set_boot_sel(kind == Kind::Recovery));
    /* ... then press the power button for the hard power-off hold. */
    latch_gpio_result(s, sink.set_pwr(true));
    return true;
}

/* Advance the state machine; call every 10 ms while active. Every transition
 * drives the sink (the module logs it with a timestamp on UART0). */
inline void step(State &s, std::uint32_t now_ms, const Timing &t, GpioSink &sink)
{
    if (!s.active) {
        return;
    }
    const std::uint32_t elapsed = now_ms - s.phase_start_ms;
    auto advance = [&](Phase next) {
        s.phase = next;
        s.phase_start_ms = now_ms;
    };

    switch (s.phase) {
    case Phase::HardOffHold:
        if (elapsed >= t.hard_off_hold_ms) {
            latch_gpio_result(s, sink.set_pwr(false)); /* release; the rails drop */
            advance(Phase::OffWait);
        }
        break;
    case Phase::OffWait:
        if (elapsed >= t.off_wait_ms) {
            latch_gpio_result(s, sink.set_pwr(true)); /* the power-on press */
            advance(Phase::OnPressHold);
        }
        break;
    case Phase::OnPressHold:
        if (elapsed >= t.on_press_ms) {
            latch_gpio_result(s, sink.set_pwr(false)); /* release the power button */
            advance(s.kind == Kind::Recovery ? Phase::BootSelHold : Phase::Settle);
        }
        break;
    case Phase::Settle:
        if (elapsed >= t.settle_ms) {
            advance(Phase::Done);
            s.active = false;
        }
        break;
    case Phase::BootSelHold:
        if (elapsed >= t.boot_sel_hold_ms) {
            /* release BOOT_SEL after the power release */
            latch_gpio_result(s, sink.set_boot_sel(false));
            advance(Phase::Done);
            s.active = false;
        }
        break;
    case Phase::Idle:
    case Phase::Done:
        break;
    }
}

} /* namespace rpi_seq */