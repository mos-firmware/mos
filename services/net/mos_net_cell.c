/* Interface selection: Wi-Fi + cellular, one default route (W24).
 *
 * The net service owns the policy; the cellular component owns the modem and
 * its esp_netif. Both radios may be up; exactly one netif is the default route
 * at any time, chosen from the persisted mode and the live link state.
 */
#include <string.h>

#include <esp_log.h>
#include <esp_netif.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <lwip/dns.h>
#include <lwip/tcpip.h>
#include <nvs.h>

#include "mos_cellular.h"
#include "mos_net.h"
#include "mos_net_internal.h"
#include "mos_net_route_policy.h"

static const char* TAG = "mos.net";

#ifndef MOS_WIFI_ONLY
static bool save_mode(mos_net_mode_t mode);
static void apply_mode(mos_net_mode_t mode);

#define NVS_NET "net"
#define KEY_MODE "mode"
#endif

/* Device-only helpers from mos_net_wifi.c (kept out of the host-testable
 * internal header because they expose esp_netif_t). */
esp_netif_t* mos_net_wifi_netif(void);
bool mos_net_wifi_link_up(void);

static SemaphoreHandle_t s_lock;
#ifdef MOS_WIFI_ONLY
static const mos_net_mode_t s_mode = MOS_NET_MODE_WIFI;
#else
static mos_net_mode_t s_mode = MOS_NET_MODE_AUTO;
#endif
static mos_net_link_t s_link = MOS_NET_LINK_NONE;
static esp_netif_t* s_route;
static bool s_cell_up;
static char s_cell_ip[16];

static void lock(void) {
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
}

static void unlock(void) {
    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }
}

static void dns_cache_clear(void* arg) {
    (void)arg;
    dns_clear_cache();
}

/* Point the resolver at the servers the default interface learned over DHCP.
 * lwIP keeps one global server list, so without this a query would still go to
 * the interface we just moved away from. */
static void apply_dns(esp_netif_t* netif) {
    esp_netif_dns_info_t main_dns;
    esp_netif_dns_info_t back_dns;
    if (esp_netif_get_dns_info(netif, ESP_NETIF_DNS_MAIN, &main_dns) == ESP_OK &&
        main_dns.ip.u_addr.ip4.addr != 0) {
        esp_netif_set_dns_info(netif, ESP_NETIF_DNS_MAIN, &main_dns);
    }
    if (esp_netif_get_dns_info(netif, ESP_NETIF_DNS_BACKUP, &back_dns) == ESP_OK &&
        back_dns.ip.u_addr.ip4.addr != 0) {
        esp_netif_set_dns_info(netif, ESP_NETIF_DNS_BACKUP, &back_dns);
    }
}

/* Chooses the default netif. Caller holds the lock. */
static void route_locked(void) {
    const bool wifi_up = mos_net_wifi_link_up();
    esp_netif_t* target = NULL;
    const mos_net_link_t link = mos_net_policy_route(s_mode, wifi_up, s_cell_up);
    if (link == MOS_NET_LINK_WIFI) {
        target = mos_net_wifi_netif();
#ifndef MOS_WIFI_ONLY
    } else if (link == MOS_NET_LINK_CELLULAR) {
        target = (esp_netif_t*)mos_cellular_netif();
#endif
    }

    if (target == NULL) {
        if (s_link != MOS_NET_LINK_NONE) {
            ESP_LOGW(TAG, "no route (wifi=%d cellular=%d mode=%d)", (int)wifi_up, (int)s_cell_up, (int)s_mode);
        }
        s_link = MOS_NET_LINK_NONE;
        s_route = NULL;
        return;
    }
    if (target == s_route) {
        s_link = link;
        return;
    }
    esp_netif_set_default_netif(target);
    apply_dns(target);
    tcpip_callback(dns_cache_clear, NULL);
    s_route = target;
    s_link = link;
    if (link == MOS_NET_LINK_CELLULAR) {
        ESP_LOGI(TAG, "route -> cellular (%s)", s_cell_ip[0] != '\0' ? s_cell_ip : "no ip");
    } else {
        ESP_LOGI(TAG, "route -> wifi");
    }
}

void mos_net_route_update(void) {
    lock();
    route_locked();
    unlock();
}

#ifdef MOS_WIFI_ONLY
/* Keep the saved dual-radio preference intact. Even a saved cellular-only
 * mode must never start the modem or suppress the station in this image. */
int mos_net_cell_init(void) {
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return MOS_NET_ERR_NO_MEM;
    ESP_LOGI(TAG, "mode=wifi (cellular disabled at build time)");
    return MOS_NET_OK;
}

int mos_net_start(void) {
    if (!mos_net_ready() || !s_lock) return MOS_NET_ERR_STATE;
    int rc = mos_net_wifi_connect_stored();
    mos_net_route_update();
    if (rc == MOS_NET_ERR_STATE) {
        ESP_LOGI(TAG, "wifi: no stored credentials yet");
        return MOS_NET_OK;
    }
    return rc;
}

int mos_net_set_mode(mos_net_mode_t mode) {
    if (mode == MOS_NET_MODE_WIFI) return s_lock ? MOS_NET_OK : MOS_NET_ERR_STATE;
    if (mode == MOS_NET_MODE_AUTO || mode == MOS_NET_MODE_CELLULAR) return MOS_NET_ERR_STATE;
    return MOS_NET_ERR_ARG;
}
#else
static void on_cell_link(bool up, const char* ip, void* ctx) {
    (void)ctx;
    lock();
    s_cell_up = up;
    if (up && ip != NULL) {
        memset(s_cell_ip, 0, sizeof(s_cell_ip));
        strncpy(s_cell_ip, ip, sizeof(s_cell_ip) - 1);
    } else {
        s_cell_ip[0] = '\0';
    }
    const mos_net_mode_t effective = mos_net_policy_effective_mode(s_mode, mos_cellular_presence());
    const bool fallback = effective != s_mode;
    if (fallback) {
        s_mode = effective;
        if (!save_mode(effective)) ESP_LOGW(TAG, "Wi-Fi-only fallback was not persisted");
    }
    route_locked();
    unlock();
    if (fallback) apply_mode(effective);
}

