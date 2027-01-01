/* Wi-Fi station bring-up, reconnect with backoff, status.
 *
 * Credentials are runtime data: mos_net_wifi_connect() stores them in the
 * secret store and the driver keeps its own copy in RAM only
 * (WIFI_STORAGE_RAM), so a plaintext password is not written a second time into
 * the Wi-Fi driver's NVS namespace. */
#include <string.h>
#include <stdlib.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "mos_net.h"
#include "mos_net_creds.h"
#include "mos_net_candidates.h"
#include "mos_net_internal.h"

static const char* TAG = "mos.net";

#define RETRY_BASE_MS 1000u
#define RETRY_MAX_MS 30000u
#define RETRY_PARKED_MS 300000u /* radio stopped after the network was not found */
#define PANEL_DEFER_MS 250u
#define ABSENT_LIMIT 3          /* consecutive "not found" results before parking */
#define MAX_TX_POWER 48         /* 12 dBm in 0.25 dBm units, the vendor's board limit */

/* The panel streams each refresh through a short DMA line queue. A radio that
 * starts, joins or sits started but unassociated starves it: refreshes fail
 * (EPD underrun) and the 470 shows a grey frame with lines. As in the vendor
 * firmware, the radio runs only while it is joining or joined, and it is never
 * started, joined or scanned while the panel is refreshing. Weak: there is no
 * HAL in host builds. */
extern bool mos_hal_panel_busy(void) __attribute__((weak));
#if defined(MOS_EPD_IRQ_DIAG) && MOS_EPD_IRQ_DIAG
/* Wi-Fi vs EPD interrupt layout dump (os/components/mos_hal/mos_hal_irqdiag.c). */
extern void mos_hal_irq_diag_dump(const char* when) __attribute__((weak));
#endif

/* Wi-Fi vs EPD experiment (docs/WIFI-DISPLAY-MEMORY.md): the vendor runs with
 * power save off; MOS_WIFI_PS_NONE (default OFF) does the same. */
#if defined(MOS_WIFI_PS_NONE) && MOS_WIFI_PS_NONE
#define MOS_WIFI_IDLE_PS WIFI_PS_NONE
#else
#define MOS_WIFI_IDLE_PS WIFI_PS_MIN_MODEM
#endif

/* Serialize driver config, candidate selection and store mutations between
 * the UI, timer and event loop. Status readers only need s_lock. */
static SemaphoreHandle_t s_control;
static mos_net_wifi_saved_t s_candidates;
static bool s_switch_pending;
static bool s_save_pending;
static uint32_t s_generation;
static int configure_saved(const char* name);
static SemaphoreHandle_t s_lock;
static esp_netif_t* s_netif;
static esp_timer_handle_t s_retry;
static bool s_bringup;
static bool s_wifi_started;
static bool s_pending_connect;
static bool s_auto_reconnect = true;
static bool s_have_creds;
static uint8_t s_attempt;
static uint8_t s_absent;      /* consecutive "network not found" disconnects */
static bool s_parked;         /* not found: radio stopped, slow retries */
static bool s_park_pending;   /* stop the radio from the timer task */
static bool s_paused;         /* device asleep: radio off, credentials kept */
static mos_net_wifi_status_t s_status;

static void secure_zero(void* buffer, size_t len) {
    volatile uint8_t* p = (volatile uint8_t*)buffer;
    while (len-- > 0) {
        *p++ = 0;
    }
}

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

static void set_state(mos_net_wifi_state_t state) {
    lock();
    s_status.state = state;
    unlock();
}

static bool panel_busy(void) { return mos_hal_panel_busy != NULL && mos_hal_panel_busy(); }

static void arm_retry(uint32_t delay_ms) {
    esp_timer_stop(s_retry);
    if (esp_timer_start_once(s_retry, (uint64_t)delay_ms * 1000) != ESP_OK) {
        ESP_LOGW(TAG, "wifi: could not arm the retry timer");
    }
}

static void schedule_retry(void) {
    uint8_t attempt;
    lock();
    attempt = s_attempt;
    if (s_attempt < 32) {
        ++s_attempt;
    }
    unlock();
    uint8_t shift = attempt > 5 ? 5 : attempt;
    uint32_t delay_ms = RETRY_BASE_MS << shift;
    if (delay_ms > RETRY_MAX_MS) {
        delay_ms = RETRY_MAX_MS;
    }
    arm_retry(s_parked ? RETRY_PARKED_MS : delay_ms);
}

