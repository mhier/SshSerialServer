// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* keyring_core.hpp - pure keyring parsing and NVS-blob codec (SPEC-005,
 * host-tested).
 *
 * authorized_keys line validation (REQ-004-03), the NVS record layout
 * (REQ-004-04) and the pieces of duplicate detection; no ESP-IDF types. The
 * fingerprint itself lives in util (shared with hostkey so the format cannot
 * drift, REQ-004-07). */
#pragma once

#include <cstdint>
#include <cstddef>
#include <span>
#include <string_view>

#include "util.hpp"

namespace keyring_core {

/* Largest accepted decoded blob: RSA-4096 public blobs are ~535 B; the cap
 * bounds the static decode buffer and the keyring table (SPEC-002 memory
 * budget: 16 entries ~12 kB). */
constexpr std::size_t kMaxBlobLen = 640;

enum class ParseError : std::uint8_t {
    None,
    EmptyLine,
    BadFormat,        /* not type + base64 blob [+ comment] */
    UnsupportedType,  /* type outside the accepted whitelist */
    SecurityKey,      /* sk-* explicitly rejected (REQ-004-03) */
    DssKey,           /* legacy ssh-dss rejected */
    BadBase64,
    AlgMismatch,      /* blob does not begin with the declared algorithm */
    BadLength,        /* ill-formed inner length prefix */
};

struct ParsedKey {
    std::string_view type;               /* view into the line */
    std::string_view comment;            /* view into the line; may be empty */
    std::span<const std::uint8_t> blob;  /* decoded wire-format blob */
};

struct ParseResult {
    ParseError error = ParseError::None;
    ParsedKey key;
    const char *reason = ""; /* human-readable, for the exec reply */
};

/* The accepted type whitelist is exactly the set the pinned wolfSSH build can
 * verify (REQ-004-03, bound to user_settings.h): */
inline bool is_accepted_type(std::string_view type)
{
    return type == "ssh-ed25519" || type == "ssh-rsa" || type == "ecdsa-sha2-nistp256" ||
           type == "ecdsa-sha2-nistp384" || type == "ecdsa-sha2-nistp521";
}

/* Security-key (FIDO/U2F) types: rejected explicitly with a reason -
 * wolfSSH has no security-key signature support (REQ-004-03). */
inline bool is_security_key_type(std::string_view type)
{
    return type.starts_with("sk-");
}

/* Check that a decoded blob begins with the identical algorithm string with
 * a well-formed inner length prefix (REQ-004-03). Used by the line parser
 * and by the load-time validation of stored NVS entries (SPEC-005). */
bool validate_blob(std::string_view type, std::span<const std::uint8_t> blob);

/* Full validation of one authorized_keys line: type whitelist, line format
 * (type + base64 blob + optional comment), base64 decode, and the blob
 * structure (it must begin with the identical algorithm string with a
 * well-formed inner length prefix). blob_out receives the decoded blob. */
ParseResult parse_authorized_keys_line(std::string_view line, std::uint8_t *blob_out,
                                       std::size_t blob_cap, std::size_t *blob_len);

/* --- NVS record layout (REQ-004-04, SPEC-005) ------------------------------
 * [u8 origin][u16 type_len][type][u32 blob_len][blob][u16 comment_len][comment]
 * All integers little-endian. Encode returns the byte count, 0 on overflow. */
std::size_t nvs_blob_encode(std::uint8_t origin, std::string_view type,
                            std::span<const std::uint8_t> blob, std::string_view comment,
                            std::uint8_t *out, std::size_t out_cap);

/* Decode with views into data (the caller keeps data alive). False when the
 * record is malformed or truncated; such entries are skipped and logged on
 * load (SPEC-005). */
bool nvs_blob_decode(const std::uint8_t *data, std::size_t len, std::uint8_t *origin,
                     std::string_view *type, std::span<const std::uint8_t> *blob,
                     std::string_view *comment);

/* Origin tag values stored in the NVS record (display only, REQ-004-01). */
constexpr std::uint8_t kOriginBootstrap = 0;
constexpr std::uint8_t kOriginNvs = 1;

inline const char *origin_str(std::uint8_t origin)
{
    return origin == kOriginBootstrap ? "bootstrap" : "nvs";
}

} /* namespace keyring_core */