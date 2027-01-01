/* NT26 cellular service: hardware probe, modem lifecycle, data link (W24).
 *
 * The slow work lives on one worker task:
 *   probe UART/AT once -> start the framed modem -> wait for registration and
 *   the ethernet handshake -> report the IP through the link callback.
 * Everything the rest of the firmware calls is a cached read or an enqueue.
 */
#include <atomic>
#include <cstdio>
#include <cstring>
#include <new>
#include <string>

#include <esp_log.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <nvs.h>
#include <nvs_flash.h>

#include "mos_board.h"

#include "mos_cell_modem.h"
#include "mos_cell_policy.h"
#include "mos_cellular.h"

/* Cellular pins for the domestic 470 (vendor main/boards/metalio-e-ink4-plus/
 * config.h). Kept behind guards so they move to mos_board.h unchanged when the
 * board contract grows them. */
#ifndef MOS_CELL_UART_PORT
#define MOS_CELL_UART_PORT UART_NUM_2
#endif
#ifndef MOS_CELL_UART_TX
#define MOS_CELL_UART_TX GPIO_NUM_58
#endif
#ifndef MOS_CELL_UART_RX
#define MOS_CELL_UART_RX GPIO_NUM_59
#endif
#ifndef MOS_CELL_MRDY
#define MOS_CELL_MRDY GPIO_NUM_60
#endif
#ifndef MOS_CELL_SRDY
#define MOS_CELL_SRDY GPIO_NUM_3
#endif
#ifndef MOS_CELL_BAUD
#define MOS_CELL_BAUD 2000000
#endif

#define NVS_NETWORK "network"
#define KEY_HARDWARE "hardware"
#define KEY_CELL_ENABLED "cell_enabled"

#define WORKER_TICK_MS 500
#define SIGNAL_PERIOD_US (30LL * 1000 * 1000)
#define PROBE_SETTLE_MS 1000

static const char* TAG = "mos.cell";

/* Implemented by the HAL only if a safe modem reset exists (see the header). */
extern "C" __attribute__((weak)) int mos_hal_cellular_reset(void);

namespace {

enum Cmd : uint8_t { CMD_START, CMD_STOP, CMD_ENABLE_ON, CMD_ENABLE_OFF };

struct Ctx {
    SemaphoreHandle_t lock = nullptr;
    QueueHandle_t queue = nullptr;
    TaskHandle_t task = nullptr;
    SemaphoreHandle_t use = nullptr;  // serialises modem use against teardown

    std::atomic<MosCellModem*> modem{nullptr};
    mos_cellular_status_t status = {};
    std::atomic<int> hardware{MOS_CELL_PRESENCE_UNKNOWN};
    bool net_requested = false;  // net service wants the cellular path (worker only)
    std::atomic<bool> want{false};  // net_requested && enabled && not absent
    std::atomic<bool> enabled{true};  // persisted user switch
    std::atomic<bool> initialised{false};
    std::atomic<bool> observed_link{false};  // modem events; consumed by worker

    int64_t retry_at_us = 0;
    int64_t signal_at_us = 0;  // worker only
    int64_t operator_at_us = 0;  // worker only
    int64_t init_us = 0;
    int start_failures = 0;

