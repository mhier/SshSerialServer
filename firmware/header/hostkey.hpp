/* hostkey.hpp - SSH host key (SPEC-004, module "hostkey").
 *
 * Generates, persists and serves the Ed25519 SSH host key from LittleFS and
 * computes its OpenSSH-style SHA256 fingerprint. A single static instance;
 * the PEM lives in static storage. */
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "esp_err.h"
#include "util.hpp"

/* Load the PEM from LittleFS, or generate and persist a new key on first
 * boot. fs_mounted reflects the LittleFS mount result: when false, an
 * ephemeral in-RAM key is generated instead (host identity then changes every
 * boot - accepted, documented, REQ-002-03). Boot step 3 (REQ-002-01). */
esp_err_t hostkey_init(bool fs_mounted);

/* The host key in static storage: PKCS#8 DER (see hostkey.cpp for why the
 * key is DER and not PEM); valid until the next hostkey_regen(). The SSH
 * server re-reads it per session, so `hostkey regen` takes effect from the
 * next handshake. */
std::span<const std::uint8_t> hostkey_pem();

/* Write "SHA256:<b64>" of the public-key blob (the util routine, REQ-004-07),
 * so the device fingerprint compares directly with `ssh-keygen -lf`. */
void hostkey_fingerprint(char out[util::kFingerprintMaxLen]);

/* Generate a new key, persist it (when the filesystem is mounted), log a
 * warning about clients' known_hosts entries. */
esp_err_t hostkey_regen();

/* False for the ephemeral in-RAM key. */
bool hostkey_is_persistent();