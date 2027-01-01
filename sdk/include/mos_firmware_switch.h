#pragma once
/* Standalone firmware contract; this is NOT the .mospkg ABI.
 * In exactly one C/C++ translation unit:
 * MOS_FIRMWARE_APP("crosspoint", "CrossPoint", "metalio_eink4_plus");
 * Call mos_fw_switch_begin() at boot to retain the descriptor. Add a Home
 * entry when mos_fw_host_present(); call mos_fw_return_home() from that entry.
 * Every OTA/SD/USB updater must refuse when !mos_fw_self_update_allowed().
 * Device token is exact, comma-separated. Port code still owns board support.
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define MOS_FW_MARKER_OFFSET 0x120u
#define MOS_FW_HOST_ID "mos"
#define MOS_FW_DEVICE "metalio_eink4_plus"
typedef struct {
    char magic[8];
    uint16_t format, flags;
    uint32_t reserved;
    char id[24], name[32], devices[64];
} mos_fw_marker_t;
#ifdef __cplusplus
static_assert(sizeof(mos_fw_marker_t) == 136, "firmware marker layout");
#define MOS_FW_EXTERN extern "C"
#else
_Static_assert(sizeof(mos_fw_marker_t) == 136, "firmware marker layout");
#define MOS_FW_EXTERN extern
#endif

/* Uses a distinct magic so an existing MicroSlate reader with no mOS return
 * hook cannot accidentally pass installation. Wire layout follows MSSWITCH. */
#define MOS_FIRMWARE_APP(ID, NAME, DEVICES) \
    MOS_FW_EXTERN const mos_fw_marker_t mos_firmware_marker; \
    __attribute__((section(".rodata_custom_desc"), used)) \
    const mos_fw_marker_t mos_firmware_marker = { \
        {'M','O','S','W','I','T','C','H'}, 1, 0, 0, ID, NAME, DEVICES }

static inline bool mos_fw_marker_valid(const mos_fw_marker_t* m) {
    return !memcmp(m->magic, "MOSWITCH", 8) && m->format == 1 &&
        !m->flags && !m->reserved && m->id[0] && m->name[0] &&
        memchr(m->id, 0, sizeof(m->id)) &&
        memchr(m->name, 0, sizeof(m->name)) &&
        memchr(m->devices, 0, sizeof(m->devices));
}
static inline bool mos_fw_device_matches(const mos_fw_marker_t* m, const char* device) {
    if (!mos_fw_marker_valid(m)) return false;
    const size_t n = strlen(device);
    for (const char* p = m->devices; *p;) {
        const char* end = strchr(p, ',');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len == n && !memcmp(p, device, n)) return true;
        if (!end) break;
        p = end + 1;
    }
    return false;
}

#ifdef ESP_PLATFORM
#include <esp_ota_ops.h>
#include <esp_system.h>
MOS_FW_EXTERN const mos_fw_marker_t mos_firmware_marker;
static inline bool mos_fw_switch_begin(void) {
    const mos_fw_marker_t* m = &mos_firmware_marker;
    __asm__ __volatile__("" : : "r"(m) : "memory");
    return mos_fw_marker_valid(m);
}
static inline const esp_partition_t* mos_fw_other_slot(void) {
    const esp_partition_t* run = esp_ota_get_running_partition();
    const esp_partition_t* other = NULL;
    unsigned count = 0;
    esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_APP,
                                                    ESP_PARTITION_SUBTYPE_ANY, NULL);
    for (; it; it = esp_partition_next(it)) {
        const esp_partition_t* p = esp_partition_get(it);
        if (p->subtype < ESP_PARTITION_SUBTYPE_APP_OTA_MIN ||
            p->subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_MAX) continue;
        ++count;
        if (run && p->address != run->address) other = p;
    }
    return count == 2 ? other : NULL;
}
static inline bool mos_fw_read_marker(const esp_partition_t* p, mos_fw_marker_t* m) {
    uint8_t magic;
    return p && esp_partition_read(p, 0, &magic, 1) == ESP_OK && magic == 0xe9 &&
        esp_partition_read(p, MOS_FW_MARKER_OFFSET, m, sizeof(*m)) == ESP_OK &&
        mos_fw_marker_valid(m);
}
/* Two OTA slots (peer profile) or three (reader + writer + mOS): mOS is whichever
 * other OTA slot carries its marker. A factory-slot recovery app is not an OTA
 * slot and is never a return target. */
static inline const esp_partition_t* mos_fw_host_slot(void) {
    const esp_partition_t* run = esp_ota_get_running_partition();
    const esp_partition_t* host = NULL;
    unsigned count = 0;
    esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_APP,
                                                    ESP_PARTITION_SUBTYPE_ANY, NULL);
    for (; it; it = esp_partition_next(it)) {
        const esp_partition_t* p = esp_partition_get(it);
        if (p->subtype < ESP_PARTITION_SUBTYPE_APP_OTA_MIN ||
            p->subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_MAX) continue;
        ++count;
        mos_fw_marker_t m;
        if (!host && run && p->address != run->address && mos_fw_read_marker(p, &m) &&
            !strcmp(m.id, MOS_FW_HOST_ID) && mos_fw_device_matches(&m, MOS_FW_DEVICE))
            host = p;
    }
    return count == 2 || count == 3 ? host : NULL;
}
static inline bool mos_fw_host_present(void) { return mos_fw_host_slot() != NULL; }
static inline bool mos_fw_self_update_allowed(void) { return !mos_fw_host_present(); }
/* Caller first finishes its own writes and shuts down its UI/storage. */
static inline bool mos_fw_return_home(void) {
    const esp_partition_t* host = mos_fw_host_slot();
    if (!host || esp_ota_set_boot_partition(host) != ESP_OK) return false;
    esp_restart();
    return true;
}
#else
static inline bool mos_fw_switch_begin(void) { return true; }
static inline bool mos_fw_host_present(void) { return false; }
static inline bool mos_fw_self_update_allowed(void) { return true; }
static inline bool mos_fw_return_home(void) { return false; }
#endif
