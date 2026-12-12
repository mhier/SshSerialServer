/* ssh_commands.hpp - exec-command dispatch (SPEC-007, module "ssh_commands").
 *
 * The exec command interface is the only user interface (REQ-005): every
 * action is one `ssh <host> "<command>"` invocation. The parser/dispatch core
 * is ESP-IDF-free (src/ssh_commands_core.hpp, host-tested); commands act
 * through the util::SshChannel abstraction. */
#pragma once

#include <string_view>

#include "util.hpp"

/* Parse and dispatch one exec command; returns the SSH exit status
 * (REQ-005-04): 0 on success, non-zero on failure. An unknown verb prints
 * usage on the stderr-equivalent. */
int ssh_commands_dispatch(std::string_view command, util::SshChannel &ch);

/* The fingerprint of the key that authenticated the current session; set by
 * ssh_server after authentication. The key commands need it for the lockout
 * invariant (REQ-004-06): the session's own key cannot be removed. */
void ssh_commands_set_session_fingerprint(std::string_view fingerprint);

/* A `reboot` command asked for a restart. Dispatch returns so that the exit
 * status and the channel close still reach the client; the ssh_server task
 * restarts the device once the session has been cleaned up (SPEC-007). */
bool ssh_commands_reboot_pending();