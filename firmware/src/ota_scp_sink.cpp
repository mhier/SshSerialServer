// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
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
#include "util.hpp"

static const char *TAG = "scp-ota";

/* The documented destination (REQ-006-01). The OpenSSH scp client passes the
 * full target path as the `scp -t` argument and the base name in the C
 * record; both accepted spellings are handled in the NEW_FILE check. */
constexpr const char *kFirmwareName = "firmware.bin";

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

    /* Feed the task watchdog on every state so a long transfer never trips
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
        /* Committed: the reboot decision in ota_scp_step() is based on this
         * flag, not on the SCP return code (REQ-006-03/04). */
        s_committed = true;
        /* Announce the reboot before the channel closes (REQ-006-04). Staged
         * on the stderr stream (SSH extended data) so the SCP acknowledgement
         * stream stays intact - injected channel data would be parsed as a
         * protocol error by the scp client; the event loop drains it before
         * the exit status. */
        if (ctx != nullptr) {
            static_cast<util::SshChannel *>(ctx)->write_stderr(
                "Update successful; rebooting...\n");
        }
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

void ota_scp_begin()
{
    s_committed = false;
}

ScpStep ota_scp_step(WOLFSSH &ssh)
{
    /* One receive pass on the non-blocking session: wolfSSH_SCP_accept() is
     * the re-entry point of the SCP sink (the same DoScpRequest() that
     * wolfSSH_accept() runs after WS_SCP_INIT) and reports the want states
     * instead of blocking. */
    const int r = wolfSSH_SCP_accept(&ssh);

    /* Check the commit after every step: the peer may close the channel
     * right after the transfer, which surfaces as an error and must not abort
     * an already committed update (REQ-006-04). */
    if (s_committed) {
        ESP_LOGI(TAG, "update committed; the session closes, then the device reboots");
        return ScpStep::Committed;
    }

    switch (r) {
    case WS_WANT_READ:
    case WS_WANT_WRITE:
        return ScpStep::Running;
    case WS_FATAL_ERROR: {
        const int err = wolfSSH_get_error(&ssh);
        if (err == WS_WANT_READ || err == WS_WANT_WRITE || err == WS_AUTH_PENDING) {
            return ScpStep::Running;
        }
        break;
    }
    case WS_SCP_COMPLETE:
    case WS_SUCCESS:
        /* The transfer ended without a commit: the peer closed early or the
         * file was never completed. */
        ESP_LOGW(TAG, "scp session ended without a committed image");
        break;
    default:
        ESP_LOGW(TAG, "scp session ended: %d", r);
        break;
    }

    /* A client disconnect mid-transfer or an aborted transfer: release the
     * OTA slot and leave a parallel console bridge session unaffected
     * (REQ-006-06). */
    ota_abort();
    return ScpStep::Failed;
}

void ota_scp_abort()
{
    ota_abort();
}
