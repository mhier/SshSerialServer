// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* keyring.hpp - authorized SSH keys (SPEC-005, module "keyring").
 *
 * Flat, NVS-backed authorized-key store: every key is equal (REQ-004-01), the
 * Kconfig seed is only the empty-keyring recovery source, and the one
 * lockout invariant is "the key that authenticated the current session cannot
 * be removed by that session" (REQ-004-06). A single static instance; the SSH
 * task is the only caller. */
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "esp_err.h"
#include "util.hpp"

enum class KeyOrigin : std::uint8_t {
    Bootstrap, /* imported from the Kconfig seed (display only) */
    Nvs,       /* added at runtime (display only) */
};

/* Bounds of the fixed owning snapshot returned by keyring_at() (no heap).
 * kKeyEntryMaxBlob matches keyring_core::kMaxBlobLen. */
constexpr std::size_t kKeyEntryMaxType = 64;
constexpr std::size_t kKeyEntryMaxBlob = 640;
constexpr std::size_t kKeyEntryMaxComment = 128;

/* Owned snapshot of one stored key: all fields are copied into the value, so
 * it stays valid across later keyring mutations and after the slot is removed
 * or reused. */
struct KeyEntry {
    std::uint16_t index;
    KeyOrigin origin;
    char type[kKeyEntryMaxType] = {}; /* e.g. "ssh-ed25519" */
    std::size_t type_len = 0;
    std::uint8_t blob[kKeyEntryMaxBlob] = {}; /* decoded SSH wire-format blob */
    std::size_t blob_len = 0;
    char comment[kKeyEntryMaxComment] = {};
    std::size_t comment_len = 0;
    char fingerprint[util::kFingerprintMaxLen] = {};

    std::string_view type_view() const { return {type, type_len}; }
    std::span<const std::uint8_t> blob_view() const { return {blob, blob_len}; }
    std::string_view comment_view() const { return {comment, comment_len}; }
};

/* A key reference: index or fingerprint (key remove <index|SHA256:fp>). */
struct KeyRef {
    std::optional<std::size_t> index;
    std::string_view fingerprint;
};

/* Load every NVS entry into the static table; import the seed keys when the
 * table is empty (REQ-004-01). Boot step 1, right after NVS is up. */
esp_err_t keyring_init();

/* Number of authorized keys; feeds `status: keys`. */
std::size_t keyring_count();

/* Owned snapshot of the key at index; std::nullopt when the slot is unused.
 * The returned value owns its data (no views into the mutable table). */
std::optional<KeyEntry> keyring_at(std::size_t index);

std::optional<std::size_t> keyring_find_blob(std::span<const std::uint8_t> blob);
std::optional<std::size_t> keyring_find_fingerprint(std::string_view fp);

/* The authentication check (REQ-003-03): decoded-blob equality, no origin or
 * privilege distinction. */
bool keyring_matches(std::span<const std::uint8_t> blob);

/* Validate (REQ-004-03), reject duplicates, store with origin nvs, commit to
 * NVS; Result::message is the exec reply ("added #<n> <type> SHA256:<fp>",
 * REQ-004-05). */
util::Result keyring_add(std::string_view line);

/* Remove any key; refuses when ref is the current session's key
 * (REQ-004-06). session_fingerprint authenticates the acting session. */
util::Result keyring_remove(KeyRef ref, std::string_view session_fingerprint);

/* Remove all keys except the session key; the mandatory "yes" confirmation is
 * enforced by the command layer (SPEC-007). */
util::Result keyring_clear(std::string_view session_fingerprint);

/* Fingerprint of a stored entry (for logging the acting session, REQ-004-06).
 * Valid while the entry exists. */
std::optional<std::string_view> keyring_fingerprint_of(std::size_t index);