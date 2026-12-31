// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* ssh_help.cpp - banner and generated help text (header/ssh_help.hpp,
 * SPEC-007).
 *
 * The single help text (REQ-005-01/06): the literal banner wording is fixed
 * by REQ-005-01 and reproduced here; the command lines are generated from
 * the command table (cmd_core::kCommandTable), which centralises help only
 * and must be kept synchronised manually with parsing and dispatch
 * (REQ-005-06). */
#include "ssh_help.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string_view>

#include "ssh_commands_core.hpp"

namespace {

/* Largest unexpanded help text the renderer emits; segments that would
 * exceed this budget are dropped. The CRLF form is at most twice this and
 * still fits the session's 4096 B output staging buffer (SPEC-006). */
constexpr std::size_t kHelpMaxBytes = 1791;

/* Bounded stack chunk handed to the channel; a newline expands to at most two
 * bytes (CRLF), so the chunk is flushed early when a newline would not fit
 * with its CR. */
constexpr std::size_t kHelpChunkBytes = 128;

/* Streams the help text into the channel's output staging buffer without a
 * module-scope scratch buffer or an extra full copy. All input is
 * length-aware over string_view; a segment is emitted only when it fits
 * entirely within kHelpMaxBytes. */
class HelpStream {
public:
    HelpStream(util::SshChannel &ch, bool crlf) : ch_(ch), crlf_(crlf) {}

    void append(std::string_view text)
    {
        if (stopped_ || text.size() > kHelpMaxBytes - written_) {
            return;
        }
        for (const char c : text) {
            put(c);
            if (stopped_) {
                return;
            }
        }
    }

    void finish() { flush(); }

private:
    void put(char c)
    {
        if (crlf_ && c == '\n') {
            if (sizeof(buf_) - len_ < 2) {
                flush();
                if (stopped_) {
                    return;
                }
            }
            buf_[len_++] = '\r';
            buf_[len_++] = '\n';
        } else {
            if (len_ == sizeof(buf_)) {
                flush();
                if (stopped_) {
                    return;
                }
            }
            buf_[len_++] = c;
        }
        ++written_;
    }

    void flush()
    {
        if (len_ == 0 || stopped_) {
            return;
        }
        if (!ch_.write_stdout(std::string_view(buf_.data(), len_))) {
            stopped_ = true;
        }
        len_ = 0;
    }

    util::SshChannel &ch_;
    bool crlf_;
    bool stopped_ = false;
    std::size_t written_ = 0;
    std::size_t len_ = 0;
    std::array<char, kHelpChunkBytes> buf_ = {};
};

void append_port(HelpStream &out, std::uint16_t port)
{
    char num[8];
    const int n = std::snprintf(num, sizeof(num), "%u", static_cast<unsigned>(port));
    if (n > 0) {
        out.append(std::string_view(num, static_cast<std::size_t>(n)));
    }
}

} /* anonymous namespace */

void ssh_help_render(util::SshChannel &ch, const HelpContext &ctx)
{
    HelpStream out(ch, ctx.crlf);

    /* Banner (REQ-005-01, literal): hostname, version, IP. */
    out.append("ESP32 Serial Console \342\200\224 "); /* em dash, as fixed by REQ-005-01 */
    out.append(ctx.hostname);
    out.append(" ");
    out.append(ctx.version);
    if (!ctx.ip.empty()) {
        out.append("  ");
        out.append(ctx.ip);
    }
    out.append("\n\n");

    out.append("Commands (run with: ssh -p ");
    append_port(out, ctx.port);
    out.append(" ");
    out.append(ctx.user);
    out.append("@");
    out.append(ctx.hostname);
    out.append(" \"<command>\")\n");
    out.append("Run ssh without a command for the interactive console (no -t needed).\n");

    for (std::size_t i = 0; i < cmd_core::kCommandTableLen; ++i) {
        const cmd_core::CommandDoc &doc = cmd_core::kCommandTable[i];
        const std::string_view usage(doc.usage);
        out.append("  ");
        out.append(usage);
        /* Align the descriptions at the column fixed by the REQ-005-01 help
         * block; over-long usages get two spaces. */
        const std::size_t current = 2 + usage.size();
        const std::size_t pad =
            (doc.description_column > current) ? (doc.description_column - current) : 2;
        for (std::size_t j = 0; j < pad; ++j) {
            out.append(" ");
        }
        out.append(doc.description);
        out.append("\n");
    }

    out.append("\nFirmware update:\n");
    out.append("  scp -P ");
    append_port(out, ctx.port);
    out.append(" <image> ");
    out.append(ctx.user);
    out.append("@");
    out.append(ctx.hostname);
    out.append(":/firmware.bin\n");
    out.append("  (the image is validated before it is booted; a bad image is rejected and this\n");
    out.append("   firmware keeps running)\n");

    /* Host-key verification hint (REQ-005-06). */
    out.append("\nVerify this device's host key out of band: run 'hostkey fp' and compare\n");
    out.append("the fingerprint with 'ssh-keygen -lf' on your workstation.\n");

    out.finish();
}
