/* ssh_server.cpp - SSH server implementation (header/ssh_server.hpp,
 * SPEC-006).
 *
 * The wolfSSH accept loop runs as one statically created FreeRTOS task;
 * exactly one session is served at a time (wolfSSH is blocking, REQ-003-05).
 * A fresh WOLFSSH_CTX is built per session so `hostkey regen` takes effect
 * from the next handshake. Every wolfSSH object and the socket are owned by
 * RAII wrappers (SPEC-000 documented exceptions): the allocations are
 * wolfSSH's own, created in exactly one place per session and released on
 * scope exit, so aborted transfers, client disconnects and handshake errors
 * leak nothing (REQ-003-07). */
#include "ssh_server.hpp"

#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstring>

#include <lwip/sockets.h>
#include <lwip/inet.h>
#include <wolfssh/error.h>
#include <wolfssh/ssh.h>
#include <wolfssh/wolfscp.h>

#include "config.hpp"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "fan.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hostkey.hpp"
#include "keyring.hpp"
#include "netif.hpp"
#include "ota_scp_sink.hpp"
#include "serial_bridge.hpp"
#include "ssh_commands.hpp"
#include "ssh_help.hpp"
#include "util.hpp"

static const char *TAG = "ssh";

/* Task model (SPEC-002): priority 7, static stack 8192 B, event-driven with
 * a 1 s accept select timeout, task watchdog subscribed. */
constexpr UBaseType_t kTaskPriority = 7;
constexpr std::uint32_t kTaskStackBytes = 8192;

namespace {

/* --- Per-session state ------------------------------------------------------
 * Passed to the wolfSSH callbacks; lives on the session handler's stack. */
struct SessionCtx {
    bool shell_requested = false;
    std::string_view exec_command; /* view into the wolfSSH-owned buffer */
    char session_fingerprint[util::kFingerprintMaxLen] = {};
    bool have_session_key = false;
};

/* --- RAII wrappers (SPEC-000) -----------------------------------------------
 * wolfSSH context, session and the accepted socket. Created in exactly one
 * place (handle_session), released in the destructors; no manual cleanup
 * paths. heap-allow: wolfSSH/wolfCrypt allocate their objects internally
 * (documented exception class, SPEC-000). */
class CtxGuard {
public:
    explicit CtxGuard(WOLFSSH_CTX *ctx) : ctx_(ctx) {}
    ~CtxGuard() { wolfSSH_CTX_free(ctx_); }
    CtxGuard(const CtxGuard &) = delete;
    CtxGuard &operator=(const CtxGuard &) = delete;
    WOLFSSH_CTX *get() const { return ctx_; }

private:
    WOLFSSH_CTX *ctx_;
};

class SessionGuard {
public:
    SessionGuard(WOLFSSH *ssh, int fd) : ssh_(ssh), fd_(fd) {}
    ~SessionGuard()
    {
        wolfSSH_free(ssh_);
        if (fd_ >= 0) {
            close(fd_);
        }
    }
    SessionGuard(const SessionGuard &) = delete;
    SessionGuard &operator=(const SessionGuard &) = delete;
    WOLFSSH *get() const { return ssh_; }

private:
    WOLFSSH *ssh_;
    int fd_;
};

/* --- SshChannel over the wolfSSH session channel ----------------------------
 * write_stdout/write_stderr map to wolfSSH channel data / extended data;
 * read_input services the socket first (select + worker) so channel input
 * arrives, then reads the buffered channel data. Every send is flushed by
 * wolfSSH immediately (SendChannelData ends in wolfSSH_SendPacket). */
class WolfsshChannel : public util::SshChannel {
public:
    WolfsshChannel(WOLFSSH *ssh, WOLFSSH_CHANNEL *channel) : ssh_(ssh), channel_(channel) {}

