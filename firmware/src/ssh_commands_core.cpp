// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* ssh_commands_core.cpp - implementation of the pure command parser
 * (ssh_commands_core.hpp). Host-tested (SPEC-012); no ESP-IDF. */
#include "ssh_commands_core.hpp"

#include <limits>

#include "util.hpp"

namespace cmd_core {
namespace {

constexpr std::size_t kMaxTokens = 8;

} /* anonymous namespace */

const CommandDoc kCommandTable[] = {
    {Verb::Console, "console | serial",
     "connect to the Raspberry-Pi serial console (or run ssh without a command)", 30},
    {Verb::Console, "console kill", "terminate an active console session (one console session at a time)", 30},
    {Verb::Restart, "restart", "restart the Raspberry Pi", 30},
    {Verb::Recovery, "recovery", "restart the Raspberry Pi into recovery", 30},
    {Verb::BootSel, "bootsel recovery|normal", "assert/release BOOT_SEL without rebooting the Pi", 30},
    {Verb::Status, "status", "status (fan, network, version)", 30},
    {Verb::Fan, "fan [<rpm>|auto [<rpm>]]", "show/set closed-loop RPM setpoint (persisted)", 31},
    {Verb::Fan, "fan duty <pct> | open [<pct>]", "show/set open-loop fixed duty (persisted)", 33},
    {Verb::Fan, "fan on | off", "enable from stored setting / stop drive (off: runtime only)", 31},
    {Verb::Key, "key list|add|remove|clear", "manage authorized SSH keys", 30},
    {Verb::Hostkey, "hostkey fp|regen", "show/rotate the SSH host key", 30},
    {Verb::Reboot, "reboot", "reboot this device", 30},
    {Verb::Exit, "exit | quit", "close the session", 30},
    {Verb::Help, "help", "this text", 30},
};
const std::size_t kCommandTableLen = sizeof(kCommandTable) / sizeof(kCommandTable[0]);

namespace {

std::string_view trim(std::string_view s)
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' ||
                          s.front() == '\n')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' ||
                          s.back() == '\n')) {
        s.remove_suffix(1);
    }
    return s;
}

/* Strip one surrounding single/double quote pair so the normal
 * `ssh host "key add 'ssh-ed25519 AAAA... c'"` form works (SPEC-007). */
std::string_view strip_quotes(std::string_view s)
{
    s = trim(s);
    if (s.size() >= 2) {
        const char first = s.front();
        const char last = s.back();
        if ((first == '\'' && last == '\'') || (first == '"' && last == '"')) {
            s.remove_prefix(1);
            s.remove_suffix(1);
        }
    }
    return s;
}

Command err(const char *message)
{
    Command c;
    c.error = message;
    c.exit_status = 1;
    return c;
}

} /* anonymous namespace */

std::optional<std::int32_t> parse_uint(std::string_view tok)
{
    if (tok.empty()) {
        return std::nullopt;
    }
    /* Unsigned accumulation with an explicit bound: signed arithmetic
     * overflowed (UB) for values above INT32_MAX, and a wrap guard on the
     * old value missed wraps landing above it ("500000000" silently yielded
     * 705032704). Anything above INT32_MAX is rejected here; the command's
     * own range checks bound the value further. */
    std::uint64_t value = 0;
    for (const char ch : tok) {
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
        value = value * 10 + static_cast<std::uint64_t>(ch - '0');
        if (value > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) {
            return std::nullopt;
        }
    }
    return static_cast<std::int32_t>(value);
}

