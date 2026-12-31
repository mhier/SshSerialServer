// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* ssh_server.hpp - SSH server (SPEC-006, module "ssh_server").
 *
 * The single wolfSSH server task: a non-blocking event loop that multiplexes
 * two fixed session slots (the exclusive console bridge slot and the command
 * slot) over a static connection table, public-key-only authentication against
 * the keyring, channel-request routing (shell/exec/scp/subsystem/pty) and
 * leak-free per-session cleanup. One statically created FreeRTOS task
 * (priority 7, stack 8192 B); the library stays compiled SINGLE_THREADED. A
 * fresh WOLFSSH_CTX is built per connection so `hostkey regen` takes effect
 * from the next handshake. */
#pragma once

#include "esp_err.h"

/* Create the static task and the listen socket (via
 * netif_create_listen_socket(CONFIG_APP_SSH_PORT)). Returns the failure so
 * app_main aborts the boot (REQ-002-01 boot step 5, fatal). No other API:
 * the module is a self-contained task; the fan and UART reader started later
 * (steps 6-7) publish readiness atomically and refuse commands safely until
 * their init is complete. */
esp_err_t ssh_server_start();
