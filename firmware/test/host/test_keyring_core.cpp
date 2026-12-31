// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* test_keyring_core.cpp - host unit tests for the pure keyring core
 * (src/keyring_core.hpp). Vectors per SPEC-012; requirement IDs per
 * REQ-012-04. */
#include "catch.hpp"
#include "keyring_core.hpp"

#include <cstring>
#include <string>

namespace {

/* A valid ed25519 authorized_keys line (the blob of a real ssh-keygen key;
 * the fingerprint below is what ssh-keygen -lf prints for it). */
constexpr const char *kValidLine =
    "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIKxr5O9SVY4zIJA34OxtRUWxS+HUxm0yjk4x8yranqJg "
    "fp-test@example";
constexpr const char *kValidFingerprint = "SHA256:rtODS5sxtOcFvmjzsDx4uNEfiBtJyjfr9kod0TogvIg";

/* Synthetic well-formed blobs (the parser checks the algorithm prefix and
 * the inner length, not the full key structure). */
constexpr const char *kRsaLine = "ssh-rsa AAAAB3NzaC1yc2EBAgME rsa@test";
constexpr const char *kEcdsa256Line =
    "ecdsa-sha2-nistp256 AAAAE2VjZHNhLXNoYTItbmlzdHAyNTYBAgME ecdsa256@test";
constexpr const char *kEcdsa384Line =
    "ecdsa-sha2-nistp384 AAAAE2VjZHNhLXNoYTItbmlzdHAzODQBAgME ecdsa384@test";
constexpr const char *kEcdsa521Line =
    "ecdsa-sha2-nistp521 AAAAE2VjZHNhLXNoYTItbmlzdHA1MjEBAgME ecdsa521@test";

/* The parse result holds views into the line, so the line storage lives in
 * this struct (the views stay valid for its lifetime). */
struct LineParser {
    std::string storage;
    std::uint8_t blob[keyring_core::kMaxBlobLen];
    std::size_t blob_len = 0;
    keyring_core::ParseResult result;

    explicit LineParser(std::string line) : storage(std::move(line))
    {
        result = keyring_core::parse_authorized_keys_line(storage, blob, sizeof(blob),
                                                          &blob_len);
    }
};

} /* anonymous namespace */

TEST_CASE("keyring: every accepted key type parses", "[REQ-004-03]")
{
    for (const char *line : {kValidLine, kRsaLine, kEcdsa256Line, kEcdsa384Line,
                             kEcdsa521Line}) {
        const LineParser p{line};
        INFO(line);
        REQUIRE(p.result.error == keyring_core::ParseError::None);
        REQUIRE(p.result.key.blob.size() > 0);
    }
}

TEST_CASE("keyring: type, blob and comment are extracted", "[REQ-004-03]")
{
    const LineParser p{kValidLine};
    REQUIRE(p.result.error == keyring_core::ParseError::None);
    REQUIRE(p.result.key.type == "ssh-ed25519");
    REQUIRE(p.result.key.comment == "fp-test@example");
    REQUIRE(p.result.key.blob.size() == 51);
    /* The blob begins with the identical algorithm string. */
    REQUIRE(keyring_core::validate_blob(p.result.key.type, p.result.key.blob));
}

TEST_CASE("keyring: lines without a comment parse", "[REQ-004-03]")
{
    const LineParser p{
        "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIKxr5O9SVY4zIJA34OxtRUWxS+HUxm0yjk4x8yranqJg"};
    REQUIRE(p.result.error == keyring_core::ParseError::None);
    REQUIRE(p.result.key.comment.empty());
}

TEST_CASE("keyring: security keys are rejected explicitly", "[REQ-004-03]")
{
    const LineParser sk{
        "sk-ssh-ed25519@openssh.com AAAAC3NzaC1lZDI1NTE5AAAAIKxr5O9SVY4zIJA34OxtRUWxS+HUxm0yjk"
        "4x8yranqJg sk@test"};
    REQUIRE(sk.result.error == keyring_core::ParseError::SecurityKey);
    REQUIRE(std::strlen(sk.result.reason) > 0);

    const LineParser sk_ecdsa{
        "sk-ecdsa-sha2-nistp256@openssh.com AAAAE2VjZHNhLXNoYTItbmlzdHAyNTYBAgME sk2@test"};
    REQUIRE(sk_ecdsa.result.error == keyring_core::ParseError::SecurityKey);
}

