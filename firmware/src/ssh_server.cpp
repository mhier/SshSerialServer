// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* ssh_server.cpp - SSH server implementation (header/ssh_server.hpp,
 * SPEC-006).
 *
 * One statically created FreeRTOS task runs a non-blocking event loop over
 * the listen socket and a fixed table of connection entries: the exclusive
 * console bridge slot and the command slot are served concurrently
 * (REQ-003-05), further connections handshake or wait for the command slot in
 * the table. The task is the only caller of wolfSSL/wolfSSH, so the library
 * stays compiled SINGLE_THREADED; no wolfSSH call and no command handler
 * blocks (SPEC-002 D1).
 *
 * Every wolfSSH object and the socket are owned by RAII wrappers (SPEC-000
 * documented exceptions): the allocations are wolfSSH's own, created when the
 * entry enters the handshake and released when it returns to the pool, so
 * aborted transfers, client disconnects and handshake errors leak nothing
 * (REQ-003-07). */
#include "ssh_server.hpp"

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>

#include <fcntl.h>
#include <lwip/inet.h>
#include <lwip/sockets.h>
#include <wolfssh/error.h>
#include <wolfssh/ssh.h>
#include <wolfssh/wolfscp.h>

#include "config.hpp"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hostkey.hpp"
#include "keyring.hpp"
#include "netif.hpp"
#include "ota_scp_sink.hpp"
#include "serial_bridge.hpp"
#include "ssh_commands.hpp"
#include "ssh_commands_core.hpp"
#include "ssh_help.hpp"
#include "util.hpp"

static const char *TAG = "ssh";

/* Task model (SPEC-002): priority 7, static stack 8192 B, one task-watchdog
 * subscription, event-driven. */
constexpr UBaseType_t kTaskPriority = 7;
constexpr std::uint32_t kTaskStackBytes = 8192;

/* Two session slots: the console bridge slot and the command slot. Further
 * connections handshake or wait for the command slot in the table, so four
 * entries bound concurrent, waiting and refused connections (REQ-003-05). */
constexpr std::size_t kMaxConnections = 4;
constexpr std::size_t kMaxPreauthConnectionsPerSource = 2;
constexpr std::size_t kMaxSourceConnectionsPerWindow = 4;

/* The event loop's select timeout: 1 s while the table is empty (accept
 * cadence, REQ-010-05), 10 ms while any connection is used (paces the bridge
 * step, the output draining and the sequence polling). */
constexpr std::uint32_t kIdleSelectSec = 1;
constexpr std::uint32_t kStepTickMs = 10;

/* Idle timeout of the handshake and of the scp sub-state, measured from the
 * last byte received (REQ-002-06); the console bridge and waiting connections
 * have no idle timeout. A separate absolute deadline bounds the whole handshake
 * from accept, so received traffic cannot keep an unauthenticated entry forever.
 * The closing drain is bounded by kCloseDrainMs. */
constexpr std::uint32_t kIdleTimeoutMs = 120000;
constexpr std::uint32_t kHandshakeTimeoutMs = CONFIG_APP_SSH_HANDSHAKE_TIMEOUT_MS;
constexpr std::uint32_t kCloseDrainMs = 2000;

/* Pause before esp_restart(): lets UART0 drain the final log lines and gives
 * the flash writes of a committed scp update about a second to settle, so a
 * QEMU guest reads them before the reset. */
constexpr std::uint32_t kRestartPauseMs = 1000;

/* Per-connection output staging: the largest synchronous command outputs fit
 * (help with CRLF expansion about 3 KB, status under 1 KB, a full key list
 * about 1.3 KB); the bridge produces at most 256 B per step. */
constexpr std::size_t kOutStageBytes = 4096;
constexpr std::size_t kErrStageBytes = 256;

namespace {

/* --- Output staging ----------------------------------------------------------
 * Static buffer with head/tail indices: output is appended without blocking
 * and the event loop drains it incrementally (SPEC-006). */
template <std::size_t N>
class StagingBuffer {
public:
    bool append(std::string_view text)
    {
        if (text.size() > room()) {
            return false;
        }
        for (const char ch : text) {
            data_[tail_++] = ch;
        }
        return true;
    }

    std::string_view pending() const { return {data_.data() + head_, tail_ - head_}; }

    std::size_t room() const { return N - (tail_ - head_); }

    void consume(std::size_t n)
    {
        head_ += n;
        if (head_ == tail_) {
            head_ = 0;
            tail_ = 0;
            return;
        }
        /* Keep the remainder at the front so the room stays usable. */
        const std::size_t remain = tail_ - head_;
        std::memmove(data_.data(), data_.data() + head_, remain);
        head_ = 0;
        tail_ = remain;
    }

    void clear()
    {
        head_ = 0;
        tail_ = 0;
    }

private:
    std::array<char, N> data_ = {};
    std::size_t head_ = 0;
    std::size_t tail_ = 0;
};

/* --- SshChannel over one wolfSSH session --------------------------------------
 * write_stdout/write_stderr append to the connection's staging buffers; the
 * event loop sends them (drain_output). read_input reads the buffered channel
 * data the worker already received; only the console bridge uses it.
 *
 * The channel is NOT cached as a pointer: wolfSSH frees the channel object
 * when the peer sends CHANNEL_CLOSE (DoChannelClose -> ChannelRemove ->
 * ChannelDelete), so every operation re-resolves it by channel ID through
 * wolfSSH_ChannelNext() and treats a gone channel as closed (REQ-003-07). A
 * connection-level error surfaced by the worker marks the session dead
 * (REQ-008-04). */
class SessionChannel : public util::SshChannel {
public:
    SessionChannel(StagingBuffer<kOutStageBytes> &out, StagingBuffer<kErrStageBytes> &err)
        : out_(out), err_(err) {}

    /* Bind to the session channel wolfSSH opened; called once the handshake
     * completed (before that there is no channel). */
    void attach(WOLFSSH *ssh, WOLFSSH_CHANNEL *channel);

    /* Drop the binding when the connection returns to the pool. */
    void detach();

    bool write_stdout(std::string_view data) override;
    bool write_stderr(std::string_view data) override;
    bool is_eof() override;
    bool is_closed() override;
    std::size_t read_input(std::uint8_t *out, std::size_t cap) override;
    std::size_t stdout_room() const override { return out_.room(); }

