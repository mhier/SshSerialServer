// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* util.cpp - implementation of the shared low-level utilities (header/util.hpp).
 *
 * Pure, ESP-IDF-free code compiled into both the firmware and the host unit
 * tests (SPEC-012). The SHA-256 and Base64 implementations are self-contained
 * so the fingerprint format (REQ-004-07) is identical on firmware and host and
 * compares directly with `ssh-keygen -lf`. */
#include "util.hpp"

namespace util {
namespace {

constexpr char kBase64Alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* SHA-256 round constants (FIPS 180-4, first 32 bits of the fractional parts
 * of the cube roots of the first 64 primes). */
constexpr std::uint32_t kSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
    0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
    0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
    0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

inline std::uint32_t rotr(std::uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32 - n));
}

void sha256_compress(std::uint32_t state[8], const std::uint8_t block[64])
{
    std::uint32_t w[64];
    for (unsigned i = 0; i < 16; ++i) {
        w[i] = (static_cast<std::uint32_t>(block[i * 4]) << 24) |
               (static_cast<std::uint32_t>(block[i * 4 + 1]) << 16) |
               (static_cast<std::uint32_t>(block[i * 4 + 2]) << 8) |
               static_cast<std::uint32_t>(block[i * 4 + 3]);
    }
    for (unsigned i = 16; i < 64; ++i) {
        const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    std::uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    std::uint32_t e = state[4], f = state[5], g = state[6], h = state[7];

    for (unsigned i = 0; i < 64; ++i) {
        const std::uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        const std::uint32_t ch = (e & f) ^ (~e & g);
        const std::uint32_t t1 = h + S1 + ch + kSha256K[i] + w[i];
        const std::uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const std::uint32_t t2 = S0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

} /* anonymous namespace */

std::size_t tokenize(std::string_view cmd, std::string_view *out, std::size_t max_tokens)
{
    std::size_t count = 0;
    std::size_t i = 0;
    const std::size_t len = cmd.size();
    while (i < len && count < max_tokens) {
        while (i < len && (cmd[i] == ' ' || cmd[i] == '\t' || cmd[i] == '\r' || cmd[i] == '\n')) {
            ++i;
        }
        if (i >= len) {
            break;
        }
        const std::size_t start = i;
        while (i < len && cmd[i] != ' ' && cmd[i] != '\t' && cmd[i] != '\r' && cmd[i] != '\n') {
            ++i;
        }
        out[count++] = cmd.substr(start, i - start);
    }
    return count;
}

bool iequals(std::string_view a, std::string_view b)
{
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') {
            ca = static_cast<char>(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = static_cast<char>(cb - 'A' + 'a');
        }
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

std::size_t base64_encode(std::span<const std::uint8_t> in, char *out, std::size_t out_cap,
                          bool padding)
{
    const std::size_t n = in.size();
    const std::size_t full_groups = n / 3;
    const std::size_t rem = n % 3;
    std::size_t needed = full_groups * 4;
    if (rem != 0) {
        needed += padding ? 4 : (rem == 1 ? 2 : 3);
    }
    if (out_cap < needed) {
        return 0;
    }

    std::size_t o = 0;
    std::size_t i = 0;
    for (; i + 3 <= n; i += 3) {
        const std::uint32_t v = (static_cast<std::uint32_t>(in[i]) << 16) |
                                (static_cast<std::uint32_t>(in[i + 1]) << 8) |
                                static_cast<std::uint32_t>(in[i + 2]);
        out[o++] = kBase64Alphabet[(v >> 18) & 0x3F];
        out[o++] = kBase64Alphabet[(v >> 12) & 0x3F];
        out[o++] = kBase64Alphabet[(v >> 6) & 0x3F];
        out[o++] = kBase64Alphabet[v & 0x3F];
    }
    if (rem == 1) {
        const std::uint32_t v = static_cast<std::uint32_t>(in[i]) << 16;
        out[o++] = kBase64Alphabet[(v >> 18) & 0x3F];
        out[o++] = kBase64Alphabet[(v >> 12) & 0x3F];
        if (padding) {
            out[o++] = '=';
            out[o++] = '=';
        }
    } else if (rem == 2) {
        const std::uint32_t v = (static_cast<std::uint32_t>(in[i]) << 16) |
                                (static_cast<std::uint32_t>(in[i + 1]) << 8);
        out[o++] = kBase64Alphabet[(v >> 18) & 0x3F];
        out[o++] = kBase64Alphabet[(v >> 12) & 0x3F];
        out[o++] = kBase64Alphabet[(v >> 6) & 0x3F];
        if (padding) {
            out[o++] = '=';
        }
    }
    return o;
}

namespace {

int base64_char_value(char c)
{
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    if (c == '+') {
        return 62;
    }
    if (c == '/') {
        return 63;
    }
    return -1;
}

} /* anonymous namespace */

bool base64_decode(std::string_view in, std::uint8_t *out, std::size_t out_cap,
                   std::size_t *written)
{
    std::size_t len = in.size();
    /* Trailing padding is optional in the accepted input (the fingerprint
     * format has none), but when present it must fill the final group. */
    std::size_t pad = 0;
    while (len > 0 && in[len - 1] == '=' && pad < 2) {
        --len;
        ++pad;
    }
    if (len % 4 == 1) {
        return false; /* impossible group */
    }
    if (pad > 0 && (len + pad) % 4 != 0) {
        return false; /* padding does not match the final group length */
    }

    std::size_t o = 0;
    std::uint32_t acc = 0;
    unsigned acc_bits = 0;
    for (std::size_t i = 0; i < len; ++i) {
        const int v = base64_char_value(in[i]);
        if (v < 0) {
            return false;
        }
        acc = (acc << 6) | static_cast<std::uint32_t>(v);
        acc_bits += 6;
        if (acc_bits >= 8) {
            acc_bits -= 8;
            if (o >= out_cap) {
                return false;
            }
            out[o++] = static_cast<std::uint8_t>((acc >> acc_bits) & 0xFF);
        }
    }
    if (acc_bits >= 8) {
        return false; /* leftover full byte not emitted */
    }
    *written = o;
    return true;
}

Sha256Digest sha256(std::span<const std::uint8_t> data)
{
    std::uint32_t state[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };

    const std::size_t n = data.size();
    std::size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        sha256_compress(state, data.data() + i);
    }

    /* Padding: 0x80, zeros, 64-bit big-endian bit length. */
    std::uint8_t tail[128];
    const std::size_t rem = n - i;
    for (std::size_t j = 0; j < rem; ++j) {
        tail[j] = data[i + j];
    }
    tail[rem] = 0x80;
    std::size_t tail_len = rem + 1;
    if (tail_len > 56) {
        for (std::size_t j = tail_len; j < 120; ++j) {
            tail[j] = 0x00;
        }
        tail_len = 120;
    } else {
        for (std::size_t j = tail_len; j < 56; ++j) {
            tail[j] = 0x00;
        }
        tail_len = 56;
    }
    const std::uint64_t bits = static_cast<std::uint64_t>(n) * 8u;
    for (unsigned j = 0; j < 8; ++j) {
        tail[tail_len + j] = static_cast<std::uint8_t>((bits >> (56 - 8 * j)) & 0xFF);
    }
    sha256_compress(state, tail);
    if (tail_len == 120) { /* the padding needed a second block */
        sha256_compress(state, tail + 64);
    }

    Sha256Digest digest;
    for (unsigned j = 0; j < 8; ++j) {
        digest.bytes[j * 4] = static_cast<std::uint8_t>((state[j] >> 24) & 0xFF);
        digest.bytes[j * 4 + 1] = static_cast<std::uint8_t>((state[j] >> 16) & 0xFF);
        digest.bytes[j * 4 + 2] = static_cast<std::uint8_t>((state[j] >> 8) & 0xFF);
        digest.bytes[j * 4 + 3] = static_cast<std::uint8_t>(state[j] & 0xFF);
    }
    return digest;
}

void fingerprint(std::span<const std::uint8_t> blob, char out[kFingerprintMaxLen])
{
    const Sha256Digest digest = sha256(blob);
    const std::span<const std::uint8_t> digest_span(digest.bytes, sizeof(digest.bytes));
    /* string_view, not the array literal: a range-for over "SHA256:" would
     * iterate the NUL terminator too. */
    constexpr std::string_view kPrefix = "SHA256:";
    std::size_t o = 0;
    for (const char c : kPrefix) {
        out[o++] = c;
    }
    o += base64_encode(digest_span, out + o, kFingerprintMaxLen - o - 1, false);
    out[o] = '\0';
}

} /* namespace util */