static mos_net_mode_t load_mode(void) {
    nvs_handle_t handle;
    int32_t value = MOS_NET_MODE_AUTO;
    if (nvs_open(NVS_NET, NVS_READONLY, &handle) == ESP_OK) {
        if (nvs_get_i32(handle, KEY_MODE, &value) != ESP_OK || value < MOS_NET_MODE_AUTO ||
            value > MOS_NET_MODE_CELLULAR) {
            value = MOS_NET_MODE_AUTO;
        }
        nvs_close(handle);
    }
    return (mos_net_mode_t)value;
}

static bool save_mode(mos_net_mode_t mode) {
    nvs_handle_t handle;
    if (nvs_open(NVS_NET, NVS_READWRITE, &handle) != ESP_OK) {
        return false;
    }
    bool ok = nvs_set_i32(handle, KEY_MODE, (int32_t)mode) == ESP_OK;
    if (ok) {
        ok = nvs_commit(handle) == ESP_OK;
    }
    nvs_close(handle);
    return ok;
}

/* Applies `mode` to both radios. Never blocks on association. */
static void apply_mode(mos_net_mode_t mode) {
    const mos_cell_presence_t presence = mos_cellular_presence();
    const mos_net_mode_t effective = mos_net_policy_effective_mode(mode, presence);
    if (effective != mode) {
        lock();
        if (s_mode == mode) {
            s_mode = effective;
            if (!save_mode(effective)) ESP_LOGW(TAG, "Wi-Fi-only fallback was not persisted");
        }
        mode = s_mode;
        unlock();
    }
    if (mos_net_policy_connect_wifi(mode)) {
        if (mos_net_wifi_connect_stored() == MOS_NET_ERR_STATE) {
            ESP_LOGI(TAG, "wifi: no stored credentials yet");
        }
    } else {
        mos_net_wifi_disconnect();
    }

    const mos_net_cell_cmd_t cell = mos_net_policy_cell_cmd(mode, presence);
    if (cell == MOS_NET_CELL_STOP) {
        mos_cellular_stop();
    } else if (cell == MOS_NET_CELL_START) {
        const int rc = mos_cellular_start();
        if (rc != MOS_CELL_OK && rc != MOS_CELL_ERR_UNSUPPORTED) {
            ESP_LOGW(TAG, "cellular start refused: rc=%d", rc);
        }
    }
    mos_net_route_update();
}

int mos_net_cell_init(void) {
    if (s_lock != NULL) {
        return MOS_NET_OK;
    }
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return MOS_NET_ERR_NO_MEM;
    }
    s_mode = load_mode();
    if (s_mode == MOS_NET_MODE_CELLULAR &&
        mos_cellular_presence() == MOS_CELL_PRESENCE_ABSENT) {
        ESP_LOGW(TAG, "cellular mode unsupported on this Wi-Fi-only unit; using auto");
        s_mode = MOS_NET_MODE_AUTO;
        if (!save_mode(s_mode)) {
            ESP_LOGW(TAG, "mode fallback not persisted (NVS write failed)");
        }
    }
    mos_cellular_set_link_cb(on_cell_link, NULL);
    ESP_LOGI(TAG, "mode=%s", s_mode == MOS_NET_MODE_WIFI       ? "wifi"
                             : s_mode == MOS_NET_MODE_CELLULAR ? "cellular"
                                                               : "auto");
    return MOS_NET_OK;
}

int mos_net_start(void) {
    if (!mos_net_ready() || s_lock == NULL) {
        return MOS_NET_ERR_STATE;
    }
    lock();
    const mos_net_mode_t mode = s_mode;
    unlock();
    apply_mode(mode);
    return MOS_NET_OK;
}

int mos_net_set_mode(mos_net_mode_t mode) {
    if (mode != MOS_NET_MODE_AUTO && mode != MOS_NET_MODE_WIFI && mode != MOS_NET_MODE_CELLULAR) {
        return MOS_NET_ERR_ARG;
    }
    if (s_lock == NULL) {
        return MOS_NET_ERR_STATE;
    }
    if (!mos_net_policy_mode_allowed(mode, mos_cellular_presence())) {
        ESP_LOGW(TAG, "mode request refused for this hardware (Wi-Fi only)");
        return MOS_NET_ERR_STATE;
    }
    if (!save_mode(mode)) {
        ESP_LOGW(TAG, "mode not persisted (NVS write failed)");
    }
    lock();
    const mos_net_mode_t previous = s_mode;
    s_mode = mode;
    unlock();
    if (previous != mode) {
        ESP_LOGI(TAG, "mode %d -> %d (a restart is the clean way to apply it)", (int)previous, (int)mode);
    }
    apply_mode(mode);
    return MOS_NET_OK;
}

#endif

mos_net_mode_t mos_net_mode(void) {
    lock();
    const mos_net_mode_t mode = s_mode;
    unlock();
    return mode;
}

mos_net_link_t mos_net_active_link(void) {
    lock();
    const mos_net_link_t link = s_link;
    unlock();
    return link;
}