    /* Connection-level error: the session is over. */
    void mark_dead() { dead_ = true; }
    bool dead() const { return dead_; }

    /* Re-resolve the session channel by ID; nullptr once the peer closed it
     * (wolfSSH then frees the channel object). */
    WOLFSSH_CHANNEL *find_channel();

private:
    StagingBuffer<kOutStageBytes> &out_;
    StagingBuffer<kErrStageBytes> &err_;
    WOLFSSH *ssh_ = nullptr;
    word32 channel_id_ = 0;
    bool have_channel_ = false;
    bool dead_ = false;
};

void SessionChannel::attach(WOLFSSH *ssh, WOLFSSH_CHANNEL *channel)
{
    ssh_ = ssh;
    channel_id_ = 0;
    have_channel_ = false;
    dead_ = false;
    if (channel != nullptr) {
        word32 id = 0;
        if (wolfSSH_ChannelGetId(channel, &id, WS_CHANNEL_ID_SELF) == WS_SUCCESS) {
            channel_id_ = id;
            have_channel_ = true;
        }
    }
}

void SessionChannel::detach()
{
    ssh_ = nullptr;
    have_channel_ = false;
    dead_ = false;
}

bool SessionChannel::write_stdout(std::string_view data)
{
    if (dead_) {
        return false;
    }
    if (data.empty()) {
        return true;
    }
    if (!out_.append(data)) {
        /* A staging overflow is a session error and logged: the bounded
         * command outputs never reach it (SPEC-006). */
        ESP_LOGE(TAG, "stdout staging overflow (%u bytes pending)",
                 static_cast<unsigned>(out_.pending().size()));
        dead_ = true;
        return false;
    }
    return true;
}

bool SessionChannel::write_stderr(std::string_view data)
{
    if (dead_) {
        return false;
    }
    if (data.empty()) {
        return true;
    }
    if (!err_.append(data)) {
        ESP_LOGE(TAG, "stderr staging overflow (%u bytes pending)",
                 static_cast<unsigned>(err_.pending().size()));
        dead_ = true;
        return false;
    }
    return true;
}

bool SessionChannel::is_eof()
{
    if (ssh_ == nullptr || dead_) {
        return true;
    }
    WOLFSSH_CHANNEL *const channel = find_channel();
    /* A gone channel is a closed channel: the peer sent CHANNEL_CLOSE and
     * wolfSSH already freed the object. */
    return channel == nullptr || wolfSSH_ChannelGetEof(channel) != 0;
}

bool SessionChannel::is_closed()
{
    if (ssh_ == nullptr || dead_) {
        return true;
    }
    return find_channel() == nullptr;
}

std::size_t SessionChannel::read_input(std::uint8_t *out, std::size_t cap)
{
    if (ssh_ == nullptr || dead_ || cap == 0) {
        return 0;
    }
    WOLFSSH_CHANNEL *const channel = find_channel();
    if (channel == nullptr) {
        return 0;
    }
    const int n = wolfSSH_ChannelRead(channel, out, static_cast<word32>(cap));
    return (n > 0) ? static_cast<std::size_t>(n) : 0;
}

WOLFSSH_CHANNEL *SessionChannel::find_channel()
{
    if (ssh_ == nullptr || !have_channel_) {
        return nullptr;
    }
    for (WOLFSSH_CHANNEL *channel = wolfSSH_ChannelNext(ssh_, nullptr); channel != nullptr;
         channel = wolfSSH_ChannelNext(ssh_, channel)) {
        word32 id = 0;
        if (wolfSSH_ChannelGetId(channel, &id, WS_CHANNEL_ID_SELF) == WS_SUCCESS &&
            id == channel_id_) {
            return channel;
        }
    }
    return nullptr;
}

/* --- RAII wrappers (SPEC-000) -----------------------------------------------
 * wolfSSH context, session and the accepted socket. Created when a connection
 * entry enters the handshake and released by reset() when it returns to the
 * pool; there is no manual cleanup path. heap-allow: wolfSSH/wolfCrypt
 * allocate their objects internally (documented exception class, SPEC-000). */
class CtxGuard {
public:
    CtxGuard() = default;
    ~CtxGuard() { reset(); }
    CtxGuard(const CtxGuard &) = delete;
    CtxGuard &operator=(const CtxGuard &) = delete;

    void reset(WOLFSSH_CTX *ctx = nullptr)
    {
        if (ctx_ != nullptr) {
            wolfSSH_CTX_free(ctx_);
        }
        ctx_ = ctx;
    }
    WOLFSSH_CTX *get() const { return ctx_; }

private:
    WOLFSSH_CTX *ctx_ = nullptr;
};

class SessionGuard {
public:
    SessionGuard() = default;
    ~SessionGuard() { reset(); }
    SessionGuard(const SessionGuard &) = delete;
    SessionGuard &operator=(const SessionGuard &) = delete;

    void reset(WOLFSSH *ssh = nullptr, int fd = -1)
    {
        if (ssh_ != nullptr) {
            wolfSSH_free(ssh_);
        }
        if (fd_ >= 0) {
            close(fd_);
        }
        ssh_ = ssh;
        fd_ = fd;
    }
    WOLFSSH *get() const { return ssh_; }
    int fd() const { return fd_; }

private:
    WOLFSSH *ssh_ = nullptr;
    int fd_ = -1;
};

/* Accepted socket: closes on every early return; ownership moves into the
 * session guard once the wolfSSH session exists (SPEC-000). */
class FdGuard {
public:
    FdGuard() = default;
    explicit FdGuard(int fd) : fd_(fd) {}
    ~FdGuard() { reset(); }
    FdGuard(const FdGuard &) = delete;
    FdGuard &operator=(const FdGuard &) = delete;

