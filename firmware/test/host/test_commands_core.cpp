// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* test_commands_core.cpp - host unit tests for the pure exec-command parser
 * (src/ssh_commands_core.hpp). Vectors per SPEC-012; requirement IDs per
 * REQ-012-04. */
#include "catch.hpp"
#include "ssh_commands_core.hpp"

#include <string>

namespace {

constexpr std::size_t kMaxLen = 512;

cmd_core::Command parse(const std::string &command, bool qemu = false)
{
    return cmd_core::parse(command, kMaxLen, qemu);
}

} /* anonymous namespace */

TEST_CASE("parser: empty command is help", "[REQ-005-01][REQ-005-02]")
{
    REQUIRE(parse("").verb == cmd_core::Verb::Help);
    REQUIRE(parse("   \t ").verb == cmd_core::Verb::Help);
    REQUIRE(parse("?").verb == cmd_core::Verb::Help);
    REQUIRE(parse("help").verb == cmd_core::Verb::Help);
    REQUIRE(parse("HELP").verb == cmd_core::Verb::Help);
}

TEST_CASE("parser: verbs are case-insensitive with whitespace tolerance",
          "[REQ-005-02]")
{
    REQUIRE(parse("  Console  ").verb == cmd_core::Verb::Console);
    REQUIRE(parse("serial").verb == cmd_core::Verb::Console);
    REQUIRE(parse("SERIAL").verb == cmd_core::Verb::Console);
    REQUIRE(parse("\trestart\t").verb == cmd_core::Verb::Restart);
    REQUIRE(parse("Recovery").verb == cmd_core::Verb::Recovery);
    REQUIRE(parse("STATUS").verb == cmd_core::Verb::Status);
    REQUIRE(parse("  fan    duty   30  ").verb == cmd_core::Verb::Fan);
    REQUIRE(parse("KEY LIST").verb == cmd_core::Verb::Key);
    REQUIRE(parse("hostkey fp").verb == cmd_core::Verb::Hostkey);
    REQUIRE(parse("Reboot").verb == cmd_core::Verb::Reboot);
    REQUIRE(parse("exit").verb == cmd_core::Verb::Exit);
    REQUIRE(parse("QUIT").verb == cmd_core::Verb::Exit);
}

TEST_CASE("parser: unknown verb is rejected with a non-zero status",
          "[REQ-005-02][REQ-005-04]")
{
    const auto result = parse("frobnicate");
    REQUIRE(result.verb == cmd_core::Verb::Unknown);
    REQUIRE_FALSE(result.error.empty());
    REQUIRE(result.exit_status != 0);
}

TEST_CASE("parser: fan sub-commands", "[REQ-005-02][REQ-009-06]")
{
    REQUIRE(parse("fan").fan_sub == cmd_core::FanSub::Show);
    REQUIRE(parse("fan 900").fan_sub == cmd_core::FanSub::Closed);
    REQUIRE(parse("fan 900").fan_rpm.value_or(0) == 900);
    REQUIRE(parse("fan auto").fan_sub == cmd_core::FanSub::Closed);
    REQUIRE_FALSE(parse("fan auto").fan_rpm.has_value());
    REQUIRE(parse("fan auto 1200").fan_rpm.value_or(0) == 1200);
    REQUIRE(parse("fan duty 30").fan_sub == cmd_core::FanSub::Open);
    REQUIRE(parse("fan duty 30").fan_pct.value_or(0) == 30);
    REQUIRE(parse("fan open").fan_sub == cmd_core::FanSub::Open);
    REQUIRE_FALSE(parse("fan open").fan_pct.has_value());
    REQUIRE(parse("fan open 80").fan_pct.value_or(0) == 80);
    REQUIRE(parse("fan on").fan_sub == cmd_core::FanSub::On);
    REQUIRE(parse("fan off").fan_sub == cmd_core::FanSub::Off);

    /* Invalid sub-command / arguments. */
    REQUIRE_FALSE(parse("fan bogus").error.empty());
    REQUIRE(parse("fan bogus").exit_status != 0);
    REQUIRE_FALSE(parse("fan duty abc").error.empty());
    REQUIRE_FALSE(parse("fan 900 extra").error.empty());
    REQUIRE_FALSE(parse("fan auto 1 2").error.empty());
}

