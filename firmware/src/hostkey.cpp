// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* hostkey.cpp - SSH host key implementation (header/hostkey.hpp, SPEC-004).
 *
 * Ed25519 host key generation (wolfCrypt), DER persistence on LittleFS and
 * the OpenSSH-style SHA256 fingerprint (util, REQ-004-07). No private key
 * material is ever compiled into the image (NFR-000-01).
 *
 * Storage format: the key is persisted as PKCS#8 DER and fed to wolfSSH as
 * WOLFSSH_FORMAT_ASN1, not as PEM: wolfSSH's PEM path calls
 * wc_CertPemToDer(PRIVATEKEY_TYPE), which wolfSSL rejects
 * (it only accepts certificate types) - even the wolfSSH echoserver example
 * loads WOLFSSH_FORMAT_ASN1. The DER includes the public key: wolfSSH signs
 * the exchange hash with wc_ed25519_sign_msg(), which requires pubKeySet, and
 * a private-only PKCS#8 leaves that unset. Keys stored in the earlier
 * private-only form are re-encoded on load. */
#include "hostkey.hpp"

#include <cstdio>
#include <cstring>

#include <fcntl.h>
#include <unistd.h>

#include <wolfssl/wolfcrypt/asn_public.h>
#include <wolfssl/wolfcrypt/ed25519.h>
#include <wolfssl/wolfcrypt/random.h>

#include "config.hpp"
#include "esp_log.h"

static const char *TAG = "hostkey";

/* LittleFS path of the persisted host key (REQ-003-02). LittleFS via VFS has
 * no meaningful file-mode bits; the 0600 semantics are a documentation note:
 * only the firmware reads the key. */
constexpr const char *kKeyPath = "/littlefs/ssh_host_ed25519_key";
/* The key is written here first and renamed over kKeyPath, so a failed write
 * never truncates the live key file. */
constexpr const char *kKeyTmpPath = "/littlefs/ssh_host_ed25519_key.tmp";

/* An Ed25519 PKCS#8 DER is ~150 B. */
constexpr std::size_t kKeyMaxLen = 512;
constexpr std::size_t kPubKeyLen = 32;
/* SSH wire-format public blob: u32(11) "ssh-ed25519" u32(32) key (51 B). */
constexpr std::size_t kBlobLen = 4 + 11 + 4 + kPubKeyLen;

