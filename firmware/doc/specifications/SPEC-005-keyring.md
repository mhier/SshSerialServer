# SPEC-005 - keyring (authorized SSH keys)

**Classes:** `Keyring`, pure core `keyring_core`
**Synopsis:** flat, NVS-backed authorized-key store with Kconfig seed import,
OpenSSH-line validation, SHA256 fingerprints and the session-key lockout
invariant.
**Implements:** `REQ-004-01` ... `REQ-004-07`, `NFR-000-03`.
**Status:** Implemented (finalised 2026-12-29)

---

## Object lifecycle

A single static instance. `keyring_init()` runs at boot step 1 (right after
NVS is up, `REQ-002-01`): it loads every NVS entry into the static table; if
the table is empty, the seed keys from `CONFIG_APP_SSH_ROOT_KEY` are imported
with origin `bootstrap` (`REQ-004-01`). The instance lives until reset; NVS
survives OTA untouched (`REQ-004-01`).

## Dependencies

- External: `nvs_flash`, wolfSSL (SHA256, base64 decode).
- Internal: `util` (fingerprint, base64, tokenising), `config`.
- Dependents: `ssh_server` (authentication match), `ssh_commands` (`key ...`
  commands), `status` (key count).

## Public interface description

`header/keyring.hpp`:

- `struct KeyEntry { std::uint16_t index; Origin origin; char
  type[kKeyEntryMaxType]; std::size_t type_len; std::uint8_t
  blob[kKeyEntryMaxBlob]; std::size_t blob_len; char
  comment[kKeyEntryMaxComment]; std::size_t comment_len; char
  fingerprint[56]; }` plus `type_view()`, `blob_view()`, `comment_view()`
  accessors - `Origin` = `bootstrap` | `nvs`, display only (`REQ-004-01`).
  The structure is a fixed, heap-free owning snapshot; returned values remain
  valid across later keyring mutations.
- `esp_err_t keyring_init()`.
- `std::size_t keyring_count()` - feeds `status: keys`.
- `std::optional<KeyEntry> keyring_at(std::size_t index)` - returns an owned
  copy of the entry, not views into the mutable slot table.
- `std::optional<std::size_t> keyring_find_blob(std::span<const std::uint8_t>
  blob)` / `keyring_find_fingerprint(std::string_view fp)`.
- `bool keyring_matches(std::span<const std::uint8_t> blob)` - the
  authentication check (`REQ-003-03`): decoded-blob equality, **no** origin
  or privilege distinction.
- `Result keyring_add(std::string_view line)` - validate (`REQ-004-03`),
  reject duplicates (including seed-imported keys), store with origin `nvs`,
  commit to NVS; `Result::message` is the exec reply (`added #<n> <type>
  SHA256:<fp>`, `REQ-004-05`).
- `Result keyring_remove(KeyRef ref)` - `KeyRef` = index or fingerprint;
  refuses when `ref` is the current session's key (`REQ-004-06`); prints the
  resulting list on success.
- `Result keyring_clear(std::string_view session_fingerprint)` - removes all
  keys except the session key; the mandatory `yes` confirmation is enforced
  by the command layer (SPEC-007).

`Result` (from `util`) = `{enum Code : Ok, ErrUsage, ErrNotFound, ErrDenied,
ErrStorage; std::string_view message}` - no exceptions (`SPEC-000`).

## Pure core (`src/keyring_core.hpp`, host-tested, no ESP-IDF)

- `parse_authorized_keys_line()` - full `REQ-004-03` validation: type
  whitelist exactly `ssh-ed25519`, `ssh-rsa`, `ecdsa-sha2-nistp256/384/521`
  (bound to the wolfSSL feature set, `SPEC-001-04`); `sk-*` and `ssh-dss`
  rejected explicitly with a reason; line = type + base64 blob + optional
  comment; blob base64-decodes and begins with the identical algorithm string
  with a well-formed inner length prefix.
- `nvs_blob_encode()/nvs_blob_decode()` - layout
  `[u8 origin][u16 type_len][type][u32 blob_len][blob][u16 comment_len][comment]`.
- `fingerprint()` - SHA256 over the decoded blob, Base64 without padding,
  `SHA256:` prefix (`REQ-004-07`), shared with hostkey via `util`.

## Internal interface description

none beyond the public interface (the SSH task is the only caller).

## Private function description

- `load_all()` / `store_entry()` / `compact()` - NVS namespace `sshkeys`,
  entry names `key/<n>` (n = 0 ... count-1). Write-safe protocol
  (`REQ-004-04`): `add` writes the new entry and renumbers/compacts only
  after the erase succeeded; `remove`/`clear` follow the same rule, so a
  power loss cannot leave an unparsable entry that blocks authentication.
  Entries that fail validation on load are skipped and logged.
- `import_seed()` - splits `CONFIG_APP_SSH_ROOT_KEY` on commas/newlines,
  parses each line via the core, imports valid lines with origin `bootstrap`,
  logs and skips malformed ones (`REQ-004-02`). An empty seed is a build
  error (`SPEC-001-05/09`, 2026-12-12 decision to keep the build failure), so
  the runtime empty/unparseable path is defensive only: warn and continue.

## Implementation

- Static table, `MAX_KEYS = 16` (Ed25519 blobs are 51 B, RSA-4096 ~535 B;
  worst case ~12 KB, well within NVS and DRAM, `REQ-004-04`).
- Key comparison is over the decoded blob, never the base64 text
  (`REQ-003-03`).
- Every operation logs the acting session fingerprint and the affected
  key's fingerprint (`REQ-004-06`).
- Lockout invariant: `keyring_remove`/`keyring_clear` take the executing
  session's fingerprint and refuse/skip that key; there is no root-key
  exception (`REQ-004-06`). The fingerprint is the command-slot session's own
  key, passed per dispatch call (`SPEC-007`); key commands only run in the
  command slot, so a parallel console session's key is not protected - it may
  be removed like any other non-own key, and the invariant still holds
  because the executing session's own key always remains (`REQ-004-06`,
  `NFR-000-03`). The keyring is touched only by the single SSH task
  (authentication during handshakes, key commands in the command slot), so
  no lock is needed.

## Tests

- Host (`SPEC-012`): line parsing/validation for every accepted and rejected
  type, blob structure checks, fingerprint format, duplicate detection,
  NVS-blob encode/decode round trip.
- QEMU-02 (persistence across a re-run), QEMU-04 (add/remove/clear and the
  lockout invariant, `REQ-004-06` acceptance) (`SPEC-012`).
