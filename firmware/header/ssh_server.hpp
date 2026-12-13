/* ssh_server.hpp - SSH server (SPEC-006, module "ssh_server").
 *
 * The wolfSSH server task: accept loop, public-key-only authentication
 * against the keyring, channel-request routing (shell/exec/scp/subsystem/
 * pty) and leak-free per-session cleanup. One statically created FreeRTOS
 * task (priority 7, stack 8192 B); exactly one session is served at a time
 * (wolfSSH is blocking, REQ-003-05). A fresh WOLFSSH_CTX is built per session
 * so `hostkey regen` takes effect from the next handshake. */
#pragma once

#include "esp_err.h"

/* Create the static task and the listen socket (via
 * netif_create_listen_socket(CONFIG_APP_SSH_PORT)). Returns the failure so
 * app_main aborts the boot (REQ-002-01 boot step 5, fatal). No other API:
 * the module is a self-contained task. */
esp_err_t ssh_server_start();