    mos_cell_link_cb_t link_cb = nullptr;
    void* link_ctx = nullptr;
};

Ctx g;

void Lock() {
    if (g.lock != nullptr) {
        xSemaphoreTake(g.lock, portMAX_DELAY);
    }
}

void Unlock() {
    if (g.lock != nullptr) {
        xSemaphoreGive(g.lock);
    }
}

void NotifyLink(bool up, const char* ip) {
    mos_cell_link_cb_t cb;
    void* ctx;
    Lock();
    cb = g.link_cb;
    ctx = g.link_ctx;
    Unlock();
    if (cb != nullptr) {
        cb(up, ip != nullptr ? ip : "", ctx);
    }
}

/* Exponential retry, capped at 15 min: a missing SIM or a bad antenna should
 * not cost a full modem init every minute. */
void ScheduleRetry() {
    Lock();
    if (!mos_cell_policy_retryable(g.status.reason)) {
        Unlock();
        return;
    }
    if (g.start_failures < 6) {
        ++g.start_failures;
    }
    const uint32_t delay_ms = mos_cell_policy_retry_delay_ms(g.start_failures);
    g.retry_at_us = esp_timer_get_time() + (int64_t)delay_ms * 1000;
    Unlock();
}

void ClearRetry() {
    Lock();
    g.start_failures = 0;
    g.retry_at_us = 0;
    Unlock();
}

void SetState(mos_cell_state_t state, mos_cell_reason_t reason) {
    mos_cell_state_t previous;
    Lock();
    previous = g.status.state;
    g.status.state = state;
    if (reason != MOS_CELL_ERR_NONE) {
        g.status.reason = reason;
    } else if (state != MOS_CELL_STATE_ERROR && state != MOS_CELL_STATE_SIM_MISSING) {
        g.status.reason = MOS_CELL_ERR_NONE;
    }
    const mos_cell_reason_t current = g.status.reason;
    Unlock();
    if (previous != state) {
        ESP_LOGI(TAG, "state %s -> %s%s%s", mos_cell_state_str(previous), mos_cell_state_str(state),
                 current != MOS_CELL_ERR_NONE ? " reason=" : "",
                 current != MOS_CELL_ERR_NONE ? mos_cell_reason_str(current) : "");
    }
}

/* ------------------------------------------------------------------------- */
/* NVS (vendor-compatible "network" namespace)                                */
/* ------------------------------------------------------------------------- */

int32_t NvsGetInt(const char* key, int32_t fallback) {
    nvs_handle_t handle;
    int32_t value = fallback;
    if (nvs_open(NVS_NETWORK, NVS_READONLY, &handle) != ESP_OK) {
        return fallback;
    }
    if (nvs_get_i32(handle, key, &value) != ESP_OK) {
        value = fallback;
    }
    nvs_close(handle);
    return value;
}

bool NvsSetInt(const char* key, int32_t value) {
    nvs_handle_t handle;
    if (nvs_open(NVS_NETWORK, NVS_READWRITE, &handle) != ESP_OK) {
        return false;
    }
    bool ok = nvs_set_i32(handle, key, value) == ESP_OK;
    if (ok) {
        ok = nvs_commit(handle) == ESP_OK;
    }
    nvs_close(handle);
    return ok;
}

/* ------------------------------------------------------------------------- */
/* Status helpers                                                             */
/* ------------------------------------------------------------------------- */

MosCellModem::Config ModemConfig() {
    MosCellModem::Config config = {.uart_num = MOS_CELL_UART_PORT,
                                   .baud_rate = MOS_CELL_BAUD,
                                   .tx_pin = MOS_CELL_UART_TX,
                                   .rx_pin = MOS_CELL_UART_RX,
                                   .mrdy_pin = MOS_CELL_MRDY,
                                   .srdy_pin = MOS_CELL_SRDY};
    return config;
}

void ReadIp(MosCellModem* modem, char* out, size_t cap) {
    out[0] = '\0';
    if (modem == nullptr) {
        return;
    }
    esp_netif_t* netif = modem->Netif();
    if (netif == nullptr || !esp_netif_is_netif_up(netif)) {
        return;
    }
    esp_netif_ip_info_t info;
    if (esp_netif_get_ip_info(netif, &info) == ESP_OK && info.ip.addr != 0) {
        esp_ip4addr_ntoa(&info.ip, out, (int)cap);
    }
}

int CsqToDbm(int csq) {
    if (csq < 0 || csq > 31) {
        return 0;
    }
    return -113 + 2 * csq;  // 3GPP 27.007 mapping
}

/* ------------------------------------------------------------------------- */
/* Data link transitions                                                      */
/* ------------------------------------------------------------------------- */

/* Worker-only reconciler. Event tasks publish observed_link; only the author
 * emits route callbacks, never while holding the status lock. */
void UpdateDataLink(bool up, const char* ip) {
    char copy[sizeof(g.status.ip)] = {0};
    if (up && ip != nullptr && ip[0] != '\0') {
        snprintf(copy, sizeof(copy), "%s", ip);
    } else {
        up = false;
    }
    bool was_up;
    char old_ip[sizeof(g.status.ip)];
    Lock();
    /* A stale modem-task callback must not resurrect the link after teardown
     * has exchanged g.modem to nullptr. */
    if (up && g.modem.load() == nullptr) {
        Unlock();
        return;
    }
    was_up = g.status.data_up;
    memcpy(old_ip, g.status.ip, sizeof(old_ip));
    g.status.data_up = up;
    memcpy(g.status.ip, copy, sizeof(g.status.ip));
    if (up) {
        g.start_failures = 0;
        g.retry_at_us = 0;
    }
    Unlock();
    if (!mos_cell_policy_link_changed(was_up, up, old_ip, copy)) {
        return;
    }
    if (up) {
        g.signal_at_us = 0;
        SetState(MOS_CELL_STATE_ONLINE, MOS_CELL_ERR_NONE);
        ESP_LOGI(TAG, "data up, ip %s", copy);
        NotifyLink(true, copy);
    } else {
        ESP_LOGW(TAG, "data link down");
        NotifyLink(false, "");
        if (g.want.load()) {
            SetState(MOS_CELL_STATE_REGISTERING, MOS_CELL_ERR_NONE);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Modem events (modem init/main tasks)                                       */
/* ------------------------------------------------------------------------- */

void OnModemEvent(MosCellModem::MosCellModemEvent event, const std::string& detail) {
    /* Shutdown joins event tasks before a new modem can start. */
    if (g.modem.load() == nullptr) return;
    switch (event) {
        case MosCellModem::MosCellModemEvent::Connecting:
            g.observed_link.store(false);
            SetState(MOS_CELL_STATE_REGISTERING, MOS_CELL_ERR_NONE);
            break;
        case MosCellModem::MosCellModemEvent::Connected:
            g.observed_link.store(true);
            ClearRetry();
            SetState(MOS_CELL_STATE_REGISTERING, MOS_CELL_ERR_NONE);
            break;
        case MosCellModem::MosCellModemEvent::Disconnected:
            g.observed_link.store(false);
            SetState(g.want.load() ? MOS_CELL_STATE_STARTING : MOS_CELL_STATE_OFF,
                     MOS_CELL_ERR_DATA);
            break;
        case MosCellModem::MosCellModemEvent::ErrorNoSim:
            g.observed_link.store(false);
            ClearRetry();
            Lock();
            g.status.sim_ready = false;
            Unlock();
            SetState(MOS_CELL_STATE_SIM_MISSING, MOS_CELL_ERR_SIM);
            ESP_LOGW(TAG, "SIM not ready; modem stays on AT only%s%s", detail.empty() ? "" : ": ",
                     detail.c_str());
            break;
        case MosCellModem::MosCellModemEvent::ErrorRegistrationDenied:
            g.observed_link.store(false);
            ClearRetry();
            SetState(MOS_CELL_STATE_ERROR, MOS_CELL_ERR_REG_DENIED);
            break;
        case MosCellModem::MosCellModemEvent::ErrorRegistrationTimeout:
            g.observed_link.store(false);
            SetState(MOS_CELL_STATE_ERROR, MOS_CELL_ERR_REG_TIMEOUT);
            ESP_LOGW(TAG, "network registration timed out");
            ScheduleRetry();
            break;
        case MosCellModem::MosCellModemEvent::ErrorInitFailed:
            g.observed_link.store(false);
            SetState(MOS_CELL_STATE_ERROR, MOS_CELL_ERR_INIT);
            ESP_LOGW(TAG, "modem init failed%s%s", detail.empty() ? "" : ": ", detail.c_str());
            ScheduleRetry();
            break;
    }
}

void OnUrc(const std::string& urc) {
    /* Phase 2 (telephony) consumes RING / +CLIP / NO CARRIER here. Never log the
     * payload: it may contain a phone number. */
    if (urc.find("RING") != std::string::npos) {
        ESP_LOGD(TAG, "incoming call notification (telephony is phase 2)");
    }
}

/* ------------------------------------------------------------------------- */
/* Worker: probe, start, stop, poll                                           */
/* ------------------------------------------------------------------------- */

void StopModem() {
    g.observed_link.store(false);
    MosCellModem* modem = g.modem.exchange(nullptr);
    if (modem == nullptr) {
        return;
    }
    /* Worker-owned loss notification precedes netif destruction. The net
     * callback completes under its route lock before we take the use guard. */
    {
            bool was_up;
        Lock();
        was_up = g.status.data_up;
        g.status.data_up = false;
        g.status.ip[0] = '\0';
        g.status.sim_ready = false;
        g.status.reg_state = -1;
        g.status.csq = 99;
        g.status.rssi_dbm = 0;
        g.status.operator_name[0] = '\0';
        Unlock();
        g.signal_at_us = 0;
        g.operator_at_us = 0;
        if (was_up) {
            NotifyLink(false, "");
        }
    }
    ESP_LOGI(TAG, "stopping modem");
    if (g.use != nullptr) {
        xSemaphoreTake(g.use, portMAX_DELAY);
    }
    modem->Shutdown();
    delete modem;
    if (g.use != nullptr) {
        xSemaphoreGive(g.use);
    }
}

bool Probe() {
    SetState(MOS_CELL_STATE_DETECTING, MOS_CELL_ERR_NONE);
    /* The module cold-boots on the shared P14 rail the moment the board
     * powers up; AT answers only after a few seconds. The vendor waits 3 s
     * before its first probe. Otherwise a first boot on a cellular unit would
     * persist "absent" and never start the modem again. */
    const int64_t elapsed_ms = (esp_timer_get_time() - g.init_us) / 1000;
    if (elapsed_ms < 3000) {
        vTaskDelay(pdMS_TO_TICKS((uint32_t)(3000 - elapsed_ms)));
    }
    bool present = false;
    {
        MosCellModem probe(ModemConfig());
        const esp_err_t rc = probe.Detect();
        if (rc == ESP_OK) {
            g.hardware = MOS_CELL_PRESENCE_PRESENT;
            present = true;
            ESP_LOGI(TAG, "hardware present: NT26 modem answers on UART%d (persisted)", MOS_CELL_UART_PORT);
        } else if (rc == ESP_ERR_NOT_FOUND) {
            g.hardware = MOS_CELL_PRESENCE_ABSENT;
            ESP_LOGI(TAG, "hardware absent: no AT response, Wi-Fi only (persisted)");
        } else {
            ESP_LOGW(TAG, "hardware probe inconclusive (%s); not persisted", esp_err_to_name(rc));
            Lock();
            g.status.presence = MOS_CELL_PRESENCE_UNKNOWN;
            Unlock();
            SetState(MOS_CELL_STATE_ERROR, MOS_CELL_ERR_NOT_DETECTED);
            return false;
        }
    }
    if (!NvsSetInt(KEY_HARDWARE, g.hardware)) {
        ESP_LOGW(TAG, "could not persist network/hardware");
    }
    Lock();
    g.status.presence = (mos_cell_presence_t)g.hardware.load();
    Unlock();
    if (!present) {
        SetState(MOS_CELL_STATE_UNAVAILABLE, MOS_CELL_ERR_NONE);
        /* Presence was unknown when net initialized. Let its worker-owned
         * callback re-evaluate a persisted cellular-only mode now. */
        NotifyLink(false, "");
    }
    return present;
}

void StartModem() {
    if (g.hardware != MOS_CELL_PRESENCE_PRESENT) {
        return;
    }
    Lock();
    g.retry_at_us = 0;
    Unlock();
    if (mos_hal_cellular_reset != nullptr) {
        if (mos_hal_cellular_reset() == 0 && PROBE_SETTLE_MS > 0) {
            vTaskDelay(pdMS_TO_TICKS(PROBE_SETTLE_MS));
        }
    }
    auto* modem = new (std::nothrow) MosCellModem(ModemConfig());
    if (modem == nullptr) {
        SetState(MOS_CELL_STATE_ERROR, MOS_CELL_ERR_INIT);
        ScheduleRetry();
        return;
    }
    modem->SetNetworkEventCallback(OnModemEvent);
    modem->SetUrcCallback(OnUrc);
    g.modem.store(modem);
    SetState(MOS_CELL_STATE_STARTING, MOS_CELL_ERR_NONE);
    const esp_err_t rc = modem->Start();
    if (rc != ESP_OK) {
        ESP_LOGE(TAG, "modem start failed: %s", esp_err_to_name(rc));
        g.modem.store(nullptr);
        modem->Shutdown();
        delete modem;
        SetState(MOS_CELL_STATE_ERROR, MOS_CELL_ERR_INIT);
        ScheduleRetry();
        return;
    }
    ESP_LOGI(TAG, "modem starting");
}
void DisableRadio() {
    StopModem();
    if (g.hardware != MOS_CELL_PRESENCE_PRESENT) {
        return;
    }
    /* Control-only session, as the vendor does: detect, then CFUN=0. The rail
     * stays powered because P14 also feeds Bluetooth and the amplifier. */
    MosCellModem control(ModemConfig());
    const esp_err_t probe = control.Detect();
    if (probe != ESP_OK) {
        ESP_LOGW(TAG, "radio off: modem did not answer (%s)", esp_err_to_name(probe));
        return;
    }
    std::string response;
    const esp_err_t rc = control.SendAt("AT+CFUN=0", response, 5000);
    if (rc == ESP_OK) {
        ESP_LOGI(TAG, "radio off: CFUN=0 accepted (data and registration stopped)");
    } else {
        ESP_LOGW(TAG, "radio off: CFUN=0 failed (%s)", esp_err_to_name(rc));
    }
}

void RefreshSignal(MosCellModem* modem) {
    std::string response;
    if (modem->SendAt("AT+CSQ", response, 500) == ESP_OK) {
        int csq = 99;
        const size_t pos = response.find("+CSQ:");
        if (pos != std::string::npos) {
            sscanf(response.c_str() + pos, "+CSQ: %d", &csq);
        }
        Lock();
        g.status.csq = csq;
        g.status.rssi_dbm = CsqToDbm(csq);
        g.status.reg_state = modem->RegistrationState();
        g.status.sim_ready = modem->SimReady();
        Unlock();
    }
    g.signal_at_us = esp_timer_get_time();
    if (g.operator_at_us == 0 && modem->RegistrationState() != -1 &&
        (modem->RegistrationState() == 1 || modem->RegistrationState() == 5)) {
        if (modem->SendAt("AT+COPS?", response, 1000) == ESP_OK) {
            char name[sizeof(g.status.operator_name)] = {0};
            int mode = 0, format = 0, act = 0;
            if (sscanf(response.c_str(), "\r\n+COPS: %d,%d,\"%31[^\"]\",%d", &mode, &format, name, &act) >= 3) {
                Lock();
                memcpy(g.status.operator_name, name, sizeof(g.status.operator_name));
                Unlock();
                ESP_LOGI(TAG, "operator \"%s\"", name);
            }
        }
        g.operator_at_us = esp_timer_get_time();
    }
}

void Worker(void* arg) {
    (void)arg;
    if (g.hardware == MOS_CELL_PRESENCE_UNKNOWN) {
        Probe();
    }
    Lock();
    g.status.presence = (mos_cell_presence_t)g.hardware.load();
    Unlock();
    if (g.hardware == MOS_CELL_PRESENCE_ABSENT) {
        SetState(MOS_CELL_STATE_UNAVAILABLE, MOS_CELL_ERR_NONE);
    }

    for (;;) {
        Cmd cmd;
        if (xQueueReceive(g.queue, &cmd, pdMS_TO_TICKS(WORKER_TICK_MS)) == pdTRUE) {
            switch (cmd) {
                case CMD_START:
                    g.net_requested = true;
                    if (g.enabled && g.hardware == MOS_CELL_PRESENCE_UNKNOWN) {
                        Probe();
                    }
                    g.want.store(mos_cell_policy_want(g.net_requested, g.enabled,
                                                       (mos_cell_presence_t)g.hardware.load()));
                    if (!g.want.load()) {
                        ClearRetry();
                        if (g.hardware == MOS_CELL_PRESENCE_ABSENT) {
                            SetState(MOS_CELL_STATE_UNAVAILABLE, MOS_CELL_ERR_NONE);
                        } else if (g.hardware == MOS_CELL_PRESENCE_PRESENT) {
                            SetState(MOS_CELL_STATE_OFF, MOS_CELL_ERR_NONE);
                        }
                    }
                    break;
                case CMD_STOP:
                    g.net_requested = false;
                    g.want.store(false);
                    ClearRetry();
                    /* Stop data *and* registration: CFUN=0 is the only "off"
                     * this board offers. Async; the caller never blocks. */
                    DisableRadio();
                    SetState(g.hardware == MOS_CELL_PRESENCE_ABSENT ? MOS_CELL_STATE_UNAVAILABLE
                                                                    : MOS_CELL_STATE_OFF,
                             MOS_CELL_ERR_NONE);
                    break;
                case CMD_ENABLE_ON: {
                    const bool was_enabled = g.enabled;
                    g.enabled = true;
                    if (!NvsSetInt(KEY_CELL_ENABLED, 1)) {
                        ESP_LOGW(TAG, "could not persist network/cell_enabled");
                    }
                    Lock();
                    g.status.enabled = true;
                    Unlock();
                    if (!was_enabled) {
                        ClearRetry();
                    }
                    if (g.enabled && g.hardware == MOS_CELL_PRESENCE_UNKNOWN) {
                        Probe();
                    }
                    g.want.store(mos_cell_policy_want(g.net_requested, g.enabled,
                                                       (mos_cell_presence_t)g.hardware.load()));
                    if (!g.want.load() && g.hardware == MOS_CELL_PRESENCE_ABSENT) {
                        SetState(MOS_CELL_STATE_UNAVAILABLE, MOS_CELL_ERR_NONE);
                    }
                    break;
                }
                case CMD_ENABLE_OFF:
                    g.enabled = false;
                    if (!NvsSetInt(KEY_CELL_ENABLED, 0)) {
                        ESP_LOGW(TAG, "could not persist network/cell_enabled");
                    }
                    Lock();
                    g.status.enabled = false;
                    Unlock();
                    g.want.store(false);
                    ClearRetry();
                    DisableRadio();
                    SetState(g.hardware == MOS_CELL_PRESENCE_ABSENT ? MOS_CELL_STATE_UNAVAILABLE
                                                                    : MOS_CELL_STATE_OFF,
                             MOS_CELL_ERR_NONE);
                    break;
            }
        }

        int64_t retry_at;
        Lock();
        retry_at = g.retry_at_us;
        Unlock();
        const mos_cell_tick_t tick = mos_cell_policy_tick(
            g.want.load(), (mos_cell_presence_t)g.hardware.load(), g.modem.load() != nullptr,
            retry_at != 0, retry_at, esp_timer_get_time());
        if (tick == MOS_CELL_TICK_START) {
            StartModem();
        } else if (tick == MOS_CELL_TICK_RESTART) {
            ESP_LOGW(TAG, "restarting modem after backoff");
            StopModem();
            StartModem();
        }

        MosCellModem* modem = g.modem.load();
        if (modem != nullptr) {
            /* Keep the cached snapshot fresh without exposing the modem
             * pointer to readers (they only ever see this struct copy). */
            char ip[sizeof(g.status.ip)];
            ReadIp(modem, ip, sizeof(ip));
            const bool sim = modem->SimReady();
            const int reg = modem->RegistrationState();
            Lock();
            g.status.sim_ready = sim;
            g.status.reg_state = reg;
            Unlock();
            UpdateDataLink(mos_cell_policy_data_usable(
                g.want.load(), g.observed_link.load(), sim, reg, ip[0] != '\0'), ip);
            const int64_t last_signal = g.signal_at_us;
            if (modem->IsInitialized() &&
                (last_signal == 0 || esp_timer_get_time() - last_signal >= SIGNAL_PERIOD_US)) {
                RefreshSignal(modem);
            }
        }
    }
}

}  // namespace

/* ------------------------------------------------------------------------- */
/* Public contract                                                            */
/* ------------------------------------------------------------------------- */

extern "C" int mos_cellular_init(void) {
    if (g.initialised.load()) {
        return MOS_CELL_OK;
    }
    memset(&g.status, 0, sizeof(g.status));
    g.status.presence = MOS_CELL_PRESENCE_UNKNOWN;
    g.status.state = MOS_CELL_STATE_OFF;
    g.status.csq = 99;
    g.init_us = esp_timer_get_time();

    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE && err != ESP_ERR_NVS_NO_FREE_PAGES &&
        err != ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGE(TAG, "nvs init: %s", esp_err_to_name(err));
        return MOS_CELL_ERR_IO;
    }
    g.hardware = NvsGetInt(KEY_HARDWARE, MOS_CELL_PRESENCE_UNKNOWN);
    g.enabled = NvsGetInt(KEY_CELL_ENABLED, 1) != 0;
    g.status.presence = (mos_cell_presence_t)g.hardware.load();
    g.status.enabled = g.enabled.load();
    if (g.hardware.load() == MOS_CELL_PRESENCE_ABSENT) {
        g.status.state = MOS_CELL_STATE_UNAVAILABLE;
    }
    ESP_LOGI(TAG, "init: hardware=%d enabled=%d", g.hardware.load(), (int)g.enabled.load());

    g.lock = xSemaphoreCreateMutex();
    g.use = xSemaphoreCreateMutex();
    g.queue = xQueueCreate(8, sizeof(Cmd));
    if (g.lock == nullptr || g.use == nullptr || g.queue == nullptr) {
        ESP_LOGE(TAG, "no memory for the service");
        return MOS_CELL_ERR_NO_MEM;
    }
    if (xTaskCreate(Worker, "mos_cell_svc", 6144, nullptr, 4, &g.task) != pdPASS) {
        ESP_LOGE(TAG, "worker task create failed");
        return MOS_CELL_ERR_NO_MEM;
    }
    g.initialised.store(true);
    return MOS_CELL_OK;
}

extern "C" bool mos_cellular_available(void) {
    return g.hardware.load() == MOS_CELL_PRESENCE_PRESENT;
}

extern "C" mos_cell_presence_t mos_cellular_presence(void) {
    return (mos_cell_presence_t)g.hardware.load();
}

extern "C" int mos_cellular_start(void) {
    if (!g.initialised.load()) {
        return MOS_CELL_ERR_STATE;
    }
    if (g.hardware.load() == MOS_CELL_PRESENCE_ABSENT) {
        return MOS_CELL_ERR_UNSUPPORTED;
    }
    const Cmd cmd = CMD_START;
    if (xQueueSend(g.queue, &cmd, 0) != pdTRUE) {
        return MOS_CELL_ERR_STATE;
    }
    return MOS_CELL_OK;
}

extern "C" int mos_cellular_stop(void) {
    if (!g.initialised.load()) {
        return MOS_CELL_ERR_STATE;
    }
    const Cmd cmd = CMD_STOP;
    if (xQueueSend(g.queue, &cmd, 0) != pdTRUE) {
        return MOS_CELL_ERR_STATE;
    }
    return MOS_CELL_OK;
}

extern "C" int mos_cellular_set_enabled(bool on) {
    if (!g.initialised.load()) {
        return MOS_CELL_ERR_STATE;
    }
    const Cmd cmd = on ? CMD_ENABLE_ON : CMD_ENABLE_OFF;
    if (xQueueSend(g.queue, &cmd, 0) != pdTRUE) {
        return MOS_CELL_ERR_STATE;
    }
    return MOS_CELL_OK;
}

extern "C" bool mos_cellular_enabled(void) {
    return g.enabled.load();
}

extern "C" int mos_cellular_status(mos_cellular_status_t* out) {
    if (out == nullptr) {
        return MOS_CELL_ERR_ARG;
    }
    if (!g.initialised.load()) {
        memset(out, 0, sizeof(*out));
        out->presence = MOS_CELL_PRESENCE_UNKNOWN;
        out->csq = 99;
        return MOS_CELL_ERR_STATE;
    }
    Lock();
    *out = g.status;
    Unlock();
    return MOS_CELL_OK;
}

extern "C" void mos_cellular_set_link_cb(mos_cell_link_cb_t cb, void* ctx) {
    Lock();
    g.link_cb = cb;
    g.link_ctx = ctx;
    Unlock();
}

extern "C" void* mos_cellular_netif(void) {
    /* Same "in use" semaphore as teardown: never read Netif from an object
     * while StopModem may delete it. */
    if (g.use != nullptr) {
        xSemaphoreTake(g.use, portMAX_DELAY);
    }
    MosCellModem* modem = g.modem.load();
    void* netif = modem != nullptr ? (void*)modem->Netif() : nullptr;
    if (g.use != nullptr) {
        xSemaphoreGive(g.use);
    }
    return netif;
}

extern "C" int mos_cellular_at(const char* cmd, char* out, size_t cap, uint32_t timeout_ms) {
    if (cmd == nullptr || out == nullptr || cap == 0) {
        return MOS_CELL_ERR_ARG;
    }
    out[0] = '\0';
    if (g.use == nullptr) {
        return MOS_CELL_ERR_STATE;
    }
    xSemaphoreTake(g.use, portMAX_DELAY);
    MosCellModem* modem = g.modem.load();
    int rc = MOS_CELL_ERR_UNSUPPORTED;
    if (modem != nullptr) {
        std::string response;
        rc = MOS_CELL_ERR_IO;
        if (modem->IsInitialized() && modem->SendAt(cmd, response, timeout_ms) == ESP_OK) {
            rc = MOS_CELL_OK;
            size_t n = response.size();
            if (n > cap - 1) {
                n = cap - 1;
            }
            memcpy(out, response.data(), n);
            out[n] = '\0';
        }
    }
    xSemaphoreGive(g.use);
    return rc;
}

extern "C" const char* mos_cell_state_str(mos_cell_state_t state) {
    switch (state) {
        case MOS_CELL_STATE_UNAVAILABLE:
            return "unavailable";
        case MOS_CELL_STATE_OFF:
            return "off";
        case MOS_CELL_STATE_DETECTING:
            return "detecting";
        case MOS_CELL_STATE_STARTING:
            return "starting";
        case MOS_CELL_STATE_SIM_MISSING:
            return "sim-missing";
        case MOS_CELL_STATE_REGISTERING:
            return "registering";
        case MOS_CELL_STATE_ONLINE:
            return "online";
        case MOS_CELL_STATE_ERROR:
            return "error";
    }
    return "unknown";
}

extern "C" const char* mos_cell_reason_str(mos_cell_reason_t reason) {
    switch (reason) {
        case MOS_CELL_ERR_NONE:
            return "none";
        case MOS_CELL_ERR_NOT_DETECTED:
            return "not-detected";
        case MOS_CELL_ERR_INIT:
            return "init-failed";
        case MOS_CELL_ERR_SIM:
            return "sim";
        case MOS_CELL_ERR_REG_DENIED:
            return "registration-denied";
        case MOS_CELL_ERR_REG_TIMEOUT:
            return "registration-timeout";
        case MOS_CELL_ERR_HANDSHAKE:
            return "handshake";
        case MOS_CELL_ERR_DATA:
            return "data";
    }
    return "unknown";
}
