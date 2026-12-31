/* keyring.cpp - authorized-key store implementation (header/keyring.hpp,
 * SPEC-005).
 *
 * Flat, NVS-backed store: every key is equal (REQ-004-01); the Kconfig seed
 * is only the empty-keyring recovery source. Fixed NVS slots key/0 .. key/15
 * make the store write-safe by construction: every mutation is a single
 * nvs_commit() per key, so a power loss can never leave an unparsable entry
 * that blocks authentication (REQ-004-04); no renumbering means no
 * write-then-compact window at all. */
#include "keyring.hpp"

#include <cstdio>
#include <cstring>

#include "config.hpp"
#include "esp_log.h"
#include "keyring_core.hpp"
#include "nvs_flash.h"

static const char *TAG = "keyring";

namespace {

/* Static reply buffers: Result::message is a view, and the keyring is only
 * ever touched by the SSH task (SPEC-002 shared-state table), so one buffer
 * per module is safe. */
char s_reply[96];

constexpr std::size_t kMaxKeys = config::kKeyringMaxKeys;
constexpr std::size_t kMaxBlob = keyring_core::kMaxBlobLen;
constexpr std::size_t kMaxType = kKeyEntryMaxType;
constexpr std::size_t kMaxComment = kKeyEntryMaxComment;
static_assert(kKeyEntryMaxBlob == keyring_core::kMaxBlobLen,
              "KeyEntry snapshot blob bound must match the keyring core");

struct Slot {
    bool used = false;
    std::uint8_t origin = keyring_core::kOriginNvs;
    char type[kMaxType] = {};
    std::size_t type_len = 0;
    std::uint8_t blob[kMaxBlob] = {};
    std::size_t blob_len = 0;
    char comment[kMaxComment] = {};
    std::size_t comment_len = 0;
    char fingerprint[util::kFingerprintMaxLen] = {};
};

Slot s_slots[kMaxKeys];

/* RAII wrapper for the NVS handle (SPEC-000: NVS handles are wrapped; the
 * handle is opened lazily per operation and closed when unused, REQ-002-02).
 * nvs_open does not allocate, the wrapper owns the open/close lifecycle. */
class NvsNamespace {
public:
    static std::optional<NvsNamespace> open(const char *ns, nvs_open_mode_t mode)
    {
        nvs_handle_t handle = 0;
        const esp_err_t err = nvs_open(ns, mode, &handle);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "nvs_open(%s) failed: %s", ns, esp_err_to_name(err));
            return std::nullopt;
        }
        return NvsNamespace(handle);
    }
    ~NvsNamespace() 
    {
        if (handle_ != 0) {
            nvs_close(handle_);
        }
    }
    NvsNamespace(const NvsNamespace &) = delete;
    NvsNamespace &operator=(const NvsNamespace &) = delete;
    /* Move: the factory result travels into std::optional. */
    NvsNamespace(NvsNamespace &&other) noexcept : handle_(other.handle_)
    {
        other.handle_ = 0;
    }

    nvs_handle_t handle() const { return handle_; }

private:
    explicit NvsNamespace(nvs_handle_t handle) : handle_(handle) {}
    nvs_handle_t handle_;
};

void slot_name(std::size_t index, char out[16])
{
    /* "key/<n>" - NVS key names are limited to 15 characters plus NUL. */
    std::snprintf(out, 16, "key/%u", static_cast<unsigned>(index));
}

void compute_fingerprint(Slot &slot)
{
    util::fingerprint(std::span<const std::uint8_t>(slot.blob, slot.blob_len),
                      slot.fingerprint);
}

