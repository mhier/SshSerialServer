// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* ssh_commands_core.hpp - pure exec-command parser (SPEC-007, host-tested).
 *
 * Tokenising, case-insensitive verbs, whitespace tolerance, sub-command
 * parsing, quote stripping for `key add` and the length cap; no ESP-IDF
 * types and no side effects. ssh_commands.cpp executes the parsed command;
 * the host unit tests (SPEC-012) verify the parse results. */
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace cmd_core {

enum class Verb : std::uint8_t {
    Unknown,
    Console, /* alias: serial */
    Restart,
    Recovery,
    BootSel, /* bare "bootsel" reports the state; sub: recovery/normal */
    Status,
    Fan,
    Key,
    Hostkey,
    Reboot,
    Exit, /* alias: quit */
    Help, /* alias: ? ; also the empty command */
    QemuUartFeed, /* test-only, parsed when allowed_qemu_commands */
    QemuUartTx,   /* test-only, parsed when allowed_qemu_commands */
};

enum class ConsoleSub : std::uint8_t {
    Bridge, /* "console" / "serial": the bridge, driven by the SSH event loop */
    Kill,   /* "console kill": ends the active bridge session */
};

enum class FanSub : std::uint8_t {
    Unknown,
    Show, /* bare "fan" */
    Closed, /* "fan auto [<rpm>]" / "fan <rpm>" */
    Open,   /* "fan duty [<pct>]" / "fan open [<pct>]" */
    On,
    Off,
};

enum class BootSelSub : std::uint8_t {
    Unknown,
    Report, /* bare "bootsel" */
    Recovery, /* "bootsel recovery": assert */
    Normal,   /* "bootsel normal": release */
};

enum class KeySub : std::uint8_t {
    Unknown,
    List,
    Add,
    Remove,
    Clear,
};

enum class HostkeySub : std::uint8_t {
    Unknown,
    Fp,
    Regen,
};

struct Command {
    Verb verb = Verb::Unknown;
    ConsoleSub console_sub = ConsoleSub::Bridge;
    FanSub fan_sub = FanSub::Unknown;
    std::optional<std::int32_t> fan_rpm; /* fan <rpm> / fan auto [<rpm>] */
    std::optional<int> fan_pct;          /* fan duty <pct> / fan open [<pct>] */
    BootSelSub bootsel_sub = BootSelSub::Unknown;
    KeySub key_sub = KeySub::Unknown;
    std::string_view key_arg; /* remainder after "key <sub>", quotes stripped */
    HostkeySub hostkey_sub = HostkeySub::Unknown;
    std::string_view error;   /* usage/error message; empty when parseable */
    int exit_status = 0;      /* 0 = ok, non-zero = rejected */
};

/* Strict non-negative decimal integer parse; nullopt on any other input. */
std::optional<std::int32_t> parse_uint(std::string_view tok);

/* --- Request classification (SPEC-006, SPEC-007) ----------------------------
 * Which of the two session slots a completed handshake claims (REQ-003-05):
 *   Console  the console bridge: a shell request with a PTY, or an exec
 *            `console`/`serial` without an argument;
 *   Command  every other exec command (including `console kill`), a shell
 *            request without a PTY and an scp upload.
 * scp_requested is the WS_SCP_INIT outcome of wolfSSH_accept; exec_command is
 * empty when no exec was requested. A command longer than max_len is never
 * classified as Console; it returns Command so the parser rejects it as too
 * long instead of opening the bridge. Subsystem requests are refused before
 * the classification. */
enum class RequestClass : std::uint8_t {
    Console,
    Command,
};

RequestClass classify_request(bool shell_requested, bool pty_requested, bool scp_requested,
                              std::string_view exec_command, std::size_t max_len);

/* --- The command table (SPEC-007) -------------------------------------------
 * The static table feeds help generation only; it does not drive parsing or
 * dispatch. Parsing in ssh_commands_core.cpp and dispatch in ssh_commands.cpp
 * are separate and must be kept synchronised manually with this table
 * (REQ-005-06). Table order is the help order (REQ-005-02). The test-only
 * qemu_uart_feed/qemu_uart_tx hooks are deliberately not part of the
 * user-facing help. */
struct CommandDoc {
    Verb verb;
    const char *usage;              /* as shown in the help text */
    const char *description;        /* one-line description */
    std::size_t description_column; /* column where the description starts in the help text */
};

extern const CommandDoc kCommandTable[];
extern const std::size_t kCommandTableLen;

/* Parse one exec command. command is bounded by the channel layer; max_len is
 * CONFIG_APP_SSH_CMD_MAX_LEN - an over-long command is rejected with a clear
 * error (REQ-005-07). allow_qemu_commands enables the test-only
 * qemu_uart_feed/qemu_uart_tx verbs (compiled only under
 * CONFIG_APP_QEMU_TEST by the caller). */
Command parse(std::string_view command, std::size_t max_len, bool allow_qemu_commands);

} /* namespace cmd_core */
