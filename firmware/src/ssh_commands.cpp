// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* ssh_commands.cpp - exec-command dispatch (header/ssh_commands.hpp,
 * SPEC-007).
 *
 * The exec command interface is the only user interface (D2). The parser is
 * the pure core (src/ssh_commands_core.hpp); this file executes the parsed
 * commands through the module APIs and the util::SshChannel abstraction. */
#include "ssh_commands.hpp"

#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "config.hpp"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "fan.hpp"
#include "hostkey.hpp"
#include "keyring.hpp"
#include "netif.hpp"
#include "ota_update.hpp"
#include "postmortem.hpp"
#include "rpi_control.hpp"
#include "serial_bridge.hpp"
#include "ssh_commands_core.hpp"
#include "ssh_help.hpp"

namespace {

/* Static reply buffer: one command runs at a time in the command slot, so a
 * module-scope buffer is safe (SPEC-006). */
char s_line[192];

CommandOutcome finished(int exit_status)
{
    return CommandOutcome{.exit_status = exit_status, .done = true, .reboot_pending = false};
}

void out(util::SshChannel &ch, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    vsnprintf(s_line, sizeof(s_line), fmt, args);
    va_end(args);
    ch.write_stdout(std::string_view(s_line, std::strlen(s_line)));
    ch.write_stdout("\n");
}

void err_out(util::SshChannel &ch, const char *message)
{
    /* Usage/errors go to the stderr-equivalent (SSH extended data) with a
     * non-zero exit status (REQ-005-02/04). */
    ch.write_stderr(message);
    ch.write_stderr("\n");
}

const char *reset_reason_str(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_POWERON: return "poweron";
    case ESP_RST_EXT: return "ext";
    case ESP_RST_SW: return "sw";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "int_wdt";
    case ESP_RST_TASK_WDT: return "task_wdt";
    case ESP_RST_WDT: return "wdt";
    case ESP_RST_DEEPSLEEP: return "deepsleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_SDIO: return "sdio";
    case ESP_RST_USB: return "usb";
    case ESP_RST_JTAG: return "jtag";
    case ESP_RST_EFUSE: return "efuse";
    case ESP_RST_PWR_GLITCH: return "pwr_glitch";
    case ESP_RST_CPU_LOCKUP: return "cpu_lockup";
    default: return "unknown";
    }
}

const char *core_mask_str(std::uint8_t mask)
{
    switch (mask) {
    case 1:
        return "CPU 0";
    case 2:
        return "CPU 1";
    case 3:
        return "CPU 0/1";
    default:
        return "CPU ?";
    }
}

/* --- status (REQ-005-05) ----------------------------------------------------
 * Pure key: value lines, one per line, no headers, so
 * `ssh ... status | grep '^fan_rpm:'` works. */
