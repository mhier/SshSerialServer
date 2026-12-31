// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* netif.cpp - network backend implementation (header/netif.hpp, SPEC-003).
 *
 * Compile-time-selected backend behind one ready/socket contract (D6): the
 * Wi-Fi STA branch for hardware, the OpenCores Ethernet branch for QEMU.
 * Exactly one branch is compiled (CONFIG_APP_NET_BACKEND); the unused branch
 * pulls in no driver code. A single static instance, initialised once; there
 * is no runtime teardown. */
#include "netif.hpp"

#include <atomic>
#include <cerrno>
#include <cstring>

#include "config.hpp"
#include "esp_log.h"
#include "esp_netif.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

#if CONFIG_APP_NET_BACKEND_WIFI
#include "esp_event.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#else
#include "esp_eth.h"
#include "esp_event.h"
#endif

static const char *TAG = "netif";

namespace {

esp_netif_t *s_netif = nullptr;
bool s_ready = false;

#if CONFIG_APP_NET_BACKEND_WIFI

/* --- Wi-Fi STA backend (REQ-010-01/02) -------------------------------------
 * Indefinite reconnect with exponential backoff 1 s ... 30 s: the disconnect
 * event arms a one-shot esp_timer that calls esp_wifi_connect(); the delay
 * doubles per attempt and resets when an IP is acquired. No runtime
 * provisioning, no AP mode, no credentials in NVS. */

constexpr std::uint32_t kBackoffMinMs = 1000;
constexpr std::uint32_t kBackoffMaxMs = 30000;
constexpr std::uint64_t kStatusPeriodUs = 15000000;
constexpr int kSyncRetryAttempts = 3;

/* Reconnect state: Idle when online or a connect attempt is in flight,
 * Pending while the reconnect timer is armed, RetryNeeded when arming failed
 * and the periodic status timer must try again. */
enum class WifiReconnectState : std::uint8_t {
    Idle,
    Pending,
    RetryNeeded,
};

std::atomic<bool> s_got_ip{false};
std::atomic<std::uint32_t> s_backoff_ms{kBackoffMinMs};
std::atomic<bool> s_status_running{false};
std::atomic<WifiReconnectState> s_reconnect_state{WifiReconnectState::Idle};
esp_timer_handle_t s_reconnect_timer = nullptr;
esp_timer_handle_t s_status_timer = nullptr;
esp_timer_handle_t s_scan_timer = nullptr;

/* Diagnostic helpers: name the common disconnect causes, and report what the
 * radio sees while no IP has been acquired. */
const char *wifi_disconnect_reason_str(std::uint16_t reason)
{
    switch (reason) {
    case WIFI_REASON_AUTH_EXPIRE: return "auth expired";
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT: return "4-way handshake timeout";
    case WIFI_REASON_MIC_FAILURE: return "MIC failure";
    case WIFI_REASON_BEACON_TIMEOUT: return "beacon timeout";
    case WIFI_REASON_NO_AP_FOUND: return "no AP found";
    case WIFI_REASON_AUTH_FAIL: return "authentication failed";
    case WIFI_REASON_ASSOC_FAIL: return "association failed";
    case WIFI_REASON_HANDSHAKE_TIMEOUT: return "handshake timeout";
    case WIFI_REASON_CONNECTION_FAIL: return "connection failed";
    default: return "other";
    }
}

void wifi_advance_backoff()
{
    const std::uint32_t next = s_backoff_ms.load() * 2u;
    s_backoff_ms.store(next > kBackoffMaxMs ? kBackoffMaxMs : next);
}

/* Arm the one-shot reconnect timer. An already armed timer is kept; other
 * start failures are retried a bounded number of times before reporting
 * failure so the status timer can rearm later. */
bool wifi_arm_reconnect_timer(std::uint32_t delay_ms)
{
    if (s_reconnect_timer == nullptr) {
        s_reconnect_state.store(WifiReconnectState::RetryNeeded);
        return false;
    }
    for (int attempt = 1; attempt <= kSyncRetryAttempts; ++attempt) {
        const esp_err_t err = esp_timer_start_once(
            s_reconnect_timer, static_cast<std::uint64_t>(delay_ms) * 1000u);
        if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) {
            s_reconnect_state.store(WifiReconnectState::Pending);
            return true;
        }
        ESP_LOGW(TAG, "reconnect timer start failed (%s), attempt %d/%d",
                 esp_err_to_name(err), attempt, kSyncRetryAttempts);
    }
    ESP_LOGE(TAG, "reconnect timer start failed after %d attempts", kSyncRetryAttempts);
    s_reconnect_state.store(WifiReconnectState::RetryNeeded);
    return false;
}

