/* ssh_help.cpp - banner and generated help text (header/ssh_help.hpp,
 * SPEC-007).
 *
 * The single help text (REQ-005-01/06): the literal banner wording is fixed
 * by REQ-005-01 and reproduced here; the command lines are generated from
 * the shared command table (cmd_core::kCommandTable) so help cannot drift
 * from the command set (REQ-005-06). */
#include "ssh_help.hpp"

#include <cstdio>
#include <cstring>

#include "ssh_commands_core.hpp"

namespace {

/* Banner + help buffer. The text is about 1.5 kB; the buffer leaves room for
 * a long hostname/version, the scp line and the host-key hint, and the CRLF
 * expansion below still fits the session's 4 kB output staging buffer. */
constexpr std::size_t kHelpBufLen = 1792;

} /* anonymous namespace */

void ssh_help_render(util::SshChannel &ch, const HelpContext &ctx)
{
    static char buf[kHelpBufLen];
    std::size_t o = 0;

    auto append = [&](const char *s) {
        const std::size_t n = std::strlen(s);
        if (o + n < kHelpBufLen) {
            std::memcpy(buf + o, s, n);
            o += n;
        }
    };

    /* Banner (REQ-005-01, literal): hostname, version, IP. */
    append("ESP32 Serial Console \342\200\224 "); /* em dash, as fixed by REQ-005-01 */
    append(ctx.hostname.data());
    append(" ");
    append(ctx.version.data());
    if (!ctx.ip.empty()) {
        append("  ");
        append(ctx.ip.data());
    }
    append("\n\n");

    append("Commands (run with: ssh -p ");
    char num[8];
    std::snprintf(num, sizeof(num), "%u", static_cast<unsigned>(ctx.port));
    append(num);
    append(" ");
    append(ctx.user.data());
    append("@");
    append(ctx.hostname.data());
    append(" \"<command>\")\n");
    append("Run ssh without a command for the interactive console (no -t needed).\n");

    for (std::size_t i = 0; i < cmd_core::kCommandTableLen; ++i) {
        const cmd_core::CommandDoc &doc = cmd_core::kCommandTable[i];
        append("  ");
        append(doc.usage);
        /* Align the descriptions at the column fixed by the REQ-005-01 help
         * block; over-long usages get two spaces. */
        const std::size_t current = 2 + std::strlen(doc.usage);
        const std::size_t pad =
            (doc.description_column > current) ? (doc.description_column - current) : 2;
        for (std::size_t j = 0; j < pad; ++j) {
            append(" ");
        }
        append(doc.description);
        append("\n");
    }

    append("\nFirmware update:\n");
    append("  scp -P ");
    std::snprintf(num, sizeof(num), "%u", static_cast<unsigned>(ctx.port));
    append(num);
    append(" <image> ");
    append(ctx.user.data());
    append("@");
    append(ctx.hostname.data());
    append(":/firmware.bin\n");
    append("  (the image is validated before it is booted; a bad image is rejected and this\n");
    append("   firmware keeps running)\n");

    /* Host-key verification hint (REQ-005-06). */
    append("\nVerify this device's host key out of band: run 'hostkey fp' and compare\n");
    append("the fingerprint with 'ssh-keygen -lf' on your workstation.\n");

    buf[o] = '\0';
    if (ctx.crlf) {
        /* PTY session: the client terminal is in raw mode and does not
         * translate LF to CRLF, so emit CRLF exactly as a real pty (ONLCR)
         * would. Bare LF would render as a descending staircase. */
        static char crbuf[2 * kHelpBufLen];
        std::size_t co = 0;
        for (std::size_t i = 0; i < o; ++i) {
            if (buf[i] == '\n') {
                crbuf[co++] = '\r';
            }
            crbuf[co++] = buf[i];
        }
        ch.write_stdout(std::string_view(crbuf, co));
    } else {
        ch.write_stdout(std::string_view(buf, o));
    }
}