void cmd_status(util::SshChannel &ch)
{
    const LinkInfo link = netif_get_link();
    const FanSetting setting = fan_setting();
    const FanLiveState live = fan_live_state();

    char ip[16] = "none";
    if (!netif_get_ip_str(ip, sizeof(ip))) {
        std::strncpy(ip, "none", sizeof(ip));
    }

    out(ch, "version: %s", config::kVersion);
    out(ch, "build: %s", FW_BUILD_DATE);
    out(ch, "uptime_s: %llu", static_cast<unsigned long long>(esp_timer_get_time() / 1000000));
    out(ch, "reset_reason: %s", reset_reason_str(esp_reset_reason()));
    out(ch, "net_backend: %s",
        link.backend == NetBackend::Wifi ? "wifi" : "qemu_eth");
    out(ch, "ip: %s", ip);
    out(ch, "hostname: %s", config::kHostname);
#if CONFIG_APP_NET_BACKEND_WIFI
    out(ch, "rssi: %d", static_cast<int>(link.rssi_dbm));
    out(ch, "wifi_retry: %s", link.retry_pending ? "pending" : "idle");
#else
    out(ch, "eth_link: %s", link.eth_link_up ? "up" : "down");
#endif
    out(ch, "fan_mode: %s", setting.mode == FanMode::Closed ? "closed" : "open");
    out(ch, "fan_state: %s",
        live.state == FanDriveState::Running   ? "running"
        : live.state == FanDriveState::Off     ? "off"
                                               : "stall");
    out(ch, "fan_duty_pct: %u", static_cast<unsigned>(live.duty_pct));
    if (setting.mode == FanMode::Open) {
        out(ch, "fan_setting_duty_pct: %u", static_cast<unsigned>(setting.duty_pct));
    } else {
        out(ch, "fan_setpoint_rpm: %d", static_cast<int>(setting.setpoint_rpm));
    }
    out(ch, "fan_setting_source: %s",
        setting.source == FanSettingSource::Nvs ? "nvs" : "default");
    out(ch, "fan_rpm: %d", static_cast<int>(live.rpm));
    out(ch, "fan_tacho_hz: %u", static_cast<unsigned>(live.tacho_hz));
    out(ch, "keys: %u", static_cast<unsigned>(keyring_count()));
    /* `status` itself runs in the command slot, so the count is 1 or 2;
     * waiting connections are not sessions (REQ-003-05, REQ-005-05). */
    const bool console_active = console_session_active();
    out(ch, "sessions: %u", console_active ? 2u : 1u);
    out(ch, "console_session: %s", console_active ? "active" : "none");
    out(ch, "ota_slot: %s", ota_running_slot());
    out(ch, "ota_state: %s", ota_state_str());

    /* Task-watchdog post-mortem of the previous boot: presented once, then
     * cleared so the next crash stores fresh data (REQ-002-06, REQ-005-05). */
    postmortem::Record record = {};
    if (postmortem_read(record)) {
        out(ch, "postmortem: present");
        out(ch, "postmortem_uptime_s: %llu",
            static_cast<unsigned long long>(record.uptime_ms / 1000));
        out(ch, "postmortem_failed_cores: 0x%x", static_cast<unsigned>(record.failed_cores));
        out(ch, "postmortem_running_core0: %s", record.running_core0);
        out(ch, "postmortem_running_core1: %s", record.running_core1);
        const std::uint8_t count = record.task_count < postmortem::kMaxTasks
                                       ? record.task_count
                                       : static_cast<std::uint8_t>(postmortem::kMaxTasks);
        for (std::uint8_t i = 0; i < count; ++i) {
            out(ch, "postmortem_task%u: %s (%s)", static_cast<unsigned>(i), record.tasks[i].name,
                core_mask_str(record.tasks[i].core_mask));
        }
        postmortem_clear();
    } else {
        out(ch, "postmortem: none");
    }
}

/* --- fan (REQ-009-06, SPEC-007) --------------------------------------------- */
void cmd_fan_show(util::SshChannel &ch)
{
    const FanSetting setting = fan_setting();
    const FanLiveState live = fan_live_state();
    out(ch, "fan_mode: %s", setting.mode == FanMode::Closed ? "closed" : "open");
    out(ch, "fan_duty_pct: %u", static_cast<unsigned>(live.duty_pct));
    if (setting.mode == FanMode::Open) {
        out(ch, "fan_setting_duty_pct: %u", static_cast<unsigned>(setting.duty_pct));
    } else {
        out(ch, "fan_setpoint_rpm: %d", static_cast<int>(setting.setpoint_rpm));
    }
    out(ch, "fan_setting_source: %s",
        setting.source == FanSettingSource::Nvs ? "nvs" : "default");
    out(ch, "fan_state: %s",
        live.state == FanDriveState::Running ? "running"
        : live.state == FanDriveState::Off   ? "off"
                                             : "stall");
    out(ch, "fan_rpm: %d", static_cast<int>(live.rpm));
    out(ch, "fan_tacho_hz: %u", static_cast<unsigned>(live.tacho_hz));
#if !CONFIG_APP_FAN_ENABLE
    out(ch, "note: fan drive disabled in this build");
#endif
}