    void reset(int fd = -1)
    {
        if (fd_ >= 0) {
            close(fd_);
        }
        fd_ = fd;
    }
    int release()
    {
        const int fd = fd_;
        fd_ = -1;
        return fd;
    }

private:
    int fd_ = -1;
};

/* --- Per-connection state ----------------------------------------------------
 * SessionCtx is handed to the wolfSSH callbacks as their context (user auth
 * and channel requests). */
struct SessionCtx {
    bool shell_requested = false;
    bool pty_requested = false;
    /* Copy of the exec command: the wolfSSH-owned string must not be kept
     * across the handshake. One byte beyond the length cap keeps an over-long
     * command recognisable for the parser; the final byte holds the terminator
     * (REQ-005-07). */
    char exec_command[config::kCmdMaxLen + 2] = {};
    std::size_t exec_len = 0;
    char session_fingerprint[util::kFingerprintMaxLen] = {};
    bool have_session_key = false;

    std::string_view exec_view() const { return {exec_command, exec_len}; }
    void set_exec_command(const char *command, word32 length);
    void clear();
};

void SessionCtx::clear()
{
    shell_requested = false;
    pty_requested = false;
    exec_command[0] = '\0';
    exec_len = 0;
    session_fingerprint[0] = '\0';
    have_session_key = false;
}

void SessionCtx::set_exec_command(const char *command, word32 length)
{
    if (command == nullptr) {
        exec_len = 0;
        exec_command[0] = '\0';
        return;
    }
    /* Enforce the length cap at the storage boundary: commands at or below
     * kCmdMaxLen are copied verbatim, over-long ones keep exactly one byte
     * beyond the cap so the classifier and parser both recognise them as too
     * long instead of truncating a padded verb into a valid command. */
    const std::size_t stored = (length > config::kCmdMaxLen) ? config::kCmdMaxLen + 1 : length;
    std::memcpy(exec_command, command, stored);
    exec_command[stored] = '\0';
    exec_len = stored;
}

/* --- Authentication (REQ-003-03) --------------------------------------------
 * Public-key only; the offered wire-format blob must match an authorized key
 * (decoded-blob comparison, no origin distinction). Every rejection logs the
 * offered key type and its SHA256 fingerprint; on success the matched key's
 * fingerprint lands in the connection's own SessionCtx (REQ-004-06). */
extern "C" int public_key_auth_cb(byte auth_type, WS_UserAuthData *auth_data, void *ctx)
{
    auto *sctx = static_cast<SessionCtx *>(ctx);
    if (auth_type != WOLFSSH_USERAUTH_PUBLICKEY) {
        ESP_LOGW(TAG, "auth type %u refused (public-key only)",
                 static_cast<unsigned>(auth_type));
        return WOLFSSH_USERAUTH_INVALID_AUTHTYPE;
    }

    const std::string_view username(reinterpret_cast<const char *>(auth_data->username),
                                    auth_data->usernameSz);
    const WS_UserAuthData_PublicKey &pk = auth_data->sf.publicKey;
    const std::span<const std::uint8_t> blob(pk.publicKey, pk.publicKeySz);
    char fingerprint[util::kFingerprintMaxLen];
    util::fingerprint(blob, fingerprint);

    if (username != config::kSshUser) {
        ESP_LOGW(TAG, "username refused; key rejected: %.*s %s",
                 static_cast<int>(pk.publicKeyTypeSz), pk.publicKeyType, fingerprint);
        return WOLFSSH_USERAUTH_INVALID_USER;
    }

    if (!keyring_matches(blob)) {
        ESP_LOGW(TAG, "key rejected: %.*s %s", static_cast<int>(pk.publicKeyTypeSz),
                 pk.publicKeyType, fingerprint);
        return WOLFSSH_USERAUTH_INVALID_PUBLICKEY;
    }

    /* Record the session's own key fingerprint for the lockout invariant
     * (REQ-004-06): this key cannot be removed by this session. */
    if (const auto index = keyring_find_blob(blob)) {
        if (const auto entry = keyring_at(*index)) {
            std::strncpy(sctx->session_fingerprint, entry->fingerprint,
                         util::kFingerprintMaxLen);
            sctx->have_session_key = true;
        }
    }

    return WOLFSSH_USERAUTH_SUCCESS;
}

/* wolfSSH reports this result only after verifying a signed request. The auth
 * callback above also accepts unsigned probes, so logging there would record
 * unauthenticated probes and bad signatures as successful logins. */
extern "C" int public_key_auth_result_cb(byte result, WS_UserAuthData *auth_data, void *ctx)
{
    (void)ctx;
    if (result != WOLFSSH_USERAUTH_SUCCESS) {
        return WS_SUCCESS;
    }

    const WS_UserAuthData_PublicKey &pk = auth_data->sf.publicKey;
    const std::span<const std::uint8_t> blob(pk.publicKey, pk.publicKeySz);
    char fingerprint[util::kFingerprintMaxLen];
    util::fingerprint(blob, fingerprint);
    ESP_LOGI(TAG, "authenticated: %.*s %s", static_cast<int>(auth_data->usernameSz),
             auth_data->username, fingerprint);
    return WS_SUCCESS;
}

/* Advertised auth methods: publickey only (REQ-003-03, NFR-000-01). */
extern "C" int user_auth_types_cb(WOLFSSH *ssh, void *ctx)
{
    (void)ssh;
    (void)ctx;
    return WOLFSSH_USERAUTH_PUBLICKEY;
}

/* --- Channel requests (REQ-003-04) ------------------------------------------
 * The callbacks only record the request; classification and dispatch happen
 * in the event loop after wolfSSH_accept returns. Returning non-zero rejects
 * the request (the want-reply semantics are honoured: wolfSSH answers with
 * failure, never leaves the client hanging). pty-req is accepted through the
 * generic channel-request callback even though WOLFSSH_TERM is off: the client
 * must believe it holds a PTY, otherwise it keeps its local terminal in cooked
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
    auto *sctx = static_cast<SessionCtx *>(ctx);
    sctx->set_exec_command(wolfSSH_ChannelGetSessionCommand(channel),
                           wolfSSH_ChannelGetSessionCommandSz(channel));
    return 0;
}

extern "C" int channel_req_subsys_cb(WOLFSSH_CHANNEL *channel, void *ctx)
{
    (void)channel;
    (void)ctx;
    /* No SFTP: subsystem requests are always refused cleanly. */
    return 1;
}

enum class ConnState : std::uint8_t {
    Free,      /* entry in the pool */
    Handshake, /* wolfSSH_accept() in progress (handshake, auth, request) */
    Waiting,   /* command request queued for the command slot (FIFO) */
    Active,    /* request running: console bridge, scp upload or command */
    Closing,   /* exit status on the wire; draining the peer's close */
};