namespace {

std::uint8_t s_key[kKeyMaxLen];
/* Staging buffer for a newly generated or decoded key; copied into s_key only
 * when the whole key is available, so a failed operation keeps the old key. */
std::uint8_t s_staging[kKeyMaxLen];
std::size_t s_key_len = 0;
std::uint8_t s_pub[kPubKeyLen] = {};
/* Mount result: persistence is possible at all. */
bool s_fs_mounted = false;
/* Actual state of the live key: true only after it was loaded from or written
 * to LittleFS. Distinct from s_fs_mounted: a mounted filesystem does not make
 * a key persistent when loading and writing it both failed. */
bool s_persistent = false;
bool s_resave = false;

/* RAII wrapper for the wolfCrypt RNG (SPEC-000: C-library objects that
 * allocate internally are owned by a wrapper and created in exactly one
 * place). Created only inside generate_key_der(), freed on scope exit. */
class Rng {
public:
    Rng() : ok_(wc_InitRng(&rng_) == 0) {}
    ~Rng() { wc_FreeRng(&rng_); }
    Rng(const Rng &) = delete;
    Rng &operator=(const Rng &) = delete;
    bool ok() const { return ok_; }
    WC_RNG &handle() { return rng_; }

private:
    WC_RNG rng_{};
    bool ok_;
};

/* Build the SSH wire-format public blob from the raw 32-byte public key. */
void build_blob(const std::uint8_t pub[kPubKeyLen], std::uint8_t out[kBlobLen])
{
    out[0] = 0;
    out[1] = 0;
    out[2] = 0;
    out[3] = 11;
    std::memcpy(out + 4, "ssh-ed25519", 11);
    out[15] = 0;
    out[16] = 0;
    out[17] = 0;
    out[18] = kPubKeyLen;
    std::memcpy(out + 19, pub, kPubKeyLen);
}

/* Extract the public key from a decoded private key. */
bool extract_public(ed25519_key &key, std::uint8_t out[kPubKeyLen])
{
    return wc_ed25519_make_public(&key, out, kPubKeyLen) == 0;
}

/* wolfSSL Ed25519 keygen, serialised to PKCS#8 DER into the static buffer
 * (SPEC-004: generate_key_der()). The static buffer keeps the previous key
 * when generation fails. */
bool generate_key_der()
{
    Rng rng;
    if (!rng.ok()) {
        ESP_LOGE(TAG, "RNG init failed");
        return false;
    }

    ed25519_key key;
    if (wc_ed25519_init(&key) != 0) {
        ESP_LOGE(TAG, "ed25519 key init failed");
        return false;
    }
    std::uint8_t pub[kPubKeyLen] = {};
    std::size_t der_len = 0;
    bool ok = false;
    do {
        if (wc_ed25519_make_key(&rng.handle(), ED25519_KEY_SIZE, &key) != 0) {
            ESP_LOGE(TAG, "ed25519 keygen failed");
            break;
        }
        if (!extract_public(key, pub)) {
            ESP_LOGE(TAG, "ed25519 public extraction failed");
            break;
        }
        const int len = wc_Ed25519KeyToDer(&key, s_staging, sizeof(s_staging));
        if (len <= 0 || static_cast<std::size_t>(len) > sizeof(s_staging)) {
            ESP_LOGE(TAG, "ed25519 DER export failed");
            break;
        }
        der_len = static_cast<std::size_t>(len);
        ok = true;
    } while (false);

    wc_ed25519_free(&key);
    if (ok) {
        std::memcpy(s_key, s_staging, der_len);
        std::memcpy(s_pub, pub, kPubKeyLen);
        s_key_len = der_len;
    }
    return ok;
}

/* Write the key to kKeyTmpPath, flush it and rename it over kKeyPath. Every
 * step is checked, so the live key file is either the previous complete key
 * or the new complete key. */
bool persist_key()
{
    const int fd = ::open(kKeyTmpPath, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        ESP_LOGE(TAG, "open %s for write failed", kKeyTmpPath);
        return false;
    }
    std::size_t left = s_key_len;
    std::size_t off = 0;
    bool ok = true;
    while (left > 0) {
        const ssize_t n = ::write(fd, s_key + off, left);
        if (n <= 0) {
            ESP_LOGE(TAG, "write %s failed", kKeyTmpPath);
            ok = false;
            break;
        }
        off += static_cast<std::size_t>(n);
        left -= static_cast<std::size_t>(n);
    }
    if (ok && ::fsync(fd) != 0) {
        ESP_LOGE(TAG, "fsync %s failed", kKeyTmpPath);
        ok = false;
    }
    if (::close(fd) != 0) {
        ESP_LOGE(TAG, "close %s failed", kKeyTmpPath);
        ok = false;
    }
    if (ok && std::rename(kKeyTmpPath, kKeyPath) != 0) {
        ESP_LOGE(TAG, "rename %s to %s failed", kKeyTmpPath, kKeyPath);
        ok = false;
    }
    if (!ok) {
        ::unlink(kKeyTmpPath);
    }
    return ok;
}

bool load_key()
{
    const int fd = ::open(kKeyPath, O_RDONLY, 0);
    if (fd < 0) {
        return false;
    }
    std::size_t total = 0;
    for (;;) {
        if (total >= kKeyMaxLen) {
            ESP_LOGE(TAG, "%s larger than %u bytes", kKeyPath,
                     static_cast<unsigned>(kKeyMaxLen));
            ::close(fd);
            return false;
        }
        const ssize_t n = ::read(fd, s_staging + total, kKeyMaxLen - total);
        if (n < 0) {
            ESP_LOGE(TAG, "read %s failed", kKeyPath);
            ::close(fd);
            return false;
        }
        if (n == 0) {
            break;
        }
        total += static_cast<std::size_t>(n);
    }
    ::close(fd);
    if (total == 0) {
        return false;
    }

    /* Recover the public key from the stored DER so the fingerprint is
     * available without regenerating anything. */
    ed25519_key key;
    if (wc_ed25519_init(&key) != 0) {
        return false;
    }
    word32 idx = 0;
    const bool decoded =
        wc_Ed25519PrivateKeyDecode(s_staging, &idx, &key, static_cast<word32>(total)) == 0;
    if (!decoded) {
        wc_ed25519_free(&key);
        ESP_LOGE(TAG, "%s could not be decoded", kKeyPath);
        return false;
    }
    std::uint8_t pub[kPubKeyLen] = {};
    const bool have_pub = extract_public(key, pub);
    /* Re-encode with the public key: wolfSSH needs pubKeySet for signing.
     * A private-only file from an older image is rewritten once. */
    const int der_len = wc_Ed25519KeyToDer(&key, s_staging, sizeof(s_staging));
    wc_ed25519_free(&key);
    if (!have_pub || der_len <= 0 ||
        static_cast<std::size_t>(der_len) > sizeof(s_staging)) {
        return false;
    }
    std::memcpy(s_key, s_staging, static_cast<std::size_t>(der_len));
    std::memcpy(s_pub, pub, kPubKeyLen);
    s_key_len = static_cast<std::size_t>(der_len);
    s_resave = s_key_len != total;
    return true;
}

} /* anonymous namespace */

