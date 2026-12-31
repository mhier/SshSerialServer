// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* postmortem.cpp - task-watchdog post-mortem capture and NVS store
 * (header/postmortem.hpp, SPEC-002).
 *
 * Two halves around the panic reboot:
 *  - esp_task_wdt_isr_user_handler() runs in the task-watchdog ISR right
 *    before IDF panics: it records the uptime, the failing tasks and the
 *    running tasks in RTC no-init memory (ISR-safe: no log, no NVS, no lock).
 *  - postmortem_boot() runs on the next boot in normal context and copies the
 *    capture into NVS, only when no record is stored yet (REQ-002-06). NVS
 *    cannot be written from the ISR; the record rides across the reboot in
 *    RTC memory instead. */
#include "postmortem.hpp"

#include <atomic>
#include <cstring>

#include "config.hpp"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

static const char *TAG = "postmortem";

namespace {

/* Written last by the ISR: a capture interrupted by a power loss fails the
 * check instead of being stored half-written. */
constexpr std::uint32_t kMagic = 0x504D5754; /* "PMWT" */
constexpr const char *kKey = "record";

/* Survives the panic reboot; not initialised at boot. After a power-on the
 * memory holds garbage, which the magic rejects. */
struct Capture {
    std::uint32_t magic;
    postmortem::Record record;
};
RTC_NOINIT_ATTR Capture s_capture;

/* RAII wrapper for the NVS handle (SPEC-000: NVS handles are wrapped and
 * closed when unused, REQ-002-02). */
class NvsNamespace {
public:
    static NvsNamespace open(const char *ns, nvs_open_mode_t mode)
    {
        nvs_handle_t handle = 0;
        if (nvs_open(ns, mode, &handle) != ESP_OK) {
            return NvsNamespace(0);
        }
        return NvsNamespace(handle);
    }
    ~NvsNamespace() { close(); }
    NvsNamespace(const NvsNamespace &) = delete;
    NvsNamespace &operator=(const NvsNamespace &) = delete;
    NvsNamespace(NvsNamespace &&other) noexcept : handle_(other.handle_) { other.handle_ = 0; }

    bool valid() const { return handle_ != 0; }
    nvs_handle_t handle() const { return handle_; }
    void close()
    {
        if (handle_ != 0) {
            nvs_close(handle_);
            handle_ = 0;
        }
    }

private:
    explicit NvsNamespace(nvs_handle_t handle) : handle_(handle) {}
    nvs_handle_t handle_;
};

void copy_name(char out[postmortem::kTaskNameLen], const char *name)
{
    std::size_t i = 0;
    if (name != nullptr) {
        for (; i + 1 < postmortem::kTaskNameLen && name[i] != '\0'; ++i) {
            out[i] = name[i];
        }
    }
    out[i] = '\0';
}

/* The IDF message handler appends " (CPU 0)", " (CPU 1)" or " (CPU 0/1)" to
 * each task name. */
std::uint8_t parse_core_mask(const char *suffix)
{
    const char *cpu = std::strstr(suffix, "CPU ");
    if (cpu == nullptr) {
        return 0;
    }
    cpu += 4;
    if (cpu[0] == '0' && cpu[1] == '/' && cpu[2] == '1') {
        return 3;
    }
    if (cpu[0] == '0') {
        return 1;
    }
    if (cpu[0] == '1') {
        return 2;
    }
    return 0;
}

/* State of the message parser: esp_task_wdt_print_triggered_tasks() sends the
 * caption, then per failing task a "\n - " separator, the name and the CPU
 * suffix. */
enum class Phase : std::uint8_t {
    Caption,
    Separator,
    Name,
    CpuSuffix,
};

struct MessageState {
    Phase phase;
    std::uint8_t stored; /* number of complete entries stored so far */
};

void capture_message(void *opaque, const char *message)
{
    auto *state = static_cast<MessageState *>(opaque);
    postmortem::Record &record = s_capture.record;
    switch (state->phase) {
    case Phase::Caption:
        state->phase = Phase::Separator;
        break;
    case Phase::Separator:
        state->phase = Phase::Name;
        break;
    case Phase::Name:
        if (state->stored < postmortem::kMaxTasks) {
            copy_name(record.tasks[state->stored].name, message);
        }
        state->phase = Phase::CpuSuffix;
        break;
    case Phase::CpuSuffix:
        if (state->stored < postmortem::kMaxTasks) {
            record.tasks[state->stored].core_mask = parse_core_mask(message);
            ++state->stored;
        }
        state->phase = Phase::Separator;
        break;
    }
}

esp_err_t store_record(const postmortem::Record &record)
{
    NvsNamespace ns = NvsNamespace::open(config::kPostmortemNamespace, NVS_READWRITE);
    if (!ns.valid()) {
        return ESP_FAIL;
    }
    esp_err_t err = nvs_set_blob(ns.handle(), kKey, &record, sizeof(record));
    if (err == ESP_OK) {
        err = nvs_commit(ns.handle());
    }
    return err;
}

} /* anonymous namespace */