int cmd_fan(util::SshChannel &ch, const cmd_core::Command &cmd)
{
    switch (cmd.fan_sub) {
    case cmd_core::FanSub::Show:
        cmd_fan_show(ch);
        return 0;
    case cmd_core::FanSub::Closed: {
        const util::Result r = fan_set_closed(cmd.fan_rpm);
        if (!r.ok()) {
            err_out(ch, r.message.data());
            return 1;
        }
        out(ch, "closed loop setpoint %d RPM (persisted)",
            static_cast<int>(cmd.fan_rpm.value_or(fan_setting().setpoint_rpm)));
        return 0;
    }
    case cmd_core::FanSub::Open: {
        const util::Result r = fan_set_open(cmd.fan_pct);
        if (!r.ok()) {
            err_out(ch, r.message.data());
            return 1;
        }
        /* The applied (possibly clamped) value is reported (REQ-009-06). */
        out(ch, "%s (persisted)", r.message.data());
        return 0;
    }
    case cmd_core::FanSub::On: {
        const util::Result r = fan_drive_on();
        if (!r.ok()) {
            err_out(ch, r.message.data());
            return 1;
        }
        out(ch, "%s", r.message.data());
        return 0;
    }
    case cmd_core::FanSub::Off: {
        const util::Result r = fan_drive_off();
        if (!r.ok()) {
            err_out(ch, r.message.data());
            return 1;
        }
        out(ch, "%s (not persisted)", r.message.data());
        return 0;
    }
    default:
        err_out(ch, "usage: fan [<rpm>|auto [<rpm>]] | fan duty <pct> | open [<pct>] | on | off");
        return 1;
    }
}

/* --- key commands (REQ-004-05/06) ------------------------------------------- */
void key_list(util::SshChannel &ch)
{
    const std::size_t count = keyring_count();
    if (count == 0) {
        out(ch, "no authorized keys");
        return;
    }
    out(ch, "#  origin     type                    comment");
    for (std::size_t i = 0; i < config::kKeyringMaxKeys; ++i) {
        const std::optional<KeyEntry> entry = keyring_at(i);
        if (!entry) {
            continue;
        }
        const std::string_view comment = entry->comment_view();
        out(ch, "%u  %-9.*s  %-23.*s  %.*s %s", static_cast<unsigned>(entry->index),
            static_cast<int>(entry->origin == KeyOrigin::Bootstrap ? 9 : 3),
            entry->origin == KeyOrigin::Bootstrap ? "bootstrap" : "nvs",
            static_cast<int>(entry->type_len > 23 ? 23 : entry->type_len), entry->type,
            static_cast<int>(comment.size()), comment.data(), entry->fingerprint);
    }
}

int cmd_key(util::SshChannel &ch, const cmd_core::Command &cmd,
            std::string_view session_fingerprint)
{
    switch (cmd.key_sub) {
    case cmd_core::KeySub::List:
        key_list(ch);
        return 0;
    case cmd_core::KeySub::Add: {
        const util::Result r = keyring_add(cmd.key_arg);
        if (!r.ok()) {
            err_out(ch, r.message.data());
            return 1;
        }
        out(ch, "%s", r.message.data());
        return 0;
    }
    case cmd_core::KeySub::Remove: {
        KeyRef ref;
        if (cmd.key_arg.starts_with("SHA256:")) {
            ref.fingerprint = cmd.key_arg;
        } else {
            const std::optional<std::int32_t> index = cmd_core::parse_uint(cmd.key_arg);
            if (!index || *index > 1024) {
                err_out(ch, "usage: key remove <index or SHA256:fp>");
                return 1;
            }
            ref.index = static_cast<std::size_t>(*index);
        }
        const util::Result r = keyring_remove(ref, session_fingerprint);
        if (!r.ok()) {
            err_out(ch, r.message.data());
            return 1;
        }
        out(ch, "key removed");
        /* Print the resulting list on success (REQ-004-05). */
        key_list(ch);
        return 0;
    }
    case cmd_core::KeySub::Clear: {
        const util::Result r = keyring_clear(session_fingerprint);
        if (!r.ok()) {
            err_out(ch, r.message.data());
            return 1;
        }
        out(ch, "%s", r.message.data());
        key_list(ch);
        return 0;
    }
    default:
        err_out(ch, "usage: key list|add|remove|clear");
        return 1;
    }
}

/* --- bootsel (REQ-007-08, SPEC-007) -------------------------------------------
 * Manual BOOT_SEL control: one immediate GPIO write, no power action, no
 * reboot. The state is runtime-only (mirror in rpi_control); the level is
 * reported as one `key: value` line. */
int cmd_bootsel(util::SshChannel &ch, const cmd_core::Command &cmd)
{
    if (cmd.bootsel_sub != cmd_core::BootSelSub::Report) {
        const esp_err_t err =
            rpi_boot_sel_set(cmd.bootsel_sub == cmd_core::BootSelSub::Recovery);
        if (err == ESP_ERR_INVALID_STATE) {
            err_out(ch, "a power sequence is active; BOOT_SEL is owned by the sequence");
            return 1;
        }
        if (err != ESP_OK) {
            err_out(ch, "BOOT_SEL drive failed");
            return 1;
        }
    }
    out(ch, "bootsel: %s", rpi_boot_sel_asserted() ? "recovery" : "normal");
    return 0;
}

