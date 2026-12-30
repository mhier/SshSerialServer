# Security Analysis - ESP32SerialConsole Firmware

**Date:** 2026-12-30
**Scope:** remote attack vectors only; attacks requiring physical access are excluded.
**Target:** the current application code in `firmware/src/` and `firmware/header/`,
its build and cryptographic configuration, and the reachable wolfSSH integration.

## Method

Five independent models received the same audit brief:

- DeepSeek V4.1 Flash
- Qwen 4 35B
- GLM-5.3 Flash
- Muse Spark Open 816B
- Kimi K3.1 Pro

Reported candidates were deduplicated and traced through the current source. The
pre-existing version of this report was not used as vulnerability evidence.
Intended administrator capabilities and issues with no attacker-relevant impact
were rejected. This is a static source review, supplemented by existing QEMU
regression tests; it is not a live attack against the physical board.

## Resolution (2026-12-30)

Both findings were addressed after the analysis:

- F-01: each source IPv4 address is limited to two simultaneous
  pre-authentication handshakes and four newly accepted connections per
  one-second window. The checks run before allocating wolfSSH objects, and a
  successful handshake resets the source's rate window. The absolute handshake
  deadline remains unchanged because hardware RSA timing was not measured.
  Distributed connection floods still require management-network filtering.
- F-02: supplied usernames are no longer logged. Rejections still contain the
  bounded key type and fingerprint required for auditing, eliminating both
  control-character injection and oversized-username UART output.

The new QEMU regressions cover multiline and 30,000-byte usernames, the
per-source concurrent cap, immediate reconnect throttling, and the existing
absolute handshake deadline. All focused tests pass. The complete 46-test
CTest suite, including the host tests and all QEMU smoke tests, also passes.

## Verified findings

| ID | Severity | Finding | Attack and impact | Evidence | Model support | Recommendation |
| --- | --- | --- | --- | --- | --- | --- |
| F-01 | Medium | Sustained unauthenticated SSH connection-table exhaustion through reconnect churn | A network peer fills all four handshakes and keeps replacements queued. Legitimate SSH/SCP connections are refused while the churn continues. The absolute handshake deadline does not stop replacement connections, although recovery occurs within 180 seconds after the attack stops. | `src/ssh_server.cpp:58`, `:66-73`, `:998-1009`, `:1162-1185`, `:1319-1324`; `src/netif.cpp:392-420`; `test/qemu/test_concurrent.py:1027-1068` | 5/5 models | Add per-source pre-authentication and connection-rate limits, consider a shorter deadline after measuring RSA login time, and restrict SSH to a management network. Add a reconnect-churn test. |
| F-02 | Low | Unsafe unauthenticated username logging: audit-record forgery and blocking UART work | CR, LF, or terminal control bytes forge multiline UART audit records. A maximum-size username also makes the single SSH task emit tens of kilobytes through blocking UART0, delaying every SSH session. No authenticated session is gained. | `src/ssh_server.cpp:426-431`; `external/wolfssh/src/internal.c:11816-11820`, `:14785-14792`; `external/wolfssh/src/ssh.c:2135-2158`; ESP-IDF `components/log/src/log.c:38-44`, `components/newlib/src/reent_syscalls.c:32-43` | Log injection: Kimi K3.1 Pro and main review; blocking effect: DeepSeek V4.1 Flash and main review | Do not log the supplied username, or escape control bytes and cap its printed length. Add multiline and oversized-username regression tests. |

## Verification notes

### F-01 - Residual reconnect-flood denial of service

The server uses one fixed four-entry connection table for handshakes, active
sessions, and waiting commands. A full table causes `accept_connection()` to
close the new socket with `connection refused (connection limit)`. The existing
QEMU test fills the table with four unauthenticated peers and confirms that a
legitimate `status` command is then refused.

The current absolute handshake deadline fixes the older, more persistent attack
in which pre-authentication traffic kept the same entries alive indefinitely.
It does not provide admission fairness: an event-loop pass accepts from the
listen socket before stepping and expiring existing entries, and an attacker can
keep new TCP connections queued to occupy entries as they become free. This is
an availability issue only; other firmware functions continue, there is no
resource leak, and management access recovers after the flood stops.

### F-02 - Forged records and blocking logger work

wolfSSH obtains the username as an arbitrary length-delimited SSH string and
performs no character sanitisation in `wolfSSH_SetUsernameRaw()`. The firmware
compares it to the configured username, but first passes the supplied bytes to
`ESP_LOGW()` with `%.*s`. A newline therefore starts attacker-chosen text on a
new UART log line. The SSH connection remains unauthenticated and is rejected.

The same missing output cap has an availability effect. wolfSSH limits an input
packet to 35,000 bytes minus framing, still allowing a username of tens of
kilobytes. ESP-IDF's configured version-1 logger calls `vprintf()`, whose
console write path emits every byte through `esp_system_console_put_char()`.
Formatting such a rejection consequently delays the one task that services all
SSH connections. The packet limit, six-attempt-per-connection limit, and fixed
UART rate bound each individual stall; a watchdog reset was not established and
is not claimed. Capping the printed username addresses this effect independently
of the connection-table mitigation for F-01.

## Checked and rejected

- The previous exec-command out-of-bounds write is fixed. `exec_command` now has
  `kCmdMaxLen + 2` bytes and the terminator remains in bounds
  (`src/ssh_server.cpp:374-410`).
- The previous sparse-key-list omission is fixed. `key_list()` scans all
  physical keyring slots (`src/ssh_commands.cpp:239-259`).
- Authentication success is now logged only from the result callback after
  signature verification, not for unsigned probes or bad signatures
  (`src/ssh_server.cpp:459-476`, `:1225-1227`).
- Console forward data is discarded during detach, so unconsumed output for an
  old session is not delivered to the next session
  (`src/serial_bridge.cpp:338-353`).
- Plaintext Wi-Fi configuration and build artifacts were not reported as remote
  firmware vulnerabilities. No remote firmware path that reads or discloses
  those secrets was found, and obtaining local artifacts is outside this scope.
- Replay of the 4 KiB UART history is an explicit, documented console feature.
  Every authorised key already has full console and administrator authority, so
  replay does not bypass an implemented role or confidentiality boundary.
- Removing other authorised keys, flashing firmware, rotating the host key, and
  controlling the Pi are explicit capabilities of every authorised key. The
  requirements define one equal administrator class, so these actions do not
  cross a privilege boundary. The empty-keyring bootstrap import is a recovery
  mechanism; no remote NVS-erasure primitive was found.
- OTA is reachable only after SSH authentication. The fixed SCP destination,
  sequential inactive-slot writes, capacity bounds, image validation, and abort
  handling prevent path traversal, running-slot overwrite, and truncated-image
  commit. Lack of signed images and Secure Boot is a documented design decision,
  not an authentication bypass.
- Password and keyboard-interactive authentication are not advertised. Public
  key signature verification still occurs after the keyring callback; an
  unsigned authorised-key probe does not create a session.
- No reachable command injection, SCP path traversal, current exec-parser
  overflow, or authenticated/unauthenticated memory-corruption primitive was
  confirmed in the reviewed first-party paths.
- The vendored wolfSSH 1.6.0 change log includes fixes for the reviewed earlier
  remote vulnerabilities. Finite-field DH is compiled out in this FreeRTOS
  configuration, and SFTP and forwarding are not part of the shipped attack
  surface. No known third-party issue was included without a reachable path.