enum class RequestKind : std::uint8_t {
    None,    /* no session request at all */
    Console, /* console bridge; holds the console slot */
    Scp,     /* scp upload; holds the command slot */
    Shell,   /* shell without a PTY (help text); holds the command slot */
    Exec,    /* exec command; holds the command slot */
};

/* One connection entry of the static table: everything the session needs. */
struct Connection {
    Connection() : channel(out, err) {}
    Connection(const Connection &) = delete;
    Connection &operator=(const Connection &) = delete;

    /* Guards own the wolfSSH objects and the socket; they also own the entry,
     * so the table owns no other session resources. */
    CtxGuard ctx;
    SessionGuard session;

    ConnState state = ConnState::Free;
    RequestKind kind = RequestKind::None;
    bool slot_held = false;       /* occupies the console or the command slot */
    bool exit_sent = false;       /* exit status and channel close are out */
    bool reboot_pending = false;  /* `reboot` / committed scp update */
    bool channel_closed = false;  /* peer closed the channel */
    bool command_pending = false; /* exec command stepped by the event loop */
    int exit_status = 0;
    const char *close_reason = nullptr;
    std::uint32_t ticket = 0; /* FIFO order of the waiting requests */
    std::uint32_t last_activity_ms = 0;
    std::uint32_t last_rx_bytes = 0;
    std::uint32_t handshake_deadline_ms = 0;
    std::uint32_t closing_deadline_ms = 0;
    std::uint32_t peer_address = 0;

    SessionCtx sctx;
    CommandState cmd;
    StagingBuffer<kOutStageBytes> out;
    StagingBuffer<kErrStageBytes> err;
    SessionChannel channel;

    /* Reset every non-RAII runtime field to the entry's initial state. Shared
     * by release and acceptance so the two paths cannot diverge; the RAII
     * guards (ctx, session, channel) and the socket are handled separately. */
    void reset_runtime();
};

void Connection::reset_runtime()
{
    state = ConnState::Free;
    kind = RequestKind::None;
    slot_held = false;
    exit_sent = false;
    reboot_pending = false;
    channel_closed = false;
    command_pending = false;
    exit_status = 0;
    close_reason = nullptr;
    ticket = 0;
    last_activity_ms = 0;
    last_rx_bytes = 0;
    handshake_deadline_ms = 0;
    closing_deadline_ms = 0;
    peer_address = 0;
    sctx.clear();
    cmd.clear();
    out.clear();
    err.clear();
}

struct SourceRate {
    std::uint32_t address = 0;
    std::uint32_t window_started_ms = 0;
    std::uint32_t last_seen_ms = 0;
    std::uint8_t connections = 0;
    bool used = false;
};

Connection s_connections[kMaxConnections];
std::array<SourceRate, 16> s_source_rates{};
std::uint32_t s_ticket_counter = 0;

StackType_t s_task_stack[kTaskStackBytes / sizeof(StackType_t)];
StaticTask_t s_task_tcb;
int s_listen_fd = -1;

std::uint32_t now_ms()
{
    return static_cast<std::uint32_t>(esp_timer_get_time() / 1000);
}

std::size_t source_handshake_count(std::uint32_t address)
{
    std::size_t count = 0;
    for (const Connection &conn : s_connections) {
        if (conn.state == ConnState::Handshake && conn.peer_address == address) {
            ++count;
        }
    }
    return count;
}

SourceRate *find_source_rate(std::uint32_t address)
{
    for (SourceRate &record : s_source_rates) {
        if (record.used && record.address == address) {
            return &record;
        }
    }
    return nullptr;
}

SourceRate *find_free_source_rate()
{
    for (SourceRate &record : s_source_rates) {
        if (!record.used) {
            return &record;
        }
    }
    return nullptr;
}

SourceRate *find_oldest_source_rate(std::uint32_t now)
{
    SourceRate *oldest = nullptr;
    for (SourceRate &record : s_source_rates) {
        if (!record.used) {
            continue;
        }
        if (oldest == nullptr ||
            now - record.last_seen_ms > now - oldest->last_seen_ms) {
            oldest = &record;
        }
    }
    return oldest;
}

bool source_rate_allowed(std::uint32_t address, std::uint32_t now)
{
    SourceRate *record = find_source_rate(address);
    if (record == nullptr) {
        record = find_free_source_rate();
        if (record == nullptr) {
            record = find_oldest_source_rate(now);
        }
        if (record == nullptr) {
            return false;
        }
        *record = SourceRate{};
        record->used = true;
        record->address = address;
        record->window_started_ms = now;
    } else if (now - record->window_started_ms >=
               config::kSshSourceConnectionWindowMs) {
        record->window_started_ms = now;
        record->connections = 0;
    }
    record->last_seen_ms = now;
    if (record->connections >= kMaxSourceConnectionsPerWindow) {
        return false;
    }
    ++record->connections;
    return true;
}

/* A completed handshake deliberately opens a fresh rate window for its
 * source: authenticated sessions are not counted against the limit that
 * bounds unauthenticated reconnect churn. A source still in the handshake
 * keeps its window. */
void reset_source_rate_after_handshake(std::uint32_t address, std::uint32_t now)
{
    SourceRate *record = find_source_rate(address);
    if (record != nullptr) {
        record->window_started_ms = now;
        record->last_seen_ms = now;
        record->connections = 0;
    }
}

/* Transient statuses: flow control, rekeying, a peer half-close or close, and
 * the want states a non-blocking socket produces. */
bool transient_status(int st)
{
    return st == WS_WANT_READ || st == WS_WANT_WRITE || st == WS_WINDOW_FULL ||
           st == WS_REKEYING || st == WS_CHANNEL_CLOSED || st == WS_AUTH_PENDING;
}

/* Channel data events: reported as the worker return value, and DoReceive()
 * records the same code in ssh->error, so it appears in both positions. */
bool channel_event(int st)
{
    return st == WS_CHAN_RXD || st == WS_EXTDATA || st == WS_EOF;
}