TEST_CASE("parser: key sub-commands and quote stripping", "[REQ-004-05][REQ-005-02]")
{
    REQUIRE(parse("key list").key_sub == cmd_core::KeySub::List);
    REQUIRE(parse("key add ssh-ed25519 AAAA c").key_sub == cmd_core::KeySub::Add);
    REQUIRE(parse("key add ssh-ed25519 AAAA c").key_arg == "ssh-ed25519 AAAA c");
    REQUIRE(parse("key remove 3").key_sub == cmd_core::KeySub::Remove);
    REQUIRE(parse("key remove 3").key_arg == "3");
    REQUIRE(parse("key remove SHA256:abcd").key_arg == "SHA256:abcd");
    REQUIRE(parse("key clear yes").key_sub == cmd_core::KeySub::Clear);

    /* Surrounding single/double quote pairs are stripped (ssh CLI quoting). */
    REQUIRE(parse("key add 'ssh-ed25519 AAAA c'").key_arg == "ssh-ed25519 AAAA c");
    REQUIRE(parse("key add \"ssh-ed25519 AAAA c\"").key_arg == "ssh-ed25519 AAAA c");
    /* Mismatched quotes are kept verbatim. */
    REQUIRE(parse("key add 'ssh-ed25519 AAAA c\"").key_arg == "'ssh-ed25519 AAAA c\"");

    /* Rejections. */
    REQUIRE_FALSE(parse("key").error.empty());
    REQUIRE_FALSE(parse("key bogus").error.empty());
    REQUIRE_FALSE(parse("key clear").error.empty());        /* missing yes */
    REQUIRE_FALSE(parse("key clear no").error.empty());     /* wrong confirmation */
    REQUIRE_FALSE(parse("key remove").error.empty());
    REQUIRE_FALSE(parse("key remove 3 extra").error.empty());
}

TEST_CASE("parser: hostkey sub-commands", "[REQ-003-02]")
{
    REQUIRE(parse("hostkey fp").hostkey_sub == cmd_core::HostkeySub::Fp);
    REQUIRE(parse("hostkey REGEN").hostkey_sub == cmd_core::HostkeySub::Regen);
    REQUIRE_FALSE(parse("hostkey").error.empty());
    REQUIRE_FALSE(parse("hostkey bogus").error.empty());
    REQUIRE_FALSE(parse("hostkey fp extra").error.empty());
}

TEST_CASE("parser: no-argument commands reject extra arguments", "[REQ-005-02]")
{
    REQUIRE_FALSE(parse("status extra").error.empty());
    REQUIRE_FALSE(parse("restart extra").error.empty());
    REQUIRE_FALSE(parse("reboot now").error.empty());
    REQUIRE_FALSE(parse("console all").error.empty());
}

TEST_CASE("parser: over-long commands are rejected with a clear error",
          "[REQ-005-07]")
{
    const std::string long_command(600, 'x');
    const auto result = parse(long_command);
    REQUIRE_FALSE(result.error.empty());
    REQUIRE(result.exit_status != 0);
    /* Exactly at the cap is fine. */
    const std::string at_cap(512, 'x');
    REQUIRE_FALSE(parse(at_cap).error.empty()); /* unknown verb, not length */
}

TEST_CASE("parser: qemu_uart_feed is test-only", "[REQ-010-06]")
{
    REQUIRE_FALSE(parse("qemu_uart_feed 48656c6c6f").verb == cmd_core::Verb::QemuUartFeed);
    REQUIRE(parse("qemu_uart_feed 48656c6c6f", true).verb == cmd_core::Verb::QemuUartFeed);
    REQUIRE_FALSE(parse("qemu_uart_feed", true).error.empty());
}

TEST_CASE("parser: qemu_uart_tx is test-only", "[REQ-010-06]")
{
    REQUIRE_FALSE(parse("qemu_uart_tx").verb == cmd_core::Verb::QemuUartTx);
    REQUIRE(parse("qemu_uart_tx", true).verb == cmd_core::Verb::QemuUartTx);
    REQUIRE_FALSE(parse("qemu_uart_tx extra", true).error.empty());
}

