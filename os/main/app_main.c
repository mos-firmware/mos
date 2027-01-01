/* Mos core entry: board, network (optional), runtime, then the shell. */
#include <stdlib.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "mos_cellular.h"
#include "mos_audio.h"
#include "mos_hal.h"
#include "mos_net.h"
#include "mos_runtime.h"
#include "mos_dictionary.h"
#include "mos_services.h"
#include "mos_shell.h"
#include "mos_starter.h"
#include "mos_usbdisk.h"
#include "mos_firmware.h"

static const char* TAG = "mos";

#if defined(MOS_CELL_SELFTEST)
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
/* Verification-only helper for the phase-1 SIM test: waits until cellular is
 * the active route, makes exactly one HTTPS request, logs the result and exits.
 * Enable by defining MOS_CELL_SELFTEST for the build (see the component
 * README); it is not part of a normal image. */
static void cell_selftest_task(void* arg) {
    (void)arg;
    for (int i = 0; i < 120; ++i) {
        if (mos_net_active_link() == MOS_NET_LINK_CELLULAR) {
            mos_net_status_t st;
            int rc = mos_net_probe("https://example.com/", NULL, 15000, &st);
            ESP_LOGI(TAG, "cell selftest: rc=%d http=%d latency=%dms", rc, st.http_status,
                     (int)st.latency_ms);
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    vTaskDelete(NULL);
}
#endif

#if defined(MOS_APP_AUTOLAUNCH)
/* Verification-only helper: launch one installed app a few seconds after the
 * shell is up, so a launch crash can be reproduced without input (emulator or
 * serial-only). Enable with -DMOS_APP_AUTOLAUNCH=ON. */
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

static void autolaunch_task(void* arg) {
    (void)arg;
    ESP_LOGI(TAG, "autolaunch: armed");
    vTaskDelay(pdMS_TO_TICKS(6000));
    ESP_LOGI(TAG, "autolaunch: opening calculator");
    const bool opened = mos_shell_open_app("calculator");
    ESP_LOGI(TAG, "autolaunch calculator -> %d", opened ? 1 : 0);
    vTaskDelete(NULL);
}
#endif

void app_main(void) {
    ESP_LOGI(TAG, "mos core boot");
    int rc = mos_hal_init();
    if (rc != 0) {
        ESP_LOGE(TAG, "hal init failed: %d", rc);
        return;
    }

    /* Networking is optional: the device is fully usable offline. Wi-Fi
     * credentials come from the secret store, and the cellular data path is
     * only started when this unit has a modem and the persisted net/mode
     * allows it. Both are asynchronous: boot does not wait for a link. */
#if defined(MOS_MINIMAL) || defined(MOS_OFFLINE)
    ESP_LOGI(TAG, "offline profile: radio startup disabled");
#else
    if (mos_net_init() == MOS_NET_OK) {
#ifndef MOS_WIFI_ONLY
        if (mos_cellular_init() != MOS_CELL_OK) {
            ESP_LOGW(TAG, "cellular service unavailable; Wi-Fi only");
        }
#endif
        if (mos_net_start() != MOS_NET_OK) ESP_LOGW(TAG, "network startup unavailable");
    } else {
        ESP_LOGW(TAG, "net init failed; continuing offline");
    }
#endif
#if defined(MOS_CELL_SELFTEST)
    xTaskCreate(cell_selftest_task, "mos_celltest", 8192, NULL, 3, NULL);
#endif

    mos_dictionary_init();
#ifdef MOS_DICTIONARY_AUTOTEST
    mos_dictionary_result_t* definition = NULL;
    const mos_dictionary_status_t dict_status = mos_dictionary_lookup("dog", &definition);
    const bool dict_ok = dict_status == MOS_DICTIONARY_OK && definition &&
        definition->fell_back && definition->meaning_count > 0 &&
        definition->meanings[0].definition_count > 0 &&
        definition->meanings[0].definitions[0].text[0] != '\0';
    ESP_LOGI(TAG, "dictionary_seed=%s", dict_ok ? "PASS" : "FAIL");
    mos_dictionary_result_free(definition);
#endif
    mos_svc_init();

    /* Audio is optional too: the service owns the BLE audio chip's UART and
     * I2S, brings the chip to local mode in the background and is idle until
     * something plays. A missing chip does not stop the shell. */
#ifndef MOS_MINIMAL
    if (mos_audio_init() != MOS_AUDIO_OK) {
        ESP_LOGW(TAG, "audio service unavailable");
    }
#endif

    rc = mos_runtime_init();
    if (rc != 0) {
        ESP_LOGE(TAG, "runtime init failed: %d", rc);
    }

    /* First boot of a fresh device: install the packages shipped in the image
     * so the home is not an empty grid. No-op when apps already exist. */
    mos_starter_install();

    /* USB disk mode (W35): builds the request queue and, in a bring-up build,
     * the autotest task. Idle until the Settings row (or the autotest) asks for
     * the card. Must run before the shell so an early request cannot race. */
    mos_usbdisk_init();
    mos_firmware_init();

    mos_shell_start();
    ESP_LOGI(TAG, "shell started");
#if defined(MOS_TEST_BOOT_CRASH)
    /* Rollback test build (os/CMakeLists.txt MOS_TEST_BOOT_CRASH). */
    vTaskDelay(pdMS_TO_TICKS(8000));
    ESP_LOGE(TAG, "MOS_TEST_BOOT_CRASH: crashing on purpose");
    abort();
#endif
#if defined(MOS_APP_AUTOLAUNCH)
    if (xTaskCreate(autolaunch_task, "mos_autolaunch", 4096, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "autolaunch task creation failed");
    }
#endif
}