/* Waits (bounded) for the panel to finish a refresh; true when it is idle. */
static bool wait_panel_idle(uint32_t timeout_ms) {
    uint32_t waited = 0;
    while (panel_busy() && waited < timeout_ms) {
        vTaskDelay(pdMS_TO_TICKS(20));
        waited += 20;
    }
    return !panel_busy();
}

static void radio_stop(void) {
    if (!s_wifi_started) {
        return;
    }
    esp_wifi_scan_stop();
    if (esp_wifi_stop() == ESP_OK) {
        s_wifi_started = false;
    }
}

/* Starts the radio; WIFI_EVENT_STA_START joins when a connect is pending. */
static void radio_wake(void) {
    if (panel_busy()) {
        arm_retry(PANEL_DEFER_MS);
        return;
    }
    esp_err_t err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "wifi start: %s", esp_err_to_name(err));
        schedule_retry();
    }
}

static void join_now(void) {
    if (panel_busy()) {
        arm_retry(PANEL_DEFER_MS);
        return;
    }
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "wifi: connect: %s", esp_err_to_name(err));
        set_state(MOS_NET_WIFI_RETRYING);
        schedule_retry();
    }
}

static void park_soon(void);

static void retry_locked(void* arg) {
    (void)arg;
    if (s_paused) {
        s_park_pending = false;
        radio_stop();
        if (s_wifi_started) arm_retry(1000);
        return;
    }
    if (s_park_pending) {
        s_park_pending = false;
        radio_stop();
        if (s_auto_reconnect && s_have_creds && s_parked) {
            ESP_LOGI(TAG, "wifi: network not found; radio off, next try in %u s",
                     (unsigned)(RETRY_PARKED_MS / 1000));
            schedule_retry();
        }
        return;
    }
    if (!s_auto_reconnect || !s_have_creds) {
        return;
    }
    if (s_switch_pending) {
        if (panel_busy()) {
            arm_retry(PANEL_DEFER_MS);
            return;
        }
        if (!s_candidates.count || configure_saved(s_candidates.ssid[0]) != MOS_NET_OK) {
            set_state(MOS_NET_WIFI_FAILED);
            s_parked = false;
            park_soon();
            return;
        }
        s_switch_pending = false;
    }
    if (!s_wifi_started) {
        ESP_LOGI(TAG, "wifi: waking the radio");
        s_pending_connect = true;
        radio_wake();
        return;
    }
    ESP_LOGI(TAG, "wifi: reconnecting");
    join_now();
}

/* Stops the radio from the timer task, not from inside the event handler. */
static void park_soon(void) {
    s_park_pending = true;
    arm_retry(10);
}

static bool reason_is_absent(int reason) {
    return reason == WIFI_REASON_NO_AP_FOUND ||
           reason == WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY ||
           reason == WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD;
}

/* Wrong password, or an AP whose security we refuse: retrying cannot help and
 * would keep the radio busy. */
static bool reason_is_fatal(int reason) {
    return reason == WIFI_REASON_AUTH_FAIL || reason == WIFI_REASON_HANDSHAKE_TIMEOUT ||
           reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
           reason == WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD;
}

