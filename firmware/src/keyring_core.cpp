// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* keyring_core.cpp - implementation of the pure keyring core
 * (keyring_core.hpp). Host-tested (SPEC-012); no ESP-IDF. */
#include "keyring_core.hpp"

namespace keyring_core {
namespace {

constexpr std::size_t kMaxTypeLen = 64;

std::size_t read_u16_le(const std::uint8_t *p)
{
    return static_cast<std::size_t>(p[0]) | (static_cast<std::size_t>(p[1]) << 8);
}

std::uint32_t read_u32_le(const std::uint8_t *p)
{
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

void write_u16_le(std::uint8_t *p, std::uint16_t v)
{
    p[0] = static_cast<std::uint8_t>(v & 0xFF);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
}

void write_u32_le(std::uint8_t *p, std::uint32_t v)
{
    p[0] = static_cast<std::uint8_t>(v & 0xFF);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<std::uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<std::uint8_t>((v >> 24) & 0xFF);
}

} /* anonymous namespace */

bool validate_blob(std::string_view type, std::span<const std::uint8_t> blob)
{
    /* The blob must begin with u32(alg_len) + alg_len bytes identical to the
     * declared type (REQ-004-03). */
    if (blob.size() < 4 + type.size() || type.size() > 0xFFFFFFFFu) {
        return false;
    }
    const std::uint32_t alg_len = (static_cast<std::uint32_t>(blob[0]) << 24) |
                                  (static_cast<std::uint32_t>(blob[1]) << 16) |
                                  (static_cast<std::uint32_t>(blob[2]) << 8) |
                                  static_cast<std::uint32_t>(blob[3]);
    if (alg_len != type.size()) {
        return false;
    }
    for (std::size_t j = 0; j < type.size(); ++j) {
        if (blob[4 + j] != static_cast<std::uint8_t>(type[j])) {
            return false;
        }
    }
    return true;
}

ParseResult parse_authorized_keys_line(std::string_view line, std::uint8_t *blob_out,
                                       std::size_t blob_cap, std::size_t *blob_len)
{
    ParseResult result;

    /* Skip leading whitespace; an empty line is rejected. */
    std::size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
        ++i;
    }
    std::string_view rest = line.substr(i);
    if (rest.empty()) {
        result.error = ParseError::EmptyLine;
        result.reason = "empty key line";
        return result;
    }

    /* Type token. */
    const std::size_t type_start = i;
    while (i < line.size() && line[i] != ' ' && line[i] != '\t') {
        ++i;
    }
    const std::string_view type = line.substr(type_start, i - type_start);
    if (type.size() > kMaxTypeLen) {
        result.error = ParseError::UnsupportedType;
        result.reason = "key type too long";
        return result;
    }

    /* Explicit rejections with a reason (REQ-004-03). */
    if (is_security_key_type(type)) {
        result.error = ParseError::SecurityKey;
        result.reason = "security keys (sk-*) are not supported";
        return result;
    }
    if (type == "ssh-dss") {
        result.error = ParseError::DssKey;
        result.reason = "ssh-dss is not supported";
        return result;
    }
    if (!is_accepted_type(type)) {
        result.error = ParseError::UnsupportedType;
        result.reason = "unsupported key type (accepted: ssh-ed25519, ssh-rsa, "
                        "ecdsa-sha2-nistp256/384/521)";
        return result;
    }

    /* Base64 blob token. */
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
        ++i;
    }
    const std::size_t blob_start = i;
    while (i < line.size() && line[i] != ' ' && line[i] != '\t') {
        ++i;
    }
    const std::string_view blob_b64 = line.substr(blob_start, i - blob_start);
    if (blob_b64.empty()) {
        result.error = ParseError::BadFormat;
        result.reason = "missing key blob";
        return result;
    }

