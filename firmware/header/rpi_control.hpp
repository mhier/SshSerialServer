/* rpi_control.hpp - Raspberry Pi power control (SPEC-009, module
 * "rpi_control").
 *
 * Non-blocking RPi power-button / BOOT_SEL sequences as power cycles
 * (2026-12-12 decision, REQ-007-02/03): hard power-off, wait, power-on. They
 * run in a dedicated low-priority task stepping a pure state machine
 * (src/rpi_seq.hpp) at 10 ms, so the SSH task stays watchdog-fed and
 * disconnect-aware while a sequence runs (REQ-007-04). The safe GPIO states
 * are driven before any other board function is initialised (REQ-007-01). */
#pragma once

#include <cstdint>
#include <optional>

#include "esp_err.h"

/* Value type into the static sequence slot (no heap). The handle is an
 * opaque token: the command-slot connection entry stores it and the SSH event
 * loop polls done()/timed_out()/gpio_failed() on its 10 ms tick (REQ-007-04,
 * SPEC-006). The flags are atomic mirrors of the sequence state: written by
 * the RPi task, read by the SSH task without a barrier. */
class SequenceHandle {
public:
    /* True once the sequence finished (GPIOs back at safe states). */
    bool done() const;
    /* True once the sequence exceeded its bounded maximum duration and was
     * force-stopped. */
    bool timed_out() const;
    /* True when any GPIO write of the sequence failed (including the safe
     * states on timeout); the first failure stays latched until the next
     * sequence starts. The sequence still runs to completion. */
    bool gpio_failed() const;

    SequenceHandle() = default;

private:
    friend std::optional<SequenceHandle> rpi_restart();
    friend std::optional<SequenceHandle> rpi_recovery();
    explicit SequenceHandle(std::uint8_t slot) : slot_(slot) {}
    std::uint8_t slot_ = 0;
};

/* Drive RPI_PWR low (button released) and RPI_BOOT_SEL high (released;
 * asserted = low), then create the task. Runs before any other board function
 * (REQ-007-01). */
esp_err_t rpi_control_init();

/* False when initialisation failed (GPIO config or task creation): the
 * restart/recovery commands answer with an error text instead of notifying a
 * missing task. */
bool rpi_control_ready();

/* Request the restart sequence (power cycle, REQ-007-02); empty if one is
 * already running (only one sequence at a time). */
std::optional<SequenceHandle> rpi_restart();

/* Request the recovery-boot sequence (BOOT_SEL asserted while powering on,
 * REQ-007-03); empty if one is already running. */
std::optional<SequenceHandle> rpi_recovery();

/* Apply the manual BOOT_SEL level immediately (REQ-007-08): true = asserted
 * (drive low), false = released (drive high). No RPI_PWR action and no
 * sequence handle; a runtime-only mirror, so every ESP32 reset releases the
 * line via rpi_control_init(). The caller checks rpi_control_ready() first,
 * as for restart/recovery.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_STATE while a power sequence is
 *         active (the sequence owns BOOT_SEL until it finishes), or a GPIO
 *         error if the line could not be driven. */
esp_err_t rpi_boot_sel_set(bool asserted);

/* Current commanded BOOT_SEL state from the runtime-only mirror (false =
 * released; also false after init). Lock-free read, safe from the SSH task,
 * including while a sequence drives the line. */
bool rpi_boot_sel_asserted();
