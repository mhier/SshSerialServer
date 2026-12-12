# SPEC-004 - hostkey (SSH host key)

**Classes:** `HostKey`
**Synopsis:** generates, persists and serves the Ed25519 SSH host key from
LittleFS and computes its OpenSSH-style SHA256 fingerprint.
**Implements:** `REQ-003-02`, `NFR-000-01`, `NFR-000-11`.
**Status:** Not Started (finalised 2026-12-12)

---

## Object lifecycle

A single static instance. `hostkey_init()` runs at boot step 3 (`REQ-002-01`):
it loads the PEM from LittleFS, or generates and persists a new key on first
boot. If the LittleFS mount failed (`REQ-002-03`), it generates an ephemeral
in-RAM key instead and logs a prominent warning (host identity then changes
every boot - accepted, documented). `hostkey_regen()` replaces the key in
place at runtime. The instance lives until reset.

## Dependencies

- External: wolfSSL (Ed25519 key generation, SHA256, base64), LittleFS
  (`joltwallet/littlefs`).
- Internal: `util` (fingerprint formatting, shared with keyring), `config`
  (file path, log tag).
- Dependents: `ssh_server` (PEM buffer at session start, fingerprint in the
  boot log and `hostkey fp`).

## Public interface description

`header/hostkey.hpp`:

- `esp_err_t hostkey_init(bool fs_mounted)` - load or generate as described
  above; `fs_mounted` reflects the LittleFS mount result.
- `std::span<const std::uint8_t> hostkey_pem()` - the PEM private key in
  static storage; valid until the next `hostkey_regen()`.
- `void hostkey_fingerprint(char out[48])` - writes `SHA256:<b64>` of the
  public-key blob (the `util` routine, `REQ-004-07`), so the device fingerprint
  compares directly with `ssh-keygen -lf`.
- `esp_err_t hostkey_regen()` - generate a new key, persist it (when the
  filesystem is mounted), log a warning about clients' `known_hosts` entries.
  Takes effect from the next handshake: `ssh_server` re-reads `hostkey_pem()`
  when it builds each session context; the running session keeps the old key.
- `bool hostkey_is_persistent()` - `false` for the ephemeral in-RAM key.

User contract: no exceptions; buffers are static; `hostkey_pem()` must not be
retained across a `hostkey_regen()` call in the same session (the SSH server
re-reads it per session).

## Internal interface description

none beyond the public interface.

## Private function description

- `generate_key_pem()` - wolfSSL Ed25519 keygen, serialised to PEM into the
  static buffer.
- `persist_key()` / `load_key()` - LittleFS file `/littlefs/ssh_host_ed25519_key`
  (PEM, private key only; 0600 file-mode semantics).
- `public_blob()` - builds the SSH wire-format public key (string
  `ssh-ed25519` + string blob) used for the fingerprint.

## Implementation

- At first boot the key is generated on the device; no private key material
  is ever compiled into the image (`NFR-000-01`, `REQ-003-02`).
- The fingerprint is printed on UART0 at boot (`REQ-002-04`, `NFR-000-11`)
  for out-of-band verification.
- `hostkey regen` is an exec command (SPEC-007); the round trip (fingerprint
  changes, clients see a new host key) is covered by QEMU-03.

## Tests

- QEMU-01 (generation + fingerprint in the boot log), QEMU-02 (identical
  fingerprint across a re-run on the same flash), QEMU-03 (`hostkey fp` /
  `hostkey regen` round trip) (`SPEC-012`).