/* --- console kill (REQ-003-05, REQ-008-04) ------------------------------------
 * Runs in the command slot; the bridge is stepped by the same SSH task, so the
 * kill request is a plain flag and the next bridge_step() returns Killed
 * (SPEC-010). */
void cmd_console_kill(util::SshChannel &ch)
{
    if (console_session_kill()) {
        out(ch, "console session terminated");
    } else {
        out(ch, "no active console session");
    }
}

/* --- qemu_uart_feed (test-only, SPEC-007/010) -------------------------------- */
#if CONFIG_APP_QEMU_TEST
int cmd_qemu_uart_feed(util::SshChannel &ch, std::string_view arg)
{
    if (arg.size() % 2 != 0 || arg.empty()) {
        err_out(ch, "usage: qemu_uart_feed <hex>");
        return 1;
    }
    static std::uint8_t bytes[512];
    std::size_t n = 0;
    for (std::size_t i = 0; i + 1 < arg.size(); i += 2) {
        auto hex_val = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        const int hi = hex_val(arg[i]);
        const int lo = hex_val(arg[i + 1]);
        if (hi < 0 || lo < 0 || n >= sizeof(bytes)) {
            err_out(ch, "invalid hex data");
            return 1;
        }
        bytes[n++] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    serial_bridge_qemu_feed(bytes, n);
    out(ch, "fed %u bytes to the stub transport", static_cast<unsigned>(n));
    return 0;
}

int cmd_qemu_uart_tx(util::SshChannel &ch)
{
    static std::uint8_t bytes[64];
    static char hex[2 * sizeof(bytes) + 1];
    const std::size_t n = serial_bridge_qemu_tx(bytes, sizeof(bytes));
    static constexpr char kDigits[] = "0123456789abcdef";
    for (std::size_t i = 0; i < n; ++i) {
        hex[2 * i] = kDigits[bytes[i] >> 4];
        hex[2 * i + 1] = kDigits[bytes[i] & 0x0F];
    }
    hex[2 * n] = '\0';
    out(ch, "tx: %s", hex);
    return 0;
}
#endif /* CONFIG_APP_QEMU_TEST */

} /* anonymous namespace */

void CommandState::clear()
{
    sequence = SequenceHandle{};
    sequence_kind = nullptr;
    waiting_sequence = false;
}