/* wolfSSH_worker() status check: the return names the event, the error names
 * the transport status, and WS_FATAL_ERROR carries its cause in the error
 * (transient when the socket has nothing to do, fatal on a disconnect or
 * protocol failure). Channel events and the transient statuses are not
 * errors. */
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

/* wolfSSH_accept() reports a non-blocking socket as WS_FATAL_ERROR with the
 * want state in wolfSSH_get_error(); WS_AUTH_PENDING keeps a pending auth
 * round going. */
bool accept_want_more(WOLFSSH *ssh, int r)
{
    if (r == WS_WANT_READ || r == WS_WANT_WRITE || r == WS_AUTH_PENDING) {
        return true;
    }
    if (r != WS_FATAL_ERROR) {
        return false;
    }
    const int err = wolfSSH_get_error(ssh);
    return err == WS_WANT_READ || err == WS_WANT_WRITE || err == WS_AUTH_PENDING;
}

/* A send status that leaves the data staged for the next loop pass. */
bool send_transient(int st)
{
    return st == WS_WINDOW_FULL || st == WS_WANT_READ || st == WS_WANT_WRITE ||
           st == WS_REKEYING || st == WS_CHANNEL_CLOSED;
}

/* A wolfSSH_stream_exit() status that leaves the exit status and the channel
 * close to be retried on the next loop pass. */
bool exit_send_transient(int st)
{
    return st == WS_WANT_READ || st == WS_WANT_WRITE || st == WS_REKEYING ||
           st == WS_WINDOW_FULL;
}

/* --- Connection release and event-loop helpers -------------------------------------------------------------------- */

bool command_slot_busy()
{
    for (const Connection &conn : s_connections) {
        if (conn.slot_held && conn.kind != RequestKind::Console) {
            return true;
        }
    }
    return false;
}

bool waiting_request_pending()
{
    for (const Connection &conn : s_connections) {
        if (conn.state == ConnState::Waiting) {
            return true;
        }
    }
    return false;
}

bool any_reboot_pending()
{
    for (const Connection &conn : s_connections) {
        if (conn.reboot_pending) {
            return true;
        }
    }
    return false;
}

/* Logged session-end reason when a connection dies while its request runs. */
const char *abort_reason(const Connection &conn)
{
    switch (conn.kind) {
    case RequestKind::Console:
        return "console";
    case RequestKind::Scp:
        return "scp-failed";
    case RequestKind::Exec:
        return "exec";
    case RequestKind::Shell:
        return "shell";
    case RequestKind::None:
        break;
    }
    return "disconnect";
}

void begin_closing(Connection &conn, int exit_status, const char *reason, std::uint32_t now)
{
    conn.exit_status = exit_status;
    conn.close_reason = reason;
    conn.exit_sent = false;
    conn.command_pending = false;
    conn.state = ConnState::Closing;
    conn.closing_deadline_ms = now + kCloseDrainMs;
}

/* Release the connection back to the pool: the bridge ends first (never
 * flushing UART2), an unfinished upload is aborted, then session_cleanup
 * releases the wolfSSH session, the context and the socket through the RAII
 * guards. The log line is emitted after that, so the heap figure is comparable
 * across sessions and across concurrent sessions (REQ-003-07). A pending
 * reboot tears down all other connections and restarts (SPEC-006). */
void reboot_teardown();

void release_connection(Connection &conn, const char *reason)
{
    if (conn.state == ConnState::Active && conn.slot_held) {
        if (conn.kind == RequestKind::Console) {
            bridge_end(BridgeEvent::Disconnect);
        } else if (conn.kind == RequestKind::Scp) {
            ota_scp_abort();
        }
    }
    conn.channel.detach();
    conn.session.reset();
    conn.ctx.reset();

    const bool reboot_pending = conn.reboot_pending;
    conn.reset_runtime();

    ESP_LOGI(TAG, "session closed (%s), free heap: %u", reason,
             static_cast<unsigned>(esp_get_free_heap_size()));

    if (reboot_pending) {
        reboot_teardown();
    }
}

/* `reboot` (SPEC-007) and a committed scp update (SPEC-008) end every other
 * session: the console bridge and every waiting command connection are closed
 * without running their request, then the device restarts (REQ-003-05,
 * REQ-006-06). */
void reboot_teardown()
{
    for (Connection &conn : s_connections) {
        if (conn.state != ConnState::Free) {
            release_connection(conn, "reboot");
        }
    }
    ESP_LOGI(TAG, "reboot requested; restarting");
    vTaskDelay(pdMS_TO_TICKS(kRestartPauseMs));
    esp_restart();
}

/* Flush the staged output without blocking: only the bytes wolfSSH accepted
 * are consumed, a full peer window leaves the remainder staged for the next
 * loop pass, a hard error marks the session dead (SPEC-006). */
void drain_output(Connection &conn)
{
    if (conn.session.get() == nullptr || conn.channel.dead()) {
        return;
    }
    const std::string_view out = conn.out.pending();
    if (!out.empty()) {
        WOLFSSH_CHANNEL *const channel = conn.channel.find_channel();
        if (channel == nullptr) {
            conn.channel.mark_dead();
            return;
        }
        const int n = wolfSSH_ChannelSend(channel, reinterpret_cast<const byte *>(out.data()),
                                          static_cast<word32>(out.size()));
        if (n > 0) {
            conn.out.consume(static_cast<std::size_t>(n));
        } else if (!send_transient(n)) {
            conn.channel.mark_dead();
            return;
        }
    }
    const std::string_view err = conn.err.pending();
    if (!err.empty()) {
        const int n = wolfSSH_extended_data_send(
            conn.session.get(), reinterpret_cast<byte *>(const_cast<char *>(err.data())),
            static_cast<word32>(err.size()));
        if (n > 0) {
            conn.err.consume(static_cast<std::size_t>(n));
        } else if (!send_transient(n)) {
            conn.channel.mark_dead();
        }
    }
}

/* One worker pass: processes what arrived and flushes pending output. A
 * connection-level error marks the session dead; flow control, rekeying and
 * want states are transient (REQ-003-07). */