static void wifi_event_locked(void* arg, esp_event_base_t base, int32_t id, void* data) {
    (void)arg;
    (void)base;
    if (id == WIFI_EVENT_STA_START) {
        s_wifi_started = true;
        esp_wifi_set_max_tx_power(MAX_TX_POWER);
        if (s_pending_connect) {
            s_pending_connect = false;
            join_now();
        }
    } else if (id == WIFI_EVENT_STA_STOP) {
        s_wifi_started = false;
    } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t* event = (wifi_event_sta_disconnected_t*)data;
        int reason = event != NULL ? event->reason : 0;
        if (s_paused) return;
        /* A manual switch can deliver the previous AP's leave event late. */
        if (!s_have_creds || reason == WIFI_REASON_ASSOC_LEAVE ||
            (event && event->ssid_len && (event->ssid_len != strlen(s_status.ssid) ||
             memcmp(event->ssid, s_status.ssid, event->ssid_len)))) return;
        lock();
        s_status.last_reason = reason;
        s_status.ip[0] = '\0';
        if (s_status.attempts < UINT16_MAX) {
            ++s_status.attempts;
        }
        unlock();
        if (reason != 0) {
            ESP_LOGW(TAG, "wifi: disconnected, reason %d", reason);
        }
        bool rejected = reason_is_fatal(reason);
        bool absent = reason_is_absent(reason);
        bool retry = s_auto_reconnect;
        if (retry && s_candidates.count && (rejected || absent)) {
            candidates_advance(&s_candidates, rejected);
            s_switch_pending = s_candidates.count &&
                               strcmp(s_candidates.ssid[0], s_status.ssid) != 0;
        }
        if (rejected && (!retry || !s_candidates.count)) {
            set_state(MOS_NET_WIFI_FAILED);
            s_parked = false;
            park_soon();
        } else if (retry) {
            set_state(MOS_NET_WIFI_RETRYING);
            if (absent) ++s_absent;
            else if (!rejected) s_absent = 0;
            /* Give every candidate a chance before stopping the radio.
             * Preserve slow single-network retries after parking. */
            if (s_absent >= ABSENT_LIMIT && s_absent >= s_candidates.count) {
                s_parked = true;
                s_absent = s_candidates.count > 1 ? 0 : ABSENT_LIMIT - 1;
                park_soon();
            } else {
                s_parked = false;
                schedule_retry();
            }
        } else {
            set_state(MOS_NET_WIFI_OFF);
            park_soon();
        }
        mos_net_route_update();
    }
}

static void save_join(void* arg) {
    xSemaphoreTake(s_control, portMAX_DELAY);
    if ((uint32_t)(uintptr_t)arg == s_generation && s_have_creds) {
        /* Read back the driver's RAM-only copy, including full-width PSKs. */
        wifi_config_t cfg = {0};
        char pass[65] = {0};
        bool failed = esp_wifi_get_config(WIFI_IF_STA, &cfg) != ESP_OK ||
                      strncmp((const char*)cfg.sta.ssid, s_status.ssid, 32);
        if (!failed) {
            memcpy(pass, cfg.sta.password, 64);
            failed = !mos_net_creds_promote(s_status.ssid, pass);
        }
        secure_zero(pass, sizeof(pass));
        secure_zero(&cfg, sizeof(cfg));
        if (failed) ESP_LOGW(TAG, "wifi: could not save network");
        if (!s_candidates.count && !failed) mos_net_creds_list(&s_candidates);
        lock();
        s_status.save_failed = failed;
        ++s_status.saved_revision;
        unlock();
    }
    xSemaphoreGive(s_control);
    vTaskDelete(NULL);
}

static void ip_event_locked(void* arg, esp_event_base_t base, int32_t id, void* data) {
    (void)arg;
    (void)base;
    if (id != IP_EVENT_STA_GOT_IP || !s_have_creds || s_switch_pending || s_paused) {
        return;
    }
    ip_event_got_ip_t* event = (ip_event_got_ip_t*)data;
    char ip[sizeof(s_status.ip)] = {0};
    if (event != NULL) {
        esp_ip4addr_ntoa(&event->ip_info.ip, ip, (int)sizeof(ip));
    }
    /* The IDF event task has only 2304 bytes of stack. Do the secret
     * store work on a short-lived worker and discard superseded joins. */
    bool failed = s_status.save_failed;
    if (s_save_pending) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK ||
            strncmp((const char*)ap.ssid, s_status.ssid, 32)) return;
        s_save_pending = false;
        failed = xTaskCreate(save_join, "wifi_save", 5120, (void*)(uintptr_t)s_generation,
                             4, NULL) != pdPASS;
    }
    esp_timer_stop(s_retry);
    lock();
    s_status.save_failed = failed;
    memcpy(s_status.ip, ip, sizeof(s_status.ip));
    s_status.state = MOS_NET_WIFI_CONNECTED;
    s_status.attempts = 0;
    s_status.last_reason = 0;
    s_attempt = 0;
    unlock();
    s_absent = 0;
    s_parked = false;
    ESP_LOGI(TAG, "wifi: connected, ip %s", ip[0] != '\0' ? ip : "-");
    mos_net_route_update();
}

static void retry_cb(void* arg) {
    xSemaphoreTake(s_control, portMAX_DELAY);
    retry_locked(arg);
    xSemaphoreGive(s_control);
}

static void on_wifi_event(void* arg, esp_event_base_t base, int32_t id, void* data) {
    xSemaphoreTake(s_control, portMAX_DELAY);
    wifi_event_locked(arg, base, id, data);
    xSemaphoreGive(s_control);
}

