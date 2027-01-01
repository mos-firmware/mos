#include "mos_audio_at.h"

#include <stdio.h>
#include <string.h>

#include <driver/gpio.h>
#include <driver/uart.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#define TAG "mos.audio.at"

/* 470 board wiring (vendor config.h): host TX -> chip RX on 39, host RX <- chip
 * TX on 38, UART1 at 115200 8N1, no flow control. */
#define AT_UART_PORT UART_NUM_1
#define AT_TX_PIN GPIO_NUM_39
#define AT_RX_PIN GPIO_NUM_38
#define AT_BAUD 115200
#define AT_RX_BUF 1024
#define AT_TX_BUF 1024
#define AT_READ_CHUNK 256

static SemaphoreHandle_t s_state_mutex;
static SemaphoreHandle_t s_cmd_mutex;
static mos_at_state_t s_state;
static bool s_ready;

/* The chip's own limits are undocumented; these only stop a lost reply from
 * leaving the screen on "Searching" or "Connecting" forever. */
#define AT_SCAN_LIMIT_US (30LL * 1000 * 1000)
#define AT_CONNECT_LIMIT_US (30LL * 1000 * 1000)
static mos_at_found_t s_found[MOS_AUDIO_BT_DEVICES_MAX];
static char s_connect_addr[MOS_AT_ADDR_LEN + 1];
static int64_t s_scan_deadline;
static int64_t s_connect_deadline;

static void lock_state(void) {
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
}
static void unlock_state(void) {
    xSemaphoreGive(s_state_mutex);
}

static void on_line(void* ctx, const char* line) {
    (void)ctx;
    /* Debug level: the chip is chatty on pairing, and a normal boot should not
     * print every AT reply. Errors are surfaced by the command layer. */
    ESP_LOGD(TAG, "rx: %s", line);
}

static void rx_task(void* arg) {
    (void)arg;
    uint8_t buf[AT_READ_CHUNK];
    for (;;) {
        const int n = uart_read_bytes(AT_UART_PORT, buf, sizeof(buf), pdMS_TO_TICKS(100));
        if (n <= 0) {
            continue;
        }
        lock_state();
        mos_at_parse_feed(&s_state, buf, (size_t)n);
        unlock_state();
    }
}