void service_connection(Connection &conn)
{
    if (conn.session.get() == nullptr) {
        return;
    }
    word32 last_channel = 0;
    const int wret = wolfSSH_worker(conn.session.get(), &last_channel);
    const int err = wolfSSH_get_error(conn.session.get());
    if (wret == WS_CHANNEL_CLOSED) {
        conn.channel_closed = true;
    }
    if (!worker_status_ok(wret, err)) {
        const char *const name = wolfSSH_get_error_name(conn.session.get());
        ESP_LOGW(TAG, "connection error: %s", name != nullptr ? name : "?");
        conn.channel.mark_dead();
    }
}

/* Progress of the peer's transmission, for the idle timeout: the receive
 * counter moves whenever a byte arrived (SPEC-006). */
void track_activity(Connection &conn, std::uint32_t now)
{
    word32 tx = 0;
    word32 rx = 0;
    word32 seq = 0;
    word32 peer_seq = 0;
    wolfSSH_GetStats(conn.session.get(), &tx, &rx, &seq, &peer_seq);
    if (rx != conn.last_rx_bytes) {
        conn.last_rx_bytes = rx;
        conn.last_activity_ms = now;
    }
}

/* --- Request start ------------------------------------------------------------------------------------------------ */

void start_console(Connection &conn, std::uint32_t now)
{
    if (console_session_active()) {
        /* Console slot exclusive: refuse actively and leave the running
         * bridge untouched (REQ-003-05, REQ-008-04). */
        ESP_LOGW(TAG, "console session refused: console slot busy");
        conn.channel.write_stderr(
            "console session already active; use 'console kill' to terminate it\n");
        begin_closing(conn, 1, "console-refused", now);
        return;
    }
    if (!bridge_begin(conn.channel)) {
        conn.channel.write_stderr(
            "console unavailable: the UART history reader is not running\n");
        begin_closing(conn, 1, "console-refused", now);
        return;
    }
    conn.kind = RequestKind::Console;
    conn.slot_held = true;
    conn.state = ConnState::Active;
    ESP_LOGI(TAG, "console session started");
}

void admit_command(Connection &conn)
{
    conn.slot_held = true;
    conn.state = ConnState::Active;
    conn.last_activity_ms = now_ms();

    switch (conn.kind) {
    case RequestKind::Scp:
        ota_scp_begin();
        break;
    case RequestKind::Exec: {
        /* The fingerprint of this session's own key (REQ-004-06): an unknown
         * session key must not fall back to a stale one. */
        const std::string_view fingerprint =
            conn.sctx.have_session_key ? std::string_view(conn.sctx.session_fingerprint)
                                       : std::string_view();
        const CommandOutcome outcome =
            ssh_commands_start(conn.sctx.exec_view(), conn.channel, fingerprint, conn.cmd);
        if (outcome.reboot_pending) {
            conn.reboot_pending = true;
        }
        if (outcome.done) {
            begin_closing(conn, outcome.exit_status, "exec", now_ms());
        } else {
            conn.command_pending = true; /* restart/recovery: stepped */
        }
        break;
    }
    case RequestKind::Shell: {
        /* No exec command and no PTY: print the help text and close with
         * status 0 (REQ-005-01). There is no menu. */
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
        ssh_help_render(conn.channel, hctx);
        begin_closing(conn, 0, "shell", now_ms());
        break;
    }
    case RequestKind::None:
        /* No session request at all; the channel requests were already
         * answered by the callbacks, so the connection closes. */
        begin_closing(conn, 0, "no-request", now_ms());
        break;
    case RequestKind::Console:
        /* Console requests are claimed in start_console(); never here. */
        begin_closing(conn, 1, "console-refused", now_ms());
        break;
    }
}

void start_request(Connection &conn, bool scp, std::uint32_t now)
{
    const cmd_core::RequestClass request_class = cmd_core::classify_request(
        conn.sctx.shell_requested, conn.sctx.pty_requested, scp, conn.sctx.exec_view(),
        config::kCmdMaxLen);
    if (request_class == cmd_core::RequestClass::Console) {
        start_console(conn, now);
        return;
    }

    if (scp) {
        conn.kind = RequestKind::Scp;
    } else if (!conn.sctx.exec_view().empty()) {
        conn.kind = RequestKind::Exec;
    } else if (conn.sctx.shell_requested) {
        conn.kind = RequestKind::Shell;
    } else {
        conn.kind = RequestKind::None;
    }

    if (command_slot_busy() || waiting_request_pending() || any_reboot_pending()) {
        /* FIFO: the request stays in the connection entry and runs after any
         * older waiting request as soon as the command slot frees; it is
         * never refused (REQ-003-05). */
        conn.ticket = ++s_ticket_counter;
        conn.state = ConnState::Waiting;
        ESP_LOGI(TAG, "command queued (command slot busy)");
        return;
    }
    admit_command(conn);
}

/* Admit the oldest waiting command request once the command slot is free. */
void try_admit_waiting()
{
    if (command_slot_busy() || any_reboot_pending()) {
        return;
    }
    Connection *next = nullptr;
    for (Connection &conn : s_connections) {
        if (conn.state != ConnState::Waiting) {
            continue;
        }
        if (next == nullptr ||
            static_cast<std::int32_t>(conn.ticket - next->ticket) < 0) {
            next = &conn;
        }
    }
    if (next != nullptr) {
        admit_command(*next);
    }
}

/* --- Per-state steps ---------------------------------------------------------------------------------------------- */

void step_handshake(Connection &conn, std::uint32_t now)
{
    track_activity(conn, now);
    const int r = wolfSSH_accept(conn.session.get());
    if (accept_want_more(conn.session.get(), r)) {
        if (static_cast<std::int32_t>(now - conn.handshake_deadline_ms) >= 0) {
            ESP_LOGW(TAG, "handshake deadline exceeded; session closed");
            release_connection(conn, "handshake-deadline");
        } else if (now - conn.last_activity_ms >= kIdleTimeoutMs) {
            ESP_LOGW(TAG, "peer idle during the handshake; session closed");
            release_connection(conn, "handshake-timeout");
        }
        return;
    }
    conn.last_activity_ms = now;

    if (r != WS_SUCCESS && r != WS_SCP_INIT) {
        const char *const name = (r == WS_FATAL_ERROR)
                                     ? wolfSSH_get_error_name(conn.session.get())
                                     : wolfSSH_ErrorToName(r);
        ESP_LOGW(TAG, "session ended during handshake: %s", name != nullptr ? name : "?");
        release_connection(conn, "handshake-error");
        return;
    }
    /* WS_SCP_INIT is an `scp -t ...` exec request: wolfSSH auto-detected the
     * SCP command; the receive session runs in the command slot. */
    reset_source_rate_after_handshake(conn.peer_address, now);
    conn.channel.attach(conn.session.get(), wolfSSH_ChannelNext(conn.session.get(), nullptr));
    start_request(conn, r == WS_SCP_INIT, now);
}