static void on_ip_event(void* arg, esp_event_base_t base, int32_t id, void* data) {
    xSemaphoreTake(s_control, portMAX_DELAY);
    ip_event_locked(arg, base, id, data);
    xSemaphoreGive(s_control);
}

static bool valid_ssid(const char* ssid) {
    size_t len = ssid != NULL ? strlen(ssid) : 0;
    if (len == 0 || len > 32) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)ssid[i];
        if (c < 0x20 || c == 0x7F) {
            return false;
        }
    }
    return true;
}

static bool valid_password(const char* password) {
    size_t len = password != NULL ? strlen(password) : 0;
    /* WPA2-PSK: 8..63 ASCII characters, or 64 hex digits for a raw PSK. An
     * empty password means an open network, which Mos does not join. */
    return len >= 8 && len <= 64;
}

int mos_net_wifi_init(void) {
    if (s_bringup) {
        return MOS_NET_OK;
    }
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* Never erase: that would take every stored secret with it. Wi-Fi can
         * still run, credentials just will not persist. */
        ESP_LOGW(TAG, "nvs: %s (credentials will not persist)", esp_err_to_name(err));
    } else if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "nvs_init: %s", esp_err_to_name(err));
        return MOS_NET_ERR_IO;
    }
    err = esp_netif_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "netif_init: %s", esp_err_to_name(err));
        return MOS_NET_ERR_IO;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "event_loop: %s", esp_err_to_name(err));
        return MOS_NET_ERR_IO;
    }
    s_control = xSemaphoreCreateMutex();
    if (!s_control) return MOS_NET_ERR_NO_MEM;
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return MOS_NET_ERR_NO_MEM;
    }
    s_netif = esp_netif_create_default_wifi_sta();
    if (s_netif == NULL) {
        ESP_LOGE(TAG, "wifi: no station netif");
        return MOS_NET_ERR_IO;
    }
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    /* As the vendor firmware: the driver keeps no NVS copy of its config.
     * Credentials already stay in RAM (WIFI_STORAGE_RAM below). */
    init.nvs_enable = false;
    err = esp_wifi_init(&init);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi_init: %s", esp_err_to_name(err));
        return MOS_NET_ERR_IO;
    }
#if defined(MOS_EPD_IRQ_DIAG) && MOS_EPD_IRQ_DIAG
    if (mos_hal_irq_diag_dump != NULL) {
        mos_hal_irq_diag_dump("after esp_wifi_init");
    }
#endif
    /* The driver's default is WIFI_STORAGE_FLASH, which would copy the SSID and
     * password into its own NVS namespace. Keep them in RAM: the secret store
     * is the only persistent copy. */
    esp_wifi_set_storage(WIFI_STORAGE_RAM);

    const esp_timer_create_args_t timer_args = {
        .callback = retry_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "mos_net_retry",
    };
    if (esp_timer_create(&timer_args, &s_retry) != ESP_OK) {
        return MOS_NET_ERR_NO_MEM;
    }
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_ip_event, NULL);

    /* The radio itself starts on demand (connect or scan), not here. */
    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) {
        err = esp_wifi_set_ps(MOS_WIFI_IDLE_PS);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi mode: %s", esp_err_to_name(err));
        return MOS_NET_ERR_IO;
    }
    s_bringup = true;
    ESP_LOGI(TAG, "wifi: station ready (radio starts on demand)");
    return MOS_NET_OK;
}

bool mos_net_wifi_ready(void) { return s_bringup; }

static int configure(const char* ssid, const char* password) {
    if (!s_bringup) {
        return MOS_NET_ERR_STATE;
    }
    if (!valid_ssid(ssid) || !valid_password(password)) {
        ESP_LOGW(TAG, "wifi: refusing credentials (ssid 1..32 bytes, WPA2 password 8..64)");
        return MOS_NET_ERR_ARG;
    }
    wifi_config_t config;
    memset(&config, 0, sizeof(config));
    memcpy(config.sta.ssid, ssid, strlen(ssid));
    memcpy(config.sta.password, password, strlen(password));
    config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    config.sta.pmf_cfg.capable = true;
    config.sta.pmf_cfg.required = false;
    bool switching = s_wifi_started && s_have_creds &&
                     s_status.state != MOS_NET_WIFI_RETRYING;
    if (switching) esp_wifi_disconnect();
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &config);
    secure_zero(&config, sizeof(config));
    if (err != ESP_OK) {
        if (switching) {
            set_state(MOS_NET_WIFI_RETRYING);
            schedule_retry();
        }
        ESP_LOGW(TAG, "wifi: set_config: %s", esp_err_to_name(err));
        return MOS_NET_ERR_IO;
    }
    ++s_generation;
    s_save_pending = true;
    lock();
    memset(s_status.ssid, 0, sizeof(s_status.ssid));
    memcpy(s_status.ssid, ssid, strlen(ssid));
    s_status.state = MOS_NET_WIFI_CONNECTING;
    s_status.save_failed = false;
    s_status.ip[0] = '\0';
    s_have_creds = true;
    unlock();
    return MOS_NET_OK;
}