bool store_to_nvs(nvs_handle_t handle, std::size_t index, const Slot &slot)
{
    std::uint8_t buf[1 + 2 + kMaxType + 4 + kMaxBlob + 2 + kMaxComment];
    const std::size_t len = keyring_core::nvs_blob_encode(
        slot.origin, std::string_view(slot.type, slot.type_len),
        std::span<const std::uint8_t>(slot.blob, slot.blob_len),
        std::string_view(slot.comment, slot.comment_len), buf, sizeof(buf));
    if (len == 0) {
        ESP_LOGE(TAG, "key %u: NVS blob encode failed", static_cast<unsigned>(index));
        return false;
    }
    char name[16];
    slot_name(index, name);
    const esp_err_t err = nvs_set_blob(handle, name, buf, len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "key %u: nvs_set_blob failed: %s", static_cast<unsigned>(index),
                 esp_err_to_name(err));
        return false;
    }
    return nvs_commit(handle) == ESP_OK;
}

/* Load and validate one stored entry; returns false (and logs) when the
 * record is malformed - such entries are skipped, never fatal (SPEC-005). */
bool load_slot(nvs_handle_t handle, std::size_t index, Slot &slot)
{
    char name[16];
    slot_name(index, name);
    std::uint8_t buf[1 + 2 + kMaxType + 4 + kMaxBlob + 2 + kMaxComment];
    size_t len = sizeof(buf);
    const esp_err_t err = nvs_get_blob(handle, name, buf, &len);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return false;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "key %u: unreadable (%s), skipped", static_cast<unsigned>(index),
                 esp_err_to_name(err));
        return false;
    }

    std::uint8_t origin = 0;
    std::string_view type;
    std::span<const std::uint8_t> blob;
    std::string_view comment;
    if (!keyring_core::nvs_blob_decode(buf, len, &origin, &type, &blob, &comment) ||
        type.size() > kMaxType || blob.size() > kMaxBlob || comment.size() > kMaxComment ||
        !keyring_core::is_accepted_type(type) ||
        !keyring_core::validate_blob(type, blob)) {
        ESP_LOGW(TAG, "key %u: invalid record, skipped", static_cast<unsigned>(index));
        return false;
    }

    slot = Slot{};
    slot.used = true;
    slot.origin = origin;
    slot.type_len = type.size();
    std::memcpy(slot.type, type.data(), slot.type_len);
    slot.blob_len = blob.size();
    std::memcpy(slot.blob, blob.data(), slot.blob_len);
    slot.comment_len = comment.size();
    std::memcpy(slot.comment, comment.data(), slot.comment_len);
    compute_fingerprint(slot);
    return true;
}

/* Import the Kconfig seed keys when the keyring is empty (REQ-004-01/02).
 * Malformed lines are reported and skipped; an empty seed is defensive-only
 * (the build enforces a non-empty seed, SPEC-001-09). */
