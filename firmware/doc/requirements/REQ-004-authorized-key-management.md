# REQ-004 — Authorized Key Management (Keyring)

**Category:** Access control / keyring
**Status:** Changed (2026-12-29)

> **Changed (2026-12-29):** lockout protection is tied to the session that
> executes the key command; a key used by a concurrently active console session
> is not protected (`REQ-003-05`).

---

## REQ-004-01 — Flat key model: every authorized key is equal (Must)

There is **one** class of authorized key. Keys carry an *origin tag* shown for
information only (`bootstrap` / `nvs`) with **no behavioural consequence** — no
key is privileged, and every key is listed by `key list`, counts towards the key
count and can be removed by `key remove` / `key clear` under the rule in
`REQ-004-06`.

- **Bootstrap seed keys** — compiled in via Kconfig
  (`CONFIG_APP_SSH_ROOT_KEY`, one OpenSSH `authorized_keys` line per key,
  newline/comma separated). On first boot (or whenever the keyring is empty)
  they are imported into the NVS keyring with origin `bootstrap`; from then on
  they are ordinary keys. They are re-imported only if NVS is erased — the
  documented recovery path.
- **Runtime keys** — added with the `key add` exec command, origin `nvs`,
  stored in NVS, surviving reboot and OTA (NVS is untouched by OTA).

**Rationale:** a public key is not a secret, so seeding from Kconfig is safe,
and equal treatment avoids a second, half-tested code path for a "special" key.
Lockout is prevented by `REQ-004-06` instead (`NFR-000-03`).

> **Note (design decision):** the flat model replaces the earlier two-tier
> "immutable root key" model. The Kconfig key set is now a **seed for the
> keyring** (the empty-keyring recovery path), not a permanently forced key.

## REQ-004-02 — Validation of the bootstrap seed (Must)

- Each line must parse as a supported key. The seed keys are parsed once at boot;
  a malformed line is reported and skipped.
- An empty or completely unparseable `CONFIG_APP_SSH_ROOT_KEY` is **not** fatal:
  the boot logs a prominent warning that no recovery seed is available and
  continues serving (the runtime keyring may still hold keys from NVS).
- The seed set is the guaranteed way back in after an NVS erase, so it should
  still be configured even though the keys are no longer forced at runtime.

## REQ-004-03 — Accepted key types and blob validation (Must)

- Accepted types are **exactly those the pinned wolfSSH build can actually
  verify**: `ssh-ed25519`, `ssh-rsa`, `ecdsa-sha2-nistp256`,
  `ecdsa-sha2-nistp384`, `ecdsa-sha2-nistp521`. The accepted list is bound to
  the wolfSSH configuration in `user_settings.h` (`REQ-011-04`); a type whose
  backing algorithm is disabled there must not be accepted.
- **Security-key (FIDO/U2F) types are rejected**, explicitly and with a clear
  reason, even though a client may offer them: `sk-ssh-ed25519@openssh.com` and
  `sk-ecdsa-sha2-*@openssh.com`. wolfSSH has no security-key signature support,
  and treating an `sk-*` blob as its plain counterpart would not verify a real
  sk signature (which carries a flags byte, a signature counter and is bound to
  the application string) — so it must not be accepted, neither as a keyring
  entry nor as a bootstrap seed key. Legacy `ssh-dss` is likewise not accepted.
- Validation on `key add`: the line must consist of type string, base64 blob and
  optional comment; the blob must base64-decode and begin with the identical
  algorithm string as the declared type and have a well-formed inner length
  prefix. Anything else is rejected with a reason.
- Duplicate keys (same blob) are rejected, also when the duplicate already
  exists as a bootstrap seed key imported into the keyring.

## REQ-004-04 — Persistence format in NVS (Must)

- Namespace `sshkeys`; one entry per key, key name `key/<n>` (n = 0,1,2,…).
- Each blob holds: key type string, decoded SSH wire-format blob, comment and
  the origin tag (`bootstrap`/`nvs`, display only).
- The NVS keyring is write-safe: `key add` uses a commit, `key remove`
  compacts/renumbers only after the erase succeeded, so a power loss cannot
  leave an unparsable entry that blocks authentication.
- Capacity: at least 16 keys (Ed25519 blobs are 51 B, RSA-4096 ≈ 535 B, so
  this is a small fraction of NVS).

## REQ-004-05 — Key commands (Must)

| Command | Behaviour |
|---|---|
| `key add <authorized_keys line>` | validate, reject duplicates, store in NVS, print `added #<n> <type> SHA256:<fp>` |
| `key list` | table of index, origin (`bootstrap`/`nvs`, informational), type, comment, `SHA256:<fp>` |
| `key remove <index\|SHA256:fp>` | remove any key (bootstrap or runtime); refuse if it is the key of the current session (`REQ-004-06`); print the resulting list |
| `key clear yes` | remove **all** keys **except** the one that authenticated the current session; the `yes` confirmation argument is mandatory |

## REQ-004-06 — Lockout prevention (Must)

One rule, applied to every key without exception:

> **The key that authenticated the current session cannot be removed by that
> session** — neither by `key remove` nor by `key clear`.

- `key remove <the session's own key>` fails with an explicit message naming the
  fingerprint; `key clear yes` skips that key and reports that it did.
- Because removal always requires a session authenticated by *some* key, and
  that key cannot be the one being removed, the usable key count can never be
  driven to zero over SSH. Removing the last remaining key would require a
  session logged in with a different key that still exists.
- Removing a different key is always allowed - there is no root-key exception
  and no "key in use by no one" special case.
- The protected key is the key that authenticated the session executing the key
  command. Key commands only run in the command slot (`REQ-003-05`), so keyring
  modifications never overlap. A key that authenticated a concurrently active
  console session is not protected: `key remove` may remove it and
  `key clear yes` removes it like any other non-own key. The invariant still
  holds, because the executing session's own key always remains.
- Recovery when a key is lost: the Kconfig seed keys are re-imported after an
  NVS erase (documented in the README).
- All key operations are logged with the acting user and the fingerprints of
  both the session key and the affected key.

**Verification (`REQ-012`):** QEMU test 4 — log in with the only key and prove
both `key remove <own>` and `key clear yes` are refused; then add a runtime key,
log in with it, remove the seed key (allowed), and prove the seed key is
rejected afterwards while the runtime key still works.

## REQ-004-07 — Fingerprints (Must)

Fingerprints are computed as OpenSSH does: SHA-256 over the **decoded blob**,
printed Base64 without padding, prefixed `SHA256:`. The same routine is used for
`key list`, login logging and host-key display, so a fingerprint from the device
can be compared with `ssh-keygen -lf` on the host.
