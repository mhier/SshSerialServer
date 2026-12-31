// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* netif.hpp - network backend (SPEC-003, module "netif").
 *
 * Compile-time-selected backend (Wi-Fi STA for hardware, OpenCores Ethernet
 * for QEMU) behind one ready/socket contract; nothing above netif may
 * reference backend internals (REQ-010-04). A single static instance,
 * initialised once from app_main; no runtime teardown. */
#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"

enum class NetBackend : std::uint8_t {
    Wifi,
    QemuEth,
};

/* Snapshot of the link state (POD, returned by value); feeds `status`
 * (REQ-005-05). rssi_dbm is valid only on the wifi backend, eth_link_up only
 * on the qemu_eth backend. retry_pending is valid only on the wifi backend:
 * true while no IP is held and a reconnect attempt is armed or being
 * rearmed. */
struct LinkInfo {
    NetBackend backend;
    bool has_ip;
    char ip[16];
    std::int8_t rssi_dbm;
    bool eth_link_up;
    bool retry_pending;
};

/* Bring up the selected backend. Called once from app_main (boot step 4);
 * failure is fatal (REQ-002-01). Wi-Fi disconnect/reconnect (indefinite retry
 * with 1 s ... 30 s backoff) is handled inside the backend. */
esp_err_t netif_backend_init();

/* True when the netif is up and a listen socket may be created. True even
 * before a link is fully up: the SSH task starts without waiting for DHCP
 * (REQ-010-05). */
bool netif_is_ready();

/* Copy the current IPv4 string; false while no address is held. Non-blocking. */
bool netif_get_ip_str(char *out, std::size_t cap);

/* Create, bind (INADDR_ANY) and listen on port with backlog 4; returns the fd
 * or -1 (errno set). Backlog 4 matches the SSH connection table bound
 * (SPEC-006): waiting command connections are accepted by the SSH task
 * promptly instead of sitting in the TCP backlog (REQ-003-05). */
int netif_create_listen_socket(std::uint16_t port);

/* Current link snapshot (REQ-005-05). */
LinkInfo netif_get_link();