void import_seed(nvs_handle_t handle)
{
    std::string_view seed = config::kSeedKeys;
    std::size_t imported = 0;
    std::size_t pos = 0;
    while (pos <= seed.size()) {
        const std::size_t sep = seed.find_first_of(",\n", pos);
        std::string_view line = (sep == std::string_view::npos)
                                    ? seed.substr(pos)
                                    : seed.substr(pos, sep - pos);
        pos = (sep == std::string_view::npos) ? seed.size() + 1 : sep + 1;

        /* Trim. */
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t' ||
                                 line.front() == '\r')) {
            line.remove_prefix(1);
        }
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t' ||
                                 line.back() == '\r')) {
            line.remove_suffix(1);
        }
        if (line.empty()) {
            continue;
        }

        std::uint8_t blob[kMaxBlob];
        std::size_t blob_len = 0;
        const keyring_core::ParseResult parsed =
            keyring_core::parse_authorized_keys_line(line, blob, sizeof(blob), &blob_len);
        if (parsed.error != keyring_core::ParseError::None) {
            ESP_LOGW(TAG, "seed key skipped (%s): %.*s", parsed.reason,
                     static_cast<int>(line.size() > 40 ? 40 : line.size()), line.data());
            continue;
        }
        if (keyring_find_blob(std::span<const std::uint8_t>(blob, blob_len))) {
            ESP_LOGW(TAG, "seed key duplicate, skipped");
            continue;
        }

        const std::size_t index = [&]() -> std::size_t {
            for (std::size_t i = 0; i < kMaxKeys; ++i) {
                if (!s_slots[i].used) {
                    return i;
                }
            }
            return kMaxKeys;
        }();
        if (index >= kMaxKeys) {
            ESP_LOGW(TAG, "seed keyring full, remaining seed keys skipped");
            break;
        }

        Slot &slot = s_slots[index];
        slot = Slot{};
        slot.used = true;
        slot.origin = keyring_core::kOriginBootstrap;
        slot.type_len = parsed.key.type.size();
        std::memcpy(slot.type, parsed.key.type.data(), slot.type_len);
        slot.blob_len = parsed.key.blob.size();
        std::memcpy(slot.blob, parsed.key.blob.data(), slot.blob_len);
        slot.comment_len =
            parsed.key.comment.size() < kMaxComment ? parsed.key.comment.size() : kMaxComment;
        std::memcpy(slot.comment, parsed.key.comment.data(), slot.comment_len);
        compute_fingerprint(slot);

        if (!store_to_nvs(handle, index, slot)) {
            ESP_LOGE(TAG, "seed key %u could not be stored", static_cast<unsigned>(index));
            slot.used = false;
            continue;
        }
        ESP_LOGI(TAG, "seed key #%u imported: %.*s %s", static_cast<unsigned>(index),
                 static_cast<int>(slot.type_len), slot.type, slot.fingerprint);
        ++imported;
    }
    if (imported == 0) {
        ESP_LOGW(TAG,
                 "no bootstrap seed keys imported - the Kconfig seed is empty "
                 "or unparseable; there is no recovery path after an NVS erase");
    }
}

} /* anonymous namespace */

esp_err_t keyring_init()
{
    const auto ns = NvsNamespace::open(config::kKeyringNamespace, NVS_READWRITE);
    if (!ns) {
        return ESP_FAIL;
    }

    std::size_t count = 0;
    for (std::size_t i = 0; i < kMaxKeys; ++i) {
        if (load_slot(ns->handle(), i, s_slots[i])) {
            ++count;
        }
    }

    if (count == 0) {
        ESP_LOGI(TAG, "keyring empty; importing the bootstrap seed");
        import_seed(ns->handle());
    }
    ESP_LOGI(TAG, "keyring: %u authorized key(s)", static_cast<unsigned>(keyring_count()));
    return ESP_OK;
}

std::size_t keyring_count()
{
    std::size_t count = 0;
    for (std::size_t i = 0; i < kMaxKeys; ++i) {
        if (s_slots[i].used) {
            ++count;
        }
    }
    return count;
}

std::optional<KeyEntry> keyring_at(std::size_t index)
{
    if (index >= kMaxKeys || !s_slots[index].used) {
        return std::nullopt;
    }
    const Slot &slot = s_slots[index];
    KeyEntry entry;
    entry.index = static_cast<std::uint16_t>(index);
    entry.origin = (slot.origin == keyring_core::kOriginBootstrap) ? KeyOrigin::Bootstrap
                                                                   : KeyOrigin::Nvs;
    entry.type_len = slot.type_len;
    std::memcpy(entry.type, slot.type, slot.type_len);
    entry.blob_len = slot.blob_len;
    std::memcpy(entry.blob, slot.blob, slot.blob_len);
    entry.comment_len = slot.comment_len;
    std::memcpy(entry.comment, slot.comment, slot.comment_len);
    std::memcpy(entry.fingerprint, slot.fingerprint, util::kFingerprintMaxLen);
    return entry;
}

std::optional<std::size_t> keyring_find_blob(std::span<const std::uint8_t> blob)
{
    for (std::size_t i = 0; i < kMaxKeys; ++i) {
        const Slot &slot = s_slots[i];
        if (slot.used && slot.blob_len == blob.size() &&
            std::memcmp(slot.blob, blob.data(), blob.size()) == 0) {
            return i;
        }
    }
    return std::nullopt;
}

