# REQ-010 — Network Backends (WiFi STA / QEMU Ethernet)

**Category:** Connectivity
**Status:** Draft

---

## REQ-010-01 — Backend selection (Must)

A single Kconfig choice `CONFIG_APP_NET_BACKEND` selects the backend:

- `wifi` (default) — `esp_wifi` + `esp_netif` station mode, **hardware**.
- `qemu_eth` — `esp_eth` with the **OpenCores** driver
  (`CONFIG_ETH_USE_OPENETH`), used by the QEMU smoke tests because Wi-Fi is not
  emulated.

Both backends must be compiled only when selected where possible, to keep the
image inside the flash budget.

## REQ-010-02 — WiFi STA behaviour (Must)

- SSID and PSK come from Kconfig (`CONFIG_APP_WIFI_SSID`,
  `CONFIG_APP_WIFI_PASSWORD`); no runtime provisioning, no AP mode, no
  credentials in NVS.
- Connection is retried indefinitely with backoff; each attempt and the final
  association (with IP and RSSI) is logged.
- Reconnect handling: on `WIFI_EVENT_STA_DISCONNECTED` the SSH server task stays
  alive (its accept fails with a timeout) and the backend retries; an IP change
  is logged.
- RSSI is available via `esp_wifi_sta_get_ap_info()` and reported in `status`.

## REQ-010-03 — Emulated Ethernet backend (Must)

- The `qemu_eth` backend initialises the OpenCores MAC/PHY (`esp_eth_mac_new_openeth`,
  `esp_eth_phy_new_dummy` or the QEMU-compatible PHY helper) and attaches it to a
  `esp_netif` with DHCP.
- The exact QEMU invocation (user-mode network with the `open_eth` NIC model,
  passed via `--qemu-extra-args`) is documented in the README and used by the
  tests.
- Link state is reported in `status` (`eth_link: up/down`) instead of RSSI.

## REQ-010-04 — Uniform interface to the rest of the firmware (Must)

- Both backends result in the same observable object: a ready `esp_netif` plus a
  helper that creates the listening socket with the configured port and a
  bounded accept timeout.
- **No SSH/SCP code may know which backend is active** (`NFR-000-09`);
  a single `netif_is_ready()`, `netif_get_ip_str()` and
  `netif_create_listen_socket()` (or equivalent) is the whole contract.
- `status` reports `net_backend` so the running configuration is unambiguous.

## REQ-010-05 — Start-up ordering and failure handling (Must)

- The SSH server task starts before/without waiting for a full DHCP lease if the
  socket layer allows it, but it must not spin: it retries accept with a timeout
  (e.g. 1 s) and logs at a low rate while the link is down.
- A permanent WiFi failure must leave the device alive (reachable over UART0)
  and logging the reason, not in a reset loop.

## REQ-010-06 — Test hooks are inert on hardware (Must)

If a QEMU-only hook is needed (e.g. a stub transport for the bridge,
`CONFIG_APP_QEMU_TEST`), it must be compiled in only for the test
configuration, must be loudly logged at boot when active, and must not alter
hardware behaviour (`NFR-000-09`).

**Verification:** QEMU tests 1–9 run entirely over the emulated Ethernet; WiFi
behaviour is a hardware checklist item (`REQ-012`).
