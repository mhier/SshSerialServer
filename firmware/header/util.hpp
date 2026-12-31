// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* util.hpp - shared low-level utilities (SPEC-002, module "util").
 *
 * The one shared low-level module: result type, the SSH channel abstraction,
 * tokenising, Base64, SHA-256 and the OpenSSH-style key fingerprint. Every
 * module that needs fingerprints (keyring, hostkey) uses the fingerprint
 * routine here, so the format cannot drift (REQ-004-07).
 *
 * Pure and ESP-IDF-free: the host unit tests compile and exercise this
 * header (SPEC-012). No heap, no exceptions (SPEC-000).
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace util {

/* --- Result (SPEC-005) ------------------------------------------------------
 * Exception-free operation result; message is a view into static or command
 * storage and must not outlive it. */
enum class ResultCode : std::uint8_t {
    Ok,
    ErrUsage,
    ErrNotFound,
    ErrDenied,
    ErrStorage,
};

struct Result {
    ResultCode code;
    std::string_view message;

    constexpr bool ok() const { return code == ResultCode::Ok; }
};

/* --- SshChannel (SPEC-007) --------------------------------------------------
 * Small channel abstraction over the wolfSSH session channel; implemented by
 * ssh_server over wolfSSH, consumed by the command handlers, the help
 * renderer, the SCP sink and the console bridge.
 *
 * None of the calls blocks: the implementation appends output to the
 * connection's staging buffers and the SSH event loop drains them into the
 * socket (SPEC-006). */
class SshChannel {
public:
    virtual ~SshChannel() = default;

    /* Write standard output (channel data). False when the output does not fit
     * the staging buffer (a session error) or the channel is gone. */
    virtual bool write_stdout(std::string_view data) = 0;
    /* Write the stderr-equivalent (SSH extended data). False as above. */
    virtual bool write_stderr(std::string_view data) = 0;
    /* True once the peer signalled channel EOF (or closed). A half-close: the
     * peer sends no more data, but the channel can still be written to. */
    virtual bool is_eof() = 0;
    /* True once the channel cannot be written to any more: the peer closed it
     * or the connection is gone. A half-closed channel (is_eof()) is not
     * closed. */
    virtual bool is_closed() = 0;
    /* Read buffered channel input (client -> device); 0 when none pending.
     * Only the console bridge uses this. */
    virtual std::size_t read_input(std::uint8_t *out, std::size_t cap) = 0;
    /* Bytes write_stdout() still accepts without overflowing. The bridge
     * produces only as much as fits (SPEC-010). */
    virtual std::size_t stdout_room() const = 0;
};

/* --- Tokenising (SPEC-007) --------------------------------------------------
 * Splits on ASCII whitespace, tolerating surrounding and repeated whitespace
 * (REQ-005-02). Tokens are views into cmd. Returns the token count. */
std::size_t tokenize(std::string_view cmd, std::string_view *out, std::size_t max_tokens);

/* Case-insensitive comparison for command verbs (ASCII). */
bool iequals(std::string_view a, std::string_view b);

/* --- Base64 (RFC 4648) ------------------------------------------------------
 * Encode without padding (the fingerprint format) or with padding.
 * base64_encode returns the character count, or 0 if out_cap is too small.
 * base64_decode is strict: invalid characters fail, and padding is optional
 * but must exactly fill the final group when present; on success *written
 * receives the byte count. */
std::size_t base64_encode(std::span<const std::uint8_t> in, char *out, std::size_t out_cap,
                          bool padding = false);
bool base64_decode(std::string_view in, std::uint8_t *out, std::size_t out_cap,
                   std::size_t *written);

/* --- SHA-256 (FIPS 180-4) ---------------------------------------------------
 * Pure implementation so the fingerprint routine is host-testable and shared
 * by firmware and tests (SPEC-012). */
struct Sha256Digest {
    std::uint8_t bytes[32];
};

Sha256Digest sha256(std::span<const std::uint8_t> data);

/* --- Fingerprints (REQ-004-07) ----------------------------------------------
 * "SHA256:" + Base64(digest) without padding: 50 characters plus the NUL
 * terminator, so the buffer size is 56 (the 48 of the specification drafts
 * cannot hold a SHA-256 fingerprint; see the implementation report). */
constexpr std::size_t kFingerprintMaxLen = 56;

void fingerprint(std::span<const std::uint8_t> blob, char out[kFingerprintMaxLen]);

} /* namespace util */
