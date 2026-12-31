// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* ota_update.hpp - firmware update state machine (SPEC-008, module
 * "ota_update").
 *
 * Holds the esp_ota lifecycle (IDLE -> WRITING -> ENDED -> COMMITTED or
 * ABORTED); entered on the first SCP file-open, reset on every close. The
 * payload streams into the inactive slot - no full-image RAM buffer, no file
 * on LittleFS (D4). */
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "esp_err.h"

/* esp_ota_get_next_update_partition() (always the inactive slot, REQ-006-02)
 * + esp_ota_begin() sized to the slot capacity; IDLE -> WRITING. */
esp_err_t ota_begin();

/* Splits a span of any size into bounded esp_ota_write() calls (<= 4096 B
 * each, bounded writes, REQ-006-02). The slot-capacity check rejects a file
 * as soon as the capacity is exceeded, not after the whole transfer
 * (REQ-006-03); progress is logged every 256 kB (REQ-006-05). */
esp_err_t ota_write(std::span<const std::uint8_t> data);

/* esp_ota_end() validates the image (magic, app descriptor, appended
 * SHA-256; REQ-006-03). */
esp_err_t ota_end();

/* esp_ota_set_boot_partition(); only after a successful ota_end(); the active
 * slot and otadata are untouched until then (REQ-006-02). */
esp_err_t ota_commit();

/* esp_ota_abort(); safe from any WRITING state (client disconnect
 * mid-transfer, REQ-006-06). */
void ota_abort();

/* Maps to `status: ota_state` (valid/pending_verify/rollback, REQ-005-05). */
const char *ota_state_str();

/* Label of the running partition (`status: ota_slot`, REQ-005-05). */
const char *ota_running_slot();

/* Arm the esp_timer one-shot CONFIG_APP_MARK_VALID_GRACE_MS after SSH is
 * listening; the callback calls esp_ota_mark_app_valid_cancel_rollback().
 * Link state is deliberately not a condition (REQ-002-05, NFR-000-04). With
 * CONFIG_APP_MARK_VALID_DISABLE=y the marking is skipped and the state is
 * logged loudly at boot (test-only). */
void ota_schedule_health_marking();