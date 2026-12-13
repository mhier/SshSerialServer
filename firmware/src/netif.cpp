/* netif.cpp - network backend implementation (header/netif.hpp, SPEC-003).
 *
 * Compile-time-selected backend behind one ready/socket contract (D6): the
 * Wi-Fi STA branch for hardware, the OpenCores Ethernet branch for QEMU.
 * Exactly one branch is compiled (CONFIG_APP_NET_BACKEND); the unused branch
 * pulls in no driver code. A single static instance, initialised once; there
 * is no runtime teardown. */
#include "netif.hpp"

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

bool s_got_ip = false;
std::uint32_t s_backoff_ms = 1000;
esp_timer_handle_t s_reconnect_timer = nullptr;

void wifi_reconnect_timer_cb(void *)
{
    if (esp_wifi_connect() != ESP_OK) {
        ESP_LOGW(TAG, "wifi reconnect attempt failed");
    }
}

extern "C" void wifi_event_handler(void *arg, esp_event_base_t base, int32_t event_id,
                                   void *data)
{
    if (base != WIFI_EVENT || event_id != WIFI_EVENT_STA_DISCONNECTED) {
        return;
    }
    s_got_ip = false;
    ESP_LOGW(TAG, "wifi disconnected; reconnecting in %u ms",
             static_cast<unsigned>(s_backoff_ms));
    if (s_reconnect_timer != nullptr) {
        esp_timer_start_once(s_reconnect_timer,
                             static_cast<std::uint64_t>(s_backoff_ms) * 1000u);
    }
    s_backoff_ms *= 2;
    if (s_backoff_ms > 30000) {
        s_backoff_ms = 30000;
    }
}

extern "C" void wifi_ip_event_handler(void *arg, esp_event_base_t base, int32_t event_id,
                                      void *data)
{
    if (base != IP_EVENT || event_id != IP_EVENT_STA_GOT_IP) {
        return;
    }
    s_got_ip = true;
    s_backoff_ms = 1000;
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

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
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
    ESP_ERROR_CHECK(esp_wifi_start());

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
    /* Backlog 1 makes the single-session limitation visible at the TCP level
     * (REQ-003-05): a second connection waits until the first session ends. */
    if (::listen(fd, 1) != 0) {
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
    if (s_got_ip) {
        wifi_ap_record_t ap = {};
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            info.rssi_dbm = ap.rssi;
        }
    }
#endif
    return info;
}