int mos_audio_at_init(void) {
    if (s_ready) {
        return MOS_AUDIO_OK;
    }
    if (s_state_mutex == NULL) {
        s_state_mutex = xSemaphoreCreateMutex();
        s_cmd_mutex = xSemaphoreCreateRecursiveMutex();
        if (s_state_mutex == NULL || s_cmd_mutex == NULL) {
            ESP_LOGE(TAG, "no memory for UART locks");
            return MOS_AUDIO_ERR;
        }
        mos_at_parse_init(&s_state);
        s_state.on_line = on_line;
        s_state.found = s_found;
        s_state.found_cap = MOS_AUDIO_BT_DEVICES_MAX;
    }

    uart_config_t cfg = {0};
    cfg.baud_rate = AT_BAUD;
    cfg.data_bits = UART_DATA_8_BITS;
    cfg.parity = UART_PARITY_DISABLE;
    cfg.stop_bits = UART_STOP_BITS_1;
    cfg.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    cfg.rx_flow_ctrl_thresh = 0;
    cfg.rx_glitch_filt_thresh = 0;
    cfg.source_clk = UART_SCLK_DEFAULT;
    cfg.flags.allow_pd = 0;

    esp_err_t err = uart_driver_install(AT_UART_PORT, AT_RX_BUF, AT_TX_BUF, 0, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart_driver_install: %s", esp_err_to_name(err));
        return MOS_AUDIO_EIO;
    }
    err = uart_param_config(AT_UART_PORT, &cfg);
    if (err == ESP_OK) {
        err = uart_set_pin(AT_UART_PORT, AT_TX_PIN, AT_RX_PIN, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart setup: %s", esp_err_to_name(err));
        uart_driver_delete(AT_UART_PORT);
        return MOS_AUDIO_EIO;
    }
    if (xTaskCreate(rx_task, "mos_audio_at", 3072, NULL, 10, NULL) != pdPASS) {
        ESP_LOGE(TAG, "no memory for the AT receive task");
        uart_driver_delete(AT_UART_PORT);
        return MOS_AUDIO_ERR;
    }
    s_ready = true;
    ESP_LOGI(TAG, "ready uart%d tx=%d rx=%d %d 8N1", (int)AT_UART_PORT, AT_TX_PIN, AT_RX_PIN, AT_BAUD);
    return MOS_AUDIO_OK;
}

bool mos_audio_at_ready(void) {
    return s_ready;
}

int mos_audio_at_send(const char* bytes) {
    if (!s_ready || bytes == NULL) {
        return MOS_AUDIO_ENOTREADY;
    }
    const size_t len = strlen(bytes);
    if (len == 0) {
        return MOS_AUDIO_EINVAL;
    }
    xSemaphoreTakeRecursive(s_cmd_mutex, portMAX_DELAY);
    const int sent = uart_write_bytes(AT_UART_PORT, bytes, len);
    if (sent != (int)len) {
        xSemaphoreGiveRecursive(s_cmd_mutex);
        ESP_LOGW(TAG, "send failed (%d/%u)", sent, (unsigned)len);
        return MOS_AUDIO_EIO;
    }
    uart_wait_tx_done(AT_UART_PORT, pdMS_TO_TICKS(100));
    xSemaphoreGiveRecursive(s_cmd_mutex);
    return MOS_AUDIO_OK;
}

/* Waits for a new "SET MODE <mode>" acknowledgement. The parser bumps ack_gen
 * on every mode line, so a stale ack cannot satisfy a new request. */
static int wait_mode_ack(unsigned ack_before, int mode, int timeout_ms) {
    const int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    for (;;) {
        lock_state();
        const bool acked = s_state.ack_gen != ack_before && s_state.mode == mode;
        const bool failed = s_state.error;
        unlock_state();
        if (acked) {
            return MOS_AUDIO_OK;
        }
        if (failed) {
            return MOS_AUDIO_EIO;
        }
        if (esp_timer_get_time() >= deadline) {
            return MOS_AUDIO_EBUSY; /* timeout: no ack, not necessarily an error */
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

int mos_audio_at_set_mode(int mode, int settle_ms, int ack_timeout_ms) {
    if (!s_ready) {
        return MOS_AUDIO_ENOTREADY;
    }
    const char* prep = NULL;
    if (mode == 1) {
        prep = "AT+RX=2\r\n";
    } else if (mode == 2) {
        prep = "AT+TX=1\r\n";
    } else if (mode == 3) {
        prep = "AT+RX=1\r\n";
    } else {
        return MOS_AUDIO_EINVAL;
    }

    xSemaphoreTakeRecursive(s_cmd_mutex, portMAX_DELAY);
    lock_state();
    mos_at_clear_error(&s_state);
    unlock_state();

    int rc = mos_audio_at_send(prep);
    if (rc == MOS_AUDIO_OK && settle_ms > 0) {
        vTaskDelay(pdMS_TO_TICKS(settle_ms));
        /* The prep reply may itself be an error (unsupported command). */
        lock_state();
        const bool prep_error = s_state.error;
        unlock_state();
        if (prep_error) {
            rc = MOS_AUDIO_EIO;
        }
    }
    if (rc == MOS_AUDIO_OK) {
        /* Snapshot the ack counter after settle: only an ack to this command
         * may satisfy the wait. */
        lock_state();
        const unsigned ack_before = s_state.ack_gen;
        unlock_state();
        char cmd[32];
        snprintf(cmd, sizeof(cmd), "AT+MODE=%d\r\n", mode);
        rc = mos_audio_at_send(cmd);
        if (rc == MOS_AUDIO_OK) {
            rc = wait_mode_ack(ack_before, mode, ack_timeout_ms);
        }
    }
    xSemaphoreGiveRecursive(s_cmd_mutex);
    return rc;
}

/* Queries one of the two identity strings. The parser bumps its generation
 * counter when a new reply lands, which is how a stale reply is ignored. */
static int query_text(const char* command, bool version, char* out, size_t cap, int timeout_ms) {
    if (!s_ready || out == NULL || cap == 0) {
        return MOS_AUDIO_ENOTREADY;
    }
    xSemaphoreTakeRecursive(s_cmd_mutex, portMAX_DELAY);
    lock_state();
    mos_at_clear_error(&s_state);
    unsigned* gen_field = version ? &s_state.version_gen : &s_state.name_gen;
    const unsigned before = *gen_field;
    unlock_state();

    int rc = mos_audio_at_send(command);
    if (rc != MOS_AUDIO_OK) {
        xSemaphoreGiveRecursive(s_cmd_mutex);
        return rc;
    }
    const int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    rc = MOS_AUDIO_EBUSY;
    for (;;) {
        lock_state();
        if (*gen_field != before) {
            const char* text = version ? s_state.version : s_state.name;
            snprintf(out, cap, "%s", text);
            rc = MOS_AUDIO_OK;
            unlock_state();
            break;
        }
        const bool failed = s_state.error;
        unlock_state();
        if (failed) {
            rc = MOS_AUDIO_EIO;
            break;
        }
        if (esp_timer_get_time() >= deadline) {
            rc = MOS_AUDIO_EBUSY;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    xSemaphoreGiveRecursive(s_cmd_mutex);
    return rc;
}

int mos_audio_at_query_version(char* out, size_t cap, int timeout_ms) {
    return query_text("AT+GVER=1\r\n", true, out, cap, timeout_ms);
}

int mos_audio_at_query_name(char* out, size_t cap, int timeout_ms) {
    return query_text("AT+GLBN=1\r\n", false, out, cap, timeout_ms);
}

int mos_audio_at_set_sample(int hz, char* out, size_t cap, int timeout_ms) {
    if (!s_ready) {
        return MOS_AUDIO_ENOTREADY;
    }
    if (hz < 8000 || hz > 96000) {
        return MOS_AUDIO_EINVAL;
    }
    if (out != NULL && cap > 0) {
        out[0] = '\0';
    }
    xSemaphoreTakeRecursive(s_cmd_mutex, portMAX_DELAY);
    lock_state();
    mos_at_clear_error(&s_state);
    const unsigned err_before = s_state.error_gen;
    const unsigned line_before = s_state.line_gen;
    unlock_state();

    char cmd[32];
    snprintf(cmd, sizeof(cmd), "AT+SAMPLE=%d\r\n", hz);
    int rc = mos_audio_at_send(cmd);
    if (rc != MOS_AUDIO_OK) {
        xSemaphoreGiveRecursive(s_cmd_mutex);
        return rc;
    }
    const int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    rc = MOS_AUDIO_EBUSY;
    for (;;) {
        lock_state();
        const bool failed = s_state.error && s_state.error_gen != err_before;
        const bool replied = s_state.line_gen != line_before;
        if (out != NULL && cap > 0) {
            snprintf(out, cap, "%s", s_state.last_line);
        }
        unlock_state();
        if (failed) {
            rc = MOS_AUDIO_EIO;
            break;
        }
        if (replied) {
            rc = MOS_AUDIO_OK;
            break;
        }
        if (esp_timer_get_time() >= deadline) {
            rc = MOS_AUDIO_EBUSY;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    xSemaphoreGiveRecursive(s_cmd_mutex);
    return rc;
}

int mos_audio_at_scan_begin(void) {
    if (!s_ready) {
        return MOS_AUDIO_ENOTREADY;
    }
    int rc = MOS_AUDIO_OK;
    lock_state();
    if (s_state.inquiring || s_state.connect == MOS_AT_CONNECT_PENDING) {
        rc = MOS_AUDIO_EBUSY;
    } else {
        mos_at_scan_begin(&s_state);
        s_scan_deadline = esp_timer_get_time() + AT_SCAN_LIMIT_US;
    }
    unlock_state();
    return rc;
}

int mos_audio_at_connect_begin(const char* address) {
    if (!s_ready) {
        return MOS_AUDIO_ENOTREADY;
    }
    if (!mos_at_address_valid(address)) {
        return MOS_AUDIO_EINVAL;
    }
    int rc = MOS_AUDIO_OK;
    lock_state();
    if (s_state.connect == MOS_AT_CONNECT_PENDING) {
        rc = MOS_AUDIO_EBUSY;
    } else {
        /* Allowed during a scan, as in the vendor firmware: there is no
         * documented command to stop one. */
        mos_at_connect_begin(&s_state, address);
        memcpy(s_connect_addr, address, sizeof(s_connect_addr));
        s_connect_deadline = esp_timer_get_time() + AT_CONNECT_LIMIT_US;
    }
    unlock_state();
    return rc;
}

void mos_audio_at_scan_run(void) {
    if (mos_audio_at_send("AT+INQUIRING\r\n") != MOS_AUDIO_OK) {
        lock_state();
        mos_at_scan_abort(&s_state);
        unlock_state();
    }
}

void mos_audio_at_connect_run(void) {
    char cmd[32];
    lock_state();
    snprintf(cmd, sizeof(cmd), "AT+CONNECT=%s\r\n", s_connect_addr);
    const bool wanted = s_state.connect == MOS_AT_CONNECT_PENDING;
    unlock_state();
    if (wanted && mos_audio_at_send(cmd) != MOS_AUDIO_OK) {
        lock_state();
        mos_at_connect_abort(&s_state);
        unlock_state();
    }
}

void mos_audio_at_bt_cancel(void) {
    lock_state();
    mos_at_scan_abort(&s_state);
    mos_at_connect_abort(&s_state);
    unlock_state();
}

void mos_audio_at_bt_tick(void) {
    if (!s_ready) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    lock_state();
    if (s_state.inquiring && now >= s_scan_deadline) {
        mos_at_scan_abort(&s_state);
    }
    if (s_state.connect == MOS_AT_CONNECT_PENDING && now >= s_connect_deadline) {
        mos_at_connect_abort(&s_state);
    }
    unlock_state();
}

void mos_audio_at_bt_list(mos_audio_bt_list_t* out) {
    memset(out, 0, sizeof(*out));
    if (!s_ready) {
        return;
    }
    lock_state();
    if (s_state.connect == MOS_AT_CONNECT_PENDING) {
        out->state = MOS_AUDIO_BT_CONNECTING;
    } else if (s_state.inquiring) {
        out->state = MOS_AUDIO_BT_SCANNING;
    } else if (s_state.connect == MOS_AT_CONNECT_FAILED) {
        out->state = MOS_AUDIO_BT_CONNECT_FAILED;
    } else if (s_state.scan_failed) {
        out->state = MOS_AUDIO_BT_SCAN_FAILED;
    }
    out->connected = s_state.connected;
    snprintf(out->device, sizeof(out->device), "%s", s_state.device);
    out->count = (int)s_state.found_count;
    for (size_t i = 0; i < s_state.found_count; ++i) {
        memcpy(out->devices[i].address, s_found[i].address, sizeof(out->devices[i].address));
        memcpy(out->devices[i].name, s_found[i].name, sizeof(out->devices[i].name));
    }
    out->revision = s_state.bt_gen;
    unlock_state();
}

void mos_audio_at_last_line(char* out, size_t cap) {
    if (out == NULL || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (s_state_mutex == NULL) {
        return;
    }
    lock_state();
    snprintf(out, cap, "%s", s_state.last_line);
    unlock_state();
}

int mos_audio_at_media(mos_audio_media_t op) {    const char* cmd = NULL;
    switch (op) {
        case MOS_AUDIO_MEDIA_PLAY_PAUSE:
            cmd = "AT+PP\r";
            break;
        case MOS_AUDIO_MEDIA_PREV:
            cmd = "AT+PREV\r";
            break;
        case MOS_AUDIO_MEDIA_NEXT:
            cmd = "AT+NEXT\r";
            break;
        case MOS_AUDIO_MEDIA_VOL_DOWN:
            cmd = "AT+VOLDOWN\r";
            break;
        case MOS_AUDIO_MEDIA_VOL_UP:
            cmd = "AT+VOLUP\r";
            break;
        default:
            return MOS_AUDIO_EINVAL;
    }
    return mos_audio_at_send(cmd);
}

void mos_audio_at_snapshot(mos_at_state_t* out) {
    if (out == NULL) {
        return;
    }
    if (s_state_mutex == NULL) {
        memset(out, 0, sizeof(*out));
        return;
    }
    lock_state();
    /* Do not copy the line assembler or the callback: only the parsed state is
     * meaningful to callers. */
    out->mode = s_state.mode;
    out->ack_gen = s_state.ack_gen;
    out->error = s_state.error;
    out->error_gen = s_state.error_gen;
    out->connected = s_state.connected;
    out->sco = s_state.sco;
    out->inquiring = s_state.inquiring;
    memcpy(out->device, s_state.device, sizeof(out->device));
    memcpy(out->version, s_state.version, sizeof(out->version));
    out->version_gen = s_state.version_gen;
    memcpy(out->name, s_state.name, sizeof(out->name));
    out->name_gen = s_state.name_gen;
    memcpy(out->last_line, s_state.last_line, sizeof(out->last_line));
    out->line_gen = s_state.line_gen;
    out->revision = s_state.revision;
    out->connect = s_state.connect;
    out->scan_failed = s_state.scan_failed;
    memcpy(out->target, s_state.target, sizeof(out->target));
    out->bt_gen = s_state.bt_gen;
    out->found = NULL; /* use mos_audio_at_bt_list() */
    out->found_cap = 0;
    out->found_count = 0;
    out->len = 0;
    out->overflow = false;
    out->line[0] = '\0';
    out->on_line = NULL;
    out->on_line_ctx = NULL;
    unlock_state();
}
