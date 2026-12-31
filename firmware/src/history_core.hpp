/* history_core.hpp - pure history-ring semantics (SPEC-010, host-tested).
 *
 * Ring/line semantics of the RPi console history (REQ-008-07): LF-delimited
 * lines, oldest-complete-line overflow, over-long-line truncation and the
 * unterminated trailing line. No ESP-IDF types; the module (src/serial_bridge.cpp)
 * provides the static buffers and the mutex; the host unit tests (SPEC-012)
 * provide the vectors. */
#pragma once

#include <cstddef>
#include <cstdint>

namespace history_core {

class History {
public:
    /* lines_buf: the byte budget for complete trailing lines (capacity bytes);
     * partial_buf: the unterminated trailing line (max_line bytes). Both are
     * caller-owned (static storage in the firmware). */
    History(std::uint8_t *lines_buf, std::size_t lines_cap, std::uint8_t *partial_buf,
            std::size_t partial_cap)
        : lines_(lines_buf), lines_cap_(lines_cap), lines_used_(0), partial_(partial_buf),
          partial_cap_(partial_cap), partial_len_(0)
    {
    }

    /* Append received bytes. LF (0x0A) delimits lines; CR alone does not, so
     * CRLF and progress-bar tricks stay coherent. An unterminated trailing
     * line is kept; a single line longer than the partial budget keeps its
     * most recent bytes. */
    void append(const std::uint8_t *data, std::size_t len)
    {
        if (partial_cap_ == 0) {
            /* No room for even the current line: no line can be formed, so
             * all received bytes are dropped. */
            return;
        }
        for (std::size_t i = 0; i < len; ++i) {
            const std::uint8_t b = data[i];
            if (partial_len_ == partial_cap_) {
                /* Keep the most recent partial_cap_ bytes of an over-long
                 * line (drop the oldest ones silently). */
                for (std::size_t j = 1; j < partial_cap_; ++j) {
                    partial_[j - 1] = partial_[j];
                }
                partial_[partial_cap_ - 1] = b;
            } else {
                partial_[partial_len_++] = b;
            }
            if (b == 0x0A) {
                commit_line(partial_, partial_len_);
                partial_len_ = 0;
            }
        }
    }

    /* Copy the stored content (complete trailing lines + the unterminated
     * trailing line) byte-exact and unlabelled into out; returns the number
     * of bytes written (bounded by out_cap). */
    std::size_t snapshot(std::uint8_t *out, std::size_t out_cap) const
    {
        std::size_t n = 0;
        const std::size_t take_lines = (lines_used_ < out_cap) ? lines_used_ : out_cap;
        for (std::size_t i = 0; i < take_lines; ++i) {
            out[n++] = lines_[i];
        }
        const std::size_t rest = out_cap - n;
        const std::size_t take_partial = (partial_len_ < rest) ? partial_len_ : rest;
        for (std::size_t i = 0; i < take_partial; ++i) {
            out[n++] = partial_[i];
        }
        return n;
    }

    /* Bytes a snapshot would return. */
    std::size_t size() const { return lines_used_ + partial_len_; }

    void clear()
    {
        lines_used_ = 0;
        partial_len_ = 0;
    }

private:
    /* Store one complete line including its trailing LF, dropping the oldest
     * complete lines while the byte budget is exceeded. */
    void commit_line(const std::uint8_t *line, std::size_t len)
    {
        if (len > lines_cap_) {
            /* The line alone exceeds the budget: keep its most recent bytes. */
            for (std::size_t i = 0; i < lines_cap_; ++i) {
                lines_[i] = line[len - lines_cap_ + i];
            }
            lines_used_ = lines_cap_;
            return;
        }
        while (lines_used_ + len > lines_cap_) {
            /* Drop the oldest complete line: everything up to and including
             * the first LF. */
            std::size_t j = 0;
            while (j < lines_used_ && lines_[j] != 0x0A) {
                ++j;
            }
            if (j >= lines_used_) {
                break; /* no complete line left to drop */
            }
            const std::size_t drop = j + 1;
            for (std::size_t i = 0; i + drop < lines_used_; ++i) {
                lines_[i] = lines_[i + drop];
            }
            lines_used_ -= drop;
        }
        for (std::size_t i = 0; i < len; ++i) {
            lines_[lines_used_ + i] = line[i];
        }
        lines_used_ += len;
    }

    std::uint8_t *lines_;
    std::size_t lines_cap_;
    std::size_t lines_used_;
    std::uint8_t *partial_;
    std::size_t partial_cap_;
    std::size_t partial_len_;
};

} /* namespace history_core */