TEST_CASE("parser: integer parsing is strict", "[REQ-005-07]")
{
    REQUIRE(cmd_core::parse_uint("42").value_or(-1) == 42);
    REQUIRE_FALSE(cmd_core::parse_uint("").has_value());
    REQUIRE_FALSE(cmd_core::parse_uint("4a").has_value());
    REQUIRE_FALSE(cmd_core::parse_uint("-1").has_value());
    REQUIRE_FALSE(cmd_core::parse_uint("99999999999999").has_value()); /* overflow */
}
TEST_CASE("parser: parse_uint rejects the signed-overflow wrap cases",
          "[REQ-005-07]")
{
    /* INT32_MAX and below are accepted. */
    REQUIRE(cmd_core::parse_uint("0").value_or(-1) == 0);
    REQUIRE(cmd_core::parse_uint("2147483647").value_or(-1) == 2147483647);
    /* Above INT32_MAX is rejected: the old signed arithmetic overflowed (UB)
     * and its wrap guard missed wraps landing above the old value. */
    REQUIRE_FALSE(cmd_core::parse_uint("2147483648").has_value());
    /* The documented wrap case: 5000000000 * ... overflowed int32 and
     * silently yielded 705032704 instead of being rejected. */
    REQUIRE_FALSE(cmd_core::parse_uint("5000000000").has_value());
    REQUIRE_FALSE(cmd_core::parse_uint("7050327040").has_value());
}

TEST_CASE("parser: value-less fan sub-commands reject extra arguments",
          "[REQ-005-02][REQ-009-06]")
{
    REQUIRE_FALSE(parse("fan on extra").error.empty());
    REQUIRE(parse("fan on extra").exit_status != 0);
    REQUIRE_FALSE(parse("fan off 1").error.empty());
    REQUIRE(parse("fan off 1").exit_status != 0);
    /* The accepted forms still parse. */
    REQUIRE(parse("fan on").fan_sub == cmd_core::FanSub::On);
    REQUIRE(parse("fan off").fan_sub == cmd_core::FanSub::Off);
}

TEST_CASE("parser: bare bootsel reports the state", "[REQ-007-08]")
{
    REQUIRE(parse("bootsel").verb == cmd_core::Verb::BootSel);
    REQUIRE(parse("bootsel").bootsel_sub == cmd_core::BootSelSub::Report);
    REQUIRE(parse("bootsel").error.empty());
    REQUIRE(parse("bootsel").exit_status == 0);
    /* Case-insensitive verb, surrounding/repeated whitespace tolerated. */
    REQUIRE(parse("  BOOTSel  ").bootsel_sub == cmd_core::BootSelSub::Report);
    REQUIRE(parse("\tbootsel\t").bootsel_sub == cmd_core::BootSelSub::Report);
}

TEST_CASE("parser: bootsel applies recovery and normal", "[REQ-007-08]")
{
    REQUIRE(parse("bootsel recovery").verb == cmd_core::Verb::BootSel);
    REQUIRE(parse("bootsel recovery").bootsel_sub == cmd_core::BootSelSub::Recovery);
    REQUIRE(parse("bootsel normal").bootsel_sub == cmd_core::BootSelSub::Normal);
    REQUIRE(parse("bootsel recovery").error.empty());
    REQUIRE(parse("bootsel normal").error.empty());
    /* Case-insensitive sub-command, whitespace tolerated. */
    REQUIRE(parse("  bootsel    RECOVERY  ").bootsel_sub ==
            cmd_core::BootSelSub::Recovery);
    REQUIRE(parse("Bootsel normal").bootsel_sub == cmd_core::BootSelSub::Normal);
}

TEST_CASE("parser: bootsel rejects an unknown sub-command with usage",
          "[REQ-007-08]")
{
    const auto result = parse("bootsel bogus");
    REQUIRE_FALSE(result.error.empty());
    REQUIRE(result.error == "usage: bootsel [recovery|normal]");
    REQUIRE(result.exit_status != 0);
}