/* Arm the next reconnect attempt with the current backoff, then advance the
 * backoff for the following attempt. If arming fails, the state stays
 * RetryNeeded and the periodic status timer retries arming on its next tick. */
void wifi_schedule_reconnect()
{
    if (s_got_ip.load()) {
        s_reconnect_state.store(WifiReconnectState::Idle);
        return;
    }
    const std::uint32_t delay_ms = s_backoff_ms.load();
    if (!wifi_arm_reconnect_timer(delay_ms)) {
        ESP_LOGE(TAG, "wifi: reconnect timer not armed (%u ms)",
                 static_cast<unsigned>(delay_ms));
    }
    wifi_advance_backoff();
}

/* Call esp_wifi_connect() and retry a synchronous failure a bounded number of
 * times. */
bool wifi_connect_attempt()
{
    for (int attempt = 1; attempt <= kSyncRetryAttempts; ++attempt) {
        const esp_err_t err = esp_wifi_connect();
        if (err == ESP_OK) {
            return true;
        }
        ESP_LOGW(TAG, "wifi connect failed (%s), attempt %d/%d", esp_err_to_name(err),
                 attempt, kSyncRetryAttempts);
    }
    return false;
}

/* Ensure the periodic status timer is running. An already running timer counts
 * as success; other start failures are retried a bounded number of times. */
esp_err_t wifi_start_status_timer()
{
    if (s_status_timer == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_status_running.load()) {
        return ESP_OK;
    }
    esp_err_t err = ESP_FAIL;
    for (int attempt = 1; attempt <= kSyncRetryAttempts; ++attempt) {
        err = esp_timer_start_periodic(s_status_timer, kStatusPeriodUs);
        if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) {
            s_status_running.store(true);
            return ESP_OK;
        }
        ESP_LOGW(TAG, "status timer start failed (%s), attempt %d/%d", esp_err_to_name(err),
                 attempt, kSyncRetryAttempts);
    }
    return err;
}

void wifi_ensure_status_timer()
{
    const esp_err_t err = wifi_start_status_timer();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi: status timer start failed: %s", esp_err_to_name(err));
    }
}

void wifi_reconnect_timer_cb(void *)
{
    if (s_got_ip.load()) {
        s_reconnect_state.store(WifiReconnectState::Idle);
        return;
    }
    s_reconnect_state.store(WifiReconnectState::Idle);
    wifi_ensure_status_timer();
    ESP_LOGI(TAG, "wifi: connection attempt to '%s'", CONFIG_APP_WIFI_SSID);
    if (!wifi_connect_attempt()) {
        if (s_got_ip.load()) {
            s_reconnect_state.store(WifiReconnectState::Idle);
            return;
        }
        ESP_LOGW(TAG, "wifi reconnect attempt failed; reconnecting in %u ms",
                 static_cast<unsigned>(s_backoff_ms.load()));
        wifi_schedule_reconnect();
    }
}

void wifi_status_timer_cb(void *)
{
    if (s_got_ip.load()) {
        const esp_err_t err = esp_timer_stop(s_status_timer);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "status timer stop failed: %s", esp_err_to_name(err));
        }
        s_status_running.store(false);
        s_reconnect_state.store(WifiReconnectState::Idle);
        return;
    }
    if (s_reconnect_state.load() == WifiReconnectState::RetryNeeded) {
        const std::uint32_t delay_ms = s_backoff_ms.load();
        if (wifi_arm_reconnect_timer(delay_ms)) {
            ESP_LOGW(TAG, "wifi: rearmed reconnect in %u ms", static_cast<unsigned>(delay_ms));
        }
        wifi_advance_backoff();
    }
    wifi_ap_record_t ap = {};
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        char ssid[33] = {};
        std::strncpy(ssid, reinterpret_cast<const char *>(ap.ssid), sizeof(ssid) - 1);
        ESP_LOGI(TAG, "wifi: associated with '%s' (ch %u, rssi %d), waiting for IP", ssid,
                 static_cast<unsigned>(ap.primary), static_cast<int>(ap.rssi));
    } else {
        ESP_LOGI(TAG, "wifi: not associated; no connection to '%s'", CONFIG_APP_WIFI_SSID);
    }
}

/* Diagnostic: one delayed scan after the first join attempt, so the log shows
 * what the radio can actually see without racing that attempt; skipped once an
 * IP is held. The timer callback starts the scan non-blocking and returns, so
 * the shared esp_timer task never waits for the scan to finish; the results
 * are fetched and logged from the WIFI_EVENT_SCAN_DONE event handler. Static
 * list buffer (SPEC-000: no heap), touched only by that event handler; at most
 * kScanListMax APs are logged. */