std::optional<std::size_t> keyring_find_fingerprint(std::string_view fp)
{
    for (std::size_t i = 0; i < kMaxKeys; ++i) {
        const Slot &slot = s_slots[i];
        if (slot.used &&
            std::string_view(slot.fingerprint, std::strlen(slot.fingerprint)) == fp) {
            return i;
        }
    }
    return std::nullopt;
}

bool keyring_matches(std::span<const std::uint8_t> blob)
{
    /* Decoded-blob equality, no origin or privilege distinction (REQ-003-03,
     * REQ-004-01). */
    return keyring_find_blob(blob).has_value();
}

std::optional<std::string_view> keyring_fingerprint_of(std::size_t index)
{
    if (index >= kMaxKeys || !s_slots[index].used) {
        return std::nullopt;
    }
    return std::string_view(s_slots[index].fingerprint,
                            std::strlen(s_slots[index].fingerprint));
}

util::Result keyring_add(std::string_view line)
{
    std::uint8_t blob[kMaxBlob];
    std::size_t blob_len = 0;
    const keyring_core::ParseResult parsed =
        keyring_core::parse_authorized_keys_line(line, blob, sizeof(blob), &blob_len);
    if (parsed.error != keyring_core::ParseError::None) {
        return {util::ResultCode::ErrUsage, parsed.reason};
    }

    if (keyring_find_blob(std::span<const std::uint8_t>(blob, blob_len))) {
        return {util::ResultCode::ErrDenied, "key already present"};
    }

    std::size_t index = kMaxKeys;
    for (std::size_t i = 0; i < kMaxKeys; ++i) {
        if (!s_slots[i].used) {
            index = i;
            break;
        }
    }
    if (index >= kMaxKeys) {
        return {util::ResultCode::ErrStorage, "keyring full (16 keys)"};
    }

    const auto ns = NvsNamespace::open(config::kKeyringNamespace, NVS_READWRITE);
    if (!ns) {
        return {util::ResultCode::ErrStorage, "NVS unavailable"};
    }

    Slot &slot = s_slots[index];
    slot = Slot{};
    slot.used = true;
    slot.origin = keyring_core::kOriginNvs;
    slot.type_len = parsed.key.type.size();
    std::memcpy(slot.type, parsed.key.type.data(), slot.type_len);
    slot.blob_len = parsed.key.blob.size();
    std::memcpy(slot.blob, parsed.key.blob.data(), slot.blob_len);
    slot.comment_len =
        parsed.key.comment.size() < kMaxComment ? parsed.key.comment.size() : kMaxComment;
    std::memcpy(slot.comment, parsed.key.comment.data(), slot.comment_len);
    compute_fingerprint(slot);

    if (!store_to_nvs(ns->handle(), index, slot)) {
        slot.used = false;
        return {util::ResultCode::ErrStorage, "NVS write failed"};
    }

    ESP_LOGI(TAG, "key added #%u: %.*s %s", static_cast<unsigned>(index),
             static_cast<int>(slot.type_len), slot.type, slot.fingerprint);

    std::snprintf(s_reply, sizeof(s_reply), "added #%u %.*s %s",
                  static_cast<unsigned>(index), static_cast<int>(slot.type_len), slot.type,
                  slot.fingerprint);
    return {util::ResultCode::Ok, std::string_view(s_reply, std::strlen(s_reply))};
}

