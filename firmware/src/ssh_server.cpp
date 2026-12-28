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

/* The session socket carries a 1 s receive timeout, so a stalled peer makes
 * the blocking wolfSSH I/O return WS_WANT_READ/WS_WANT_WRITE instead of
 * hanging the task; the accept loops retry while feeding the watchdog and
 * give up after this many consecutive idle retries (~120 s without a byte),
 * which frees the session for a dead or stalled peer (REQ-002-06,
 * REQ-003-07). */
constexpr int kSocketRecvTimeoutS = 1;
constexpr int kAcceptIdleRetries = 120;

/* write_stdout() bound on a stuck peer window: ~5 s of WINDOW_FULL before
 * the write is abandoned (REQ-003). */
constexpr int kWindowFullRetries = 500;
constexpr int kWindowFullDelayMs = 10;

namespace {

/* --- Per-session state ------------------------------------------------------
 * Passed to the wolfSSH callbacks; lives on the session handler's stack. */
struct SessionCtx {
    bool shell_requested = false;
    bool pty_requested = false;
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

/* Transient statuses: flow control, rekeying, a peer half-close or close, and
 * the want states a socket timeout produces. */
bool transient_status(int st)
{
    return st == WS_WANT_READ || st == WS_WANT_WRITE || st == WS_WINDOW_FULL ||
           st == WS_REKEYING || st == WS_CHANNEL_CLOSED;
}

/* Channel data events: reported as the worker return value, and DoReceive()
 * records the same code in ssh->error, so it appears in both positions. */
bool channel_event(int st)
{
    return st == WS_CHAN_RXD || st == WS_EXTDATA || st == WS_EOF;
}

/* wolfSSH_worker() status check: the return names the event, the error names
 * the transport status, and WS_FATAL_ERROR carries its cause in the error
 * (transient on a receive timeout, fatal on a disconnect or protocol failure).
 * Channel events and the transient statuses are not errors. */
bool worker_status_ok(int wret, int err)
{
    if (wret == WS_FATAL_ERROR) {
        return transient_status(err);
    }
    const bool event = wret == WS_SUCCESS || channel_event(wret) ||
                       wret == WS_CHANNEL_CLOSED || wret == WS_REKEYING ||
                       wret == WS_WANT_READ || wret == WS_WANT_WRITE;
    return event && (err == WS_SUCCESS || channel_event(err) || transient_status(err));
}

/* wolfSSH_accept() reports a socket timeout as WS_FATAL_ERROR with the want
 * state in wolfSSH_get_error() (and clears it for the retry). */
bool accept_want_more(WOLFSSH *ssh, int r)
{
    if (r == WS_WANT_READ || r == WS_WANT_WRITE) {
        return true;
    }
    if (r != WS_FATAL_ERROR) {
        return false;
    }
    const int err = wolfSSH_get_error(ssh);
    return err == WS_WANT_READ || err == WS_WANT_WRITE;
}

/* --- SshChannel over the wolfSSH session channel ----------------------------
 * write_stdout/write_stderr map to wolfSSH channel data / extended data;
 * read_input services the socket first (select + worker) so channel input
 * arrives, then reads the buffered channel data. Every send is flushed by
 * wolfSSH immediately (SendChannelData ends in wolfSSH_SendPacket).
 *
 * The channel is NOT cached as a pointer: wolfSSH frees the channel object
 * when the peer sends CHANNEL_CLOSE (DoChannelClose -> ChannelRemove ->
 * ChannelDelete), so every operation re-resolves it by channel ID through
 * wolfSSH_ChannelNext() and treats a gone channel as closed (REQ-003-07).
 * Connection-level errors surfaced by the worker (socket reset, keepalive
 * failure) set the dead flag, which ends the bridge loop and the session
 * instead of looping forever on a dead connection (REQ-008-04). */
class WolfsshChannel : public util::SshChannel {
public:
    WolfsshChannel(WOLFSSH *ssh, WOLFSSH_CHANNEL *channel) : ssh_(ssh)
    {
        if (channel != nullptr) {
            word32 id = 0;
            if (wolfSSH_ChannelGetId(channel, &id, WS_CHANNEL_ID_SELF) == WS_SUCCESS) {
                channel_id_ = id;
                have_channel_ = true;
            }
        }
    }

