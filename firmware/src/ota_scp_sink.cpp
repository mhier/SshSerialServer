/* ota_scp_sink.cpp - SCP receive session wired to the OTA sink
 * (header/ota_scp_sink.hpp, SPEC-008).
 *
 * Streaming only: every wolfSSH SCP receive callback chunk goes straight
 * into ota_update - no full-image RAM buffer, no file on LittleFS (D4,
 * NFR-000-06). The destination is validated before the first byte is written
 * (REQ-006-01). Error path: ota_abort() + a clear SCP error; the current
 * firmware keeps running (REQ-006-03, NFR-000-02). */
#include "ota_scp_sink.hpp"

#include <cstring>
#include <span>

#include "esp_log.h"
#include "esp_task_wdt.h"

#include "ota_update.hpp"

static const char *TAG = "scp-ota";

/* The documented destination (REQ-006-01). The OpenSSH scp client passes the
 * full target path as the `scp -t` argument and the base name in the C
 * record; both accepted spellings are handled in the NEW_FILE check. */
constexpr const char *kFirmwareName = "firmware.bin";

/* Same idle bound as the ssh_server accept loops (~120 s without a byte;
 * each retry follows the 1 s socket receive timeout). */
constexpr int kScpIdleRetries = 120;

/* Set by the FILE_DONE handler once esp_ota_end() + esp_ota_set_boot_partition()
 * succeeded: the image is committed and the device reboots into it, whatever
 * the SCP return code says afterwards (the peer's channel close surfaces as
 * WS_FATAL_ERROR; REQ-006-03/04). */
static bool s_committed = false;

extern "C" int ota_scp_sink_recv(WOLFSSH *ssh, int state, const char *basePath,
                                 const char *fileName, int fileMode, word64 mTime, word64 aTime,
                                 word32 totalFileSz, byte *buf, word32 bufSz, word32 fileOffset,
                                 void *ctx)
{
    (void)fileMode;
    (void)mTime;
    (void)aTime;
    (void)totalFileSz;
    (void)fileOffset;
    (void)ctx;

    /* The transfer runs inside the blocking wolfSSH accept of ota_scp_run();
     * feed the task watchdog on every state so a long transfer never trips
     * it (REQ-002-06). */
    esp_task_wdt_reset();

    switch (state) {
    case WOLFSSH_SCP_NEW_REQUEST:
        /* Transfer started; nothing to do until the file header arrives. */
        return WS_SCP_CONTINUE;

    case WOLFSSH_SCP_NEW_FILE: {
        /* Destination validation before any bytes are written
         * (REQ-006-01): only /firmware.bin (also firmware.bin). */
        const bool name_ok =
            fileName != nullptr && std::strcmp(fileName, kFirmwareName) == 0;
        const bool path_ok =
            basePath == nullptr || basePath[0] == '\0' ||
            std::strcmp(basePath, "/firmware.bin") == 0 ||
            std::strcmp(basePath, "firmware.bin") == 0 ||
            std::strcmp(basePath, "/") == 0;
        if (!name_ok || !path_ok) {
            ESP_LOGW(TAG, "scp destination rejected: '%s' '%s'",
                     basePath != nullptr ? basePath : "(null)",
                     fileName != nullptr ? fileName : "(null)");
            wolfSSH_SetScpErrorMsg(ssh, "only /firmware.bin is accepted");
            return WS_SCP_ABORT;
        }
        if (ota_begin() != ESP_OK) {
            wolfSSH_SetScpErrorMsg(ssh, "no inactive OTA slot available");
            return WS_SCP_ABORT;
        }
        ESP_LOGI(TAG, "scp receiving %s", kFirmwareName);
        return WS_SCP_CONTINUE;
    }

    case WOLFSSH_SCP_FILE_PART: {
        if (bufSz == 0) {
            return WS_SCP_CONTINUE;
        }
        const esp_err_t werr = ota_write(std::span<const std::uint8_t>(buf, bufSz));
        if (werr != ESP_OK) {
            ESP_LOGE(TAG, "OTA write failed at offset %u",
                     static_cast<unsigned>(fileOffset));
            wolfSSH_SetScpErrorMsg(ssh, werr == ESP_ERR_INVALID_SIZE
                                          ? "image exceeds the OTA slot capacity"
                                          : "firmware write failed");
            ota_abort();
            return WS_SCP_ABORT;
        }
        return WS_SCP_CONTINUE;
    }

    case WOLFSSH_SCP_FILE_DONE: {
        /* Validate, then commit; only then is the SCP reply a success
         * (REQ-006-03). */
        if (ota_end() != ESP_OK) {
            ESP_LOGE(TAG, "image validation failed");
            wolfSSH_SetScpErrorMsg(ssh, "image validation failed");
            ota_abort();
            return WS_SCP_ABORT;
        }
        if (ota_commit() != ESP_OK) {
            ESP_LOGE(TAG, "boot partition switch failed");
            wolfSSH_SetScpErrorMsg(ssh, "boot partition switch failed");
            ota_abort();
            return WS_SCP_ABORT;
        }
        /* Committed: the reboot decision in ota_scp_run() is based on this
         * flag, not on the SCP return code (REQ-006-03/04). */
        s_committed = true;
        /* Announce the reboot before the channel closes (REQ-006-04). Sent
         * as SSH extended data (the stderr stream) so the SCP
         * acknowledgement stream stays intact - injected channel data would
         * be parsed as a protocol error by the scp client. */
        static const char msg[] = "Update successful; rebooting...\n";
        wolfSSH_extended_data_send(ssh, reinterpret_cast<byte *>(const_cast<char *>(msg)),
                                   static_cast<word32>(std::strlen(msg)));
        return WS_SCP_CONTINUE;
    }

    case WOLFSSH_SCP_NEW_DIR:
    case WOLFSSH_SCP_END_DIR:
        wolfSSH_SetScpErrorMsg(ssh, "directories are not supported");
        return WS_SCP_ABORT;

    default:
        ESP_LOGE(TAG, "unexpected scp state %d", state);
        return WS_SCP_ABORT;
    }
}