esp_err_t hostkey_init(bool fs_mounted)
{
    s_fs_mounted = fs_mounted;
    s_persistent = false;
    if (fs_mounted) {
        /* A leftover temporary file stems from an interrupted write and is
         * stale: the live key only changes through a successful rename.
         * ENOENT (nothing to clean) is the normal case. */
        ::unlink(kKeyTmpPath);
    }
    if (fs_mounted && load_key()) {
        /* The loaded key is on LittleFS; a failed re-encode rewrite leaves the
         * previously stored key in place, so persistence is not affected. */
        s_persistent = true;
        ESP_LOGI(TAG, "host key loaded from %s", kKeyPath);
        if (s_resave && !persist_key()) {
            ESP_LOGW(TAG, "host key not rewritten in the current DER format");
        }
        return ESP_OK;
    }
    if (!generate_key_der()) {
        return ESP_FAIL;
    }
    if (!fs_mounted) {
        /* REQ-002-03: mount failed -> ephemeral in-RAM key; host identity
         * changes every boot (accepted, documented). */
        ESP_LOGW(TAG,
                 "LittleFS not mounted: using an ephemeral in-RAM host key; "
                 "the host identity changes every boot");
        return ESP_OK;
    }
    if (persist_key()) {
        s_persistent = true;
        ESP_LOGI(TAG, "host key stored at %s", kKeyPath);
    } else {
        /* The generated key is usable in RAM; hostkey_is_persistent() reports
         * the failed persistence. */
        ESP_LOGW(TAG,
                 "host key generated but not persisted: using an ephemeral "
                 "in-RAM key; the host identity changes on the next boot");
    }
    return ESP_OK;
}

std::span<const std::uint8_t> hostkey_der()
{
    return std::span<const std::uint8_t>(s_key, s_key_len);
}

void hostkey_fingerprint(char out[util::kFingerprintMaxLen])
{
    std::uint8_t blob[kBlobLen];
    build_blob(s_pub, blob);
    util::fingerprint(std::span<const std::uint8_t>(blob, sizeof(blob)), out);
}

esp_err_t hostkey_regen()
{
    if (!generate_key_der()) {
        return ESP_FAIL;
    }
    /* The new key is only in RAM until it is written to LittleFS. */
    s_persistent = false;
    ESP_LOGW(TAG,
             "host key regenerated; clients must update their known_hosts "
             "entry (the new fingerprint is shown by 'hostkey fp')");
    if (!s_fs_mounted) {
        ESP_LOGW(TAG,
                 "LittleFS not mounted: the regenerated key is ephemeral; the "
                 "host identity changes on the next boot");
        return ESP_OK;
    }
    if (!persist_key()) {
        ESP_LOGE(TAG,
                 "regenerated host key not persisted: the key is ephemeral and "
                 "the host identity changes on the next boot");
        return ESP_FAIL;
    }
    s_persistent = true;
    return ESP_OK;
}

bool hostkey_is_persistent()
{
    return s_persistent;
}