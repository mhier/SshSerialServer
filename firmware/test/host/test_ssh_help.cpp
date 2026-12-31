// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* test_ssh_help.cpp - host unit tests for the generated help renderer
 * (header/ssh_help.hpp, src/ssh_help.cpp). Vectors per SPEC-012; requirement
 * IDs per REQ-012-04. */
#include "catch.hpp"
#include "ssh_help.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace {

class RecordingChannel : public util::SshChannel {
public:
    bool write_stdout(std::string_view data) override
    {
        out_.append(data);
        if (data.size() > max_chunk_) {
            max_chunk_ = data.size();
        }
        ++writes_;
        return true;
    }
    bool write_stderr(std::string_view data) override { return data.size() <= 4096; }
    bool is_eof() override { return false; }
    bool is_closed() override { return false; }
    std::size_t read_input(std::uint8_t *, std::size_t) override { return 0; }
    std::size_t stdout_room() const override { return 4096 - out_.size(); }

    const std::string &out() const { return out_; }
    std::size_t max_chunk() const { return max_chunk_; }
    std::size_t writes() const { return writes_; }

private:
    std::string out_;
    std::size_t max_chunk_ = 0;
    std::size_t writes_ = 0;
};

constexpr std::size_t kHelpMaxBytes = 1791;
constexpr std::size_t kHelpMaxCrlfBytes = 2 * kHelpMaxBytes;

HelpContext fixed_context()
{
    return HelpContext{
        .hostname = "esp32-test-host",
        .version = "1.2.3",
        .ip = "192.168.1.50",
        .port = 2222,
        .user = "operator",
        .crlf = false,
    };
}

std::string expected_help()
{
    return
        "ESP32 Serial Console \342\200\224 esp32-test-host 1.2.3  192.168.1.50\n"
        "\n"
        "Commands (run with: ssh -p 2222 operator@esp32-test-host \"<command>\")\n"
        "Run ssh without a command for the interactive console (no -t needed).\n"
        "  console | serial            connect to the Raspberry-Pi serial console (or run ssh without a command)\n"
        "  console kill                terminate an active console session (one console session at a time)\n"
        "  restart                     restart the Raspberry Pi\n"
        "  recovery                    restart the Raspberry Pi into recovery\n"
        "  bootsel recovery|normal     assert/release BOOT_SEL without rebooting the Pi\n"
        "  status                      status (fan, network, version)\n"
        "  fan [<rpm>|auto [<rpm>]]     show/set closed-loop RPM setpoint (persisted)\n"
        "  fan duty <pct> | open [<pct>]  show/set open-loop fixed duty (persisted)\n"
        "  fan on | off                 enable from stored setting / stop drive (off: runtime only)\n"
        "  key list|add|remove|clear   manage authorized SSH keys\n"
        "  hostkey fp|regen            show/rotate the SSH host key\n"
        "  reboot                      reboot this device\n"
        "  exit | quit                 close the session\n"
        "  help                        this text\n"
        "\n"
        "Firmware update:\n"
        "  scp -P 2222 <image> operator@esp32-test-host:/firmware.bin\n"
        "  (the image is validated before it is booted; a bad image is rejected and this\n"
        "   firmware keeps running)\n"
        "\n"
        "Verify this device's host key out of band: run 'hostkey fp' and compare\n"
        "the fingerprint with 'ssh-keygen -lf' on your workstation.\n";
}

} /* anonymous namespace */

TEST_CASE("help: length-aware context views render the exact text",
          "[REQ-005-01][REQ-005-06]")
{
    constexpr std::string_view kHost = "esp32-test-host";
    constexpr std::string_view kVersion = "1.2.3";
    constexpr std::string_view kIp = "192.168.1.50";
    constexpr std::string_view kUser = "operator";
    const std::string host_storage = std::string(kHost) + "-TRAILING";
    const std::string version_storage = std::string(kVersion) + "-TRAILING";
    const std::string ip_storage = std::string(kIp) + "-TRAILING";
    const std::string user_storage = std::string(kUser) + "-TRAILING";
    const HelpContext ctx = {
        .hostname = std::string_view(host_storage.data(), kHost.size()),
        .version = std::string_view(version_storage.data(), kVersion.size()),
        .ip = std::string_view(ip_storage.data(), kIp.size()),
        .port = 2222,
        .user = std::string_view(user_storage.data(), kUser.size()),
        .crlf = false,
    };

    RecordingChannel ch;
    ssh_help_render(ch, ctx);

    REQUIRE(ch.out() == expected_help());
    REQUIRE(ch.out().find("TRAILING") == std::string::npos);
    REQUIRE(ch.max_chunk() <= 128);
    REQUIRE(ch.writes() > 1);
}

TEST_CASE("help: PTY request renders the same text with CRLF line endings",
          "[REQ-005-01][REQ-003-04]")
{
    HelpContext ctx = fixed_context();
    ctx.crlf = true;
    RecordingChannel ch;
    ssh_help_render(ch, ctx);

    std::string expected;
    for (const char c : expected_help()) {
        if (c == '\n') {
            expected += '\r';
        }
        expected += c;
    }
    REQUIRE(ch.out() == expected);
    REQUIRE(ch.max_chunk() <= 128);
    REQUIRE(ch.writes() > 1);
}

TEST_CASE("help: empty IP omits the address separator", "[REQ-005-01]")
{
    HelpContext ctx = fixed_context();
    ctx.ip = {};
    RecordingChannel ch;
    ssh_help_render(ch, ctx);

    const std::string banner =
        "ESP32 Serial Console \342\200\224 esp32-test-host 1.2.3\n\n"
        "Commands (run with: ssh -p 2222 operator@esp32-test-host \"<command>\")\n";
    REQUIRE(ch.out().compare(0, banner.size(), banner) == 0);
}

TEST_CASE("help: over-long fields stay within the maximum output",
          "[REQ-005-01][NFR-000-06]")
{
    HelpContext ctx = fixed_context();
    const std::string huge(4096, 'v');
    ctx.version = huge;

    RecordingChannel lf;
    ssh_help_render(lf, ctx);
    REQUIRE(lf.out().size() <= kHelpMaxBytes);
    REQUIRE(lf.out().find("vvvv") == std::string::npos);
    REQUIRE(lf.out().find("Commands (run with:") != std::string::npos);
    REQUIRE(lf.out().find("ssh-keygen -lf") != std::string::npos);

    ctx.crlf = true;
    RecordingChannel crlf;
    ssh_help_render(crlf, ctx);
    REQUIRE(crlf.out().size() <= kHelpMaxCrlfBytes);
    REQUIRE(crlf.max_chunk() <= 128);
}
