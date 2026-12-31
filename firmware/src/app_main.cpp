/* app_main.cpp - boot sequence (SPEC-002, REQ-002-01).
 *
 * Boot step order: RPi control safe states first (REQ-007-01), then NVS +
 * post-mortem store + keyring, LittleFS, host key, network, fan, UART2
 * history reader, SSH server, health marking. The SSH server starts last
 * among the command-serving subsystems so fan_init() and uart_reader_start()
 * have completed before any command can run. Failures of steps 1-4 and 7 are
 * fatal and logged with the ESP-IDF error name (the boot stops with a
 * periodic error log so the device stays diagnosable on UART0); steps 5-6
 * log a warning and continue (the SSH server must stay reachable). Boot
 * diagnostics per REQ-002-04 are emitted on UART0 only. */
#include <cstdarg>
#include <cstdio>

#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "config.hpp"
#include "fan.hpp"
#include "hostkey.hpp"
#include "keyring.hpp"
#include "netif.hpp"
#include "ota_update.hpp"
#include "postmortem.hpp"
#include "rpi_control.hpp"
#include "serial_bridge.hpp"
#include "ssh_server.hpp"

static const char *TAG = "boot";

namespace {

/* Fatal boot failure (steps 1-4 and 7): log with the ESP-IDF error name and stop
 * the boot, keeping the device observable on UART0. No reboot loop: the
 * failures of these steps are configuration/storage failures, not transient
 * ones. */
[[noreturn]] void fatal(const char *step, esp_err_t err)
{
    ESP_LOGE(TAG, "FATAL: %s failed: %s", step, esp_err_to_name(err));
    while (true) {
        ESP_LOGE(TAG, "FATAL: %s failed: %s - boot stopped", step, esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}

void log_littlefs_capacity()
{
    /* Mount result plus the partition capacity. The exact free-space figure
     * is not available: ESP-IDF 5.5 has no statvfs and the VFS-mounted
     * littlefs does not expose its stats (deviation reported in the
     * implementation notes; the only persisted file is the ~240 B host key). */
    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                                           ESP_PARTITION_SUBTYPE_DATA_SPIFFS, NULL);
    if (part != nullptr) {
        ESP_LOGI(TAG, "littlefs: mounted on %s (%u KiB)", part->label,
                 static_cast<unsigned>(part->size / 1024));
    } else {
        ESP_LOGI(TAG, "littlefs: mounted");
    }
}

/* A completely erased partition means a fresh device: initialising it
 * (format once) destroys nothing. A corrupt but non-blank filesystem is
 * never reformatted (REQ-002-03): recovery is a deliberate manual action. */
bool littlefs_partition_erased()
{
    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                                           ESP_PARTITION_SUBTYPE_DATA_SPIFFS, NULL);
    if (part == nullptr) {
        return false;
    }
    std::uint8_t buf[512];
    if (esp_partition_read(part, 0, buf, sizeof(buf)) != ESP_OK) {
        return false;
    }
    for (const std::uint8_t b : buf) {
        if (b != 0xFF) {
            return false;
        }
    }
    return true;
}

} /* anonymous namespace */