void step_active(Connection &conn, std::uint32_t now)
{
    switch (conn.kind) {
    case RequestKind::Console: {
        const BridgeEvent event = bridge_step(conn.channel);
        if (event == BridgeEvent::Running) {
            break;
        }
        /* The bridge ended: release the bridge state and free the console
         * slot, then send the exit status and close the channel. */
        bridge_end(event);
        conn.slot_held = false;
        begin_closing(conn, 0, "console", now);
        break;
    }
    case RequestKind::Scp: {
        track_activity(conn, now);
        const ScpStep step = ota_scp_step(*conn.session.get());
        if (step == ScpStep::Running) {
            if (now - conn.last_activity_ms >= kIdleTimeoutMs) {
                ESP_LOGW(TAG, "peer idle during the scp session; session closed");
                ota_scp_abort();
                begin_closing(conn, 1, "scp-timeout", now);
            }
            break;
        }
        if (step == ScpStep::Committed) {
            /* Reply, exit status and channel close go out, then the device
             * restarts after the session is released (SPEC-008). */
            conn.reboot_pending = true;
            begin_closing(conn, 0, "scp-committed", now);
        } else {
            begin_closing(conn, 1, "scp-failed", now);
        }
        break;
    }
    case RequestKind::Exec:
        if (conn.command_pending) {
            const CommandOutcome outcome = ssh_commands_step(conn.cmd, conn.channel);
            if (outcome.reboot_pending) {
                conn.reboot_pending = true;
            }
            if (outcome.done) {
                conn.command_pending = false;
                begin_closing(conn, outcome.exit_status, "exec", now);
            }
        }
        break;
    case RequestKind::Shell:
    case RequestKind::None:
        /* Completed immediately in admit_command(); already Closing. */
        break;
    }
}

void step_closing(Connection &conn, std::uint32_t now)
{
    if (conn.channel.dead()) {
        release_connection(conn, conn.close_reason);
        return;
    }
    /* The exit status and channel close go out once the staged output is on
     * the wire, so the client sees the reply before the close. Transient want
     * and rekey states keep the exit pending for the next pass; the session
     * is released only after they were sent (SPEC-006). */
    if (!conn.exit_sent && !wolfSSH_OutputPending(conn.session.get()) &&
        conn.out.pending().empty() && conn.err.pending().empty()) {
        const int r = wolfSSH_stream_exit(conn.session.get(), conn.exit_status);
        const int status =
            (r == WS_FATAL_ERROR) ? wolfSSH_get_error(conn.session.get()) : r;
        if (status == WS_SUCCESS) {
            conn.exit_sent = true;
            /* Command finished and exit status on the wire: the command slot
             * is free for a waiting request. */
            conn.slot_held = false;
        } else if (!exit_send_transient(status)) {
            release_connection(conn, conn.close_reason);
            return;
        }
    }
    /* Drain the peer's close: the worker reports it, and a client that never
     * closes is freed by the drain deadline (SPEC-006). */
    if (conn.channel_closed && conn.exit_sent) {
        release_connection(conn, conn.close_reason);
        return;
    }
    if (static_cast<std::int32_t>(now - conn.closing_deadline_ms) >= 0) {
        release_connection(conn, conn.close_reason);
    }
}

void step_connection(Connection &conn)
{
    const std::uint32_t now = now_ms();
    switch (conn.state) {
    case ConnState::Free:
        break;
    case ConnState::Handshake:
        step_handshake(conn, now);
        break;
    case ConnState::Waiting:
        /* Service the socket so a channel close or disconnect of the waiting
         * client is noticed and the entry released. */
        service_connection(conn);
        if (conn.channel.dead() || conn.channel_closed || conn.channel.is_closed()) {
            release_connection(conn, "disconnect");
        }
        break;
    case ConnState::Active:
        service_connection(conn);
        drain_output(conn);
        if (conn.channel.dead()) {
            release_connection(conn, abort_reason(conn));
            break;
        }
        step_active(conn, now);
        /* Send what the step produced in the same loop pass. */
        drain_output(conn);
        break;
    case ConnState::Closing:
        service_connection(conn);
        drain_output(conn);
        step_closing(conn, now);
        break;
    }
}

/* --- Accept ------------------------------------------------------------------------------------------------------- */