TEST_CASE("keyring: ssh-dss is rejected", "[REQ-004-03]")
{
    const LineParser p{"ssh-dss AAAAB3NzaC1yc2EBAgME dss@test"};
    REQUIRE(p.result.error == keyring_core::ParseError::DssKey);
}

TEST_CASE("keyring: unknown types are rejected", "[REQ-004-03]")
{
    const LineParser p{"ssh-x9 AAAAB3NzaC1yc2EBAgME x9@test"};
    REQUIRE(p.result.error == keyring_core::ParseError::UnsupportedType);
}

TEST_CASE("keyring: malformed lines are rejected with a reason", "[REQ-004-03]")
{
    REQUIRE(LineParser{""}.result.error == keyring_core::ParseError::EmptyLine);
    REQUIRE(LineParser{"   "}.result.error == keyring_core::ParseError::EmptyLine);
    /* Missing blob. */
    REQUIRE(LineParser{"ssh-ed25519"}.result.error == keyring_core::ParseError::BadFormat);
    /* Bad base64. */
    REQUIRE(LineParser{"ssh-ed25519 !!!!not-base64!!!! c"}.result.error ==
            keyring_core::ParseError::BadBase64);
    /* Algorithm string mismatch: the blob claims ssh-rsa. */
    REQUIRE(LineParser{"ssh-ed25519 AAAAB3NzaC1yc2EBAgME mismatch@test"}.result.error ==
            keyring_core::ParseError::AlgMismatch);
    /* Ill-formed inner length prefix (blob shorter than the algorithm). */
    REQUIRE(LineParser{"ssh-ed25519 AAACA3NzaC1lZDI1NTE5 c"}.result.error !=
            keyring_core::ParseError::None);
}

TEST_CASE("keyring: fingerprint of the accepted key matches ssh-keygen",
          "[REQ-004-07]")
{
    const LineParser p{kValidLine};
    REQUIRE(p.result.error == keyring_core::ParseError::None);
    char fp[util::kFingerprintMaxLen];
    util::fingerprint(p.result.key.blob, fp);
    REQUIRE(std::string(fp) == kValidFingerprint);
}

TEST_CASE("keyring: NVS blob encode/decode round trip", "[REQ-004-04]")
{
    const LineParser p{kValidLine};
    REQUIRE(p.result.error == keyring_core::ParseError::None);

    std::uint8_t buf[512];
    const std::size_t len = keyring_core::nvs_blob_encode(
        keyring_core::kOriginNvs, p.result.key.type, p.result.key.blob, p.result.key.comment,
        buf, sizeof(buf));
    REQUIRE(len > 0);

    std::uint8_t origin = 0;
    std::string_view type;
    std::span<const std::uint8_t> blob;
    std::string_view comment;
    REQUIRE(keyring_core::nvs_blob_decode(buf, len, &origin, &type, &blob, &comment));
    REQUIRE(origin == keyring_core::kOriginNvs);
    REQUIRE(type == p.result.key.type);
    REQUIRE(blob.size() == p.result.key.blob.size());
    REQUIRE(std::memcmp(blob.data(), p.result.key.blob.data(), blob.size()) == 0);
    REQUIRE(comment == p.result.key.comment);
    REQUIRE(std::string(keyring_core::origin_str(origin)) == "nvs");
    REQUIRE(std::string(keyring_core::origin_str(keyring_core::kOriginBootstrap)) ==
            "bootstrap");
}

TEST_CASE("keyring: NVS blob decode rejects malformed records", "[REQ-004-04]")
{
    std::uint8_t buf[64];
    const std::uint8_t small_blob[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    const std::size_t len = keyring_core::nvs_blob_encode(
        keyring_core::kOriginBootstrap, "ssh-ed25519",
        std::span<const std::uint8_t>(small_blob, sizeof(small_blob)), "c", buf, sizeof(buf));
    REQUIRE(len > 0);

    std::uint8_t origin = 0;
    std::string_view type;
    std::span<const std::uint8_t> blob;
    std::string_view comment;
    /* Truncated record. */
    REQUIRE_FALSE(keyring_core::nvs_blob_decode(buf, len - 1, &origin, &type, &blob, &comment));
    /* Trailing garbage. */
    std::uint8_t extended[72];
    std::memcpy(extended, buf, len);
    extended[len] = 0xFF;
    REQUIRE_FALSE(
        keyring_core::nvs_blob_decode(extended, len + 1, &origin, &type, &blob, &comment));
}