CommandOutcome ssh_commands_start(std::string_view command, util::SshChannel &ch,
                                  std::string_view session_fingerprint, CommandState &state)
{
    const cmd_core::Command cmd =
        cmd_core::parse(command, config::kCmdMaxLen, config::kQemuTest);

    if (!cmd.error.empty()) {
        err_out(ch, cmd.error.data());
        return finished(cmd.exit_status);
    }

    /* Dispatch is a separate switch; cmd_core::kCommandTable feeds help only
     * and must be kept synchronised manually with this switch and the parser. */
    switch (cmd.verb) {
    case cmd_core::Verb::Console:
        if (cmd.console_sub == cmd_core::ConsoleSub::Kill) {
            cmd_console_kill(ch);
            return finished(0);
        }
        /* The bridge is driven by the SSH event loop in the console slot
         * (SPEC-006): a console request never reaches the dispatcher. */
        err_out(ch, "console request cannot run in the command slot");
        return finished(1);
    case cmd_core::Verb::Restart:
    case cmd_core::Verb::Recovery: {
        if (!rpi_control_ready()) {
            err_out(ch, "rpi control unavailable (initialisation failed)");
            return finished(1);
        }
        const bool restart = (cmd.verb == cmd_core::Verb::Restart);
        const std::optional<SequenceHandle> handle = restart ? rpi_restart() : rpi_recovery();
        if (!handle) {
            err_out(ch, "a power sequence is already running");
            return finished(1);
        }
        /* The command slot stays occupied for the sequence duration; the
         * event loop polls the handle in 10 ms ticks (REQ-007-04). */
        state.sequence = *handle;
        state.sequence_kind = restart ? "restart" : "recovery";
        state.waiting_sequence = true;
        return CommandOutcome{.exit_status = 0, .done = false, .reboot_pending = false};
    }
    case cmd_core::Verb::BootSel:
        if (!rpi_control_ready()) {
            err_out(ch, "rpi control unavailable (initialisation failed)");
            return finished(1);
        }
        return finished(cmd_bootsel(ch, cmd));
    case cmd_core::Verb::Status:
        cmd_status(ch);
        return finished(0);
    case cmd_core::Verb::Fan:
        return finished(cmd_fan(ch, cmd));
    case cmd_core::Verb::Key:
        return finished(cmd_key(ch, cmd, session_fingerprint));
    case cmd_core::Verb::Hostkey: {
        if (cmd.hostkey_sub == cmd_core::HostkeySub::Regen) {
            if (hostkey_regen() != ESP_OK) {
                err_out(ch, "host key regeneration failed");
                return finished(1);
            }
        }
        char fp[util::kFingerprintMaxLen];
        hostkey_fingerprint(fp);
        out(ch, "%s", fp);
        if (cmd.hostkey_sub == cmd_core::HostkeySub::Regen) {
            out(ch, "warning: clients must update their known_hosts entry");
        }
        return finished(0);
    }
    case cmd_core::Verb::Reboot:
        /* Reply and let the session close (exit status, channel close), then
         * the SSH event loop restarts the device once the session is released
         * and closes the other sessions (SPEC-006). A restart from here would
         * kill the connection without a close and the ssh client would hang
         * until its own timeout. */
        out(ch, "rebooting...");
        return CommandOutcome{.exit_status = 0, .done = true, .reboot_pending = true};
    case cmd_core::Verb::Exit:
        return finished(0);
    case cmd_core::Verb::Help: {
        char ip[16];
        if (!netif_get_ip_str(ip, sizeof(ip))) {
            ip[0] = '\0';
        }
        const HelpContext ctx = {
            .hostname = config::kHostname,
            .version = config::kVersion,
            .ip = ip,
            .port = config::kSshPort,
            .user = config::kSshUser,
        };
        ssh_help_render(ch, ctx);
        return finished(0);
    }
#if CONFIG_APP_QEMU_TEST
    case cmd_core::Verb::QemuUartFeed: {
        /* The hex argument is the remainder after the verb token. */
        const std::size_t space = command.find(' ');
        const std::string_view arg =
            (space == std::string_view::npos) ? std::string_view() : command.substr(space + 1);
        return finished(cmd_qemu_uart_feed(ch, arg));
    }
    case cmd_core::Verb::QemuUartTx:
        return finished(cmd_qemu_uart_tx(ch));
#else
    case cmd_core::Verb::QemuUartFeed:
    case cmd_core::Verb::QemuUartTx:
        /* Unreachable: the parser only produces these verbs in test builds. */
        break;
#endif
    case cmd_core::Verb::Unknown:
        err_out(ch, "unknown command");
        return finished(1);
    }

    err_out(ch, "unknown command");
    return finished(1);
}

CommandOutcome ssh_commands_step(CommandState &state, util::SshChannel &ch)
{
    if (!state.waiting_sequence) {
        /* Nothing pending: the command already completed in its start step. */
        return finished(0);
    }
    if (!state.sequence.done() && !state.sequence.timed_out()) {
        /* A half-closed channel (the OpenSSH client sends EOF right after the
         * exec request when stdin is not a terminal) still takes the reply;
         * only a closed channel or a dead connection means the client is
         * gone - the sequence then runs to completion in the background. */
        if (!ch.is_closed()) {
            return CommandOutcome{.exit_status = 0, .done = false, .reboot_pending = false};
        }
        state.waiting_sequence = false;
        return finished(0);
    }

    state.waiting_sequence = false;
    if (state.sequence.timed_out()) {
        err_out(ch, "power sequence timed out");
        if (state.sequence.gpio_failed()) {
            err_out(ch, "power sequence GPIO drive failed");
        }
        return finished(1);
    }
    if (state.sequence.gpio_failed()) {
        err_out(ch, "power sequence GPIO drive failed");
        return finished(1);
    }
    out(ch, "%s sequence completed (hard-off %u ms, off-wait %u ms, on-press %u ms)",
        state.sequence_kind, static_cast<unsigned>(config::kPwrHardOffHoldMs),
        static_cast<unsigned>(config::kPwrOffWaitMs),
        static_cast<unsigned>(config::kPwrHoldMs));
    return finished(0);
}