constexpr std::uint16_t kScanListMax = 16;

void wifi_log_scan_results()
{
    std::uint16_t ap_num = 0;
    esp_wifi_scan_get_ap_num(&ap_num);
    ESP_LOGI(TAG, "scan: %u AP(s) visible", static_cast<unsigned>(ap_num));
    if (ap_num == 0) {
        return;
    }
    static wifi_ap_record_t list[kScanListMax];
    std::uint16_t count = (ap_num > kScanListMax) ? kScanListMax : ap_num;
    if (esp_wifi_scan_get_ap_records(&count, list) != ESP_OK) {
        ESP_LOGW(TAG, "scan: record fetch failed");
        return;
    }
    bool target_seen = false;
    for (std::uint16_t i = 0; i < count; ++i) {
        char ssid[33] = {};
        std::strncpy(ssid, reinterpret_cast<const char *>(list[i].ssid), sizeof(ssid) - 1);
        ESP_LOGI(TAG, "scan: '%s' ch %u rssi %d", ssid,
                 static_cast<unsigned>(list[i].primary), static_cast<int>(list[i].rssi));
        if (std::strcmp(ssid, CONFIG_APP_WIFI_SSID) == 0) {
            target_seen = true;
        }
    }
    ESP_LOGI(TAG, "scan: target '%s' %s", CONFIG_APP_WIFI_SSID,
             target_seen ? "found" : "NOT found");
}

void wifi_scan_timer_cb(void *)
{
    if (s_got_ip.load()) {
        return;
    }
    wifi_scan_config_t scan_cfg = {};
    if (esp_wifi_scan_start(&scan_cfg, false) != ESP_OK) {
        ESP_LOGW(TAG, "scan: start failed");
    }
}

extern "C" void wifi_event_handler(void *arg, esp_event_base_t base, int32_t event_id,
                                   void *data)
{
    if (base != WIFI_EVENT) {
        return;
    }
    if (event_id == WIFI_EVENT_STA_START) {
        /* The driver does not join by itself after esp_wifi_start(); the first
         * join must be started here (the canonical station pattern). */
        ESP_LOGI(TAG, "wifi: station started; connecting to '%s'", CONFIG_APP_WIFI_SSID);
        if (!wifi_connect_attempt()) {
            ESP_LOGW(TAG, "wifi: initial connect call failed; reconnecting in %u ms",
                     static_cast<unsigned>(s_backoff_ms.load()));
            wifi_schedule_reconnect();
        }
        return;
    }
    if (event_id == WIFI_EVENT_SCAN_DONE) {
        const auto *ev = static_cast<const wifi_event_sta_scan_done_t *>(data);
        if (ev != nullptr && ev->status != 0) {
            ESP_LOGW(TAG, "scan: failed (status %u)", static_cast<unsigned>(ev->status));
        } else {
            wifi_log_scan_results();
        }
        /* Free any records not fetched by the bounded list or after a failed
         * fetch; the driver allocates the list per scan. */
        esp_wifi_clear_ap_list();
        return;
    }
    if (event_id != WIFI_EVENT_STA_DISCONNECTED) {
        return;
    }
    s_got_ip.store(false);
    const auto *ev = static_cast<const wifi_event_sta_disconnected_t *>(data);
    ESP_LOGW(TAG, "wifi disconnected (reason %u: %s); reconnecting in %u ms",
             static_cast<unsigned>(ev->reason), wifi_disconnect_reason_str(ev->reason),
             static_cast<unsigned>(s_backoff_ms.load()));
    wifi_schedule_reconnect();
    wifi_ensure_status_timer();
}

extern "C" void wifi_ip_event_handler(void *arg, esp_event_base_t base, int32_t event_id,
                                      void *data)
{
    if (base != IP_EVENT || event_id != IP_EVENT_STA_GOT_IP) {
        return;
    }
    s_got_ip.store(true);
    s_backoff_ms.store(kBackoffMinMs);
    s_reconnect_state.store(WifiReconnectState::Idle);
    if (s_reconnect_timer != nullptr) {
        const esp_err_t stop_err = esp_timer_stop(s_reconnect_timer);
        if (stop_err != ESP_OK && stop_err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "reconnect timer stop failed: %s", esp_err_to_name(stop_err));
        }
    }
    if (s_status_running.load() && s_status_timer != nullptr) {
        const esp_err_t stop_err = esp_timer_stop(s_status_timer);
        if (stop_err != ESP_OK && stop_err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "status timer stop failed: %s", esp_err_to_name(stop_err));
        }
        s_status_running.store(false);
    }
    const auto *ev = static_cast<const ip_event_got_ip_t *>(data);
    char ip[16];
    esp_ip4addr_ntoa(&ev->ip_info.ip, ip, sizeof(ip));
    ESP_LOGI(TAG, "station IP: %s", ip);
}

