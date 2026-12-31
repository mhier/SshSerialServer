// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* test_util.cpp - host unit tests for the shared low-level utilities
 * (header/util.hpp, src/util.cpp). Covers the fingerprint format
 * (REQ-004-07) and the parsing helpers (REQ-005-02). */
#include "catch.hpp"
#include "util.hpp"

#include <cstring>
#include <string>
#include <vector>

namespace {

std::vector<std::uint8_t> hex_to_bytes(const std::string &hex)
{
    std::vector<std::uint8_t> out;
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
        const auto v = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            return c - 'a' + 10;
        };
        out.push_back(static_cast<std::uint8_t>((v(hex[i]) << 4) | v(hex[i + 1])));
    }
    return out;
}

} /* anonymous namespace */

TEST_CASE("sha256: known-answer vectors (FIPS 180-4)", "[REQ-004-07]")
{
    const auto empty = util::sha256({});
    const std::string empty_expected =
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
    std::string hex;
    for (auto b : empty.bytes) {
        char buf[3];
        std::snprintf(buf, sizeof(buf), "%02x", b);
        hex += buf;
    }
    REQUIRE(hex == empty_expected);

    const std::string abc = "abc";
    const auto abc_digest =
        util::sha256(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(abc.data()), 3));
    const std::string abc_expected =
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    hex.clear();
    for (auto b : abc_digest.bytes) {
        char buf[3];
        std::snprintf(buf, sizeof(buf), "%02x", b);
        hex += buf;
    }
    REQUIRE(hex == abc_expected);
}

TEST_CASE("base64: encode and decode round trip", "[REQ-004-07]")
{
    const std::string in = "foobar";
    char out[16];
    std::span<const std::uint8_t> span(reinterpret_cast<const std::uint8_t *>(in.data()), in.size());
    REQUIRE(util::base64_encode(span, out, sizeof(out), false) == 8);
    REQUIRE(std::string(out, 8) == "Zm9vYmFy");

    std::uint8_t decoded[16];
    std::size_t written = 0;
    REQUIRE(util::base64_decode("Zm9vYmFy", decoded, sizeof(decoded), &written));
    REQUIRE(written == 6);
    REQUIRE(std::string(reinterpret_cast<const char *>(decoded), written) == in);

    /* Padded form decodes as well. */
    REQUIRE(util::base64_decode("Zm9vYmFy", decoded, sizeof(decoded), &written));
    REQUIRE(written == 6);
}

TEST_CASE("base64: rejects invalid input", "[REQ-004-07]")
{
    std::uint8_t decoded[16];
    std::size_t written = 0;
    REQUIRE_FALSE(util::base64_decode("Zm9vYmF!", decoded, sizeof(decoded), &written));
    /* A single leftover character group is impossible. */
    REQUIRE_FALSE(util::base64_decode("Z", decoded, sizeof(decoded), &written));
    /* Output buffer too small. */
    std::uint8_t small[2];
    REQUIRE_FALSE(util::base64_decode("Zm9vYmFy", small, sizeof(small), &written));
    /* A valid short input decodes. */
    REQUIRE(util::base64_decode("Zm9v", decoded, sizeof(decoded), &written));
    REQUIRE(written == 3);
}

TEST_CASE("base64: rejects non-canonical padding", "[REQ-004-07]")
{
    std::uint8_t decoded[16];
    std::size_t written = 0;
    /* Padding must match the final group length. */
    REQUIRE_FALSE(util::base64_decode("AAA==", decoded, sizeof(decoded), &written));
    REQUIRE_FALSE(util::base64_decode("AA=", decoded, sizeof(decoded), &written));
    REQUIRE_FALSE(util::base64_decode("AAAA=", decoded, sizeof(decoded), &written));
    REQUIRE_FALSE(util::base64_decode("AAA===", decoded, sizeof(decoded), &written));
    /* Embedded padding is invalid. */
    REQUIRE_FALSE(util::base64_decode("AA=A", decoded, sizeof(decoded), &written));
    REQUIRE_FALSE(util::base64_decode("A=AA", decoded, sizeof(decoded), &written));
    /* Canonical padded forms decode. */
    REQUIRE(util::base64_decode("AAA=", decoded, sizeof(decoded), &written));
    REQUIRE(written == 2);
    REQUIRE(util::base64_decode("AA==", decoded, sizeof(decoded), &written));
    REQUIRE(written == 1);
}

TEST_CASE("fingerprint: matches ssh-keygen -lf for a known ed25519 key",
          "[REQ-004-07][REQ-012-04]")
{
    /* Public blob of an ed25519 key generated with ssh-keygen; the expected
     * fingerprint is the one ssh-keygen -lf prints for it. */
    const std::string blob_b64 =
        "AAAAC3NzaC1lZDI1NTE5AAAAIKxr5O9SVY4zIJA34OxtRUWxS+HUxm0yjk4x8yranqJg";
    std::uint8_t blob[64];
    std::size_t blob_len = 0;
    REQUIRE(util::base64_decode(blob_b64, blob, sizeof(blob), &blob_len));
    REQUIRE(blob_len == 51);

    char fp[util::kFingerprintMaxLen];
    util::fingerprint(std::span<const std::uint8_t>(blob, blob_len), fp);
    REQUIRE(std::string(fp) == "SHA256:rtODS5sxtOcFvmjzsDx4uNEfiBtJyjfr9kod0TogvIg");
}

TEST_CASE("fingerprint: format is SHA256: plus unpadded Base64", "[REQ-004-07]")
{
    const std::vector<std::uint8_t> data = hex_to_bytes("00112233445566778899aabbccddeeff");
    char fp[util::kFingerprintMaxLen];
    util::fingerprint(std::span<const std::uint8_t>(data.data(), data.size()), fp);
    const std::string s(fp);
    REQUIRE(s.starts_with("SHA256:"));
    REQUIRE(s.size() == 7 + 43); /* 32 bytes -> 43 Base64 chars without padding */
    REQUIRE(s.find('=') == std::string::npos);
}

TEST_CASE("tokenize: whitespace tolerance and token cap", "[REQ-005-02]")
{
    std::string_view tokens[8];
    REQUIRE(util::tokenize("  fan   duty\t30  ", tokens, 8) == 3);
    REQUIRE(tokens[0] == "fan");
    REQUIRE(tokens[1] == "duty");
    REQUIRE(tokens[2] == "30");

    REQUIRE(util::tokenize("", tokens, 8) == 0);
    REQUIRE(util::tokenize("   ", tokens, 8) == 0);
    REQUIRE(util::tokenize("a b c", tokens, 2) == 2);
}

TEST_CASE("iequals: case-insensitive verb comparison", "[REQ-005-02]")
{
    REQUIRE(util::iequals("FAN", "fan"));
    REQUIRE(util::iequals("Key", "kEY"));
    REQUIRE_FALSE(util::iequals("fan", "fans"));
    REQUIRE_FALSE(util::iequals("fan", "f an"));
}