    std::size_t decoded = 0;
    if (!util::base64_decode(blob_b64, blob_out, blob_cap, &decoded)) {
        result.error = ParseError::BadBase64;
        result.reason = "key blob is not valid base64 (or too large)";
        return result;
    }
    if (decoded == 0) {
        result.error = ParseError::BadBase64;
        result.reason = "key blob is empty";
        return result;
    }

    /* Blob structure: it must begin with the identical algorithm string with
     * a well-formed inner length prefix (REQ-004-03). */
    if (!validate_blob(type, std::span<const std::uint8_t>(blob_out, decoded))) {
        result.error = (decoded < 4)
                           ? ParseError::BadLength
                           : ParseError::AlgMismatch;
        result.reason = (decoded < 4)
                            ? "key blob too short for its algorithm string"
                            : "key blob algorithm string does not match the declared type";
        return result;
    }

    /* Optional comment: the remainder, trimmed. */
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
        ++i;
    }
    std::string_view comment = line.substr(i);
    while (!comment.empty() &&
           (comment.back() == ' ' || comment.back() == '\t' || comment.back() == '\r' ||
            comment.back() == '\n')) {
        comment.remove_suffix(1);
    }

    result.key.type = type;
    result.key.comment = comment;
    result.key.blob = std::span<const std::uint8_t>(blob_out, decoded);
    *blob_len = decoded;
    result.error = ParseError::None;
    return result;
}

std::size_t nvs_blob_encode(std::uint8_t origin, std::string_view type,
                            std::span<const std::uint8_t> blob, std::string_view comment,
                            std::uint8_t *out, std::size_t out_cap)
{
    const std::size_t total = 1 + 2 + type.size() + 4 + blob.size() + 2 + comment.size();
    if (total > out_cap || type.size() > 0xFFFF || blob.size() > 0xFFFFFFFFu ||
        comment.size() > 0xFFFF) {
        return 0;
    }
    std::size_t o = 0;
    out[o++] = origin;
    write_u16_le(out + o, static_cast<std::uint16_t>(type.size()));
    o += 2;
    for (std::size_t i = 0; i < type.size(); ++i, ++o) {
        out[o] = static_cast<std::uint8_t>(type[i]);
    }
    write_u32_le(out + o, static_cast<std::uint32_t>(blob.size()));
    o += 4;
    for (std::size_t i = 0; i < blob.size(); ++i, ++o) {
        out[o] = blob[i];
    }
    write_u16_le(out + o, static_cast<std::uint16_t>(comment.size()));
    o += 2;
    for (std::size_t i = 0; i < comment.size(); ++i, ++o) {
        out[o] = static_cast<std::uint8_t>(comment[i]);
    }
    return o;
}

bool nvs_blob_decode(const std::uint8_t *data, std::size_t len, std::uint8_t *origin,
                     std::string_view *type, std::span<const std::uint8_t> *blob,
                     std::string_view *comment)
{
    /* [u8 origin][u16 type_len][type][u32 blob_len][blob][u16 comment_len][comment] */
    if (len < 1 + 2) {
        return false;
    }
    std::size_t o = 0;
    *origin = data[o++];
    const std::size_t type_len = read_u16_le(data + o);
    o += 2;
    if (o + type_len > len) {
        return false;
    }
    *type = std::string_view(reinterpret_cast<const char *>(data + o), type_len);
    o += type_len;
    if (o + 4 > len) {
        return false;
    }
    const std::uint32_t blob_len = read_u32_le(data + o);
    o += 4;
    if (blob_len > len - o) {
        return false;
    }
    *blob = std::span<const std::uint8_t>(data + o, blob_len);
    o += blob_len;
    if (o + 2 > len) {
        return false;
    }
    const std::size_t comment_len = read_u16_le(data + o);
    o += 2;
    if (comment_len != len - o) {
        return false; /* trailing garbage or truncation */
    }
    *comment = std::string_view(reinterpret_cast<const char *>(data + o), comment_len);
    return true;
}

} /* namespace keyring_core */