    bool write_stdout(std::string_view data) override
    {
        if (ssh_ == nullptr || data.empty()) {
            return ssh_ != nullptr;
        }
        /* Send until every byte is buffered: SendChannelData clamps to the
         * peer window, the peer maximum packet size and the local maximum,
         * so one call can send less than requested. A full peer window is
         * flow control, not an error: service the socket so a WINDOW_ADJUST
         * can arrive, then retry, bounded. */
        std::size_t sent = 0;
        int window_retries = 0;
        while (sent < data.size()) {
            WOLFSSH_CHANNEL *const channel = find_channel();
            if (channel == nullptr || dead_) {
                return false;
            }
            const int n = wolfSSH_ChannelSend(
                channel, reinterpret_cast<const byte *>(data.data()) + sent,
                static_cast<word32>(data.size() - sent));
            if (n > 0) {
                sent += static_cast<std::size_t>(n);
                window_retries = 0;
            } else if (n == WS_WINDOW_FULL) {
                service_socket();
                if (++window_retries > kWindowFullRetries) {
                    ESP_LOGW(TAG, "peer window stuck full; %u of %u bytes sent",
                             static_cast<unsigned>(sent),
                             static_cast<unsigned>(data.size()));
                    return false;
                }
                esp_task_wdt_reset();
                vTaskDelay(pdMS_TO_TICKS(kWindowFullDelayMs));
            } else {
                return false; /* a real send error */
            }
        }
        return true;
    }

    bool write_stderr(std::string_view data) override
    {
        if (ssh_ == nullptr || data.empty()) {
            return ssh_ != nullptr;
        }
        const int n = wolfSSH_extended_data_send(
            ssh_, reinterpret_cast<byte *>(const_cast<char *>(data.data())),
            static_cast<word32>(data.size()));
        return n >= 0 && !dead_;
    }

    bool is_eof() override
    {
        if (ssh_ == nullptr || dead_) {
            return true;
        }
        WOLFSSH_CHANNEL *const channel = find_channel();
        /* A gone channel is a closed channel: the peer sent CHANNEL_CLOSE
         * and wolfSSH already freed the object. */
        return channel == nullptr || wolfSSH_ChannelGetEof(channel) != 0;
    }

    std::size_t read_input(std::uint8_t *out, std::size_t cap) override
    {
        service_socket();
        if (dead_ || cap == 0) {
            return 0;
        }
        WOLFSSH_CHANNEL *const channel = find_channel();
        if (channel == nullptr) {
            return 0;
        }
        const int n = wolfSSH_ChannelRead(channel, out, static_cast<word32>(cap));
        return (n > 0) ? static_cast<std::size_t>(n) : 0;
    }

    /* Non-blocking socket service: when the peer sent something, run the
     * wolfSSH worker (processes packets, buffers channel data, flushes
     * pending output). A connection-level error marks the session dead;
     * flow-control and rekey states are transient and do not. */
    void service_socket()
    {
        if (ssh_ == nullptr || dead_) {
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
            const int wret = wolfSSH_worker(ssh_, &last_channel);
            const int err = wolfSSH_get_error(ssh_);
            if (!worker_status_ok(wret, err)) {
                ESP_LOGW(TAG, "connection error during servicing: %s",
                         wolfSSH_get_error_name(ssh_) != nullptr
                             ? wolfSSH_get_error_name(ssh_)
                             : "?");
                dead_ = true;
            }
        }
    }

private:
    /* Re-resolve the session channel by ID; nullptr once the peer closed it
     * (wolfSSH then frees the channel object). */
    WOLFSSH_CHANNEL *find_channel()
    {
        if (ssh_ == nullptr || !have_channel_) {
            return nullptr;
        }
        for (WOLFSSH_CHANNEL *channel = wolfSSH_ChannelNext(ssh_, nullptr);
             channel != nullptr; channel = wolfSSH_ChannelNext(ssh_, channel)) {
            word32 id = 0;
            if (wolfSSH_ChannelGetId(channel, &id, WS_CHANNEL_ID_SELF) == WS_SUCCESS &&
                id == channel_id_) {
                return channel;
            }
        }
        return nullptr;
    }

