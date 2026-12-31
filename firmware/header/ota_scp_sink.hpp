// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* ota_scp_sink.hpp - SCP receive session wired to the OTA sink (SPEC-008,
 * module "ota_scp_sink").
 *
 * Drives one wolfSSH SCP receive session in the command slot, stepped
 * non-blockingly by the SSH event loop (SPEC-006); it does not outlive that
 * session. Streaming only: every callback chunk goes straight into ota_update
 * (no full-image RAM buffer). */
#pragma once

#include <cstdint>

#include <wolfssh/error.h>
#include <wolfssh/ssh.h>
#include <wolfssh/wolfscp.h>

/* Progress of the SCP receive session (SPEC-008). */
enum class ScpStep : std::uint8_t {
    Running,   /* transfer in progress, step again */
    Committed, /* image validated, committed and announced; reboot pending */
    Failed,    /* transfer aborted; ota_update already released the slot */
};

/* Start a new SCP receive session in the command slot (resets the committed
 * flag); called when the scp request is admitted. */
void ota_scp_begin();

/* One non-blocking step of the SCP receive session, called by the SSH event
 * loop while the session is active. Each step runs the receive side once and
 * interprets the want states; the committed flag is checked after every step,
 * so a peer closing right after the transfer cannot abort an already
 * committed update (REQ-006-04).
 *
 * The callbacks do the work:
 *   - open: the destination must be /firmware.bin (or firmware.bin); any
 *     other path is rejected with a clear SCP error before any bytes are
 *     written (REQ-006-01), then ota_begin();
 *   - write: ota_write() per receive callback chunk;
 *   - complete: ota_end() -> on success ota_commit() -> "Update successful;
 *     rebooting..." staged on the session's stderr (SSH extended data, so the
 *     SCP acknowledgement stream stays intact) and Committed returned. The
 *     caller sends the exit status, closes the channel and sets the
 *     command-slot entry's reboot_pending flag: without the exit status the
 *     scp client waits for the connection to die, and the reboot kills the
 *     guest before the TCP close reaches it (the `reboot` command pattern,
 *     SPEC-007); the SSH event loop restarts the device after the cleanup;
 *   - any error (short file, wrong magic, SHA mismatch, write error, capacity
 *     exceeded): ota_abort(), clear SCP error, the current firmware keeps
 *     running (REQ-006-03, NFR-000-02); Failed is returned. */
ScpStep ota_scp_step(WOLFSSH &ssh);

/* Abort a session that ended without an SCP result (client disconnect or the
 * idle timeout, REQ-006-06): ota_abort() releases the OTA slot and the device
 * stays fully operational. */
void ota_scp_abort();

/* wolfSSH SCP receive callback entry (WS_CallbackScpRecv), registered by
 * ssh_server on the per-connection context; routes the states to ota_update.
 * ctx is the session's SshChannel, used to stage the announcement on stderr.
 * extern "C" linkage: registered as a C callback. */
extern "C" int ota_scp_sink_recv(WOLFSSH *ssh, int state, const char *basePath,
                                 const char *fileName, int fileMode, word64 mTime,
                                 word64 aTime, word32 totalFileSz, byte *buf,
                                 word32 bufSz, word32 fileOffset, void *ctx);
