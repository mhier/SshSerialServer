// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* ssh_help.hpp - banner and generated help text (SPEC-007, module "ssh_help").
 *
 * The single help text (REQ-005-01/06) is generated from the command table,
 * which centralises the help entries only; parsing and dispatch are separate
 * and must be kept synchronised manually with the table. The text goes into
 * the session's output staging buffer (SPEC-006). */
#pragma once

#include <cstdint>
#include <string_view>

#include "util.hpp"

/* Everything the help text needs about the current device/session. The
 * string_view members are length-delimited; they need not be NUL-terminated
 * and only ip may be empty. */
struct HelpContext {
    std::string_view hostname;
    std::string_view version;
    std::string_view ip; /* may be empty while no address is held */
    std::uint16_t port;
    std::string_view user;
    /* Set when the client holds a PTY (shell request): its terminal is in
     * raw mode and needs CRLF line endings (see ssh_help_render). */
    bool crlf = false;
};

/* Render banner + help text (including the `console kill` line) + the exact
 * scp line for the current port/user/hostname + the host-key verification
 * hint (REQ-005-06). The text is streamed in bounded chunks directly into the
 * channel's output staging buffer, capped at 1791 bytes before PTY CRLF
 * expansion (SPEC-007). */
void ssh_help_render(util::SshChannel &ch, const HelpContext &ctx);