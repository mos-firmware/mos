#include "mos_audio_i2s.h"

#include <math.h>
#include <string.h>

#include <driver/i2s_std.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>

#include "mos_audio.h"
#include "mos_board.h"

#define TAG "mos.audio.i2s"

/* Vendor constants (bt_audio_codec.cc / audio_codec.h). */
#define AUDIO_I2S_BCLK_PIN GPIO_NUM_42
#define AUDIO_I2S_WS_PIN GPIO_NUM_43
#define AUDIO_I2S_DOUT_PIN GPIO_NUM_44
#define AUDIO_I2S_DIN_PIN GPIO_NUM_45
#define AUDIO_DEFAULT_RATE 16000
#define DMA_DESC_NUM 4
#define DMA_FRAME_NUM 240

static int s_rate; /* configured bus rate, 0 when closed */
static i2s_chan_handle_t s_tx;
static i2s_chan_handle_t s_rx;
static bool s_tx_enabled;
static bool s_rx_enabled;
static int32_t* s_slots; /* stereo interleaved scratch, PSRAM */
static size_t s_slots_cap; /* int32 elements */
static int32_t* s_mic_slots; /* capture scratch, PSRAM: never on a caller stack */

static esp_err_t init_channel(i2s_chan_handle_t handle, int rate, gpio_num_t bclk, gpio_num_t ws, gpio_num_t dout,
                              gpio_num_t din) {
    i2s_std_config_t cfg = {0};
    cfg.clk_cfg.sample_rate_hz = (uint32_t)rate;
    cfg.clk_cfg.clk_src = I2S_CLK_SRC_DEFAULT;
#if SOC_I2S_HW_VERSION_2
    cfg.clk_cfg.ext_clk_freq_hz = 0;
#endif
    cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    cfg.slot_cfg.data_bit_width = I2S_DATA_BIT_WIDTH_32BIT;
    cfg.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO;
    cfg.slot_cfg.slot_mode = I2S_SLOT_MODE_STEREO;
    cfg.slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;
    cfg.slot_cfg.ws_width = I2S_DATA_BIT_WIDTH_32BIT;
    cfg.slot_cfg.ws_pol = false;
    cfg.slot_cfg.bit_shift = true;
#if SOC_I2S_HW_VERSION_2
    cfg.slot_cfg.left_align = true;
    cfg.slot_cfg.big_endian = false;
    cfg.slot_cfg.bit_order_lsb = false;
#endif
    cfg.gpio_cfg.mclk = I2S_GPIO_UNUSED;
    cfg.gpio_cfg.bclk = bclk;
    cfg.gpio_cfg.ws = ws;
    cfg.gpio_cfg.dout = dout;
    cfg.gpio_cfg.din = din;
    return i2s_channel_init_std_mode(handle, &cfg);
}

int mos_audio_i2s_open(void) {
    return mos_audio_i2s_open_rate(AUDIO_DEFAULT_RATE);
}

int mos_audio_i2s_rate(void) {
    return s_tx != NULL ? s_rate : 0;
}

int mos_audio_i2s_open_rate(int rate) {
    if (rate <= 0) {
        rate = AUDIO_DEFAULT_RATE;
    }
    if (s_tx != NULL) {
        if (s_rate == rate) {
            return MOS_AUDIO_OK;
        }
        /* A different file rate: rebuild the channels at the new declaration.
         * The chip is the clock master; this changes the driver's bookkeeping
         * and the DMA timeouts, not the actual BCLK. */
        ESP_LOGI(TAG, "rate %d -> %d Hz, reopening", s_rate, rate);
        mos_audio_i2s_close();
    }
    i2s_chan_config_t chan_cfg = {
        .id = I2S_NUM_0,
        .role = I2S_ROLE_SLAVE,
        .dma_desc_num = DMA_DESC_NUM,
        .dma_frame_num = DMA_FRAME_NUM,
        .auto_clear_after_cb = true,
        .auto_clear_before_cb = false,
        .allow_pd = false,
        .intr_priority = 0,
        .tx_destination = I2S_DESTINATION_DMA,
        .rx_destination = I2S_DESTINATION_DMA,
    };
    esp_err_t err = i2s_new_channel(&chan_cfg, &s_tx, &s_rx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel: %s", esp_err_to_name(err));
        s_tx = s_rx = NULL;
        return MOS_AUDIO_EIO;
    }

    const char* stage = "tx_init";
    err = init_channel(s_tx, rate, AUDIO_I2S_BCLK_PIN, AUDIO_I2S_WS_PIN, AUDIO_I2S_DOUT_PIN, AUDIO_I2S_DIN_PIN);
    if (err == ESP_OK) {
        stage = "rx_init";
        err = init_channel(s_rx, rate, AUDIO_I2S_BCLK_PIN, AUDIO_I2S_WS_PIN, AUDIO_I2S_DOUT_PIN,
                           AUDIO_I2S_DIN_PIN);
    }
    if (err == ESP_OK) {
        stage = "tx_enable";
        err = i2s_channel_enable(s_tx);
        s_tx_enabled = err == ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "init failed stage=%s err=%s", stage, esp_err_to_name(err));
        mos_audio_i2s_close();
        return MOS_AUDIO_EIO;
    }
    s_rate = rate;

    if (s_slots == NULL) {
        s_slots_cap = (size_t)MOS_AUDIO_I2S_MAX_WRITE * 2;
        s_slots = heap_caps_malloc(s_slots_cap * sizeof(int32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        s_mic_slots = heap_caps_malloc((size_t)MOS_AUDIO_I2S_MAX_MIC * 2 * sizeof(int32_t),
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_slots == NULL || s_mic_slots == NULL) {
            ESP_LOGE(TAG, "no PSRAM for the I2S scratch buffers");
            mos_audio_i2s_close();
            return MOS_AUDIO_ERR;
        }
    }
    ESP_LOGI(TAG, "ready %d Hz stereo/32-bit slave (bclk=%d ws=%d dout=%d din=%d)", rate,
             AUDIO_I2S_BCLK_PIN, AUDIO_I2S_WS_PIN, AUDIO_I2S_DOUT_PIN, AUDIO_I2S_DIN_PIN);
    return MOS_AUDIO_OK;
}

void mos_audio_i2s_close(void) {
    s_rate = 0;
    if (s_tx != NULL) {
        if (s_tx_enabled) {
            const esp_err_t e = i2s_channel_disable(s_tx);
            if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) {
                ESP_LOGW(TAG, "tx disable: %s", esp_err_to_name(e));
            }
            s_tx_enabled = false;
        }
        i2s_del_channel(s_tx);
        s_tx = NULL;
    }
    if (s_rx != NULL) {
        if (s_rx_enabled) {
            const esp_err_t e = i2s_channel_disable(s_rx);
            if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) {
                ESP_LOGW(TAG, "rx disable: %s", esp_err_to_name(e));
            }
            s_rx_enabled = false;
        }
        i2s_del_channel(s_rx);
        s_rx = NULL;
    }
    if (s_slots != NULL) {
        heap_caps_free(s_slots);
        s_slots = NULL;
        s_slots_cap = 0;
    }
    if (s_mic_slots != NULL) {
        heap_caps_free(s_mic_slots);
        s_mic_slots = NULL;
    }
}

