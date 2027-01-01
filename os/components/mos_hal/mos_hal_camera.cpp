/* Adapted from the stock 470 DVP driver (MIT). Sensor table: Apache-2.0.
 * Keep the sensor software reset, eight warmup frames, and one-shot DMA ownership.
 * The panel flush mutex gates the complete controller lifetime, including deletion.
 */
#include <atomic>
#include <utility>
#include <driver/gpio.h>
#include <esp_cam_ctlr_dvp.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
extern "C" {
#include "mos_hal_internal.h"
#include "mos_camera.h"
}
#include "boards/common/camera/dvp/gc2145/gc2145_vga_settings.h"
static constexpr const char* kTag = "mos.camera";
static constexpr int kWidth=640, kHeight=480;
static constexpr size_t kFrameBytes=kWidth*kHeight*2;
static constexpr unsigned kWarmupFrames=8;
static constexpr size_t kControllerInternalBudgetBytes=8192;
#define CAM_SCCB_ADDR 0x3c
#define CAM_PIN_D0 GPIO_NUM_46
#define CAM_PIN_PCLK GPIO_NUM_54
#define CAM_PIN_MCLK GPIO_NUM_55
#define CAM_PIN_VSYNC GPIO_NUM_56
#define CAM_PIN_HREF GPIO_NUM_57
#define CAM_MCLK_HZ 20000000
#define I2C_SDA_PIN GPIO_NUM_0
#define I2C_SCL_PIN GPIO_NUM_1
struct CaptureRequest {
    uint32_t timeout_ms=20000;
    bool (*cancelled)(void*)=nullptr;
    void* context=nullptr;
    bool keep_awake=false;
};
struct DetectInfo { uint16_t pid=0; };
static esp_err_t LogStep(const char* step, esp_err_t err) {
    if(err != ESP_OK) ESP_LOGE(kTag, "%s: %s", step, esp_err_to_name(err));
    return err;
}
static esp_err_t CheckRails() {
    uint8_t pins[2];
    esp_err_t e=mos_ioexp_read_inputs(pins);
    if(e==ESP_OK && (!(pins[0] & (1<<5)) || !(pins[1] & (1<<2))))
        e=ESP_ERR_INVALID_STATE;
    return e; /* Never toggle shared P05 or P12: touch and cellular use them. */
}
class DvpCameraSession {
public:
    explicit DvpCameraSession(const CaptureRequest& request)
        : request_(request), deadline_(esp_timer_get_time() + int64_t(request.timeout_ms) * 1000) {}

    ~DvpCameraSession() {
        // DMA and ISR must stop before freeing the callback context/frame.
        if (started_) {
            esp_cam_ctlr_stop(controller_);
        }
        if (enabled_) {
            esp_cam_ctlr_disable(controller_);
        }
        if (stream_on_) {
            const uint8_t zero = 0;
            mos_bus_write_reg_to(CAM_SCCB_ADDR, 0xfe, &zero, 1, 100);
            mos_bus_write_reg_to(CAM_SCCB_ADDR, 0xf2, &zero, 1, 100);
        }
        if (controller_) {
            LogStep("LCD_CAM controller/MCLK release", esp_cam_ctlr_del(controller_));
            gpio_reset_pin(CAM_PIN_MCLK);
        }
        heap_caps_free(frame_);
        if (done_) {
            vSemaphoreDelete(done_);
        }
    }

    esp_err_t Check() const {
        if (request_.cancelled && request_.cancelled(request_.context)) {
            return ESP_ERR_INVALID_STATE;
        }
        return esp_timer_get_time() >= deadline_ ? ESP_ERR_TIMEOUT : ESP_OK;
    }

    esp_err_t Write(uint8_t reg, uint8_t value) {
        esp_err_t err = Check();
        return err == ESP_OK ? mos_bus_write_reg_to(CAM_SCCB_ADDR, reg, &value, 1, 100) : err;
    }

    esp_err_t Read(uint8_t reg, uint8_t& value) {
        esp_err_t err = Check();
        return err == ESP_OK ? mos_bus_read_reg_stop_to(CAM_SCCB_ADDR, reg, &value, 1, 100) : err;
    }

