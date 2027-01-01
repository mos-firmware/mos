#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "mos_hash.h"
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_NVS_NOT_FOUND 1
#define ESP_ERR_NVS_NOT_ENOUGH_SPACE 2
#define NVS_READONLY 0
#define NVS_READWRITE 1
typedef int nvs_handle_t;
esp_err_t nvs_open(const char*, int, nvs_handle_t*);
esp_err_t nvs_set_blob(nvs_handle_t, const char*, const void*, size_t);
esp_err_t nvs_get_blob(nvs_handle_t, const char*, void*, size_t*);
esp_err_t nvs_commit(nvs_handle_t);
esp_err_t nvs_erase_key(nvs_handle_t, const char*);
const char* esp_err_to_name(esp_err_t);
void nvs_close(nvs_handle_t);
typedef struct { uint32_t address, size, subtype; } esp_partition_t;
typedef intptr_t esp_partition_iterator_t;
#define ESP_PARTITION_TYPE_APP 0
#define ESP_PARTITION_TYPE_DATA 1
#define ESP_PARTITION_SUBTYPE_ANY 0xff
#define ESP_PARTITION_SUBTYPE_APP_FACTORY 0x00
#define ESP_PARTITION_SUBTYPE_DATA_OTA 0x00
#define ESP_PARTITION_SUBTYPE_APP_OTA_MIN 0x10
#define ESP_PARTITION_SUBTYPE_APP_OTA_MAX 0x20
const esp_partition_t* esp_ota_get_running_partition(void);
const esp_partition_t* esp_ota_get_boot_partition(void);
esp_partition_iterator_t esp_partition_find(int, int, const char*);
esp_partition_iterator_t esp_partition_next(esp_partition_iterator_t);
const esp_partition_t* esp_partition_get(esp_partition_iterator_t);
void esp_partition_iterator_release(esp_partition_iterator_t);
const esp_partition_t* esp_partition_find_first(int, int, const char*);
esp_err_t esp_partition_read(const esp_partition_t*, size_t, void*, size_t);
esp_err_t esp_partition_write(const esp_partition_t*, size_t, const void*, size_t);
esp_err_t esp_partition_erase_range(const esp_partition_t*, size_t, size_t);
esp_err_t esp_ota_set_boot_partition(const esp_partition_t*);
void esp_restart(void);
typedef int esp_ota_img_states_t;
#define ESP_OTA_IMG_PENDING_VERIFY 1
esp_err_t esp_ota_get_state_partition(const esp_partition_t*, esp_ota_img_states_t*);
esp_err_t esp_ota_mark_app_valid_cancel_rollback(void);
typedef struct {uint32_t offset, size;} esp_partition_pos_t;
typedef struct { uint32_t image_len; } esp_image_metadata_t;
#define ESP_IMAGE_VERIFY 0
#define ESP_IMAGE_VERIFY_SILENT 1
typedef struct { uint8_t app_elf_sha256[32]; } esp_app_desc_t;
const esp_app_desc_t* esp_app_get_description(void);
esp_err_t esp_image_verify(int, const esp_partition_pos_t*, esp_image_metadata_t*);
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(p) ((void)(p))
#define portEXIT_CRITICAL(p) ((void)(p))
#define pdPASS 1
int xTaskCreate(void (*fn)(void*), const char*, int, void*, int, void*);
void vTaskDelay(int);
#define pdMS_TO_TICKS(ms) (ms)
void vTaskDelete(void*);
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_LOGE(tag, ...) ((void)(tag))
typedef mos_sha256_t* psa_hash_operation_t;
#define PSA_HASH_OPERATION_INIT NULL
#define PSA_SUCCESS 0
#define PSA_ALG_SHA_256 0
static inline int psa_crypto_init(void) { return 0; }
static inline int psa_hash_setup(psa_hash_operation_t* op, int alg) {
    (void)alg;
    *op = mos_sha256_new();
    return *op ? 0 : -1;
}
static inline int psa_hash_update(psa_hash_operation_t* op, const void* p, size_t n) {
    mos_sha256_update(*op, p, n); return 0;
}
static inline int psa_hash_finish(psa_hash_operation_t* op, uint8_t* out, size_t cap, size_t* n) {
    (void)cap;
    mos_sha256_final(*op, out); *n = 32; return 0;
}
static inline void psa_hash_abort(psa_hash_operation_t* op) { mos_sha256_free(*op); *op = NULL; }
