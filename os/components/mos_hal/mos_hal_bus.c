/* Shared I2C master bus for the board peripherals:
 * TPS65185 (panel power), PCA9555 (expander), FT6336U (touch), BQ27220 (gauge),
 * CX25601N (charger).
 *
 * One bus, one mutex, cached device handles. 100 kHz like the vendor tree.
 */
#include <stdio.h>
#include <string.h>

#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <esp_log.h>
#include <esp_rom_sys.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "mos_board.h"
#include "mos_hal_internal.h"

#define TAG "mos_hal.i2c"

#define MOS_I2C_MAX_DEVICES 8

static i2c_master_bus_handle_t s_bus;
static SemaphoreHandle_t s_lock;
static StaticSemaphore_t s_lock_storage;
static struct {
    uint8_t addr;
    i2c_master_dev_handle_t dev;
} s_devices[MOS_I2C_MAX_DEVICES];

static void recover_pins(gpio_num_t sda, gpio_num_t scl) {
    /* A peripheral that lost power can clamp SDA. Clock it free before the
     * driver takes over, exactly like the vendor bring-up does. */
    const gpio_config_t conf = {
        .pin_bit_mask = (1ULL << sda) | (1ULL << scl),
        .mode = GPIO_MODE_INPUT_OUTPUT_OD,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&conf);
    gpio_set_level(sda, 1);
    gpio_set_level(scl, 1);
    esp_rom_delay_us(20);
    for (int i = 0; i < 9 && gpio_get_level(sda) == 0; ++i) {
        gpio_set_level(scl, 0);
        esp_rom_delay_us(5);
        gpio_set_level(scl, 1);
        esp_rom_delay_us(5);
    }
    /* STOP */
    gpio_set_level(sda, 0);
    esp_rom_delay_us(5);
    gpio_set_level(scl, 1);
    esp_rom_delay_us(5);
    gpio_set_level(sda, 1);
    esp_rom_delay_us(5);
}

esp_err_t mos_bus_init(void) {
    if (s_bus != NULL) {
        return ESP_OK;
    }
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutexStatic(&s_lock_storage);
        if (s_lock == NULL) {
            ESP_LOGE(TAG, "mutex allocation failed");
            return ESP_ERR_NO_MEM;
        }
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (s_bus == NULL) {
        recover_pins(MOS_I2C_SDA, MOS_I2C_SCL);
        const i2c_master_bus_config_t config = {
            .i2c_port = MOS_I2C_PORT,
            .sda_io_num = MOS_I2C_SDA,
            .scl_io_num = MOS_I2C_SCL,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags.enable_internal_pullup = true,
        };
        i2c_master_bus_handle_t created = NULL;
        err = i2c_new_master_bus(&config, &created);
        if (err == ESP_OK) {
            s_bus = created;
            ESP_LOGI(TAG, "bus ready SDA=%d SCL=%d %d kHz", (int)MOS_I2C_SDA, (int)MOS_I2C_SCL, MOS_I2C_HZ / 1000);
            /* Probe-only inventory (no reads: some devices lock up on a blind
             * read). Cheap and it is the first thing to look at when a device
             * stops answering. */
            char found[96];
            size_t used = 0;
            found[0] = '\0';
            for (uint8_t addr = 0x08; addr < 0x78; ++addr) {
                if (i2c_master_probe(s_bus, addr, 50) != ESP_OK) {
                    continue;
                }
                const int n = snprintf(found + used, sizeof(found) - used, "%s0x%02X", used ? " " : "", addr);
                if (n < 0 || (size_t)n >= sizeof(found) - used) {
                    break;
                }
                used += (size_t)n;
            }
            ESP_LOGI(TAG, "i2c devices: %s", used ? found : "none");
        } else {
            ESP_LOGE(TAG, "i2c_new_master_bus: %s", esp_err_to_name(err));
        }
    }
    xSemaphoreGive(s_lock);
    return err;
}

bool mos_bus_ready(void) {
    return s_bus != NULL;
}

