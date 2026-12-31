// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* postmortem.hpp - task-watchdog post-mortem record (SPEC-002, module
 * "postmortem").
 *
 * When the task watchdog times out, the IDF panic path reboots the device
 * (CONFIG_ESP_TASK_WDT_PANIC). The watchdog ISR captures a small record in
 * RTC no-init memory (no flash, ISR-safe); the next boot stores it in NVS and
 * `status` presents it. The store is write-once: an already stored record
 * blocks further writes until `status` has presented and cleared it, so
 * repeated crashes do not wear the flash (REQ-002-06). */
#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"

namespace postmortem {

inline constexpr std::size_t kTaskNameLen = 16; /* CONFIG_FREERTOS_MAX_TASK_NAME_LEN */
inline constexpr std::size_t kMaxTasks = 6;     /* starved-task entries recorded */
inline constexpr std::uint32_t kRecordVersion = 1;

/* One task that did not reset the task watchdog in time. */
struct TaskEntry {
    char name[kTaskNameLen]; /* task name, NUL terminated */
    std::uint8_t core_mask;  /* bit 0: CPU 0, bit 1: CPU 1; 0: unknown */
};

/* The record the task-watchdog ISR captures, as stored in NVS and shown by
 * `status` (REQ-002-06, REQ-005-05). Plain data, no constructors: the same
 * layout sits in RTC no-init memory before the reboot. */
struct Record {
    std::uint32_t version;      /* kRecordVersion */
    std::uint32_t uptime_ms;    /* time since boot when the watchdog fired */
    std::uint32_t failed_cores; /* bitmask of cores with timed-out tasks */
    char running_core0[kTaskNameLen]; /* task running on CPU 0 at the timeout */
    char running_core1[kTaskNameLen]; /* task running on CPU 1 at the timeout */
    std::uint8_t task_count;    /* valid entries in tasks */
    TaskEntry tasks[kMaxTasks];
};

} /* namespace postmortem */

/* Boot step, called after NVS initialisation (REQ-002-01): when the previous
 * boot was ended by the task watchdog, store the captured record in NVS,
 * unless a record is already stored (write-once; REQ-002-06). The capture is
 * cleared in all cases so it is never stored twice. */
esp_err_t postmortem_boot();

/* Copy the stored record into out; false when none is stored (also for a
 * record of a different version or length). Does not modify NVS. */
bool postmortem_read(postmortem::Record &out);

/* Erase the stored record; called by `status` after presenting it, so the
 * next watchdog crash stores fresh data (REQ-005-05). */
void postmortem_clear();