extern "C" void esp_task_wdt_isr_user_handler(void)
{
    /* Runs in the task-watchdog ISR just before the panic: ISR-safe data
     * only, no logging, no NVS, no locks. The magic goes in last. */
    postmortem::Record &record = s_capture.record;
    std::memset(&record, 0, sizeof(record));
    record.version = postmortem::kRecordVersion;
    record.uptime_ms = static_cast<std::uint32_t>(xTaskGetTickCountFromISR()) * portTICK_PERIOD_MS;
    for (BaseType_t core = 0; core < portNUM_PROCESSORS; ++core) {
        const TaskHandle_t task = xTaskGetCurrentTaskHandleForCore(core);
        const char *name = (task != nullptr) ? pcTaskGetName(task) : "";
        copy_name(core == 0 ? record.running_core0 : record.running_core1, name);
    }
    MessageState state = {Phase::Caption, 0};
    int cpus_fail = 0;
    if (esp_task_wdt_print_triggered_tasks(&capture_message, &state, &cpus_fail) == ESP_OK) {
        record.failed_cores = static_cast<std::uint32_t>(cpus_fail);
        record.task_count = state.stored;
    }
    std::atomic_thread_fence(std::memory_order_release);
    s_capture.magic = kMagic;
}

esp_err_t postmortem_boot()
{
    if (s_capture.magic != kMagic) {
        return ESP_OK;
    }
    if (s_capture.record.version != postmortem::kRecordVersion) {
        s_capture.magic = 0;
        return ESP_OK;
    }

    esp_err_t result = ESP_OK;
    postmortem::Record stored = {};
    if (postmortem_read(stored)) {
        /* Write-once (REQ-002-06): a stored record waits for its `status`
         * presentation; consecutive crashes write no flash. */
        ESP_LOGI(TAG, "task-watchdog capture discarded: a post-mortem record is already stored");
    } else {
        result = store_record(s_capture.record);
        if (result == ESP_OK) {
            ESP_LOGW(TAG, "task-watchdog capture stored for `status` (uptime %u s)",
                     static_cast<unsigned>(s_capture.record.uptime_ms / 1000));
        } else {
            ESP_LOGE(TAG, "post-mortem store failed: %s", esp_err_to_name(result));
        }
    }
    s_capture.magic = 0; /* handled: never stored twice */
    return result;
}

bool postmortem_read(postmortem::Record &out)
{
    NvsNamespace ns = NvsNamespace::open(config::kPostmortemNamespace, NVS_READONLY);
    if (!ns.valid()) {
        return false; /* namespace absent: nothing stored yet */
    }
    std::size_t len = sizeof(out);
    const esp_err_t err = nvs_get_blob(ns.handle(), kKey, &out, &len);
    return err == ESP_OK && len == sizeof(out) && out.version == postmortem::kRecordVersion;
}

void postmortem_clear()
{
    NvsNamespace ns = NvsNamespace::open(config::kPostmortemNamespace, NVS_READWRITE);
    if (!ns.valid()) {
        return;
    }
    const esp_err_t err = nvs_erase_key(ns.handle(), kKey);
    if (err == ESP_OK) {
        const esp_err_t commit = nvs_commit(ns.handle());
        if (commit != ESP_OK) {
            ESP_LOGW(TAG, "post-mortem erase commit failed: %s", esp_err_to_name(commit));
        }
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "post-mortem erase failed: %s", esp_err_to_name(err));
    }
}