    bool write_stdout(std::string_view data) override
    {
        if (channel_ == nullptr || data.empty()) {
            return channel_ != nullptr;
        }
        const int n = wolfSSH_ChannelSend(channel_,
                                          reinterpret_cast<const byte *>(data.data()),
                                          static_cast<word32>(data.size()));
        return n >= 0;
    }

    bool write_stderr(std::string_view data) override
    {
        if (ssh_ == nullptr || data.empty()) {
            return ssh_ != nullptr;
        }
        const int n = wolfSSH_extended_data_send(
            ssh_, reinterpret_cast<byte *>(const_cast<char *>(data.data())),
            static_cast<word32>(data.size()));
        return n >= 0;
    }

    bool is_eof() override
    {
        return channel_ != nullptr && wolfSSH_ChannelGetEof(channel_) != 0;
    }

    std::size_t read_input(std::uint8_t *out, std::size_t cap) override
    {
        service_socket();
        if (channel_ == nullptr || cap == 0) {
            return 0;
        }
        const int n = wolfSSH_ChannelRead(channel_, out, static_cast<word32>(cap));
        return (n > 0) ? static_cast<std::size_t>(n) : 0;
    }

    /* Non-blocking socket service: when the peer sent something, run the
     * wolfSSH worker (processes packets, buffers channel data, flushes
     * pending output). */
    void service_socket()
    {
        if (ssh_ == nullptr) {
            return;
        }
        const int fd = wolfSSH_get_fd(ssh_);
        if (fd < 0) {
            return;
        }
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(fd, &readfds);
        timeval tv = {};
        if (select(fd + 1, &readfds, nullptr, nullptr, &tv) > 0) {
            word32 last_channel = 0;
            wolfSSH_worker(ssh_, &last_channel);
        }
    }

private:
    WOLFSSH *ssh_;
    WOLFSSH_CHANNEL *channel_;
};

/* --- Authentication (REQ-003-03) --------------------------------------------
 * Public-key only; the offered wire-format blob must match an authorized
 * key (decoded-blob comparison, no origin distinction). Every rejection
 * logs the offered key type and its SHA256 fingerprint. */
extern "C" int public_key_auth_cb(byte auth_type, WS_UserAuthData *auth_data, void *ctx)
{
    auto *sctx = static_cast<SessionCtx *>(ctx);
    if (auth_type != WOLFSSH_USERAUTH_PUBLICKEY) {
        ESP_LOGW(TAG, "auth type %u refused (public-key only)",
                 static_cast<unsigned>(auth_type));
        return WOLFSSH_USERAUTH_INVALID_AUTHTYPE;
    }

    const std::string_view username(
        reinterpret_cast<const char *>(auth_data->username), auth_data->usernameSz);
    if (username != config::kSshUser) {
        ESP_LOGW(TAG, "username '%.*s' refused", static_cast<int>(username.size()),
                 username.data());
        return WOLFSSH_USERAUTH_INVALID_USER;
    }

    const WS_UserAuthData_PublicKey &pk = auth_data->sf.publicKey;
    const std::span<const std::uint8_t> blob(pk.publicKey, pk.publicKeySz);

    char fingerprint[util::kFingerprintMaxLen];
    util::fingerprint(blob, fingerprint);

    if (!keyring_matches(blob)) {
        ESP_LOGW(TAG, "key rejected: %.*s %s",
                 static_cast<int>(pk.publicKeyTypeSz), pk.publicKeyType, fingerprint);
        return WOLFSSH_USERAUTH_INVALID_PUBLICKEY;
    }

    /* Record the session's key fingerprint for the lockout invariant
     * (REQ-004-06): this key cannot be removed by this session. */
    if (const auto index = keyring_find_blob(blob)) {
        if (const auto entry = keyring_at(*index)) {
            std::strncpy(sctx->session_fingerprint, entry->fingerprint,
                         util::kFingerprintMaxLen);
            sctx->have_session_key = true;
        }
    }

    ESP_LOGI(TAG, "authenticated: %.*s %s", static_cast<int>(username.size()), username.data(),
             fingerprint);
    return WOLFSSH_USERAUTH_SUCCESS;
}

/* Advertised auth methods: publickey only (REQ-003-03, NFR-000-01). */
extern "C" int user_auth_types_cb(WOLFSSH *ssh, void *ctx)
{
    (void)ssh;
    (void)ctx;
    return WOLFSSH_USERAUTH_PUBLICKEY;
}

/* --- Channel requests (REQ-003-04) ------------------------------------------
 * The callbacks only record the request; dispatch happens after
 * wolfSSH_accept returns. Returning non-zero rejects the request (the
 * want-reply semantics are honoured: wolfSSH answers with failure, never
 * leaves the client hanging). pty-req is accepted and ignored by wolfSSH
 * itself (no WOLFSSH_TERM: the request falls through to a success reply). */
extern "C" int channel_req_shell_cb(WOLFSSH_CHANNEL *channel, void *ctx)
{
    (void)channel;
    static_cast<SessionCtx *>(ctx)->shell_requested = true;
    return 0;
}

extern "C" int channel_req_exec_cb(WOLFSSH_CHANNEL *channel, void *ctx)
{
    const char *command = wolfSSH_ChannelGetSessionCommand(channel);
    static_cast<SessionCtx *>(ctx)->exec_command = (command != nullptr) ? command : "";
    return 0;
}

extern "C" int channel_req_subsys_cb(WOLFSSH_CHANNEL *channel, void *ctx)
{
    (void)channel;
    (void)ctx;
    /* No SFTP: subsystem requests are always refused cleanly. */
    return 1;
}

/* --- Session handling -------------------------------------------------------- */

void service_until_close(WOLFSSH *ssh, int fd)
{
    /* After the command output and the exit status are on the wire, service
     * the socket briefly so the client's channel close is received and the
     * session ends cleanly. Bounded: a client that never closes is freed by
     * the TCP keepalive (REQ-002-06). */
    for (int i = 0; i < 20; ++i) { /* up to ~2 s */
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(fd, &readfds);
        timeval tv = {};
        tv.tv_sec = 0;
        tv.tv_usec = 100 * 1000;
        const int sel = select(fd + 1, &readfds, nullptr, nullptr, &tv);
        esp_task_wdt_reset();
        if (sel < 0) {
            break;
        }
        if (sel > 0) {
            word32 last_channel = 0;
            wolfSSH_worker(ssh, &last_channel);
            const int err = wolfSSH_get_error(ssh);
            if (err != WS_SUCCESS && err != WS_WANT_READ && err != WS_WANT_WRITE) {
                break;
            }
        }
    }
}

/* Returns the session-end reason; the caller logs it after this function
 * returns, i.e. after the RAII guards released session, context and socket. */
const char *handle_session(int client_fd)
{
    SessionCtx sctx;

    /* TCP keepalive: a dead peer is detected and the session freed instead
     * of hanging the task forever (REQ-002-06). */
    int opt_on = 1;
    setsockopt(client_fd, SOL_SOCKET, SO_KEEPALIVE, &opt_on, sizeof(opt_on));
    int keep_idle = 30;
    int keep_intvl = 10;
    int keep_cnt = 3;
    setsockopt(client_fd, IPPROTO_TCP, TCP_KEEPIDLE, &keep_idle, sizeof(keep_idle));
    setsockopt(client_fd, IPPROTO_TCP, TCP_KEEPINTVL, &keep_intvl, sizeof(keep_intvl));
    setsockopt(client_fd, IPPROTO_TCP, TCP_KEEPCNT, &keep_cnt, sizeof(keep_cnt));

    /* Fresh context per session: the host key is re-read, so `hostkey regen`
     * takes effect from the next handshake. */
    CtxGuard ctx(wolfSSH_CTX_new(WOLFSSH_ENDPOINT_SERVER, nullptr));
    if (ctx.get() == nullptr) {
        ESP_LOGE(TAG, "wolfSSH_CTX_new failed");
        close(client_fd);
        return "context";
    }
    wolfSSH_SetUserAuth(ctx.get(), &public_key_auth_cb);
    wolfSSH_SetUserAuthTypes(ctx.get(), &user_auth_types_cb);
    const std::span<const std::uint8_t> pem = hostkey_pem();
    /* WOLFSSH_FORMAT_ASN1 (PKCS#8 DER), not PEM: wolfSSH 1.4.20's PEM path
     * calls wc_CertPemToDer(PRIVATEKEY_TYPE), which wolfSSL 5.8.2 rejects;
     * see the note in hostkey.cpp. */
    const int key_ret = wolfSSH_CTX_UsePrivateKey_buffer(
        ctx.get(), pem.data(), static_cast<word32>(pem.size()), WOLFSSH_FORMAT_ASN1);
    if (key_ret != WS_SUCCESS) {
        ESP_LOGE(TAG, "host key rejected by wolfSSH (ret %d)", key_ret);
        close(client_fd);
        return "host-key";
    }
    wolfSSH_CTX_SetChannelReqShellCb(ctx.get(), &channel_req_shell_cb);
    wolfSSH_CTX_SetChannelReqExecCb(ctx.get(), &channel_req_exec_cb);
    wolfSSH_CTX_SetChannelReqSubsysCb(ctx.get(), &channel_req_subsys_cb);
    wolfSSH_SetScpRecv(ctx.get(), &ota_scp_sink_recv);

    SessionGuard session(wolfSSH_new(ctx.get()), client_fd);
    if (session.get() == nullptr) {
        ESP_LOGE(TAG, "wolfSSH_new failed");
        return "session-alloc"; /* SessionGuard closes the socket */
    }
    wolfSSH_SetUserAuthCtx(session.get(), &sctx);
    wolfSSH_SetChannelReqCtx(session.get(), &sctx);
    wolfSSH_SetScpRecvCtx(session.get(), &sctx);
    wolfSSH_set_fd(session.get(), client_fd);

    const int r = wolfSSH_accept(session.get());
    const char *reason = "handshake-error";

    if (r == WS_SCP_INIT) {
        /* An `scp -t ...` exec request: wolfSSH auto-detected the SCP
         * command; drive the receive session into the OTA sink. On success
         * this does not return (the device reboots). */
        reason = "scp";
        WOLFSSH_CHANNEL *channel = wolfSSH_ChannelNext(session.get(), nullptr);
        WolfsshChannel ch(session.get(), channel);
        ota_scp_run(session.get(), ch);
        reason = "scp-failed";
    } else if (r == WS_SUCCESS) {
        WOLFSSH_CHANNEL *channel = wolfSSH_ChannelNext(session.get(), nullptr);
        WolfsshChannel ch(session.get(), channel);

        if (!sctx.exec_command.empty()) {
            if (sctx.have_session_key) {
                ssh_commands_set_session_fingerprint(sctx.session_fingerprint);
            }
            const int status = ssh_commands_dispatch(sctx.exec_command, ch);
            wolfSSH_stream_exit(session.get(), static_cast<int>(status));
            reason = "exec";
        } else if (sctx.shell_requested) {
            /* No exec command: banner + help, then close with status 0
             * (REQ-005-01). There is no menu. */
            char ip[16];
            if (!netif_get_ip_str(ip, sizeof(ip))) {
                ip[0] = '\0';
            }
            const HelpContext hctx = {
                .hostname = config::kHostname,
                .version = config::kVersion,
                .ip = ip,
                .port = config::kSshPort,
                .user = config::kSshUser,
            };
            ssh_help_render(ch, hctx);
            wolfSSH_stream_exit(session.get(), 0);
            reason = "shell";
        } else {
            wolfSSH_stream_exit(session.get(), 0);
            reason = "no-request";
        }
        service_until_close(session.get(), client_fd);
    } else {
        const char *name = wolfSSH_ErrorToName(r);
        ESP_LOGW(TAG, "session ended during handshake: %s", name != nullptr ? name : "?");
    }

    /* session_cleanup: RAII releases session, context and socket (the
     * SessionGuard/CtxGuard destructors); on a bridge session the bridge was
     * released by serial_bridge_run itself and UART2 was never flushed. */
    return reason;
}

/* --- Accept loop ------------------------------------------------------------- */

StackType_t s_task_stack[kTaskStackBytes / sizeof(StackType_t)];
StaticTask_t s_task_tcb;
int s_listen_fd = -1;

void ssh_server_task(void *arg)
{
    const int listen_fd = reinterpret_cast<intptr_t>(arg);
    esp_task_wdt_add(nullptr);
    ESP_LOGI(TAG, "SSH server listening on port %u (single session)",
             static_cast<unsigned>(config::kSshPort));

    std::uint32_t idle_ticks = 0;
    while (true) {
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(listen_fd, &readfds);
        timeval tv = {};
        tv.tv_sec = 1; /* 1 s accept timeout (REQ-010-05) */
        const int sel = select(listen_fd + 1, &readfds, nullptr, nullptr, &tv);
        esp_task_wdt_reset();

        if (sel < 0) {
            ESP_LOGE(TAG, "accept select failed: %d", errno);
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (sel == 0) {
            /* Timeout: retry without spinning; log the link state at a low
             * rate while it is down. */
            if (!netif_is_ready() && ++idle_ticks >= 60) {
                idle_ticks = 0;
                ESP_LOGW(TAG, "waiting for the network backend");
            }
            continue;
        }

        sockaddr_in peer = {};
        socklen_t peer_len = sizeof(peer);
        const int client_fd =
            accept(listen_fd, reinterpret_cast<sockaddr *>(&peer), &peer_len);
        if (client_fd < 0) {
            ESP_LOGE(TAG, "accept failed: %d", errno);
            continue;
        }
        /* The listen backlog is 1, so a second connection waits at the TCP
         * level until this session ends (REQ-003-05 queued/refused record). */
        ESP_LOGI(TAG, "connection accepted from %s", inet_ntoa(peer.sin_addr));
        const char *reason = handle_session(client_fd);
        /* Logged after the session released its buffers, so the figure is
         * comparable across sessions (heap-leak check, SPEC-012). */
        ESP_LOGI(TAG, "session closed (%s), free heap: %u", reason,
                 static_cast<unsigned>(esp_get_free_heap_size()));

        /* `reboot` (SPEC-007): the reply, the exit status and the channel
         * close are on the wire and the session is released, so the restart
         * cannot strand the client. */
        if (ssh_commands_reboot_pending()) {
            ESP_LOGI(TAG, "reboot requested; restarting");
            vTaskDelay(pdMS_TO_TICKS(100)); /* let UART0 drain */
            esp_restart();
        }
    }
}

} /* anonymous namespace */

void ssh_server_start()
{
    s_listen_fd = netif_create_listen_socket(config::kSshPort);
    if (s_listen_fd < 0) {
        ESP_LOGE(TAG, "listen socket on port %u failed: %d",
                 static_cast<unsigned>(config::kSshPort), errno);
        /* Fatal (REQ-002-01 step 5): app_main logs and stops the boot. */
        return;
    }

    if (xTaskCreateStatic(&ssh_server_task, "ssh_server",
                          kTaskStackBytes / sizeof(StackType_t),
                          reinterpret_cast<void *>(reinterpret_cast<intptr_t>(s_listen_fd)),
                          kTaskPriority, s_task_stack, &s_task_tcb) == nullptr) {
        ESP_LOGE(TAG, "ssh_server task creation failed");
        close(s_listen_fd);
        s_listen_fd = -1;
    }
}