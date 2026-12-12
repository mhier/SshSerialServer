/* ota_scp_sink.hpp - SCP receive session wired to the OTA sink (SPEC-008,
 * module "ota_scp_sink").
 *
 * Drives one wolfSSH SCP receive session inside the session that ran the scp
 * command; it does not outlive that session. Streaming only: every callback
 * chunk goes straight into ota_update (no full-image RAM buffer). */
#pragma once

#include <span>

#include <wolfssh/error.h>
#include <wolfssh/ssh.h>
#include <wolfssh/wolfscp.h>

#include "util.hpp"

/* Drive the SCP receive session for this connection (wolfSSH_accept has
 * already returned WS_SCP_INIT for the `scp -t ...` exec request):
 *   - open: the destination must be /firmware.bin (or firmware.bin); any
 *     other path is rejected with a clear SCP error before any bytes are
 *     written (REQ-006-01), then ota_begin();
 *   - write: ota_write() per receive callback chunk;
 *   - complete: ota_end() -> ota_commit() -> "Update successful; rebooting..."
 *     -> esp_restart() after 500 ms so the client receives the message
 *     (REQ-006-04). The message travels as SSH extended data (stderr) so the
 *     SCP acknowledgement stream stays intact;
 *   - any error: ota_abort(), clear SCP error, the current firmware keeps
 *     running (REQ-006-03, NFR-000-02).
 * Does not return after a successful update (the device reboots). */
void ota_scp_run(WOLFSSH *ssh, util::SshChannel &ch);

/* wolfSSH SCP receive callback entry (WS_CallbackScpRecv), registered by
 * ssh_server on the per-session context; routes the states to ota_update.
 * extern "C" linkage: registered as a C callback. */
extern "C" int ota_scp_sink_recv(WOLFSSH *ssh, int state, const char *basePath,
                                 const char *fileName, int fileMode, word64 mTime,
                                 word64 aTime, word32 totalFileSz, byte *buf,
                                 word32 bufSz, word32 fileOffset, void *ctx);