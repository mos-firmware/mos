/* PCA9555 / TCA9555 16-bit IO expander.
 *
 * Pin roles on the Metalio E-Ink 4 Plus (see mos_board.h):
 *   P00 VCOM_CTRL, P01 PWRUP, P02 WAKEUP, P03 motor, P04 PA enable,
 *   P05 camera/panel rail, P06 audio route, P07 power good (input)
 *   P10 volume up, P11 volume down, P12 touch/4G reset, P13 shutdown pulse,
 *   P14 BT/PA rail, P16 RTC int (input), P17 power key (input)
 *
 * Output latch is kept here and written only when it changes, so unrelated
 * pins are never disturbed.
 */
#include <string.h>

#include <esp_log.h>

#include "mos_board.h"
#include "mos_hal_internal.h"

#define TAG "mos_hal.ioexp"

#define REG_INPUT0 0x00
#define REG_OUTPUT0 0x02
#define REG_CONFIG0 0x06

#define P0_OUTPUT_MASK                                                                        \
    ((uint8_t)((1u << MOS_IO_VCOM_CTRL) | (1u << MOS_IO_PWRUP) | (1u << MOS_IO_WAKEUP) |      \
               (1u << MOS_IO_MOTOR) | (1u << MOS_IO_PA_EN) | (1u << MOS_IO_CAM_SCR) |         \
               (1u << MOS_IO_AUDIO_SEL)))
#define P0_INPUT_MASK ((uint8_t)~P0_OUTPUT_MASK)

/* P10, P11 and P17 are active-low buttons. Leave all three high impedance. */
#define P1_OUTPUT_MASK                                                                        \
    ((uint8_t)((1u << (MOS_IO_TP_RST & 7)) | (1u << (MOS_IO_PWR_PULSE & 7)) |                 \
               (1u << (MOS_IO_BT_PA_PWR & 7))))
#define P1_INPUT_MASK ((uint8_t)~P1_OUTPUT_MASK)
_Static_assert((P1_INPUT_MASK & 0x83) == 0x83, "470 side buttons must be inputs");

#define P0_INITIAL (uint8_t)(1u << MOS_IO_CAM_SCR)
#define P1_INITIAL (uint8_t)((1u << (MOS_IO_TP_RST & 7)) | (1u << (MOS_IO_BT_PA_PWR & 7)))

static uint8_t s_addr;
static uint8_t s_latch[2];
static bool s_ready;

static esp_err_t write_reg(uint8_t reg, uint8_t value) {
    return mos_bus_write_reg(s_addr, reg, &value, 1);
}

esp_err_t mos_ioexp_init(void) {
    if (s_ready) {
        return ESP_OK;
    }
    if (!mos_bus_ready()) {
        ESP_LOGE(TAG, "i2c bus not ready");
        return ESP_ERR_INVALID_STATE;
    }

    static const uint8_t k_candidates[] = {0x20, 0x24, 0x21, 0x22, 0x23, 0x25, 0x26, 0x27};
    for (size_t i = 0; i < sizeof(k_candidates); ++i) {
        if (mos_bus_probe(k_candidates[i], 50) != ESP_OK) {
            continue;
        }
        s_addr = k_candidates[i];

        /* Latch first, then direction: outputs drive the stored value once the
         * pin becomes an output, inputs stay high-Z. */
        s_latch[0] = P0_INITIAL;
        s_latch[1] = P1_INITIAL;
        esp_err_t err = write_reg(REG_OUTPUT0 + 0, s_latch[0]);
        if (err == ESP_OK) {
            err = write_reg(REG_OUTPUT0 + 1, s_latch[1]);
        }
        if (err == ESP_OK) {
            err = write_reg(REG_CONFIG0 + 0, P0_INPUT_MASK);
        }
        if (err == ESP_OK) {
            err = write_reg(REG_CONFIG0 + 1, P1_INPUT_MASK);
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "config failed at 0x%02X: %s", s_addr, esp_err_to_name(err));
            continue;
        }

        /* Reading the inputs clears a latched interrupt. */
        uint8_t ports[2] = {0xFF, 0xFF};
        mos_bus_read_reg(s_addr, REG_INPUT0, ports, sizeof(ports));
        s_ready = true;
        ESP_LOGI(TAG, "ready at 0x%02X P0=0x%02X P1=0x%02X", s_addr, ports[0], ports[1]);
        return ESP_OK;
    }
    ESP_LOGE(TAG, "no expander ACK on the shared bus");
    return ESP_ERR_NOT_FOUND;
}

bool mos_ioexp_ready(void) {
    return s_ready;
}

uint8_t mos_ioexp_addr(void) {
    return s_addr;
}

esp_err_t mos_ioexp_set_output(int pin, bool high) {
    if (!s_ready || pin < 0 || pin > 15) {
        return ESP_ERR_INVALID_STATE;
    }
    const int port = pin >> 3;
    const uint8_t bit = (uint8_t)(1u << (pin & 7));
    return mos_ioexp_update(port, bit, high ? bit : 0);
}

esp_err_t mos_ioexp_update(int port, uint8_t mask, uint8_t value) {
    if (!s_ready || port < 0 || port > 1) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t next = (uint8_t)((s_latch[port] & (uint8_t)~mask) | (value & mask));
    if (next == s_latch[port]) {
        return ESP_OK;
    }
    const esp_err_t err = write_reg(REG_OUTPUT0 + port, next);
    if (err == ESP_OK) {
        s_latch[port] = next;
    } else {
        ESP_LOGW(TAG, "write P%d failed: %s", port, esp_err_to_name(err));
    }
    return err;
}

esp_err_t mos_ioexp_read_inputs(uint8_t out[2]) {
    if (!s_ready || out == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return mos_bus_read_reg(s_addr, REG_INPUT0, out, 2);
}

uint8_t mos_ioexp_output_latch(int port) {
    if (port < 0 || port > 1) {
        return 0;
    }
    return s_latch[port];
}