RequestClass classify_request(bool shell_requested, bool pty_requested, bool scp_requested,
                              std::string_view exec_command, std::size_t max_len)
{
    if (scp_requested) {
        return RequestClass::Command;
    }
    if (!exec_command.empty()) {
        /* Enforce the command length bound before the bare bridge verb is
         * recognised: a padded `console`/`serial` longer than max_len must
         * reach the parser's over-long rejection, not open the bridge. */
        if (exec_command.size() > max_len) {
            return RequestClass::Command;
        }
        std::string_view tokens[2];
        const std::size_t n = util::tokenize(exec_command, tokens, 2);
        /* Only the bare bridge verb claims the console slot; `console kill`
         * and every rejected form carry an argument and run as a command. */
        if (n == 1 && (util::iequals(tokens[0], "console") || util::iequals(tokens[0], "serial"))) {
            return RequestClass::Console;
        }
        return RequestClass::Command;
    }
    if (shell_requested) {
        return pty_requested ? RequestClass::Console : RequestClass::Command;
    }
    /* No session request at all: the command slot answers it and closes. */
    return RequestClass::Command;
}

Command parse(std::string_view command, std::size_t max_len, bool allow_qemu_commands)
{
    /* The exec command string length is bounded; an over-long command is
     * rejected with a clear error instead of overflowing buffers
     * (REQ-005-07). */
    if (command.size() > max_len) {
        return err("command too long");
    }

    std::string_view tokens[kMaxTokens];
    const std::size_t n = util::tokenize(command, tokens, kMaxTokens);

    Command c;
    if (n == 0) {
        /* Empty command: the help text (REQ-005-01/02). */
        c.verb = Verb::Help;
        return c;
    }

    const std::string_view verb_tok = tokens[0];
    if (util::iequals(verb_tok, "console") || util::iequals(verb_tok, "serial")) {
        c.verb = Verb::Console;
    } else if (util::iequals(verb_tok, "restart")) {
        c.verb = Verb::Restart;
    } else if (util::iequals(verb_tok, "recovery")) {
        c.verb = Verb::Recovery;
    } else if (util::iequals(verb_tok, "bootsel")) {
        c.verb = Verb::BootSel;
    } else if (util::iequals(verb_tok, "status")) {
        c.verb = Verb::Status;
    } else if (util::iequals(verb_tok, "fan")) {
        c.verb = Verb::Fan;
    } else if (util::iequals(verb_tok, "key")) {
        c.verb = Verb::Key;
    } else if (util::iequals(verb_tok, "hostkey")) {
        c.verb = Verb::Hostkey;
    } else if (util::iequals(verb_tok, "reboot")) {
        c.verb = Verb::Reboot;
    } else if (util::iequals(verb_tok, "exit") || util::iequals(verb_tok, "quit")) {
        c.verb = Verb::Exit;
    } else if (util::iequals(verb_tok, "help") || verb_tok == "?") {
        c.verb = Verb::Help;
    } else if (allow_qemu_commands && util::iequals(verb_tok, "qemu_uart_feed")) {
        c.verb = Verb::QemuUartFeed;
    } else if (allow_qemu_commands && util::iequals(verb_tok, "qemu_uart_tx")) {
        c.verb = Verb::QemuUartTx;
    } else {
        return err("unknown command");
    }

    const bool no_args = (c.verb == Verb::Restart || c.verb == Verb::Recovery ||
                          c.verb == Verb::Status || c.verb == Verb::Reboot ||
                          c.verb == Verb::Exit);
    if (no_args && n > 1) {
        return err("command takes no arguments");
    }

    switch (c.verb) {
    case Verb::Console: {
        /* `console`/`serial` opens the bridge; `console kill` terminates the
         * active bridge session from the command slot (SPEC-007, SPEC-010). */
        if (n == 1) {
            c.console_sub = ConsoleSub::Bridge;
            break;
        }
        if (!util::iequals(tokens[1], "kill")) {
            return err("unknown console sub-command");
        }
        if (n > 2) {
            return err("usage: console kill");
        }
        c.console_sub = ConsoleSub::Kill;
        break;
    }
    case Verb::BootSel: {
        /* Bare "bootsel" reports; the sub-command is exactly one token. */
        if (n == 1) {
            c.bootsel_sub = BootSelSub::Report;
            break;
        }
        const std::string_view sub = tokens[1];
        if (n != 2) {
            return err("usage: bootsel [recovery|normal]");
        }
        if (util::iequals(sub, "recovery")) {
            c.bootsel_sub = BootSelSub::Recovery;
        } else if (util::iequals(sub, "normal")) {
            c.bootsel_sub = BootSelSub::Normal;
        } else {
            return err("usage: bootsel [recovery|normal]");
        }
        break;
    }
    case Verb::Fan: {
        if (n == 1) {
            c.fan_sub = FanSub::Show;
            break;
        }
        const std::string_view sub = tokens[1];
        if (util::iequals(sub, "auto")) {
            c.fan_sub = FanSub::Closed;
            if (n > 3) {
                return err("too many arguments");
            }
            if (n == 3) {
                c.fan_rpm = parse_uint(tokens[2]);
                if (!c.fan_rpm) {
                    return err("invalid RPM setpoint");
                }
            }
        } else if (util::iequals(sub, "duty") || util::iequals(sub, "open")) {
            c.fan_sub = FanSub::Open;
            if (n > 3) {
                return err("too many arguments");
            }
            if (n == 3) {
                const std::optional<std::int32_t> pct = parse_uint(tokens[2]);
                if (!pct) {
                    return err("invalid duty percent");
                }
                c.fan_pct = static_cast<int>(*pct);
            }
        } else if (util::iequals(sub, "on")) {
            c.fan_sub = FanSub::On;
            if (n > 2) {
                return err("too many arguments");
            }
        } else if (util::iequals(sub, "off")) {
            c.fan_sub = FanSub::Off;
            if (n > 2) {
                return err("too many arguments");
            }
        } else {
            /* "fan <rpm>": closed loop with the given setpoint. */
            c.fan_rpm = parse_uint(sub);
            if (c.fan_rpm) {
                c.fan_sub = FanSub::Closed;
                if (n > 2) {
                    return err("too many arguments");
                }
            } else {
                return err("unknown fan sub-command");
            }
        }
        break;
    }
    case Verb::Key: {
        if (n < 2) {
            return err("usage: key list|add|remove|clear");
        }
        const std::string_view sub = tokens[1];
        if (util::iequals(sub, "list")) {
            c.key_sub = KeySub::List;
            if (n > 2) {
                return err("too many arguments");
            }
        } else if (util::iequals(sub, "add")) {
            c.key_sub = KeySub::Add;
            /* The remainder of the command verbatim as the line; a
             * surrounding quote pair is stripped (SPEC-007). */
            const std::size_t consumed =
                static_cast<std::size_t>(tokens[1].data() + tokens[1].size() - command.data());
            c.key_arg = strip_quotes(command.substr(consumed));
        } else if (util::iequals(sub, "remove")) {
            c.key_sub = KeySub::Remove;
            if (n != 3) {
                return err("usage: key remove <index or SHA256:fp>");
            }
            c.key_arg = tokens[2];
        } else if (util::iequals(sub, "clear")) {
            c.key_sub = KeySub::Clear;
            if (n != 3 || !util::iequals(tokens[2], "yes")) {
                return err("usage: key clear yes");
            }
            c.key_arg = tokens[2];
        } else {
            return err("unknown key sub-command");
        }
        break;
    }
    case Verb::Hostkey: {
        if (n != 2) {
            return err("usage: hostkey fp|regen");
        }
        const std::string_view sub = tokens[1];
        if (util::iequals(sub, "fp")) {
            c.hostkey_sub = HostkeySub::Fp;
        } else if (util::iequals(sub, "regen")) {
            c.hostkey_sub = HostkeySub::Regen;
        } else {
            return err("unknown hostkey sub-command");
        }
        break;
    }
    case Verb::QemuUartFeed: {
        if (n != 2) {
            return err("usage: qemu_uart_feed <hex>");
        }
        break;
    }
    case Verb::QemuUartTx: {
        if (n != 1) {
            return err("usage: qemu_uart_tx");
        }
        break;
    }
    case Verb::Restart:
    case Verb::Recovery:
    case Verb::Status:
    case Verb::Reboot:
    case Verb::Exit:
    case Verb::Help:
    case Verb::Unknown:
        break;
    }

    return c;
}

} /* namespace cmd_core */
