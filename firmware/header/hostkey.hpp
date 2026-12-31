// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* hostkey.hpp - SSH host key (SPEC-004, module "hostkey").
 *
 * Generates, persists and serves the Ed25519 SSH host key from LittleFS and
 * computes its OpenSSH-style SHA256 fingerprint. A single static instance;
 * the PKCS#8 DER key lives in static storage. */
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "esp_err.h"
#include "util.hpp"

/* Load the DER key from LittleFS, or generate and persist a new key on first
 * boot. fs_mounted reflects the LittleFS mount result; when false, an
 * ephemeral in-RAM key is generated instead (host identity then changes every
 * boot - accepted, documented, REQ-002-03). A failed write also leaves an
 * ephemeral in-RAM key: it is still usable, hostkey_is_persistent() reports
 * the failure and the call returns ESP_OK. ESP_FAIL only when key generation
 * itself fails. Boot step 3 (REQ-002-01). */
esp_err_t hostkey_init(bool fs_mounted);

/* The host key in static storage: PKCS#8 DER (see hostkey.cpp for why the
 * key is DER and not PEM); valid until the next hostkey_regen(). The SSH
 * server re-reads it per session, so `hostkey regen` takes effect from the
 * next handshake. */
std::span<const std::uint8_t> hostkey_der();

/* Write "SHA256:<b64>" of the public-key blob (the util routine, REQ-004-07),
 * so the device fingerprint compares directly with `ssh-keygen -lf`. */
void hostkey_fingerprint(char out[util::kFingerprintMaxLen]);

/* Generate a new key, persist it when the filesystem is mounted, and log a
 * warning about clients' known_hosts entries. On a persistence failure the
 * new key stays live in RAM as an ephemeral key and the call returns
 * ESP_FAIL; on a generation failure the previous key is kept and ESP_FAIL is
 * returned. */
esp_err_t hostkey_regen();

/* True only while the live key is stored on LittleFS; false for an ephemeral
 * in-RAM key (filesystem not mounted or persisting it failed). */
bool hostkey_is_persistent();