TEST_CASE("parser: bootsel rejects extra arguments with usage",
          "[REQ-007-08]")
{
    const auto result = parse("bootsel recovery extra");
    REQUIRE_FALSE(result.error.empty());
    REQUIRE(result.error == "usage: bootsel [recovery|normal]");
    REQUIRE(result.exit_status != 0);
    const auto two_subs = parse("bootsel recovery normal");
    REQUIRE(two_subs.exit_status != 0);
}

TEST_CASE("parser: an RSA-4096 authorized_keys line fits the command cap",
          "[REQ-004-03][REQ-005-07]")
{
    /* A full RSA-4096 authorized_keys line is about 740 characters; the old
     * 512 B default made `key add` impossible for such keys even though
     * ssh-rsa is accepted. The production cap is CONFIG_APP_SSH_CMD_MAX_LEN
     * (default 1024). */
    constexpr std::size_t kProdCap = 1024;
    const std::string blob(700, 'A'); /* base64-sized body */
    const std::string line = "key add ssh-rsa " + blob + " comment@host";
    REQUIRE(line.size() > 700);
    const auto ok = cmd_core::parse(line, kProdCap, false);
    REQUIRE(ok.key_sub == cmd_core::KeySub::Add);
    REQUIRE(ok.key_arg == "ssh-rsa " + blob + " comment@host");
    /* The old 512 B cap rejects the same line. */
    const auto too_long = cmd_core::parse(line, 512, false);
    REQUIRE_FALSE(too_long.error.empty());
    REQUIRE(too_long.exit_status != 0);
}

TEST_CASE("parser: console kill selects the kill sub-command",
          "[REQ-005-02][REQ-003-05][REQ-008-04]")
{
    REQUIRE(parse("console kill").verb == cmd_core::Verb::Console);
    REQUIRE(parse("console kill").console_sub == cmd_core::ConsoleSub::Kill);
    REQUIRE(parse("console kill").error.empty());
    REQUIRE(parse("console kill").exit_status == 0);
    REQUIRE(parse("serial kill").console_sub == cmd_core::ConsoleSub::Kill);
    REQUIRE(parse("  CONSOLE   KILL ").console_sub == cmd_core::ConsoleSub::Kill);
    /* Bare console/serial remains the bridge request. */
    REQUIRE(parse("console").console_sub == cmd_core::ConsoleSub::Bridge);
    REQUIRE(parse("serial").console_sub == cmd_core::ConsoleSub::Bridge);
}

TEST_CASE("parser: console kill rejects extra arguments with usage",
          "[REQ-005-02][REQ-003-05]")
{
    const auto result = parse("console kill extra");
    REQUIRE_FALSE(result.error.empty());
    REQUIRE(result.error == "usage: console kill");
    REQUIRE(result.exit_status != 0);
    const auto serial_result = parse("serial kill now");
    REQUIRE(serial_result.error == "usage: console kill");
    REQUIRE(serial_result.exit_status != 0);
}

TEST_CASE("parser: console rejects an unknown sub-command",
          "[REQ-005-02][REQ-003-05]")
{
    const auto result = parse("console resume");
    REQUIRE_FALSE(result.error.empty());
    REQUIRE(result.error == "unknown console sub-command");
    REQUIRE(result.exit_status != 0);
    const auto serial_result = parse("serial bogus");
    REQUIRE(serial_result.error == "unknown console sub-command");
    REQUIRE(serial_result.exit_status != 0);
}

TEST_CASE("request classification: exec console and serial claim the console slot",
          "[REQ-003-05][REQ-005-01][REQ-008-02]")
{
    using cmd_core::RequestClass;
    REQUIRE(cmd_core::classify_request(false, false, false, "console", kMaxLen) ==
            RequestClass::Console);
    REQUIRE(cmd_core::classify_request(false, false, false, "serial", kMaxLen) ==
            RequestClass::Console);
    REQUIRE(cmd_core::classify_request(false, false, false, "  CoNsOlE  ", kMaxLen) ==
            RequestClass::Console);
    REQUIRE(cmd_core::classify_request(false, false, false, "\tserial\t", kMaxLen) ==
            RequestClass::Console);
    /* A shell request with a PTY opens the bridge automatically. */
    REQUIRE(cmd_core::classify_request(true, true, false, "", kMaxLen) ==
            RequestClass::Console);
}