    esp_err_t Prepare(DetectInfo& info) {
        esp_err_t err = Check();
        if (err != ESP_OK) {
            return err;
        }
        ESP_LOGI(kTag, "prepare: I2C1 SDA=%d SCL=%d, sensor=0x%02x, shared P5/P12 check", int(I2C_SDA_PIN),
                 int(I2C_SCL_PIN), CAM_SCCB_ADDR);
        err = CheckRails();
        LogStep("power/reset lease", err);
        if (err != ESP_OK) {
            return err;
        }
        // Like the demo: initialize the DVP controller and its LCD_CAM XCLK
        // before SCCB access. Keep this same controller until the session ends.
        ESP_LOGI(kTag, "MCLK: LCD_CAM controller=0 GPIO%d target=%u Hz", int(CAM_PIN_MCLK), unsigned(CAM_MCLK_HZ));
        err = InitController();
        LogStep("LCD_CAM controller/MCLK init", err);
        if (err != ESP_OK) {
            return err;
        }
        // This is the requested hardware configuration, not a GPIO measurement.
        ESP_LOGI(kTag, "MCLK: LCD_CAM configured %u Hz on GPIO%d, settle=10ms", unsigned(CAM_MCLK_HZ),
                 int(CAM_PIN_MCLK));
        vTaskDelay(pdMS_TO_TICKS(10));
        err = Check();
        if (err != ESP_OK) {
            return LogStep("before SCCB probe", err);
        }
        err = mos_bus_probe(CAM_SCCB_ADDR, 100);
        LogStep("SCCB probe 0x3C (address ACK)", err);
        if (err != ESP_OK) {
            return err;
        }
        err = Write(0xfe, 0);  // Select sensor page only; never toggle shared P12.
        LogStep("SCCB select page 0 (reg 0xFE=0x00)", err);
        if (err != ESP_OK) {
            return err;
        }
        uint8_t pid[2]{};
        // Match the sensor driver's single-register SCCB reads; do not rely on
        // an undocumented sequential-read/auto-increment behavior.
        err = Read(0xf0, pid[0]);
        LogStep("PID high (reg 0xF0)", err);
        if (err != ESP_OK) {
            return err;
        }
        ESP_LOGI(kTag, "PID high: 0x%02x", pid[0]);
        err = Read(0xf1, pid[1]);
        LogStep("PID low (reg 0xF1)", err);
        if (err != ESP_OK) {
            return err;
        }
        ESP_LOGI(kTag, "PID low: 0x%02x", pid[1]);
        info.pid = (uint16_t(pid[0]) << 8) | pid[1];
        ESP_LOGI(kTag, "sensor @0x%02x PID=0x%04x MCLK=%d", CAM_SCCB_ADDR, info.pid, CAM_MCLK_HZ);
        if (info.pid != 0x2145) {
            ESP_LOGE(kTag, "PID mismatch: got=0x%04x expected GC2145=0x2145", info.pid);
            return ESP_ERR_NOT_FOUND;
        }
        return Check();
    }

    esp_err_t ConfigureCapture() {
        // Official VGA table starts with the GC2145 software reset + 16ms delay.
        // Mark output for cleanup before applying a partially successful table.
        stream_on_ = true;
        for (const auto& entry : kGc2145Vga) {
            esp_err_t err = Check();
            if (err != ESP_OK) {
                return err;
            }
            if (entry.reg == 0xff) {
                vTaskDelay(pdMS_TO_TICKS(entry.value));
            } else if ((err = Write(entry.reg, entry.value)) != ESP_OK) {
                return err;
            }
        }
        esp_err_t err = Write(0xfe, 0);
        if (err == ESP_OK) {
            err = Write(0xf2, 0);
        }
        if (err != ESP_OK) {
            return err;
        }

        frame_ = static_cast<uint8_t*>(
            esp_cam_ctlr_alloc_buffer(controller_, kFrameBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA));
        done_ = xSemaphoreCreateBinaryStatic(&done_storage_);
        if (!frame_ || !done_) {
            return ESP_ERR_NO_MEM;
        }
        esp_cam_ctlr_evt_cbs_t callbacks{};
        callbacks.on_get_new_trans = NextFrame;
        callbacks.on_trans_finished = FrameDone;
        err = esp_cam_ctlr_register_event_callbacks(controller_, &callbacks, this);
        if (err != ESP_OK) {
            return err;
        }
        return ESP_OK;
    }

    esp_err_t Grab() {
        struct StopOnExit {
            DvpCameraSession& session;
            ~StopOnExit() {
                if (session.started_) {
                    esp_cam_ctlr_stop(session.controller_);
                    session.started_ = false;
                }
                if (session.enabled_) {
                    esp_cam_ctlr_disable(session.controller_);
                    session.enabled_ = false;
                }
            }
        } stop{*this};
        deadline_ = esp_timer_get_time() + int64_t(request_.timeout_ms) * 1000;
        esp_err_t err = Check();
        if (err == ESP_OK && !frame_) {
            err = ConfigureCapture();
        }
        if (err != ESP_OK) {
            return err;
        }
        requests_ = 0;
        received_ = 0;
        xSemaphoreTake(done_, 0);
        // IDF 的 stop() 会关闭采集硬件；start() 仅启动 DMA，必须重新配对 enable/disable。
        err = esp_cam_ctlr_enable(controller_);
        if (err != ESP_OK) {
            return LogStep("capture enable", err);
        }
        enabled_ = true;
        // start() changes state even if its initial DMA setup fails, so clean up either way.
        started_ = true;
        err = esp_cam_ctlr_start(controller_);
        if (err == ESP_OK) {
            err = Write(0xf2, 0x0f);
        }
        if (err != ESP_OK) {
            return err;
        }
        while (xSemaphoreTake(done_, pdMS_TO_TICKS(20)) != pdTRUE) {
            if ((err = Check()) != ESP_OK) {
                if (err == ESP_ERR_TIMEOUT) {
                    ESP_LOGE(kTag, "operation=capture stage=wait_frame code=%d transactions=%u received=%u expected=%u",
                             int(err), requests_.load(), unsigned(received_), unsigned(kFrameBytes));
                }
                return err;
            }
        }
        err = Check();
        if (err != ESP_OK) {
            return err;
        }
        err = esp_cam_ctlr_stop(controller_);
        if (err != ESP_OK) {
            return err;
        }
        started_ = false;
        err = esp_cam_ctlr_disable(controller_);
        if (err != ESP_OK) {
            return LogStep("capture disable", err);
        }
        enabled_ = false;
        err = Write(0xf2, 0);
        if (err != ESP_OK) {
            return err;
        }
        warmup_ = 0;
        ESP_LOGD(kTag, "captured %ux%u RGB565X, %u bytes", kWidth, kHeight, unsigned(received_));
        return received_ == kFrameBytes ? ESP_OK : ESP_ERR_INVALID_SIZE;
    }