esp_err_t backend_init()
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_netif = esp_netif_create_default_wifi_sta();
    if (s_netif == nullptr) {
        return ESP_FAIL;
    }
    const esp_err_t host_err = esp_netif_set_hostname(s_netif, config::kHostname);
    if (host_err != ESP_OK) {
        ESP_LOGW(TAG, "hostname '%s' not set: %s", config::kHostname,
                 esp_err_to_name(host_err));
    }

    wifi_init_config_t wifi_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wifi_cfg));

    /* Set the regulatory domain explicitly: the IDF default ("01", world
     * safe) allows only channels 1-11, so an AP on 12/13 is never scanned
     * and the STA stays silent. DE allows 1-13; with 802.11d disabled the
     * domain stays fixed regardless of what an AP announces. */
    ESP_ERROR_CHECK(esp_wifi_set_country_code("DE", false));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_START,
                                               &wifi_event_handler, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                               &wifi_event_handler, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_SCAN_DONE,
                                               &wifi_event_handler, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                               &wifi_ip_event_handler, nullptr));

    esp_timer_create_args_t timer_args{};
    timer_args.callback = &wifi_reconnect_timer_cb;
    timer_args.name = "wifi_reconn";
    const esp_err_t timer_err = esp_timer_create(&timer_args, &s_reconnect_timer);
    if (timer_err != ESP_OK) {
        ESP_LOGE(TAG, "reconnect timer create failed: %s", esp_err_to_name(timer_err));
        s_reconnect_timer = nullptr;
        return timer_err;
    }

    esp_timer_create_args_t status_args{};
    status_args.callback = &wifi_status_timer_cb;
    status_args.name = "wifi_stat";
    const esp_err_t status_err = esp_timer_create(&status_args, &s_status_timer);
    if (status_err != ESP_OK) {
        ESP_LOGE(TAG, "status timer create failed: %s", esp_err_to_name(status_err));
        s_status_timer = nullptr;
        return status_err;
    }

    esp_timer_create_args_t scan_args{};
    scan_args.callback = &wifi_scan_timer_cb;
    scan_args.name = "wifi_scan";
    const esp_err_t scan_err = esp_timer_create(&scan_args, &s_scan_timer);
    if (scan_err != ESP_OK) {
        ESP_LOGE(TAG, "scan timer create failed: %s", esp_err_to_name(scan_err));
        s_scan_timer = nullptr;
    }

    wifi_config_t wifi_config = {};
    std::strncpy(reinterpret_cast<char *>(wifi_config.sta.ssid), CONFIG_APP_WIFI_SSID,
                 sizeof(wifi_config.sta.ssid) - 1);
    std::strncpy(reinterpret_cast<char *>(wifi_config.sta.password),
                 CONFIG_APP_WIFI_PASSWORD, sizeof(wifi_config.sta.password) - 1);
    /* Explicit WPA2-PSK: an unset authmode leaves the driver default, and an
     * open access point with the same SSID must never be joined (the driver
     * default mitigates this for 8+ character PSKs; explicit is the correct
     * hardening). */
    wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    /* Modem power save off: it adds latency and jitter to SSH sessions. */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_LOGI(TAG, "wifi: joining '%s' (WPA2-PSK minimum)", CONFIG_APP_WIFI_SSID);
    ESP_ERROR_CHECK(esp_wifi_start());

    const esp_err_t status_start_err = wifi_start_status_timer();
    if (status_start_err != ESP_OK) {
        ESP_LOGE(TAG, "status timer start failed: %s", esp_err_to_name(status_start_err));
        return status_start_err;
    }
    if (s_scan_timer != nullptr) {
        esp_timer_start_once(s_scan_timer, 6000000);
    }

    s_ready = true;
    return ESP_OK;
}

#else /* CONFIG_APP_NET_BACKEND_QEMU_ETH */

/* --- OpenCores Ethernet backend for QEMU (REQ-010-03) ----------------------
 * esp_eth_mac_new_openeth + the generic (dummy) PHY attached to a default
 * esp_netif with a DHCP client. QEMU's OpenCores NIC has no real PHY state,
 * so eth_link_up reports the netif link events (ETHERNET_EVENT_CONNECTED /
 * _DISCONNECTED) and the IP acquisition is logged. */

bool s_eth_up = false;