    WOLFSSH *ssh_;
    word32 channel_id_ = 0;
    bool have_channel_ = false;
    bool dead_ = false;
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
 * leaves the client hanging). pty-req is accepted through the generic
 * channel-request callback even though WOLFSSH_TERM is off: the client must
 * believe it holds a PTY, otherwise it keeps its local terminal in cooked
 * mode (local echo of passwords, Ctrl-C killing the client instead of being
 * forwarded to the Raspberry Pi). No terminal emulation is done, and
 * window-change is accepted and ignored for the same reason. */
bool request_is(const byte *type, word32 type_size, const char *name)
{
    const std::size_t name_len = std::strlen(name);
    return type_size == name_len && std::memcmp(type, name, name_len) == 0;
}

extern "C" int channel_req_any_cb(WOLFSSH_CHANNEL *channel, const byte *type, word32 type_size,
                                  const byte *data, word32 data_size, int want_reply, void *ctx)
{
    (void)channel;
    (void)data;
    (void)data_size;
    (void)want_reply;
    if (request_is(type, type_size, "pty-req")) {
        if (ctx != nullptr) {
            static_cast<SessionCtx *>(ctx)->pty_requested = true;
        }
        return WOLFSSH_REQ_ACCEPT;
    }
    if (request_is(type, type_size, "window-change")) {
        return WOLFSSH_REQ_ACCEPT;
    }
    return WOLFSSH_REQ_UNHANDLED;
}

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

/* Set by handle_session when an scp session committed an image: the task
 * restarts the device once the session is cleaned up (the `reboot` command
 * pattern, SPEC-007/008). */
bool s_scp_reboot_pending = false;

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
            const int wret = wolfSSH_worker(ssh, &last_channel);
            const int err = wolfSSH_get_error(ssh);
            if (!worker_status_ok(wret, err)) {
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
    s_scp_reboot_pending = false;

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
    /* Receive timeout: a stalled peer makes the blocking wolfSSH I/O return
     * WS_WANT_READ/WS_WANT_WRITE instead of hanging the task; the accept
     * loops below retry while feeding the watchdog (REQ-002-06). */
    timeval rcv_timeout = {};
    rcv_timeout.tv_sec = kSocketRecvTimeoutS;
    setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &rcv_timeout, sizeof(rcv_timeout));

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
    /* WOLFSSH_FORMAT_ASN1 (PKCS#8 DER), not PEM: wolfSSH's PEM path
     * calls wc_CertPemToDer(PRIVATEKEY_TYPE), which wolfSSL rejects;
     * see the note in hostkey.cpp. */
    const int key_ret = wolfSSH_CTX_UsePrivateKey_buffer(
        ctx.get(), pem.data(), static_cast<word32>(pem.size()), WOLFSSH_FORMAT_ASN1);
    if (key_ret != WS_SUCCESS) {
        ESP_LOGE(TAG, "host key rejected by wolfSSH (ret %d)", key_ret);
        close(client_fd);
        return "host-key";
    }
    wolfSSH_CTX_SetChannelReqAnyCb(ctx.get(), &channel_req_any_cb);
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

    /* Drive the handshake to completion: with the receive timeout a stalled
     * peer makes wolfSSH_accept report the want state instead of blocking
     * forever; retry while feeding the watchdog, bounded so a dead or
     * stalled peer frees the session (REQ-002-06, REQ-003-07). */
    int r = WS_SUCCESS;
    int idle_retries = 0;
    bool idle_timeout = false;
    for (;;) {
        r = wolfSSH_accept(session.get());
        if (!accept_want_more(session.get(), r)) {
            break;
        }
        esp_task_wdt_reset();
        if (++idle_retries >= kAcceptIdleRetries) {
            idle_timeout = true;
            break;
        }
    }

