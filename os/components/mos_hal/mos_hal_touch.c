/* FT6336U capacitive touch over the shared I2C bus.
 *
 * The 470 reports portrait coordinates plus a
 * cover-glass virtual-key band beyond y=1600. Mos reports coordinates in the
 * UI frame (684x1216 portrait, same as the framebuffer); virtual-key presses
 * are turned into key events instead of touch points.
 *
 * Polling is synchronous: one 6-byte register read per call, edge detection
 * kept here. A tap shorter than the caller's poll interval can be missed; the
 * chip holds contact while the finger is down, so anything held >~50 ms is
 * seen. An interrupt-fed queue can replace this later without touching the
 * public interface.
 */
#include <string.h>

#include <driver/gpio.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "mos_board.h"
#include "mos_hal_internal.h"

#define TAG "mos_hal.touch"

#define FT_REG_TD_STATUS 0x02
#define FT_REG_CHIP_ID 0xA3
#define FT_REG_FW_VER 0xA6
#define FT_REG_INT_MODE 0xA4
#define FT_CHIP_ID_6336 0x64

#define FT_EVENT_DOWN 0
#define FT_EVENT_UP 1
#define FT_EVENT_CONTACT 2

/* Cover-glass keys, from the vendor board config. */
#define VK_Y 1600
#define VK_TOL 30
#define VK_HOME_X 100
#define VK_PREV_X 200
#define VK_NEXT_X 300

static bool s_ready;
static bool s_finger_down;
static int32_t s_last_x;
static int32_t s_last_y;

/* Virtual key currently held, or 0. */
static mos_hal_key_id_t s_vk_held;
static bool s_vk_has_held;

static esp_err_t ft_read(uint8_t reg, uint8_t* buf, size_t len) {
    return mos_bus_read_reg(MOS_TOUCH_ADDR, reg, buf, len);
}

static esp_err_t ft_write(uint8_t reg, uint8_t value) {
    return mos_bus_write_reg(MOS_TOUCH_ADDR, reg, &value, 1);
}

static int32_t clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

/* Match the vendor FT6336U map. Only X outside the portrait width
 * unambiguously identifies a native landscape sample. */
static void map_to_ui(int raw_x, int raw_y, int32_t* x, int32_t* y) {
    int32_t ux;
    int32_t uy;
    if (raw_x < MOS_PANEL_UI_W) {
        ux = raw_x;
        uy = raw_y;
    } else {
        ux = MOS_PANEL_UI_W - 1 - raw_y;
        uy = raw_x;
    }
    *x = clamp_i32(ux, 0, MOS_PANEL_UI_W - 1);
    *y = clamp_i32(uy, 0, MOS_PANEL_UI_H - 1);
}

static bool hit_vk(int raw_x, int raw_y, mos_hal_key_id_t* out) {
    if (raw_y < VK_Y - VK_TOL || raw_y > VK_Y + VK_TOL) {
        return false;
    }
    const int xs[3] = {VK_PREV_X, VK_HOME_X, VK_NEXT_X};
    const mos_hal_key_id_t ids[3] = {MOS_HAL_KEY_BACK, MOS_HAL_KEY_HOME, MOS_HAL_KEY_DOWN};
    for (int i = 0; i < 3; ++i) {
        const int dx = raw_x - xs[i];
        if (dx >= -VK_TOL && dx <= VK_TOL) {
            *out = ids[i];
            return true;
        }
    }
    return false;
}

static void release_vk(void) {
    if (s_vk_has_held) {
        mos_keys_push(s_vk_held, false);
        s_vk_has_held = false;
    }
}

int mos_touch_init(void) {
    if (s_ready) {
        return 0;
    }
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << MOS_TOUCH_INT,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);

    /* Shared touch/4G reset on P12: pulse low 10 ms, then high, wait 300 ms. */
    if (mos_ioexp_ready()) {
        if (mos_ioexp_set_output(MOS_IO_TP_RST, false) == ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(10));
            mos_ioexp_set_output(MOS_IO_TP_RST, true);
            vTaskDelay(pdMS_TO_TICKS(300));
        }
    } else {
        ESP_LOGW(TAG, "expander missing; skipping touch reset pulse");
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    uint8_t chip = 0;
    uint8_t fw = 0;
    const esp_err_t err = ft_read(FT_REG_CHIP_ID, &chip, 1);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "no ACK at 0x%02X: %s", MOS_TOUCH_ADDR, esp_err_to_name(err));
        return -1;
    }
    ft_read(FT_REG_FW_VER, &fw, 1);
    /* Keep INT low while a contact is present; polling drives the readout. */
    ft_write(FT_REG_INT_MODE, 0x00);

    s_ready = true;
    ESP_LOGI(TAG, "FT6336U chip=0x%02X%s fw=0x%02X addr=0x%02X", chip,
             chip == FT_CHIP_ID_6336 ? " (FT6336)" : "", fw, MOS_TOUCH_ADDR);
    return 0;
}

static bool queue_touch(mos_hal_touch_t* out, int32_t x, int32_t y, mos_hal_touch_phase_t phase, uint8_t fingers) {
    if (out != NULL) {
        out->x = x;
        out->y = y;
        out->phase = phase;
        out->fingers = fingers;
    }
    return true;
}

bool mos_touch_poll(mos_hal_touch_t* out) {
    if (!s_ready) {
        return false;
    }

    uint8_t buf[6] = {0};
    const esp_err_t err = ft_read(FT_REG_TD_STATUS, buf, sizeof(buf));
    if (err != ESP_OK) {
        /* One failed read: keep the current state, do not synthesize an up. */
        return false;
    }

    const int fingers = buf[0] & 0x0F;
    const int event = (buf[1] >> 6) & 0x03;
    if (fingers == 0 || (event != FT_EVENT_DOWN && event != FT_EVENT_CONTACT)) {
        release_vk();
        if (s_finger_down) {
            s_finger_down = false;
            return queue_touch(out, s_last_x, s_last_y, MOS_HAL_TOUCH_UP, 0);
        }
        return false;
    }

    const int raw_x = ((buf[1] & 0x0F) << 8) | buf[2];
    const int raw_y = ((buf[3] & 0x0F) << 8) | buf[4];

    mos_hal_key_id_t vk = MOS_HAL_KEY_HOME;
    const bool on_vk = hit_vk(raw_x, raw_y, &vk);
    if (on_vk) {
        if (!s_vk_has_held || s_vk_held != vk) {
            release_vk();
            s_vk_held = vk;
            s_vk_has_held = true;
            mos_keys_push(vk, true);
        }
        /* A tap that started on the panel and slid onto a key cancels it. */
        if (s_finger_down) {
            s_finger_down = false;
            return queue_touch(out, s_last_x, s_last_y, MOS_HAL_TOUCH_UP, 0);
        }
        return false;
    }
    release_vk();

    int32_t x = 0;
    int32_t y = 0;
    map_to_ui(raw_x, raw_y, &x, &y);

    if (!s_finger_down) {
        s_finger_down = true;
        s_last_x = x;
        s_last_y = y;
        return queue_touch(out, x, y, MOS_HAL_TOUCH_DOWN, (uint8_t)(fingers > 2 ? 2 : fingers));
    }
    if (x != s_last_x || y != s_last_y) {
        s_last_x = x;
        s_last_y = y;
        return queue_touch(out, x, y, MOS_HAL_TOUCH_MOVE, (uint8_t)(fingers > 2 ? 2 : fingers));
    }
    return false;
}