static int configure_saved(const char* name) {
    char password[65] = {0};
    int rc = mos_net_creds_get(name, password) ? configure(name, password) : MOS_NET_ERR_STATE;
    secure_zero(password, sizeof(password));
    return rc;
}

static int start_join(const char* name, const char* password) {
    if (!s_bringup) return MOS_NET_ERR_STATE;
    xSemaphoreTake(s_control, portMAX_DELAY);
    mos_net_wifi_saved_t candidates = {0};
    if (!name) {
        mos_net_creds_list(&candidates);
        name = candidates.ssid[0];
    }
    int rc = password ? configure(name, password) : configure_saved(name);
    if (rc != MOS_NET_OK) {
        xSemaphoreGive(s_control);
        return rc;
    }
    lock();
    s_status.attempts = 0;
    s_status.last_reason = 0;
    unlock();
    s_paused = false; /* an explicit join wins over sleep */
    s_candidates = candidates;
    s_attempt = 0;
    s_switch_pending = false;
    esp_timer_stop(s_retry);
    s_park_pending = false;
    s_parked = false;
    s_absent = 0;
    if (s_wifi_started) {
        join_now();
    } else {
        s_pending_connect = true;
        radio_wake();
    }
    xSemaphoreGive(s_control);
    return MOS_NET_OK;
}

int mos_net_wifi_connect(const char* ssid, const char* password) {
    return ssid && password ? start_join(ssid, password) : MOS_NET_ERR_ARG;
}

int mos_net_wifi_connect_saved(const char* name) {
    return name ? start_join(name, NULL) : MOS_NET_ERR_ARG;
}

int mos_net_wifi_connect_stored(void) { return start_join(NULL, NULL); }

static void disconnect_locked(void) {
    ++s_generation;
    s_candidates.count = 0;
    s_switch_pending = s_save_pending = false;
    esp_timer_stop(s_retry);
    lock();
    s_pending_connect = false;
    s_have_creds = false;
    s_status.state = MOS_NET_WIFI_OFF;
    s_status.save_failed = false;
    s_status.ip[0] = '\0';
    unlock();
    s_park_pending = false;
    s_parked = false;
    esp_wifi_disconnect();
    radio_stop();
    mos_net_route_update();
}

int mos_net_wifi_disconnect(void) {
    if (!s_bringup) return MOS_NET_ERR_STATE;
    xSemaphoreTake(s_control, portMAX_DELAY);
    disconnect_locked();
    xSemaphoreGive(s_control);
    return MOS_NET_OK;
}

void mos_net_wifi_saved(mos_net_wifi_saved_t* out) {
    if (!out) return;
    *out = (mos_net_wifi_saved_t){0};
    if (!s_bringup) return;
    xSemaphoreTake(s_control, portMAX_DELAY);
    mos_net_creds_list(out);
    xSemaphoreGive(s_control);
}

int mos_net_wifi_forget_saved(const char* name) {
    if (!s_bringup || !name) return MOS_NET_ERR_STATE;
    xSemaphoreTake(s_control, portMAX_DELAY);
    bool ok = mos_net_creds_remove(name);
    if (ok) {
        candidates_remove(&s_candidates, name);
        if (!strcmp(name, s_status.ssid)) {
            disconnect_locked();
            lock();
            s_status.ssid[0] = 0;
            unlock();
        }
    }
    xSemaphoreGive(s_control);
    return ok ? MOS_NET_OK : MOS_NET_ERR_IO;
}