    const uint8_t* Frame() const {
        return frame_;
    }

    uint8_t* TakeFrame() {
        return std::exchange(frame_, nullptr);
    }

private:
    esp_err_t InitController() {
        esp_cam_ctlr_dvp_pin_config_t pins{};
        pins.data_width = CAM_CTLR_DATA_WIDTH_8;
        for (int i = 0; i < ESP_CAM_CTLR_DVP_DATA_SIG_NUM; ++i) {
            pins.data_io[i] = i < 8 ? gpio_num_t(int(CAM_PIN_D0) + i) : GPIO_NUM_NC;
        }
        pins.pclk_io = CAM_PIN_PCLK;
        pins.vsync_io = CAM_PIN_VSYNC;
        pins.de_io = CAM_PIN_HREF;
        pins.xclk_io = CAM_PIN_MCLK;
        esp_cam_ctlr_dvp_config_t config{};
        config.clk_src = CAM_CLK_SRC_DEFAULT;
        config.h_res = kWidth;
        config.v_res = kHeight;
        config.input_data_color_type = CAM_CTLR_COLOR_RGB565;
        config.output_data_color_type = CAM_CTLR_COLOR_RGB565;
        config.cam_data_width = 8;
        config.external_xtal = false;
        config.xclk_freq = CAM_MCLK_HZ;
        config.dma_burst_size = 64;
        config.pin = &pins;
        // Leave byte_swap disabled: preserve the sensor's RGB565_BE byte order.

        const size_t free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (free < kControllerInternalBudgetBytes) {
            ESP_LOGW(kTag, "operation=prepare stage=controller result=no_memory free=%u required=%u",
                     unsigned(free), unsigned(kControllerInternalBudgetBytes));
            return ESP_ERR_NO_MEM;
        }
        const esp_err_t error = esp_cam_new_dvp_ctlr(&config, &controller_);
        return error;
    }

    static bool IRAM_ATTR NextFrame(esp_cam_ctlr_handle_t, esp_cam_ctlr_trans_t* trans, void* arg) {
        auto* self = static_cast<DvpCameraSession*>(arg);
        // The IDF starts the NEXT DMA transaction before delivering FrameDone.
        // Supply our output only once; all warmup/subsequent frames use the
        // driver's backup buffer so the completed photo can never be overwritten.
        if (++self->requests_ == self->warmup_ + 1) {
            trans->buffer = self->frame_;
            trans->buflen = kFrameBytes;
        }
        return false;
    }

    static bool IRAM_ATTR FrameDone(esp_cam_ctlr_handle_t, esp_cam_ctlr_trans_t* trans, void* arg) {
        auto* self = static_cast<DvpCameraSession*>(arg);
        if (trans->buffer != self->frame_) {
            return false;
        }
        self->received_ = trans->received_size;
        BaseType_t wake = pdFALSE;
        xSemaphoreGiveFromISR(self->done_, &wake);
        return wake == pdTRUE;
    }

    CaptureRequest request_;
    int64_t deadline_;
    bool stream_on_ = false;
    bool enabled_ = false, started_ = false;
    esp_cam_ctlr_handle_t controller_ = nullptr;
    uint8_t* frame_ = nullptr;
    SemaphoreHandle_t done_ = nullptr;
    StaticSemaphore_t done_storage_{}; // 控制块随会话保存，不再从内部堆动态申请
    std::atomic<unsigned> requests_{0}; // ISR 提交数用于区分无帧和交付超时
    unsigned warmup_ = kWarmupFrames;
    size_t received_ = 0;
};


extern "C" int mos_camera_capture(uint8_t** rgb565) {
    if(!rgb565) return ESP_ERR_INVALID_ARG;
    *rgb565=nullptr;
    if(!mos_epd_camera_lock(3000)) return ESP_ERR_TIMEOUT;
    esp_err_t result;
    {
        DvpCameraSession session(CaptureRequest{});
        DetectInfo info;
        result=session.Prepare(info);
        if(result==ESP_OK) result=session.Grab();
        if(result==ESP_OK) *rgb565=session.TakeFrame();
    }
    mos_epd_camera_unlock();
    ESP_LOGI(kTag,"capture result=%s",esp_err_to_name(result));
    return result;
}
