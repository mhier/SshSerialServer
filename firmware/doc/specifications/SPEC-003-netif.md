# SPEC-003 - netif (network backend)

**Classes:** `Netif`
**Synopsis:** compile-time-selected network backend (Wi-Fi STA for hardware,
OpenCores Ethernet for QEMU) exposing one ready/socket contract to the SSH
server.
**Implements:** `REQ-010-01` ... `REQ-010-06`, `NFR-000-09`.
**Status:** Implemented (finalised 2026-12-29)

---

## Object lifecycle

A single static instance, initialised once from `app_main` (boot step 4,
`REQ-002-01`) via `netif_init()`. It lives until reset; there is no runtime
teardown. Wi-Fi disconnect/reconnect is handled inside the backend (indefinite
retry with backoff), never by re-initialising the module.

## Dependencies

- External: `esp_netif`, lwIP BSD sockets; `esp_wifi` (wifi backend only);
  `esp_eth` with the OpenCores driver (qemu_eth backend only).
- Internal: `config` (Kconfig values), `util` (logging).
- Dependents: `ssh_server` (listen socket only). Nothing above `netif` may
  reference backend internals (`REQ-010-04`).

## Public interface description

`header/netif.hpp`:

- `esp_err_t netif_init()` - bring up the selected backend. Called once;
  failure is fatal (`REQ-002-01`). Returns the ESP-IDF error for the log.
- `bool netif_is_ready()` - the netif is up and a listen socket may be
  created. True even before a link is fully up (the SSH task starts without
  waiting for DHCP, `REQ-010-05`).
- `bool netif_get_ip_str(char *out, size_t cap)` - copy the current IPv4
  string; `false` while no address is held. Non-blocking.
- `int netif_create_listen_socket(uint16_t port)` - create, bind
  (INADDR_ANY) and listen on `port` with backlog 4; returns the fd or -1
  (`errno` set). Backlog 4 matches the SSH connection table bound
  (`SPEC-006`): waiting command connections are accepted by the SSH task
  promptly instead of sitting in the TCP backlog, and the task's fixed table
  bounds concurrent, waiting and refused connections (`REQ-003-05`).
- `LinkInfo netif_get_link()` - `struct LinkInfo { Backend backend; bool
  has_ip; char ip[16]; int8_t rssi_dbm; bool eth_link_up; bool retry_pending;
  }`; `rssi_dbm` is valid only on wifi (`esp_wifi_sta_get_ap_info()`),
  `eth_link_up` only on qemu_eth, and `retry_pending` only on wifi (true while
  no IP is held and a reconnect attempt is armed or waiting to be rearmed, the
  "offline, retry pending" state). Feeds `status` (`REQ-005-05`) as
  `wifi_retry` (`pending`/`idle`, SPEC-007).

User contract: all calls are non-blocking and safe before IP acquisition; no
exceptions; the struct is returned by value (POD).

## Internal interface description

none - the module is self-contained behind its public contract.

## Private function description

- WiFi branch (`netif.cpp`): `wifi_event_handler()` (registered with
  `extern "C"`): `WIFI_EVENT_STA_GOT_IP` logs the IP;
  `WIFI_EVENT_STA_DISCONNECTED` schedules a reconnect with exponential
  backoff 1 s ... 30 s (capped, indefinite, `REQ-010-02`); IP changes are
  logged. `WIFI_EVENT_STA_START` and `wifi_reconnect_timer_cb()` call
  `esp_wifi_connect()` with a bounded retry; a synchronous failure rearms the
  reconnect timer with the next backoff. Reconnect/status timer create
  failures and an initial status timer start failure propagate out of init
  (`REQ-002-01`); runtime timer start failures are retried a bounded number of
  times, and if the reconnect timer cannot be armed the periodic status timer
  retries arming on its next tick while the state reports retry pending.
  `WIFI_EVENT_SCAN_DONE` fetches and logs the results of the one-shot
  diagnostic scan. `wifi_scan_timer_cb()` starts that scan non-blocking (skipped
  once an IP is held), so the shared `esp_timer` task never blocks for the
  scan's duration. `wifi_start_config()` builds the STA config from
  `CONFIG_APP_WIFI_SSID`/`CONFIG_APP_WIFI_PASSWORD` (no runtime provisioning,
  no AP mode, no credentials in NVS).
- Ethernet branch (`netif_eth.cpp`): `esp_eth_mac_new_openeth` +
  `esp_eth_phy_new_dummy`, attached to a default `esp_netif` with a DHCP
  client; link up/down transitions logged (`REQ-010-03`).
- Compile gating: exactly one branch is compiled, selected by
  `CONFIG_APP_NET_BACKEND` (`REQ-010-01`); the unused branch pulls in no
  driver code.

## Implementation

- Both backends end in the same observable object: a ready `esp_netif` plus
  the listen-socket factory (`REQ-010-04`). The SSH server wraps the fd in
  `select()` with a 1 s timeout before `accept()`; while the link is down it
  retries without spinning and logs at a low rate (`REQ-010-05`).
- A permanent Wi-Fi failure leaves the device alive and logging on UART0, not
  in a reset loop (`REQ-005-05`/`REQ-010-05`).
- QEMU test hooks: none in this module; the stub transport hook lives in
  `serial_bridge` (`REQ-010-06`, SPEC-010).

## Tests

- QEMU-01, QEMU-02 and every other QEMU case (backend = qemu_eth)
  (`SPEC-012`).
- Wi-Fi association, reconnect after AP loss, RSSI accuracy: hardware
  checklist (`REQ-010` verification, `REQ-012-03`).