int mos_net_wifi_forget(void) {
    if (!s_bringup) return MOS_NET_ERR_STATE;
    xSemaphoreTake(s_control, portMAX_DELAY);
    disconnect_locked();
    mos_net_wifi_saved_t saved;
    mos_net_creds_list(&saved);
    bool ok = true;
    while (saved.count) {
        if (!mos_net_creds_remove(saved.ssid[--saved.count])) ok = false;
    }
    lock();
    s_status.ssid[0] = 0;
    unlock();
    xSemaphoreGive(s_control);
    return ok ? MOS_NET_OK : MOS_NET_ERR_IO;
}

bool mos_net_wifi_has_credentials(void) {
    mos_net_wifi_saved_t saved;
    mos_net_wifi_saved(&saved);
    return saved.count != 0;
}

esp_netif_t* mos_net_wifi_netif(void) { return s_netif; }

bool mos_net_wifi_link_up(void) {
    bool up = false;
    lock();
    up = s_status.state == MOS_NET_WIFI_CONNECTED;
    unlock();
    return up;
}

int mos_net_wifi_status(mos_net_wifi_status_t* out) {
    if (out == NULL) {
        return MOS_NET_ERR_ARG;
    }
    if (!s_bringup) {
        memset(out, 0, sizeof(*out));
        out->state = MOS_NET_WIFI_OFF;
        return MOS_NET_ERR_STATE;
    }
    lock();
    *out = s_status;
    unlock();

    wifi_ap_record_t ap;
    if (out->state == MOS_NET_WIFI_CONNECTED && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        out->rssi = ap.rssi;
        out->channel = ap.primary;
    }
    if (out->state == MOS_NET_WIFI_CONNECTED && s_netif != NULL) {
        esp_netif_ip_info_t info;
        if (esp_netif_get_ip_info(s_netif, &info) == ESP_OK && info.ip.addr != 0) {
            esp_ip4addr_ntoa(&info.ip, out->ip, (int)sizeof(out->ip));
        }
    }
    return MOS_NET_OK;
}

void mos_net_wifi_set_auto_reconnect(bool on) {
    if (!s_bringup) {
        s_auto_reconnect = on;
        return;
    }
    xSemaphoreTake(s_control, portMAX_DELAY);
    s_auto_reconnect = on;
    if (!on) esp_timer_stop(s_retry);
    xSemaphoreGive(s_control);
}

bool mos_net_wifi_radio_off(void) { return !s_wifi_started; }

int mos_net_wifi_pause(bool on) {
    if (!s_bringup) return MOS_NET_ERR_STATE;
    xSemaphoreTake(s_control, portMAX_DELAY);
    if (s_paused != on) {
        s_paused = on;
        esp_timer_stop(s_retry);
        s_park_pending = false;
        s_parked = false;
        s_absent = 0;
        s_attempt = 0;
        lock();
        const mos_net_wifi_state_t state = s_status.state;
        const bool wanted = s_have_creds && s_auto_reconnect &&
                            state != MOS_NET_WIFI_OFF && state != MOS_NET_WIFI_FAILED;
        if (wanted) {
            s_status.state = MOS_NET_WIFI_RETRYING;
            s_status.ip[0] = '\0';
        }
        unlock();
        ESP_LOGI(TAG, "wifi: %s", on ? "paused for sleep" : "resumed");
        if (on || wanted) arm_retry(10);
        mos_net_route_update();
    }
    xSemaphoreGive(s_control);
    return MOS_NET_OK;
}

int mos_net_wifi_set_low_latency(bool on) {
    if (!s_bringup) {
        return MOS_NET_ERR_STATE;
    }
    esp_err_t err = esp_wifi_set_ps(on ? WIFI_PS_NONE : MOS_WIFI_IDLE_PS);
    return err == ESP_OK ? MOS_NET_OK : MOS_NET_ERR_IO;
}

/* mos_net_wifi_auth_t keeps ESP-IDF out of the public header; the enum values
 * are ordered by strength, so the shell can label a row without the driver. */
