/* Physical keys: the AI key on a GPIO, home/volume on the PCA9555 expander.
 *
 * All keys are low active. Sampling is synchronous from mos_hal_key_poll():
 * one expander input read (clears its interrupt latch) plus one GPIO read.
 * A 30 ms debounce matches the vendor input path.
 *
 * Mapping chosen for the Mos shell (2026-12-14: the top button is the
 * sleep button, the lower one navigates):
 *   top AI key (GPIO61) -> MOS_HAL_KEY_POWER  (screen sleep/wake)
 *   expander P17 power  -> MOS_HAL_KEY_HOME
 *   expander P10 vol+   -> MOS_HAL_KEY_VOLUME_UP
 *   expander P11 vol-   -> MOS_HAL_KEY_VOLUME_DOWN
 * Cover-glass virtual keys (touch) push events through the same queue.
 */
#include <stdatomic.h>
#include <string.h>

#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "mos_board.h"
#include "mos_hal_internal.h"

#define TAG "mos_hal.keys"

#define DEBOUNCE_US 30000
#define EVENT_QUEUE_CAPACITY 8

typedef struct {
    mos_hal_key_id_t id;
    int io;          /* expander pin, or -1 for a direct GPIO */
    int gpio;        /* direct GPIO pin, or -1 for an expander pin */
    bool down;       /* debounced state */
    bool raw_down;   /* last raw sample */
    int64_t last_change_us;
} key_slot_t;

static key_slot_t s_keys[] = {
    {.id = MOS_HAL_KEY_POWER, .io = -1, .gpio = MOS_AI_KEY_GPIO},
    {.id = MOS_HAL_KEY_HOME, .io = MOS_IO_POWER, .gpio = -1},
    {.id = MOS_HAL_KEY_VOLUME_UP, .io = MOS_IO_VOL_UP, .gpio = -1},
    {.id = MOS_HAL_KEY_VOLUME_DOWN, .io = MOS_IO_VOL_DOWN, .gpio = -1},
};

static struct {
    mos_hal_key_t events[EVENT_QUEUE_CAPACITY];
    unsigned head;
    unsigned count;
} s_queue;

static portMUX_TYPE s_queue_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_ready;
/* esp_timer ms (never 0) of the fresh press of the expander power key; 0 = up. */
static atomic_uint s_power_down_ms;

void mos_keys_push(mos_hal_key_id_t id, bool pressed) {
    portENTER_CRITICAL(&s_queue_mux);
    if (s_queue.count < EVENT_QUEUE_CAPACITY) {
        const unsigned idx = (s_queue.head + s_queue.count) % EVENT_QUEUE_CAPACITY;
        s_queue.events[idx].id = id;
        s_queue.events[idx].pressed = pressed;
        s_queue.count++;
    }
    portEXIT_CRITICAL(&s_queue_mux);
}

static bool take_queued(mos_hal_key_t* out) {
    bool have = false;
    portENTER_CRITICAL(&s_queue_mux);
    if (s_queue.count > 0) {
        if (out != NULL) {
            *out = s_queue.events[s_queue.head];
        }
        s_queue.head = (s_queue.head + 1) % EVENT_QUEUE_CAPACITY;
        s_queue.count--;
        have = true;
    }
    portEXIT_CRITICAL(&s_queue_mux);
    return have;
}

static bool read_inputs(uint8_t ports[2]) {
    return mos_ioexp_read_inputs(ports) == ESP_OK;
}

static bool slot_is_down(const key_slot_t* slot, const uint8_t ports[2]) {
    if (slot->gpio >= 0) {
        return gpio_get_level(slot->gpio) == 0;
    }
    const int port = slot->io >> 3;
    const uint8_t bit = (uint8_t)(1u << (slot->io & 7));
    /* Low active: pressed pulls the expander pin low. */
    return (ports[port] & bit) == 0;
}

int mos_keys_init(void) {
    if (s_ready) {
        return 0;
    }
    gpio_config_t boot = {
        .pin_bit_mask = 1ULL << MOS_AI_KEY_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&boot);

    /* Baseline so a key held at boot does not look like a fresh press. */
    uint8_t ports[2] = {0xFF, 0xFF};
    bool exp_ok = read_inputs(ports);
    vTaskDelay(pdMS_TO_TICKS(20));
    uint8_t later[2] = {0xFF, 0xFF};
    if (read_inputs(later)) {
        ports[0] = later[0];
        ports[1] = later[1];
        exp_ok = true;
    }
    for (size_t i = 0; i < sizeof(s_keys) / sizeof(s_keys[0]); ++i) {
        key_slot_t* slot = &s_keys[i];
        const bool down = (slot->gpio < 0 && !exp_ok) ? false : slot_is_down(slot, ports);
        slot->down = down;
        slot->raw_down = down;
        slot->last_change_us = esp_timer_get_time();
    }

    s_ready = true;
    ESP_LOGI(TAG, "ready ai_key=GPIO%d (sleep) expander=%s P1=0x%02X",
             (int)MOS_AI_KEY_GPIO, exp_ok ? "ok" : "FAIL", ports[1]);
    return 0;
}

uint32_t mos_key_power_held_ms(void) {
    const uint32_t since = atomic_load(&s_power_down_ms);
    return since ? (uint32_t)(esp_timer_get_time() / 1000) - since : 0;
}

bool mos_key_poll(mos_hal_key_t* out) {
    if (!s_ready) {
        return false;
    }
    if (take_queued(out)) {
        return true;
    }

    uint8_t ports[2] = {0, 0};
    const bool exp_ok = read_inputs(ports);
    const int64_t now = esp_timer_get_time();

    for (size_t i = 0; i < sizeof(s_keys) / sizeof(s_keys[0]); ++i) {
        key_slot_t* slot = &s_keys[i];
        if (slot->gpio < 0 && !exp_ok) {
            continue;
        }
        const bool raw = slot_is_down(slot, ports);
        if (raw != slot->raw_down) {
            /* Raw level moved: restart the debounce window. */
            slot->raw_down = raw;
            slot->last_change_us = now;
            continue;
        }
        if (raw != slot->down && now - slot->last_change_us >= DEBOUNCE_US) {
            slot->down = raw;
            if (slot->io == MOS_IO_POWER) {
                const uint32_t ms = (uint32_t)(now / 1000);
                atomic_store(&s_power_down_ms, raw ? (ms ? ms : 1u) : 0u);
            }
            mos_keys_push(slot->id, raw);
        }
    }
    return take_queued(out);
}