bool mos_bus_lock(int timeout_ms) {
    if (s_lock == NULL) {
        return false;
    }
    if (timeout_ms < 0) {
        return xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE;
    }
    return xSemaphoreTake(s_lock, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void mos_bus_unlock(void) {
    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }
}

/* Caller holds the bus lock. */
static esp_err_t device_locked(uint8_t addr7, i2c_master_dev_handle_t* out) {
    if (out == NULL || s_bus == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    int free_slot = -1;
    for (int i = 0; i < MOS_I2C_MAX_DEVICES; ++i) {
        if (s_devices[i].dev != NULL) {
            if (s_devices[i].addr == addr7) {
                *out = s_devices[i].dev;
                return ESP_OK;
            }
        } else if (free_slot < 0) {
            free_slot = i;
        }
    }
    if (free_slot < 0) {
        return ESP_ERR_NO_MEM;
    }
    const i2c_device_config_t config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr7,
        .scl_speed_hz = MOS_I2C_HZ,
        .scl_wait_us = 10000, /* BQ27220 can stretch > 4 ms */
    };
    i2c_master_dev_handle_t dev = NULL;
    const esp_err_t err = i2c_master_bus_add_device(s_bus, &config, &dev);
    if (err == ESP_OK) {
        s_devices[free_slot].addr = addr7;
        s_devices[free_slot].dev = dev;
        *out = dev;
    }
    return err;
}

esp_err_t mos_bus_probe(uint8_t addr7, int timeout_ms) {
    if (!mos_bus_lock(200)) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = s_bus != NULL ? i2c_master_probe(s_bus, addr7, timeout_ms) : ESP_ERR_INVALID_STATE;
    mos_bus_unlock();
    return err;
}

esp_err_t mos_bus_write_reg(uint8_t addr7, uint8_t reg, const uint8_t* data, size_t len) {
    return mos_bus_write_reg_to(addr7, reg, data, len, 100);
}

esp_err_t mos_bus_write_reg_to(uint8_t addr7, uint8_t reg, const uint8_t* data, size_t len, int timeout_ms) {
    if (len > 0 && data == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!mos_bus_lock(200)) {
        return ESP_ERR_TIMEOUT;
    }
    i2c_master_dev_handle_t dev = NULL;
    esp_err_t err = device_locked(addr7, &dev);
    if (err == ESP_OK) {
        if (len == 0) {
            err = i2c_master_transmit(dev, &reg, 1, timeout_ms);
        } else {
            const uint8_t bytes[2] = {reg, data[0]};
            if (len == 1) {
                err = i2c_master_transmit(dev, bytes, sizeof(bytes), timeout_ms);
            } else {
                i2c_master_transmit_multi_buffer_info_t buffers[] = {
                    {.write_buffer = &reg, .buffer_size = 1},
                    {.write_buffer = data, .buffer_size = len},
                };
                err = i2c_master_multi_buffer_transmit(dev, buffers, 2, timeout_ms);
            }
        }
    }
    mos_bus_unlock();
    return err;
}

esp_err_t mos_bus_read_reg(uint8_t addr7, uint8_t reg, uint8_t* data, size_t len) {
    if (data == NULL || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!mos_bus_lock(200)) {
        return ESP_ERR_TIMEOUT;
    }
    i2c_master_dev_handle_t dev = NULL;
    esp_err_t err = device_locked(addr7, &dev);
    if (err == ESP_OK) {
        err = i2c_master_transmit_receive(dev, &reg, 1, data, len, 100);
    }
    mos_bus_unlock();
    return err;
}

esp_err_t mos_bus_read_reg_stop(uint8_t addr7, uint8_t reg, uint8_t* data, size_t len) {
    return mos_bus_read_reg_stop_to(addr7, reg, data, len, 100);
}

esp_err_t mos_bus_read_reg_stop_to(uint8_t addr7, uint8_t reg, uint8_t* data, size_t len, int timeout_ms) {
    if (data == NULL || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!mos_bus_lock(200)) {
        return ESP_ERR_TIMEOUT;
    }
    i2c_master_dev_handle_t dev = NULL;
    esp_err_t err = device_locked(addr7, &dev);
    if (err == ESP_OK) {
        err = i2c_master_transmit(dev, &reg, 1, timeout_ms);
        if (err == ESP_OK) {
            err = i2c_master_receive(dev, data, len, timeout_ms);
        }
    }
    mos_bus_unlock();
    return err;
}
