// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* ssh_commands.hpp - exec-command dispatch (SPEC-007, module "ssh_commands").
 *
 * The exec command interface is the only user interface (REQ-005): every
 * action is one `ssh <host> "<command>"` invocation. The parser/dispatch core
 * is ESP-IDF-free (src/ssh_commands_core.hpp, host-tested); commands act
 * through the util::SshChannel abstraction.
 *
 * Commands run in the command slot inside the single SSH task, one at a time
 * (REQ-003-05, SPEC-006). All per-connection state lives in CommandState,
 * which the SSH connection entry owns; the module holds no session state. */
#pragma once

#include <string_view>

#include "rpi_control.hpp"
#include "util.hpp"

/* Per-connection command state (SPEC-007): the RPi sequence a command is
 * waiting for, if any. Static storage in the SSH connection entry, no heap. */
struct CommandState {
    SequenceHandle sequence;       /* stateless view of the single power sequence */
    const char *sequence_kind = nullptr; /* "restart" or "recovery" */
    bool waiting_sequence = false;

    /* Reset to the idle state in place (no large temporary on the SSH task stack). */
    void clear();
};

/* Result of one command step (SPEC-007). reboot_pending travels with the
 * outcome instead of a module global: the SSH event loop restarts the device
 * once the session is released (SPEC-006). */
struct CommandOutcome {
    int exit_status = 0;      /* SSH exit status (REQ-005-04) */
    bool done = false;        /* command finished, reply staged in the channel */
    bool reboot_pending = false;
};

/* Parse and dispatch one exec command for the executing (command-slot)
 * session. session_fingerprint is that session's own authenticated key and
 * feeds the key lockout invariant (REQ-004-06); it is empty for a session
 * without a key. Immediate commands return done = true with the exit status;
 * restart/recovery start the RPi sequence, store its handle in state and
 * return done = false (stepped by ssh_commands_step()). An unknown verb
 * prints usage on the stderr-equivalent. */
CommandOutcome ssh_commands_start(std::string_view command, util::SshChannel &ch,
                                  std::string_view session_fingerprint, CommandState &state);

/* Advance a pending command (poll the RPi sequence handle, check that the
 * client is still there) and return done = true with the reply and exit status
 * when the sequence ends or the client is gone. Called by the SSH event loop
 * on its 10 ms tick; never blocks (REQ-007-04). */
CommandOutcome ssh_commands_step(CommandState &state, util::SshChannel &ch);
