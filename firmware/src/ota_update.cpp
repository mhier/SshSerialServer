// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* ota_update.cpp - firmware update state machine (header/ota_update.hpp,
 * SPEC-008).
 *
 * Streams an scp upload into the inactive OTA slot with validation, commit,
 * abort and grace-period health marking (D5). Power-loss safe: otadata
 * switches only on commit, so an interrupted upload leaves the old slot
 * selected (REQ-006-04). */
#include "ota_update.hpp"

#include <cstring>

#include "config.hpp"
#include "esp_ota_ops.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "ota";

namespace {

enum class OtaPhase : std::uint8_t {
    Idle,
    Writing,
    Ended,
    Committed,
    Aborted,
};

OtaPhase s_phase = OtaPhase::Idle;
esp_ota_handle_t s_handle = 0;
const esp_partition_t *s_target = nullptr;
std::size_t s_bytes = 0;
std::size_t s_last_progress = 0;
esp_timer_handle_t s_health_timer = nullptr;

constexpr std::size_t kProgressStep = 256 * 1024; /* log every 256 kB (REQ-006-05) */

void health_marking_cb(void *)
{
    s_health_timer = nullptr;
    const esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "image marked valid (health grace period elapsed)");
    } else {
        ESP_LOGE(TAG, "marking image valid failed: %s", esp_err_to_name(err));
    }
}

} /* anonymous namespace */

esp_err_t ota_begin()
{
    if (s_phase != OtaPhase::Idle) {
        ESP_LOGE(TAG, "ota_begin in phase %u", static_cast<unsigned>(s_phase));
        return ESP_ERR_INVALID_STATE;
    }
    /* Always the inactive slot (REQ-006-02): the running image is never
     * overwritten. Sequential writes (SPEC-008): the slot is erased lazily,
     * sector by sector, as the data arrives - no full-slot erase up front,
     * no long blocking erase during the transfer. */
    s_target = esp_ota_get_next_update_partition(nullptr);
    if (s_target == nullptr) {
        ESP_LOGE(TAG, "no inactive OTA slot");
        return ESP_ERR_NOT_FOUND;
    }
    const esp_err_t err =
        esp_ota_begin(s_target, OTA_WITH_SEQUENTIAL_WRITES, &s_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        return err;
    }
    s_phase = OtaPhase::Writing;
    s_bytes = 0;
    s_last_progress = 0;
    ESP_LOGI(TAG, "OTA writing to %s", s_target->label);
    return ESP_OK;
}

esp_err_t ota_write(std::span<const std::uint8_t> data)
{
    if (s_phase != OtaPhase::Writing) {
        return ESP_ERR_INVALID_STATE;
    }
    /* The slot-capacity check rejects a file as soon as the capacity is
     * exceeded, not after the whole transfer (REQ-006-03). */
    if (s_bytes + data.size() > s_target->size) {
        ESP_LOGE(TAG, "image exceeds slot capacity (%u B)",
                 static_cast<unsigned>(s_target->size));
        return ESP_ERR_INVALID_SIZE;
    }
    /* Bounded writes (REQ-006-02): the scp sink passes whatever wolfSSH
     * delivers (up to its 32 kB receive buffer), so a larger chunk is split
     * into one esp_ota_write() per bounded piece. */
    constexpr std::size_t kMaxWrite = 4096;
    for (std::size_t off = 0; off < data.size(); off += kMaxWrite) {
        const std::size_t n =
            (data.size() - off < kMaxWrite) ? (data.size() - off) : kMaxWrite;
        const esp_err_t err = esp_ota_write(s_handle, data.data() + off, n);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
            return err;
        }
        s_bytes += n;
    }
    if (s_bytes - s_last_progress >= kProgressStep) {
        s_last_progress = s_bytes;
        ESP_LOGI(TAG, "OTA progress: %u / %u B", static_cast<unsigned>(s_bytes),
                 static_cast<unsigned>(s_target->size));
    }
    return ESP_OK;
}