TEST_CASE("request classification: commands, shell without PTY and scp use the command slot",
          "[REQ-003-05][REQ-005-01]")
{
    using cmd_core::RequestClass;
    REQUIRE(cmd_core::classify_request(false, false, false, "status", kMaxLen) ==
            RequestClass::Command);
    REQUIRE(cmd_core::classify_request(false, true, false, "fan", kMaxLen) ==
            RequestClass::Command);
    REQUIRE(cmd_core::classify_request(false, false, false, "restart", kMaxLen) ==
            RequestClass::Command);
    /* shell without PTY prints the help text in the command slot. */
    REQUIRE(cmd_core::classify_request(true, false, false, "", kMaxLen) ==
            RequestClass::Command);
    /* scp claims the command slot, including when an exec string is present. */
    REQUIRE(cmd_core::classify_request(false, false, true, "", kMaxLen) ==
            RequestClass::Command);
    REQUIRE(cmd_core::classify_request(false, false, true, "scp -t /firmware.bin", kMaxLen) ==
            RequestClass::Command);
    /* No session request at all closes in the command slot. */
    REQUIRE(cmd_core::classify_request(false, false, false, "", kMaxLen) ==
            RequestClass::Command);
}

TEST_CASE("request classification: console kill and rejected console forms use the command slot",
          "[REQ-003-05][REQ-005-02]")
{
    using cmd_core::RequestClass;
    /* Only the bare bridge verb claims the console slot: console kill must
     * run in the command slot so it can terminate the active bridge. */
    REQUIRE(cmd_core::classify_request(false, false, false, "console kill", kMaxLen) ==
            RequestClass::Command);
    REQUIRE(cmd_core::classify_request(false, false, false, "serial kill", kMaxLen) ==
            RequestClass::Command);
    REQUIRE(cmd_core::classify_request(false, false, false, "console kill extra", kMaxLen) ==
            RequestClass::Command);
    REQUIRE(cmd_core::classify_request(false, false, false, "console bogus", kMaxLen) ==
            RequestClass::Command);
}

TEST_CASE("request classification: over-long padded console verb is a command request",
          "[REQ-003-05][REQ-005-07]")
{
    using cmd_core::RequestClass;
    /* A padded bare console/serial within the cap is still the bridge. */
    const std::string console_at_cap = std::string("console").append(kMaxLen - 7, ' ');
    REQUIRE(console_at_cap.size() == kMaxLen);
    REQUIRE(cmd_core::classify_request(false, false, false, console_at_cap, kMaxLen) ==
            RequestClass::Console);
    const std::string serial_at_cap = std::string("serial").append(kMaxLen - 6, ' ');
    REQUIRE(serial_at_cap.size() == kMaxLen);
    REQUIRE(cmd_core::classify_request(false, false, false, serial_at_cap, kMaxLen) ==
            RequestClass::Console);
    /* One byte over the cap is a command request so the parser rejects it
     * with the existing length error instead of opening the bridge. */
    const std::string console_over_cap = console_at_cap + " ";
    REQUIRE(console_over_cap.size() == kMaxLen + 1);
    REQUIRE(cmd_core::classify_request(false, false, false, console_over_cap, kMaxLen) ==
            RequestClass::Command);
    const auto parsed = cmd_core::parse(console_over_cap, kMaxLen, false);
    REQUIRE(parsed.error == "command too long");
    REQUIRE(parsed.exit_status != 0);
    const std::string serial_over_cap = serial_at_cap + " ";
    REQUIRE(cmd_core::classify_request(false, false, false, serial_over_cap, kMaxLen) ==
            RequestClass::Command);
}

TEST_CASE("command table: console kill follows console | serial",
          "[REQ-005-02][REQ-005-06][REQ-003-05]")
{
    REQUIRE(cmd_core::kCommandTableLen >= 2);
    REQUIRE(std::string_view(cmd_core::kCommandTable[0].usage) == "console | serial");
    REQUIRE(std::string_view(cmd_core::kCommandTable[1].usage) == "console kill");
    REQUIRE(std::string_view(cmd_core::kCommandTable[1].description) ==
            "terminate an active console session (one console session at a time)");
}