/* wolfSSH_accept() reports a socket timeout as WS_FATAL_ERROR with the want
 * state in wolfSSH_get_error() (and clears it for the retry). */
static bool scp_accept_want_more(WOLFSSH *ssh, int r)
{
    if (r == WS_WANT_READ || r == WS_WANT_WRITE) {
        return true;
    }
    if (r != WS_FATAL_ERROR) {
        return false;
    }
    const int err = wolfSSH_get_error(ssh);
    return err == WS_WANT_READ || err == WS_WANT_WRITE;
}

bool ota_scp_run(WOLFSSH *ssh, util::SshChannel &ch)
{
    (void)ch;
    /* Drive the SCP receive session: this second wolfSSH_accept runs the
     * sink to completion (DoScpRequest), invoking ota_scp_sink_recv per
     * state. With the 1 s socket receive timeout a stalled peer reports the
     * want state instead of blocking forever; retry while feeding the
     * watchdog, bounded (REQ-002-06). A client disconnect mid-transfer
     * surfaces as an error here; ota_abort() releases the slot and the
     * device stays fully operational (REQ-006-06). */
    s_committed = false;
    int r = WS_SUCCESS;
    int idle_retries = 0;
    while (true) {
        r = wolfSSH_accept(ssh);
        /* Check the commit after every accept return: the peer may close the
         * channel right after the transfer, which surfaces as an error and
         * must not abort an already committed update (REQ-006-04). */
        if (s_committed) {
            break;
        }
        if (!scp_accept_want_more(ssh, r)) {
            break;
        }
        esp_task_wdt_reset();
        if (++idle_retries >= kScpIdleRetries) {
            ESP_LOGW(TAG, "peer idle during the scp session; giving up");
            break;
        }
    }

    if (!s_committed) {
        if (r != WS_SCP_COMPLETE && r != WS_SUCCESS) {
            ESP_LOGW(TAG, "scp session ended: %d", r);
        }
        ota_abort();
        return false;
    }

    /* Success path: the image is committed and the reboot was announced to
     * the client (extended data, flushed with the FILE_DONE handler). The
     * caller releases the client through the SSH protocol (exit status) and
     * the ssh_server task restarts the device after the cleanup (REQ-006-04,
     * the `reboot` command pattern). The new image is pending-verify until
     * its grace period elapses (REQ-002-05). */
    ESP_LOGI(TAG, "update committed; the session closes, then the device reboots");
    return true;
}