extern "C" void app_main()
{
    /* --- Boot diagnostics header (REQ-002-04) -------------------------------- */
    ESP_LOGI(TAG, "ESP32SerialConsole %s (build %s)", config::kVersion, FW_BUILD_DATE);
    ESP_LOGI(TAG, "target: esp32, IDF: %s", esp_get_idf_version());
    ESP_LOGI(TAG, "hostname: %s, ssh port: %u, user: %s", config::kHostname,
             static_cast<unsigned>(config::kSshPort), config::kSshUser);
#if CONFIG_APP_QEMU_TEST
    ESP_LOGW(TAG, "################################################");
    ESP_LOGW(TAG, "### QEMU TEST BUILD: stub serial transport active");
    ESP_LOGW(TAG, "################################################");
#endif
#if CONFIG_APP_MARK_VALID_DISABLE
    ESP_LOGW(TAG, "################################################");
    ESP_LOGW(TAG, "### health marking DISABLED: rollback is forced");
    ESP_LOGW(TAG, "################################################");
#endif

    /* --- RPi control first (REQ-007-01) --------------------------------------
     * Safe GPIO states + task before any other board function. */
    if (rpi_control_init() != ESP_OK) {
        ESP_LOGW(TAG, "rpi_control init failed; restart/recovery unavailable");
    }

    /* --- 1. NVS (erase+retry) + keyring -------------------------------------- */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS init %s; erasing and retrying", esp_err_to_name(err));
        err = nvs_flash_erase();
        if (err == ESP_OK) {
            err = nvs_flash_init();
        }
    }
    if (err != ESP_OK) {
        fatal("nvs_flash_init", err);
    }
    /* A task-watchdog crash of the previous boot is stored in NVS here, in
     * normal context and before anything else touches NVS (REQ-002-06). */
    {
        const esp_err_t pm_err = postmortem_boot();
        if (pm_err != ESP_OK) {
            ESP_LOGW(TAG, "post-mortem store failed (%s); continuing", esp_err_to_name(pm_err));
        }
    }
    err = keyring_init();
    if (err != ESP_OK) {
        fatal("keyring_init", err);
    }

    /* --- 2. LittleFS (REQ-002-03) ---------------------------------------------
     * A blank partition (fresh device) is initialised once; a corrupt
     * non-blank filesystem is never reformatted - the device continues with
     * an in-RAM host key and recovery stays a deliberate manual action. */
    bool fs_mounted = false;
    {
        esp_vfs_littlefs_conf_t conf{};
        conf.base_path = "/littlefs";
        conf.partition_label = "littlefs";
        conf.format_if_mount_failed = littlefs_partition_erased();
        conf.read_only = false;
        conf.dont_mount = false;
        conf.grow_on_mount = false;
        const esp_err_t lfs_err = esp_vfs_littlefs_register(&conf);
        if (lfs_err != ESP_OK) {
            ESP_LOGE(TAG, "littlefs mount failed: %s (continuing with an "
                          "in-RAM host key)", esp_err_to_name(lfs_err));
        } else {
            fs_mounted = true;
        }
    }
    if (fs_mounted) {
        log_littlefs_capacity();
    }

    /* --- 3. Host key ---------------------------------------------------------- */
    err = hostkey_init(fs_mounted);
    if (err != ESP_OK) {
        fatal("hostkey_init", err);
    }
    {
        char fp[util::kFingerprintMaxLen];
        hostkey_fingerprint(fp);
        ESP_LOGI(TAG, "host key fingerprint: %s%s", fp,
                 hostkey_is_persistent() ? "" : " (ephemeral, in-RAM)");
    }

    /* --- 4. Network backend (failure fatal) ---------------------------------- */
    err = netif_backend_init();
    if (err != ESP_OK) {
        fatal("netif_backend_init", err);
    }

    /* --- 5. Fan (warning-only; gated by CONFIG_APP_FAN_ENABLE) ---------------- */
    err = fan_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "fan init failed (%s); fan control unavailable",
                 esp_err_to_name(err));
    }

    /* --- 6. UART2 history reader (warning-only; gated) ------------------------ */
    err = uart_reader_start();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "uart reader start failed (%s); console history unavailable",
                 esp_err_to_name(err));
    }

    /* --- 7. SSH server (failure fatal) ---------------------------------------- */
    err = ssh_server_start();
    if (err != ESP_OK) {
        fatal("ssh_server_start", err);
    }

    /* --- 8. Rollback grace / health marking (REQ-002-05) ---------------------- */
    ota_schedule_health_marking();

    /* --- Boot diagnostics footer (REQ-002-04) --------------------------------- */
    ESP_LOGI(TAG, "authorized keys: %u (all equal; origins per key in 'key list')",
             static_cast<unsigned>(keyring_count()));
    {
        const FanSetting setting = fan_setting();
        ESP_LOGI(TAG, "fan setting: %s duty %u%% / setpoint %d RPM (%s)",
                 setting.mode == FanMode::Closed ? "closed" : "open",
                 static_cast<unsigned>(setting.duty_pct),
                 static_cast<int>(setting.setpoint_rpm),
                 setting.source == FanSettingSource::Nvs ? "nvs" : "default");
    }
    ESP_LOGI(TAG, "free heap after init: %u",
             static_cast<unsigned>(esp_get_free_heap_size()));
    ESP_LOGI(TAG, "boot complete");
}