esp_err_t ota_end()
{
    if (s_phase != OtaPhase::Writing) {
        return ESP_ERR_INVALID_STATE;
    }
    /* Validates the image: ESP image magic, app descriptor, appended
     * SHA-256 (REQ-006-03). */
    const esp_err_t err = esp_ota_end(s_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end validation failed: %s", esp_err_to_name(err));
        s_phase = OtaPhase::Writing; /* the caller aborts */
        return err;
    }
    s_phase = OtaPhase::Ended;
    ESP_LOGI(TAG, "image validated (%u B)", static_cast<unsigned>(s_bytes));
    return ESP_OK;
}

esp_err_t ota_commit()
{
    if (s_phase != OtaPhase::Ended) {
        return ESP_ERR_INVALID_STATE;
    }
    /* Only after a successful ota_end(); the active slot and otadata are
     * untouched until then (REQ-006-02). */
    const esp_err_t err = esp_ota_set_boot_partition(s_target);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
        return err;
    }
    s_phase = OtaPhase::Committed;
    ESP_LOGI(TAG, "boot partition switched to %s", s_target->label);
    return ESP_OK;
}

void ota_abort()
{
    if (s_phase == OtaPhase::Writing) {
        esp_ota_abort(s_handle);
    }
    s_phase = OtaPhase::Idle; /* reset on every close (client disconnect
                                 mid-transfer is safe, REQ-006-06) */
    s_handle = 0;
    s_target = nullptr;
    s_bytes = 0;
}

const char *ota_state_str()
{
    /* status: ota_state (valid/pending_verify/rollback, REQ-005-05). The
     * running image's own otadata state; "rollback" is reported when the
     * bootloader rolled back onto this image (the failed slot is left in
     * ESP_OTA_IMG_ABORTED/INVALID state by the bootloader). */
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running == nullptr) {
        return "valid";
    }
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    if (esp_ota_get_state_partition(running, &state) != ESP_OK) {
        return "valid";
    }
    if (state == ESP_OTA_IMG_PENDING_VERIFY || state == ESP_OTA_IMG_NEW) {
        return "pending_verify";
    }
    /* Look at the other app slot for a rollback trace. */
    const esp_partition_t *other = esp_ota_get_next_update_partition(running);
    if (other != nullptr) {
        esp_ota_img_states_t other_state = ESP_OTA_IMG_UNDEFINED;
        if (esp_ota_get_state_partition(other, &other_state) == ESP_OK &&
            (other_state == ESP_OTA_IMG_ABORTED || other_state == ESP_OTA_IMG_INVALID)) {
            return "rollback";
        }
    }
    return "valid";
}

const char *ota_running_slot()
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    return (running != nullptr) ? running->label : "?";
}

void ota_schedule_health_marking()
{
    /* REQ-002-05: the image marks itself valid only after the SSH server is
     * listening and the grace period elapsed. Link state is deliberately not
     * a condition (NFR-000-04). */
    if (config::kMarkValidDisable) {
        ESP_LOGW(TAG,
                 "############ health marking DISABLED (test build): the image "
                 "will NOT mark itself valid; the bootloader will roll back ############");
        return;
    }
    if (s_health_timer == nullptr) {
        esp_timer_create_args_t timer_args{};
        timer_args.callback = &health_marking_cb;
        timer_args.name = "ota_health";
        if (esp_timer_create(&timer_args, &s_health_timer) != ESP_OK) {
            ESP_LOGE(TAG, "health timer create failed");
            return;
        }
    }
    esp_timer_start_once(s_health_timer,
                         static_cast<std::uint64_t>(config::kMarkValidGraceMs) * 1000u);
    ESP_LOGI(TAG, "health marking scheduled in %u ms",
             static_cast<unsigned>(config::kMarkValidGraceMs));
}