util::Result keyring_remove(KeyRef ref, std::string_view session_fingerprint)
{
    std::optional<std::size_t> index;
    if (ref.index) {
        index = *ref.index;
        if (*index >= kMaxKeys || !s_slots[*index].used) {
            return {util::ResultCode::ErrNotFound, "no such key"};
        }
    } else {
        index = keyring_find_fingerprint(ref.fingerprint);
        if (!index) {
            return {util::ResultCode::ErrNotFound, "no such key"};
        }
    }

    /* Lockout invariant (REQ-004-06): the key that authenticated the current
     * session cannot be removed by that session. */
    if (std::string_view(s_slots[*index].fingerprint,
                         std::strlen(s_slots[*index].fingerprint)) == session_fingerprint) {
        ESP_LOGW(TAG, "removal of the session's own key #%u refused",
                 static_cast<unsigned>(*index));
        return {util::ResultCode::ErrDenied,
                "refusing to remove the key of the current session"};
    }

    const auto ns = NvsNamespace::open(config::kKeyringNamespace, NVS_READWRITE);
    if (!ns) {
        return {util::ResultCode::ErrStorage, "NVS unavailable"};
    }

    char name[16];
    slot_name(*index, name);
    const esp_err_t err = nvs_erase_key(ns->handle(), name);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGE(TAG, "nvs_erase_key(%s) failed: %s", name, esp_err_to_name(err));
        return {util::ResultCode::ErrStorage, "NVS erase failed"};
    }
    if (nvs_commit(ns->handle()) != ESP_OK) {
        ESP_LOGE(TAG, "nvs_commit failed after erase");
        return {util::ResultCode::ErrStorage, "NVS commit failed"};
    }

    ESP_LOGI(TAG, "key #%u removed (session %.*s)", static_cast<unsigned>(*index),
             static_cast<int>(session_fingerprint.size() > 20 ? 20 : session_fingerprint.size()),
             session_fingerprint.data());
    s_slots[*index] = Slot{};
    return {util::ResultCode::Ok, "removed"};
}

util::Result keyring_clear(std::string_view session_fingerprint)
{
    const auto ns = NvsNamespace::open(config::kKeyringNamespace, NVS_READWRITE);
    if (!ns) {
        return {util::ResultCode::ErrStorage, "NVS unavailable"};
    }

    /* Pass 1: erase the NVS entries and commit before any RAM slot is
     * cleared. A failure (or a reboot) in between then leaves both views
     * consistent: the uncommitted NVS edits revert and the RAM still holds
     * the keys (write-safe protocol, REQ-004-04). */
    std::size_t removed = 0;
    bool kept = false;
    for (std::size_t i = 0; i < kMaxKeys; ++i) {
        if (!s_slots[i].used) {
            continue;
        }
        if (std::string_view(s_slots[i].fingerprint,
                             std::strlen(s_slots[i].fingerprint)) == session_fingerprint) {
            /* The session key is never removed (REQ-004-06). */
            kept = true;
            continue;
        }
        char name[16];
        slot_name(i, name);
        const esp_err_t err = nvs_erase_key(ns->handle(), name);
        if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGE(TAG, "nvs_erase_key(%s) failed: %s", name, esp_err_to_name(err));
            return {util::ResultCode::ErrStorage, "NVS erase failed"};
        }
        ++removed;
    }
    if (removed > 0 && nvs_commit(ns->handle()) != ESP_OK) {
        ESP_LOGE(TAG, "nvs_commit failed after clear");
        return {util::ResultCode::ErrStorage, "NVS commit failed"};
    }

    /* Pass 2: the NVS view is committed; clearing the RAM slots now cannot
     * fail, so the two views can never diverge. */
    for (std::size_t i = 0; i < kMaxKeys; ++i) {
        if (!s_slots[i].used) {
            continue;
        }
        if (std::string_view(s_slots[i].fingerprint,
                             std::strlen(s_slots[i].fingerprint)) == session_fingerprint) {
            continue;
        }
        ESP_LOGI(TAG, "key #%u removed by clear (session %.*s)",
                 static_cast<unsigned>(i),
                 static_cast<int>(session_fingerprint.size() > 20 ? 20
                                                                  : session_fingerprint.size()),
                 session_fingerprint.data());
        s_slots[i] = Slot{};
    }

    std::snprintf(s_reply, sizeof(s_reply), "cleared %u key(s)%s",
                  static_cast<unsigned>(removed), kept ? ", session key kept" : "");
    return {util::ResultCode::Ok, std::string_view(s_reply, std::strlen(s_reply))};
}