bool mos_audio_i2s_ready(void) {
    return s_tx != NULL && s_slots != NULL;
}

int mos_audio_i2s_write(const int16_t* mono, int samples, int volume) {
    if (s_tx == NULL || s_slots == NULL || mono == NULL || samples <= 0) {
        return MOS_AUDIO_ENOTREADY;
    }
    if (samples > MOS_AUDIO_I2S_MAX_WRITE || (size_t)samples * 2 > s_slots_cap) {
        samples = MOS_AUDIO_I2S_MAX_WRITE;
    }
    if (volume < 0) {
        volume = 0;
    } else if (volume > 100) {
        volume = 100;
    }
    /* Square-law host gain, exactly the vendor's shape: 0..65536 applied to a
     * 16-bit sample, i.e. the sample sits in the top bits of the 32-bit slot. */
    const int32_t factor = (int32_t)(pow((double)volume / 100.0, 2) * 65536.0);
    for (int i = 0; i < samples; ++i) {
        const int64_t scaled = (int64_t)mono[i] * factor;
        const int32_t value =
            scaled > INT32_MAX ? INT32_MAX : (scaled < INT32_MIN ? INT32_MIN : (int32_t)scaled);
        s_slots[2 * i] = value;
        s_slots[2 * i + 1] = value;
    }

    size_t written = 0;
    const esp_err_t err =
        i2s_channel_write(s_tx, s_slots, (size_t)samples * 2 * sizeof(int32_t), &written, 250);
    if (err != ESP_OK) {
        /* A stalled slave clock (chip in low power, cable, chip reset) shows up
         * here as a timeout. Report it; the sink decides whether to give up. */
        if (err != ESP_ERR_TIMEOUT) {
            ESP_LOGW(TAG, "write: %s", esp_err_to_name(err));
        }
        return err == ESP_ERR_TIMEOUT ? 0 : MOS_AUDIO_EIO;
    }
    return (int)(written / (2 * sizeof(int32_t)));
}

int mos_audio_i2s_read_mic(int16_t* out, int samples, int timeout_ms) {
    if (s_rx == NULL || s_mic_slots == NULL || out == NULL || samples <= 0) {
        return MOS_AUDIO_ENOTREADY;
    }
    if (samples > MOS_AUDIO_I2S_MAX_MIC) {
        samples = MOS_AUDIO_I2S_MAX_MIC;
    }
    if (!s_rx_enabled) {
        const esp_err_t e = i2s_channel_enable(s_rx);
        if (e != ESP_OK) {
            ESP_LOGW(TAG, "rx enable: %s", esp_err_to_name(e));
            return MOS_AUDIO_EIO;
        }
        s_rx_enabled = true;
    }
    size_t got = 0;
    const esp_err_t err = i2s_channel_read(s_rx, s_mic_slots, (size_t)samples * 2 * sizeof(int32_t), &got,
                                           (TickType_t)(timeout_ms > 0 ? timeout_ms : 1));
    if (err != ESP_OK) {
        return err == ESP_ERR_TIMEOUT ? 0 : MOS_AUDIO_EIO;
    }
    const int frames = (int)(got / (2 * sizeof(int32_t)));
    for (int i = 0; i < frames; ++i) {
        const int32_t value = s_mic_slots[2 * i] >> 12; /* vendor: 12-bit shift, then clip */
        out[i] = (int16_t)(value > INT16_MAX ? INT16_MAX : (value < -INT16_MAX ? -INT16_MAX : value));
    }
    return frames;
}