void accept_connection(int listen_fd)
{
    sockaddr_in peer = {};
    socklen_t peer_len = sizeof(peer);
    const int client_fd = accept(listen_fd, reinterpret_cast<sockaddr *>(&peer), &peer_len);
    if (client_fd < 0) {
        ESP_LOGE(TAG, "accept failed: %d", errno);
        return;
    }
    FdGuard client(client_fd);

    Connection *conn = nullptr;
    for (Connection &candidate : s_connections) {
        if (candidate.state == ConnState::Free) {
            conn = &candidate;
            break;
        }
    }
    if (conn == nullptr) {
        /* The four-entry table is the bound for concurrent, waiting and
         * handshaking connections (REQ-003-05). */
        ESP_LOGW(TAG, "connection refused (connection limit)");
        return;
    }

    const std::uint32_t peer_address = peer.sin_addr.s_addr;
    if (source_handshake_count(peer_address) >= kMaxPreauthConnectionsPerSource) {
        ESP_LOGW(TAG, "connection refused (source handshake limit) from %s",
                 inet_ntoa(peer.sin_addr));
        return;
    }
    if (!source_rate_allowed(peer_address, now_ms())) {
        ESP_LOGW(TAG, "connection refused (source connection rate limit) from %s",
                 inet_ntoa(peer.sin_addr));
        return;
    }

    /* Non-blocking socket: the handshake and every later step report the want
     * states instead of blocking the task (SPEC-002 D1). */
    const int flags = fcntl(client_fd, F_GETFL, 0);
    if (flags < 0 || fcntl(client_fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        ESP_LOGE(TAG, "cannot set the connection non-blocking: %d", errno);
        return;
    }
    /* TCP keepalive: a vanished peer is detected in every session state
     * (REQ-002-06, REQ-003-07). TCP_NODELAY avoids the Nagle/delayed-ACK
     * stall on small SSH replies. The options only tune the connection, so a
     * failure is logged and the session is still served. */
    auto apply_socket_option = [client_fd](int level, int name, int value, const char *label) {
        if (setsockopt(client_fd, level, name, &value, sizeof(value)) < 0) {
            ESP_LOGW(TAG, "cannot set %s: %d", label, errno);
        }
    };
    apply_socket_option(SOL_SOCKET, SO_KEEPALIVE, 1, "SO_KEEPALIVE");
    apply_socket_option(IPPROTO_TCP, TCP_KEEPIDLE, 30, "TCP_KEEPIDLE");
    apply_socket_option(IPPROTO_TCP, TCP_KEEPINTVL, 10, "TCP_KEEPINTVL");
    apply_socket_option(IPPROTO_TCP, TCP_KEEPCNT, 3, "TCP_KEEPCNT");
    apply_socket_option(IPPROTO_TCP, TCP_NODELAY, 1, "TCP_NODELAY");

    /* Fresh context per connection: the host key is re-read, so `hostkey
     * regen` takes effect from the next handshake; a handshake in progress
     * keeps its key (REQ-003-02). */
    WOLFSSH_CTX *const ctx = wolfSSH_CTX_new(WOLFSSH_ENDPOINT_SERVER, nullptr);
    if (ctx == nullptr) {
        ESP_LOGE(TAG, "wolfSSH_CTX_new failed");
        return;
    }
    conn->ctx.reset(ctx);
    const std::span<const std::uint8_t> der = hostkey_der();
    /* WOLFSSH_FORMAT_ASN1 (PKCS#8 DER), not PEM: wolfSSH's PEM path calls
     * wc_CertPemToDer(PRIVATEKEY_TYPE), which wolfSSL rejects; see the note in
     * hostkey.cpp. */
    const int key_ret = wolfSSH_CTX_UsePrivateKey_buffer(
        ctx, der.data(), static_cast<word32>(der.size()), WOLFSSH_FORMAT_ASN1);
    if (key_ret != WS_SUCCESS) {
        ESP_LOGE(TAG, "host key rejected by wolfSSH (ret %d)", key_ret);
        conn->ctx.reset();
        return;
    }
    wolfSSH_SetUserAuth(ctx, &public_key_auth_cb);
    wolfSSH_SetUserAuthResult(ctx, &public_key_auth_result_cb);
    wolfSSH_SetUserAuthTypes(ctx, &user_auth_types_cb);
    wolfSSH_CTX_SetChannelReqAnyCb(ctx, &channel_req_any_cb);
    wolfSSH_CTX_SetChannelReqShellCb(ctx, &channel_req_shell_cb);
    wolfSSH_CTX_SetChannelReqExecCb(ctx, &channel_req_exec_cb);
    wolfSSH_CTX_SetChannelReqSubsysCb(ctx, &channel_req_subsys_cb);
    wolfSSH_SetScpRecv(ctx, &ota_scp_sink_recv);

    WOLFSSH *const ssh = wolfSSH_new(ctx);
    if (ssh == nullptr) {
        ESP_LOGE(TAG, "wolfSSH_new failed");
        conn->ctx.reset();
        return;
    }
    conn->session.reset(ssh, client.release());
    wolfSSH_SetUserAuthCtx(ssh, &conn->sctx);
    wolfSSH_SetChannelReqCtx(ssh, &conn->sctx);
    /* The SCP sink stages its announcement on this session's channel. */
    wolfSSH_SetScpRecvCtx(ssh, &conn->channel);
    wolfSSH_set_fd(ssh, client_fd);

    conn->reset_runtime();
    conn->peer_address = peer_address;
    const std::uint32_t now = now_ms();
    conn->last_activity_ms = now;
    conn->handshake_deadline_ms = now + kHandshakeTimeoutMs;
    conn->channel.detach();
    conn->state = ConnState::Handshake;

    ESP_LOGI(TAG, "connection accepted from %s", inet_ntoa(peer.sin_addr));
}

/* --- Event loop --------------------------------------------------------------------------------------------------- */

void ssh_server_task(void *arg)
{
    const int listen_fd = reinterpret_cast<intptr_t>(arg);
    esp_task_wdt_add(nullptr);
    ESP_LOGI(TAG, "SSH server listening on port %u (%u connections, one console and one command session)",
             static_cast<unsigned>(config::kSshPort),
             static_cast<unsigned>(kMaxConnections));

    std::uint32_t idle_ticks = 0;
    while (true) {
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(listen_fd, &readfds);
        int max_fd = listen_fd;
        bool any_used = false;
        for (const Connection &conn : s_connections) {
            if (conn.state != ConnState::Free && conn.session.fd() >= 0) {
                FD_SET(conn.session.fd(), &readfds);
                if (conn.session.fd() > max_fd) {
                    max_fd = conn.session.fd();
                }
                any_used = true;
            }
        }
        timeval tv = {};
        if (any_used) {
            tv.tv_usec = kStepTickMs * 1000;
        } else {
            tv.tv_sec = kIdleSelectSec;
        }
        const int sel = select(max_fd + 1, &readfds, nullptr, nullptr, &tv);
        esp_task_wdt_reset(); /* every loop iteration feeds the task watchdog */

        if (sel < 0) {
            ESP_LOGE(TAG, "select failed: %d", errno);
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (sel == 0 && !any_used) {
            /* Timeout: retry without spinning; log the link state at a low
             * rate while it is down. */
            if (!netif_is_ready() && ++idle_ticks >= 60) {
                idle_ticks = 0;
                ESP_LOGW(TAG, "waiting for the network backend");
            }
            continue;
        }
        if (FD_ISSET(listen_fd, &readfds)) {
            accept_connection(listen_fd);
        }
        for (Connection &conn : s_connections) {
            if (conn.state != ConnState::Free) {
                step_connection(conn);
            }
        }
        /* A connection may have freed the command slot. */
        try_admit_waiting();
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
