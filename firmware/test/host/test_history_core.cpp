/* test_history_core.cpp - host unit tests for the pure history ring
 * (src/history_core.hpp). Vectors per SPEC-012; requirement IDs per
 * REQ-012-04. */
#include "catch.hpp"
#include "history_core.hpp"

#include <cstring>
#include <string>

namespace {

std::string snap(const history_core::History &h, std::uint8_t *buf, std::size_t cap)
{
    const std::size_t n = h.snapshot(buf, cap);
    return std::string(reinterpret_cast<const char *>(buf), n);
}

} /* anonymous namespace */

TEST_CASE("history: LF delimits lines; CR alone does not split", "[REQ-008-07]")
{
    std::uint8_t lines[64];
    std::uint8_t partial[64];
    history_core::History h(lines, sizeof(lines), partial, sizeof(partial));

    h.append(reinterpret_cast<const std::uint8_t *>("a\nb\nc\n"), 6);
    std::uint8_t out[64];
    REQUIRE(snap(h, out, sizeof(out)) == "a\nb\nc\n");

    /* CR alone does not split: CRLF stays coherent. */
    history_core::History h2(lines, sizeof(lines), partial, sizeof(partial));
    h2.append(reinterpret_cast<const std::uint8_t *>("line\r\nnext\r"), 11);
    REQUIRE(snap(h2, out, sizeof(out)) == "line\r\nnext\r");
}

TEST_CASE("history: overflow drops the oldest complete lines", "[REQ-008-07]")
{
    std::uint8_t lines[16];
    std::uint8_t partial[64];
    history_core::History h(lines, sizeof(lines), partial, sizeof(partial));

    h.append(reinterpret_cast<const std::uint8_t *>("aaa\nbbb\nccc\nddd\neee\nfff\n"), 24);
    /* 5-byte lines; the 16-byte budget keeps the 4 newest complete lines. */
    std::uint8_t out[64];
    REQUIRE(snap(h, out, sizeof(out)) == "ccc\nddd\neee\nfff\n");
}

TEST_CASE("history: an over-long line keeps its most recent bytes", "[REQ-008-07]")
{
    std::uint8_t lines[64];
    std::uint8_t partial[8]; /* max_line = 8 */
    history_core::History h(lines, sizeof(lines), partial, sizeof(partial));

    h.append(reinterpret_cast<const std::uint8_t *>("123456789AB\n"), 12);
    std::uint8_t out[64];
    /* The line keeps its most recent bytes: the partial budget is 8 bytes,
     * so the most recent 8 stream bytes ("56789AB\n") are kept. */
    REQUIRE(snap(h, out, sizeof(out)) == "56789AB\n");
}

TEST_CASE("history: an unterminated trailing line is kept as-is", "[REQ-008-07]")
{
    std::uint8_t lines[64];
    std::uint8_t partial[64];
    history_core::History h(lines, sizeof(lines), partial, sizeof(partial));

    h.append(reinterpret_cast<const std::uint8_t *>("done\nprompt$ "), 13);
    std::uint8_t out[64];
    /* Byte-exact and unlabelled: no marker, separator or trailing text. */
    REQUIRE(snap(h, out, sizeof(out)) == "done\nprompt$ ");
}

TEST_CASE("history: snapshot is byte-exact including ANSI/VT sequences",
          "[REQ-008-07]")
{
    std::uint8_t lines[128];
    std::uint8_t partial[128];
    history_core::History h(lines, sizeof(lines), partial, sizeof(partial));

    const std::string data = "\x1b[2J\x1b[Hbooting...\r\n[  OK  ] done\n";
    h.append(reinterpret_cast<const std::uint8_t *>(data.data()), data.size());
    std::uint8_t out[128];
    REQUIRE(snap(h, out, sizeof(out)) == data);
}

TEST_CASE("history: clear empties the ring", "[REQ-008-07]")
{
    std::uint8_t lines[64];
    std::uint8_t partial[64];
    history_core::History h(lines, sizeof(lines), partial, sizeof(partial));
    h.append(reinterpret_cast<const std::uint8_t *>("x\n"), 2);
    REQUIRE(h.size() == 2);
    h.clear();
    REQUIRE(h.size() == 0);
    std::uint8_t out[64];
    REQUIRE(snap(h, out, sizeof(out)) == "");
}

TEST_CASE("history: a zero partial capacity discards all input", "[REQ-008-07]")
{
    std::uint8_t lines[64];
    history_core::History h(lines, sizeof(lines), nullptr, 0);

    h.append(reinterpret_cast<const std::uint8_t *>("abc\ndef\nprompt$ "), 17);
    REQUIRE(h.size() == 0);
    std::uint8_t out[64];
    REQUIRE(snap(h, out, sizeof(out)) == "");
}

TEST_CASE("history: snapshot is bounded by the output capacity", "[REQ-008-07]")
{
    std::uint8_t lines[64];
    std::uint8_t partial[64];
    history_core::History h(lines, sizeof(lines), partial, sizeof(partial));
    h.append(reinterpret_cast<const std::uint8_t *>("abcdefgh\n"), 9);
    std::uint8_t out[4];
    REQUIRE(h.snapshot(out, sizeof(out)) == 4);
}