static mos_net_wifi_auth_t scan_auth(wifi_auth_mode_t mode) {
    switch (mode) {
        case WIFI_AUTH_OPEN:
            return MOS_NET_WIFI_AUTH_OPEN;
        case WIFI_AUTH_WEP:
            return MOS_NET_WIFI_AUTH_WEP;
        case WIFI_AUTH_WPA_PSK:
        case WIFI_AUTH_WPA_WPA2_PSK:
            return MOS_NET_WIFI_AUTH_WPA;
        case WIFI_AUTH_WPA2_PSK:
            return MOS_NET_WIFI_AUTH_WPA2;
        case WIFI_AUTH_WPA3_PSK:
        case WIFI_AUTH_WPA2_WPA3_PSK:
        case WIFI_AUTH_OWE:
            return MOS_NET_WIFI_AUTH_WPA3;
        /* WIFI_AUTH_WPA2_ENTERPRISE is an alias of WIFI_AUTH_ENTERPRISE. */
        case WIFI_AUTH_WPA2_ENTERPRISE:
        case WIFI_AUTH_WPA3_ENTERPRISE:
        case WIFI_AUTH_WPA2_WPA3_ENTERPRISE:
        case WIFI_AUTH_WPA_ENTERPRISE:
        case WIFI_AUTH_WPA3_ENT_192:
        case WIFI_AUTH_WAPI_PSK:
        case WIFI_AUTH_DPP:
            return MOS_NET_WIFI_AUTH_ENTERPRISE;
        default:
            return MOS_NET_WIFI_AUTH_UNKNOWN;
    }
}

static int scan_once(mos_net_wifi_ap_t* out, size_t max) {
    wifi_scan_config_t config;
    memset(&config, 0, sizeof(config));
    config.show_hidden = false;
    /* Blocking: the driver runs the sweep and wakes us when it is done. It
     * refuses while a join is in progress (ESP_ERR_WIFI_STATE), which the
     * caller shows as "try again". */
    esp_err_t err = esp_wifi_scan_start(&config, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "wifi scan: %s", esp_err_to_name(err));
        if (err == ESP_ERR_WIFI_STATE) {
            return MOS_NET_ERR_STATE;
        }
        if (err == ESP_ERR_WIFI_TIMEOUT) {
            return MOS_NET_ERR_TIMEOUT;
        }
        return MOS_NET_ERR_IO;
    }
    uint16_t found = 0;
    if (esp_wifi_scan_get_ap_num(&found) != ESP_OK) {
        esp_wifi_clear_ap_list();
        return MOS_NET_ERR_IO;
    }
    if (found == 0) {
        esp_wifi_clear_ap_list();
        return 0;
    }
    if (found > MOS_NET_WIFI_SCAN_MAX) {
        found = MOS_NET_WIFI_SCAN_MAX; /* the strongest, the driver sorts them */
    }
    wifi_ap_record_t* records = calloc(found, sizeof(*records));
    if (records == NULL) {
        esp_wifi_clear_ap_list();
        return MOS_NET_ERR_NO_MEM;
    }
    uint16_t got = found;
    /* Takes (and frees) the driver's list, even when it is empty. */
    err = esp_wifi_scan_get_ap_records(&got, records);
    if (err != ESP_OK) {
        esp_wifi_clear_ap_list();
        free(records);
        return MOS_NET_ERR_IO;
    }
    mos_net_scan_hit_t hits[MOS_NET_WIFI_SCAN_MAX];
    memset(hits, 0, sizeof(hits));
    for (uint16_t i = 0; i < got; ++i) {
        hits[i].ssid = (const char*)records[i].ssid;
        hits[i].rssi = records[i].rssi;
        hits[i].channel = records[i].primary;
        hits[i].auth = (int)scan_auth(records[i].authmode);
    }
    int count = mos_net_scan_merge(hits, got, out, max);
    free(records);
    ESP_LOGI(TAG, "wifi scan: %d network(s) of %u seen", count, (unsigned)got);
    return count;
}

int mos_net_wifi_scan(mos_net_wifi_ap_t* out, size_t max) {
    if (!s_bringup) {
        return MOS_NET_ERR_STATE;
    }
    if (out == NULL || max == 0) {
        return MOS_NET_ERR_ARG;
    }
    if (!wait_panel_idle(2000)) {
        return MOS_NET_ERR_STATE;
    }
    const bool woke = !s_wifi_started;
    if (woke) {
        esp_err_t err = esp_wifi_start();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "wifi start: %s", esp_err_to_name(err));
            return MOS_NET_ERR_IO;
        }
        s_wifi_started = true; /* WIFI_EVENT_STA_START confirms it shortly */
    }
    const int rc = scan_once(out, max);
    if (woke) {
        /* A scan the user asked for does not join anything: park the radio
         * again unless a connect arrived meanwhile. */
        lock();
        const mos_net_wifi_state_t state = s_status.state;
        unlock();
        if (state != MOS_NET_WIFI_CONNECTING && state != MOS_NET_WIFI_CONNECTED && !s_pending_connect) {
            radio_stop();
        }
    }
    return rc;
}