extern "C" void eth_event_handler(void *arg, esp_event_base_t base, int32_t event_id,
                                  void *data)
{
    if (base == ETH_EVENT) {
        if (event_id == ETHERNET_EVENT_CONNECTED) {
            s_eth_up = true;
            ESP_LOGI(TAG, "ethernet link up");
        } else if (event_id == ETHERNET_EVENT_DISCONNECTED) {
            s_eth_up = false;
            ESP_LOGW(TAG, "ethernet link down");
        }
        return;
    }
    if (base == IP_EVENT && event_id == IP_EVENT_ETH_GOT_IP) {
        const auto *ev = static_cast<const ip_event_got_ip_t *>(data);
        char ip[16];
        esp_ip4addr_ntoa(&ev->ip_info.ip, ip, sizeof(ip));
        ESP_LOGI(TAG, "ethernet IP: %s", ip);
    }
}

esp_err_t backend_init()
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    esp_netif_inherent_config_t inherent = ESP_NETIF_INHERENT_DEFAULT_ETH();
    inherent.if_desc = "stationalone";
    inherent.route_prio = 64;
    const esp_netif_config_t netif_cfg = {
        .base = &inherent,
        .stack = ESP_NETIF_NETSTACK_DEFAULT_ETH,
    };
    s_netif = esp_netif_new(&netif_cfg);
    if (s_netif == nullptr) {
        return ESP_FAIL;
    }
    esp_netif_set_hostname(s_netif, config::kHostname);

    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    esp_eth_mac_t *mac = esp_eth_mac_new_openeth(&mac_cfg);
    if (mac == nullptr) {
        return ESP_FAIL;
    }
    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.autonego_timeout_ms = 100;
    esp_eth_phy_t *phy = esp_eth_phy_new_generic(&phy_cfg);
    if (phy == nullptr) {
        return ESP_FAIL;
    }

    esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(mac, phy);
    esp_eth_handle_t eth = nullptr;
    ESP_ERROR_CHECK(esp_eth_driver_install(&eth_cfg, &eth));

    esp_eth_netif_glue_handle_t glue = esp_eth_new_netif_glue(eth);
    if (glue == nullptr) {
        return ESP_FAIL;
    }
    ESP_ERROR_CHECK(esp_netif_attach(s_netif, glue));

    ESP_ERROR_CHECK(esp_event_handler_register(ETH_EVENT, ETHERNET_EVENT_CONNECTED,
                                               &eth_event_handler, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(ETH_EVENT, ETHERNET_EVENT_DISCONNECTED,
                                               &eth_event_handler, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP,
                                               &eth_event_handler, nullptr));

    ESP_ERROR_CHECK(esp_eth_start(eth));

    s_ready = true;
    return ESP_OK;
}

#endif /* CONFIG_APP_NET_BACKEND */

} /* anonymous namespace */

esp_err_t netif_backend_init()
{
    return backend_init();
}

bool netif_is_ready()
{
    return s_ready;
}

bool netif_get_ip_str(char *out, std::size_t cap)
{
    if (s_netif == nullptr || out == nullptr || cap == 0) {
        return false;
    }
    esp_netif_ip_info_t info;
    if (esp_netif_get_ip_info(s_netif, &info) != ESP_OK || info.ip.addr == 0) {
        return false;
    }
    char ip[16];
    esp_ip4addr_ntoa(&info.ip, ip, sizeof(ip));
    std::strncpy(out, ip, cap);
    out[cap - 1] = '\0';
    return true;
}

int netif_create_listen_socket(std::uint16_t port)
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    int opt = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
        const int e = errno;
        ::close(fd);
        errno = e;
        return -1;
    }
    /* Backlog 4 matches the SSH connection table bound (SPEC-006): waiting
     * command connections are accepted by the SSH task promptly instead of
     * sitting in the TCP backlog (REQ-003-05). */
    if (::listen(fd, 4) != 0) {
        const int e = errno;
        ::close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

LinkInfo netif_get_link()
{
    LinkInfo info = {};
#if CONFIG_APP_NET_BACKEND_WIFI
    info.backend = NetBackend::Wifi;
#else
    info.backend = NetBackend::QemuEth;
    info.eth_link_up = s_eth_up;
#endif
    info.has_ip = netif_get_ip_str(info.ip, sizeof(info.ip));
#if CONFIG_APP_NET_BACKEND_WIFI
    if (s_got_ip.load()) {
        wifi_ap_record_t ap = {};
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            info.rssi_dbm = ap.rssi;
        }
    }
    info.retry_pending =
        !s_got_ip.load() && s_reconnect_state.load() != WifiReconnectState::Idle;
#endif
    return info;
}