    const char *reason = "handshake-error";
    if (idle_timeout) {
        ESP_LOGW(TAG, "peer idle during the handshake; session closed");
        reason = "handshake-timeout";
    } else if (r == WS_SCP_INIT) {
        /* An `scp -t ...` exec request: wolfSSH auto-detected the SCP
         * command; drive the receive session into the OTA sink. On a
         * committed update the session closes cleanly first (the announcement
         * reaches the client before the close) and the task restarts the
         * device after the cleanup - the `reboot` command pattern (SPEC-007):
         * restarting inside the session would kill the connection without a
         * close and the scp client would hang. */
        reason = "scp";
        WOLFSSH_CHANNEL *channel = wolfSSH_ChannelNext(session.get(), nullptr);
        WolfsshChannel ch(session.get(), channel);
        if (ota_scp_run(session.get(), ch)) {
            /* Release the client through the SSH protocol before the
             * restart: without the exit status the scp client waits for the
             * connection to die, and the reboot kills the guest before the
             * TCP close reaches it. Same pattern as the `reboot` command
             * (SPEC-007): reply, close the channel, restart after the
             * cleanup. */
            wolfSSH_stream_exit(session.get(), 0);
            service_until_close(session.get(), client_fd);
            s_scp_reboot_pending = true;
            reason = "scp-committed";
        } else {
            reason = "scp-failed";
        }
    } else if (r == WS_SUCCESS) {
        WOLFSSH_CHANNEL *channel = wolfSSH_ChannelNext(session.get(), nullptr);
        WolfsshChannel ch(session.get(), channel);

        if (!sctx.exec_command.empty()) {
            /* Always set: an unknown session key must not fall back to a
             * stale fingerprint of a previous session for the lockout
             * invariant (REQ-004-06). */
            ssh_commands_set_session_fingerprint(
                sctx.have_session_key ? std::string_view(sctx.session_fingerprint)
                                      : std::string_view());
            const int status = ssh_commands_dispatch(sctx.exec_command, ch);
            wolfSSH_stream_exit(session.get(), static_cast<int>(status));
            reason = "exec";
        } else if (sctx.shell_requested) {
            if (sctx.pty_requested) {
                /* Interactive login session (ssh without an exec command):
                 * OpenSSH requests a PTY automatically, so the local terminal
                 * is raw and the bridge can run without `-t` (REQ-005-01,
                 * REQ-008-02). */
                if (!uart_reader_ready()) {
                    ch.write_stderr("console unavailable: the UART history reader is not running\n");
                    wolfSSH_stream_exit(session.get(), 1);
                    reason = "shell";
                } else {
                    BridgeResult result = BridgeResult::Eof;
                    serial_bridge_run(ch, result);
                    wolfSSH_stream_exit(session.get(), 0);
                    reason = "shell-console";
                }
            } else {
                /* No exec command and no PTY: print the help text and close
                 * with status 0 (REQ-005-01). There is no menu. */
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
                    .crlf = false,
                };
                ssh_help_render(ch, hctx);
                wolfSSH_stream_exit(session.get(), 0);
                reason = "shell";
            }
        } else {
            wolfSSH_stream_exit(session.get(), 0);
            reason = "no-request";
        }
        service_until_close(session.get(), client_fd);
    } else {
        /* WS_FATAL_ERROR carries its cause in the error. */
        const char *name = (r == WS_FATAL_ERROR) ? wolfSSH_get_error_name(session.get())
                                                 : wolfSSH_ErrorToName(r);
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

        /* `reboot` (SPEC-007) and a committed scp update (SPEC-008): the
         * reply, the exit status and the channel close are on the wire and
         * the session is released, so the restart cannot strand the client. */
        if (ssh_commands_reboot_pending() || s_scp_reboot_pending) {
            ESP_LOGI(TAG, "reboot requested; restarting");
            vTaskDelay(pdMS_TO_TICKS(100)); /* let UART0 drain */
            esp_restart();
        }
    }
}

} /* anonymous namespace */

esp_err_t ssh_server_start()
{
    s_listen_fd = netif_create_listen_socket(config::kSshPort);
    if (s_listen_fd < 0) {
        ESP_LOGE(TAG, "listen socket on port %u failed: %d",
                 static_cast<unsigned>(config::kSshPort), errno);
        /* Fatal (REQ-002-01 step 5): the caller aborts the boot. */
        return ESP_FAIL;
    }

    if (xTaskCreateStatic(&ssh_server_task, "ssh_server",
                          kTaskStackBytes / sizeof(StackType_t),
                          reinterpret_cast<void *>(reinterpret_cast<intptr_t>(s_listen_fd)),
                          kTaskPriority, s_task_stack, &s_task_tcb) == nullptr) {
        ESP_LOGE(TAG, "ssh_server task creation failed");
        close(s_listen_fd);
        s_listen_fd = -1;
        return ESP_FAIL;
    }
    return ESP_OK;
}