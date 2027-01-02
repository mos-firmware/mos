#include "mos_firmware.h"
#include <string.h>

#ifndef MOS_FIRMWARE_HOST
void mos_firmware_init(void) {}
void mos_firmware_boot_ready(void) {}
bool mos_firmware_busy(void) { return false; }
void mos_firmware_status(mos_firmware_status_t* out) { memset(out, 0, sizeof(*out)); }
bool mos_firmware_start(mos_firmware_action_t action, const char* name) {
    (void)action; (void)name; return false;
}
int mos_firmware_sources(char names[][96], int cap) { (void)names; (void)cap; return 0; }
int mos_firmware_roles(void) { return 0; }
void mos_firmware_role_status(mos_firmware_role_t role, mos_firmware_status_t* out) {
    (void)role; memset(out, 0, sizeof(*out));
}
bool mos_firmware_role_start(mos_firmware_role_t role, mos_firmware_action_t action, const char* name) {
    (void)role; (void)action; (void)name; return false;
}
void mos_firmware_confirm_boot(void) {}
bool mos_firmware_take_rollback_notice(void) { return false; }
#else
#include "firmware_core.h"
#include "firmware_layout.h"
#include "mos_fileshare.h"
#include "mos_hal.h"
#include "mos_runtime.h"
#include "mos_services.h"
#include "mos_usbdisk.h"
#include <dirent.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <esp_app_desc.h>
#include <esp_image_format.h>
#include <esp_log.h>
#include <nvs.h>
#include <psa/crypto.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

MOS_FIRMWARE_APP(MOS_FW_HOST_ID, "mOS", MOS_FW_DEVICE);
#ifndef MOS_FW_SD_ROOT
#define MOS_FW_SD_ROOT "/sdcard"
#endif
#define SOURCE_DIR MOS_FW_SD_ROOT "/firmwares"
#define CACHE_DIR MOS_FW_SD_ROOT "/metalio/e-ink/firmwares"
#define FW_HANDOFF_MS 3000 /* time for the shell to draw before recovery takes over */
/* Rollback after a Wi-Fi mOS update. Before handing off, mOS saves a copy of
 * itself to the SD cache and records a trial. Each start of a different build
 * counts one attempt; the shell accepts it (mos_firmware_confirm_boot) once it
 * has run 30 s past start-up. The start after FW_TRIAL_TRIES unaccepted ones
 * asks the recovery app to write the saved copy back. Covers crashes after
 * mos_firmware_init() runs (about 3 s into a start), not earlier ones. */
#define FW_TRIAL_KEY "trial"
#define FW_TRIAL_TRIES 3
enum { TRIAL_NONE, TRIAL_RUNNING, TRIAL_ROLLED_BACK };
typedef struct {
    uint32_t format, state, attempts, prev_size;
    uint8_t prev_hash[32]; /* SD cache copy of the build to put back */
    uint8_t prev_elf[32];  /* that build's ELF hash, to recognise it running */
} fw_trial_t;
static bool s_trial_active, s_rolled_back;
enum { PENDING_NONE, PENDING_INSTALL, PENDING_UPDATE };
typedef struct {
    uint32_t format, pending, origin;
    fw_image_t image;
    uint8_t host_hash[32];
    uint32_t host_size;
    char source[96];
} journal_t;
/* One journal and one slot per role (reader, writer). The peer profile has only
 * the reader role. s_role is the role the single active worker owns; it changes
 * only while s_busy is held. */
static journal_t s_journals[FW_MAX_ROLES];
static unsigned s_role;
#define s_journal (s_journals[s_role])
static const char* const JOURNAL_KEY[FW_MAX_ROLES] = { "journal", "journal_w" };
static fw_layout_t s_fwl;
static const esp_partition_t* s_slot[FW_MAX_ROLES];
static mos_firmware_status_t s_status;     /* action-wide: stage, message, progress */
static mos_firmware_status_t s_info[FW_MAX_ROLES]; /* per-role image fields */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static atomic_bool s_busy;
static bool s_layout, s_ready, s_store_ok;
static mos_firmware_action_t s_action;
static char s_source[96];
static const char* TAG = "firmware";
static uint32_t s_write_size;
static uint32_t s_inspect_size;
static const char* s_read_stage;
static uint32_t s_read_total, s_read_done;
static unsigned s_progress_start, s_progress_end, s_write_start;
static bool s_writing;

static void progress_range(unsigned start, unsigned end) {
    s_progress_start = start;
    s_progress_end = end;
}
static unsigned overall_progress(void) {
    portENTER_CRITICAL(&s_lock);
    unsigned value = s_status.percent;
    portEXIT_CRITICAL(&s_lock);
    return value;
}
static void write_range(unsigned start, unsigned end) {
    if (s_writing) progress_range(s_write_start + (95 - s_write_start) * start / 100,
                                 s_write_start + (95 - s_write_start) * end / 100);
}
static void progress_complete(void) {
    portENTER_CRITICAL(&s_lock);
    s_status.percent = 100;
    portEXIT_CRITICAL(&s_lock);
}

/* Publish only 5% steps. The UI can coalesce these into quiet e-ink redraws. */
static void progress(const char* stage, uint32_t done, uint32_t total) {
    if (!atomic_load(&s_busy)) return;
    if (done > total) done = total;
    unsigned percent = s_progress_start + (total ? (uint64_t)(s_progress_end - s_progress_start) * done / total : 0);
    if (percent > 99) percent = 99;
    portENTER_CRITICAL(&s_lock);
    bool changed = strcmp(s_status.stage, stage) || s_status.total != total ||
        !total || (uint64_t)done * 20 / total != (uint64_t)s_status.completed * 20 / total;
    if (changed) {
        snprintf(s_status.stage, sizeof(s_status.stage), "%s", stage);
        s_status.completed = done;
        s_status.total = total;
    }
    if (percent > s_status.percent) s_status.percent = percent;
    portEXIT_CRITICAL(&s_lock);
    if (changed) ESP_LOGI(TAG, "%s: %lu/%lu bytes", stage, (unsigned long)done, (unsigned long)total);
}
static void read_progress_begin(const char* stage, uint32_t total) {
    s_read_stage = stage;
    s_read_total = total;
    s_read_done = 0;
    progress(stage, 0, total);
}
static void read_progress(uint32_t offset, size_t n) {
    if (s_read_stage && offset + n > s_read_done) {
        s_read_done = offset + n;
        progress(s_read_stage, s_read_done, s_read_total);
    }
}

static bool file_read(void* ctx, uint32_t offset, void* out, size_t n) {
    FILE* f = ctx;
    if (!(offset & 0xffff)) vTaskDelay(1);
    bool ok = (ftell(f) == (long)offset || fseek(f, (long)offset, SEEK_SET) == 0) && fread(out, 1, n, f) == n;
    if (ok) read_progress(offset, n);
    return ok;
}
static bool flash_read(void* ctx, uint32_t offset, void* out, size_t n) {
    if (!mos_hal_panel_io_lock(5000)) return false;
    bool ok = esp_partition_read(ctx, offset, out, n) == ESP_OK;
    mos_hal_panel_io_unlock();
    if (ok) read_progress(offset, n);
    return ok;
}
static bool digest(fw_read_fn read, void* ctx, uint32_t length, uint8_t out[32]) {
    read_progress_begin(read == file_read ?
        (length == s_inspect_size ? "Verifying SD image" : "Checking SD image hash") :
        (length == s_inspect_size ? "Verifying flash image" : "Checking flash image hash"), length);
    psa_hash_operation_t hash = PSA_HASH_OPERATION_INIT;
    uint8_t buf[1024];
    size_t produced = 0;
    bool ok = psa_crypto_init() == PSA_SUCCESS &&
        psa_hash_setup(&hash, PSA_ALG_SHA_256) == PSA_SUCCESS;
    for (uint32_t pos = 0; ok && pos < length;) {
        size_t n = length - pos;
        if (n > sizeof(buf)) n = sizeof(buf);
        ok = read(ctx, pos, buf, n) && psa_hash_update(&hash, buf, n) == PSA_SUCCESS;
        pos += n;
        if (ok) read_progress(pos - n, n);
    }
    if (ok) ok = psa_hash_finish(&hash, out, 32, &produced) == PSA_SUCCESS && produced == 32;
    psa_hash_abort(&hash);
    return ok;
}
/* Capacity of the active role's slot. An unrecognized table still validates
 * images against the peer size so the host-side --inspect tool works; writes stay
 * disabled by s_layout. */
static uint32_t slot_cap(void) {
    return s_fwl.kind == FW_LAYOUT_NONE ? FW_PEER_SLOT : s_fwl.slot[s_role].size;
}
static uint32_t host_cap(void) { return s_fwl.kind == FW_LAYOUT_TRIPLE ? FW_TRIPLE_MOS : FW_PEER_SLOT; }
static const esp_partition_t* role_slot(void) { return s_slot[s_role]; }
static bool flash_erase(void* ctx, uint32_t offset, size_t n) {
    write_range(10, 50);
    s_read_stage = NULL;
    progress("Erasing firmware slot", offset, slot_cap());
    if (!mos_hal_panel_io_lock(5000)) return false;
    bool ok = esp_partition_erase_range(ctx, offset, n) == ESP_OK;
    mos_hal_panel_io_unlock();
    if (ok) progress("Erasing firmware slot", offset + n, slot_cap());
    vTaskDelay(1); /* allow IDLE/watchdog during long erases */
    return ok;
}
static bool flash_write(void* ctx, uint32_t offset, const void* data, size_t n) {
    write_range(offset ? 50 : 85, offset ? 85 : 87);
    s_read_stage = NULL;
    const char* stage = offset ? "Writing firmware" : "Writing boot header";
    uint32_t total = offset ? s_write_size - FW_SECTOR : FW_SECTOR;
    progress(stage, offset ? offset - FW_SECTOR : 0, total);
    if (!mos_hal_panel_io_lock(5000)) return false;
    bool ok = esp_partition_write(ctx, offset, data, n) == ESP_OK;
    mos_hal_panel_io_unlock();
    if (ok) progress(stage, (offset ? offset - FW_SECTOR : 0) + n, total);
    if (!offset) write_range(87, 97); /* next operation hashes the readback */
    vTaskDelay(1);
    return ok;
}
static bool flash_verify(void* ctx) {
    write_range(97, 100);
    s_read_stage = NULL;
    progress("Checking boot compatibility", 0, 0);
    const esp_partition_t* p = ctx;
    esp_partition_pos_t pos = { .offset = p->address, .size = p->size };
    esp_image_metadata_t meta;
    if (!mos_hal_panel_io_lock(5000)) return false;
    bool ok = esp_image_verify(ESP_IMAGE_VERIFY, &pos, &meta) == ESP_OK;
    mos_hal_panel_io_unlock();
    return ok;
}
static bool select_slot(void) {
    progress_range(95, 99);
    progress("Selecting firmware for restart", 0, 0);
    if (!role_slot() || !mos_hal_panel_io_lock(5000)) return false;
    bool ok = esp_ota_set_boot_partition(role_slot()) == ESP_OK;
    mos_hal_panel_io_unlock();
    return ok;
}
/* The 16 KB NVS is nearly full on boards that ran the original vendor firmware. These
 * keys were written only by that firmware: no mOS or peer code (CrossPoint,
 * MicroSlate, XType) reads or writes them, and only a vendor rollback recreates
 * them, with defaults. Other keys in the same namespaces (MicroSlate's ble_kb
 * kb_N_* and ui_prefs writeMode, its reader id/tag/reinst) stay. Deleted one key at a time, never by erasing a
 * namespace. Runs only after a journal write failed for lack of space. */
static const struct { const char* ns; const char* key; } VENDOR_DEAD_KEYS[] = {
    {"ui_prefs", "url"}, {"ui_prefs", "token"},
    {"ble_kb", "day"}, {"ble_kb", "text"}, {"ble_kb", "icon"}, {"ble_kb", "lunar"},
    {"chat_cloud", "provider"}, {"chat_cloud", "yx_tts"},
    {"wallpaper", "shutdown"}, {"wallpaper", "standby"}, {"wallpaper", "reading"},
    {"wallpaper", "off_overlay"}, {"wallpaper", "stb_overlay"},
    {"pager", "enabled"}, {"pager", "devices"},
    {"xtype", "cell_enabled"}, {"ota", "skip_ver"},
    /* The stock reader and its screen tuning: about 60 of the 378 entries. */
    {"reader", "font"}, {"reader", "font_size"}, {"reader", "spacing"}, {"reader", "para_gap"},
    {"reader", "margin"}, {"reader", "para_px"}, {"reader", "letter_px"}, {"reader", "line_px"},
    {"reader", "margin_px"}, {"reader", "margin_top"}, {"reader", "margin_bottom"}, {"reader", "margin_left"},
    {"reader", "margin_right"}, {"reader", "indent_ch"}, {"reader", "aa"}, {"reader", "aa_strength"},
    {"reader", "underline"}, {"reader", "ul_offset"}, {"reader", "writing_mode"}, {"reader", "text_dir"},
    {"reader", "text_align"}, {"reader", "orient"}, {"reader", "inline_images"}, {"reader", "background"},
    {"reader", "foot_msk"}, {"reader", "foot_layout"}, {"reader", "foot_positions"}, {"reader", "hide_prog"},
    {"reader", "page_turn"}, {"reader", "auto_turn_s"}, {"reader", "shake_turn"}, {"reader", "shake_level5"},
    {"reader", "tap_zones"}, {"reader", "shelf_view"}, {"reader", "shelf_pct"}, {"reader", "rec0"},
    {"reader", "rec1"}, {"reader", "rec2"}, {"reader", "rec3"}, {"reader", "hs_sec"}, {"reader", "hs_fin"},
    {"reader", "hs_ok"}, {"reader", "hs_days"}, {"screen", "full_refresh_n"}, {"screen", "refresh_profile"},
    {"screen", "page_effect"}, {"screen", "black_depth"}, {"screen", "offset_top"},
    {"screen", "offset_bottom"}, {"screen", "offset_left"}, {"screen", "offset_right"},
    {"screen", "off_def_top"}, {"screen", "off_def_bottom"}, {"screen", "off_def_left"},
    {"screen", "off_def_right"},
};
static unsigned reclaim_vendor_nvs(void) {
    unsigned removed = 0;
    if (!mos_hal_panel_io_lock(5000)) return 0;
    for (size_t i = 0; i < sizeof(VENDOR_DEAD_KEYS) / sizeof(VENDOR_DEAD_KEYS[0]); ++i) {
        nvs_handle_t h;
        /* READONLY first: READWRITE would create a missing namespace and spend an entry. */
        if (nvs_open(VENDOR_DEAD_KEYS[i].ns, NVS_READONLY, &h) != ESP_OK) continue;
        nvs_close(h);
        if (nvs_open(VENDOR_DEAD_KEYS[i].ns, NVS_READWRITE, &h) != ESP_OK) continue;
        if (nvs_erase_key(h, VENDOR_DEAD_KEYS[i].key) == ESP_OK && nvs_commit(h) == ESP_OK) ++removed;
        nvs_close(h);
    }
    mos_hal_panel_io_unlock();
    ESP_LOGW(TAG, "NVS full: removed %u vendor-only keys", removed);
    return removed;
}
static bool save(const journal_t* j) {
    progress("Saving recovery journal", 0, 0);
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("mos_fw", NVS_READWRITE, &nvs);
    if (err != ESP_OK) { ESP_LOGE(TAG, "journal: nvs_open: %s", esp_err_to_name(err)); return false; }
    if (!mos_hal_panel_io_lock(5000)) { ESP_LOGE(TAG, "journal: panel io lock timed out"); nvs_close(nvs); return false; }
    err = nvs_set_blob(nvs, JOURNAL_KEY[s_role], j, sizeof(*j));
    if (err == ESP_ERR_NVS_NOT_ENOUGH_SPACE) {
        mos_hal_panel_io_unlock();
        if (reclaim_vendor_nvs()) {
            if (!mos_hal_panel_io_lock(5000)) { nvs_close(nvs); return false; }
            err = nvs_set_blob(nvs, JOURNAL_KEY[s_role], j, sizeof(*j));
        } else if (!mos_hal_panel_io_lock(5000)) { nvs_close(nvs); return false; }
    }
    if (err != ESP_OK) ESP_LOGE(TAG, "journal: nvs_set_blob(%u B): %s", (unsigned)sizeof(*j), esp_err_to_name(err));
    else if ((err = nvs_commit(nvs)) != ESP_OK) ESP_LOGE(TAG, "journal: nvs_commit: %s", esp_err_to_name(err));
    bool ok = err == ESP_OK;
    mos_hal_panel_io_unlock();
    nvs_close(nvs);
    if (ok) s_journal = *j;
    return ok;
}
static void message(const char* text) {
    portENTER_CRITICAL(&s_lock);
    snprintf(s_status.message, sizeof(s_status.message), "%s", text);
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGI(TAG, "%s", text);
}
static bool basename_valid(const char* name) {
    if (!name || !name[0] || name[0] == '.' || strlen(name) >= 96) return false;
    for (const unsigned char* p = (const unsigned char*)name; *p; ++p) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '_' || *p == '-' || *p == '.')) return false;
    }
    size_t n = strlen(name);
    return n > 4 && !strcmp(name + n - 4, ".bin");
}
static void cache_path(const fw_image_t* image, char path[192]) {
    char hex[65];
    for (unsigned i = 0; i < 32; ++i) snprintf(hex + i * 2, 3, "%02x", image->hash[i]);
    snprintf(path, 192, CACHE_DIR "/%s.bin", hex);
}
static bool inspect_file(FILE* f, bool host, fw_image_t* image) {
    if (fseek(f, 0, SEEK_END)) return false;
    long size = ftell(f);
    const uint32_t cap = host ? host_cap() : slot_cap();
    s_inspect_size = size >= 0 && (unsigned long)size <= cap ? (uint32_t)size : 0;
    read_progress_begin("Checking image structure", s_inspect_size);
    return size >= 0 && (unsigned long)size <= cap &&
        fw_inspect(file_read, f, (uint32_t)size, cap, host, digest, image);
}
/* Optional sidecar: tag, byte count, full-file SHA256. Arduino's app descriptor
 * may name its SDK build instead of the reader release. Bind the human tag to
 * the already-verified bytes; it is descriptive metadata, not authentication. */
static bool source_tag(const char* path, fw_image_t* image) {
    char meta[208], tag[33], hash[65], expected[65], extra;
    snprintf(meta, sizeof(meta), "%s.txt", path);
    FILE* f = fopen(meta, "rb");
    if (!f) return errno == ENOENT;
    unsigned long size;
    bool ok = fscanf(f, "%32s %lu %64s %c", tag, &size, hash, &extra) == 3;
    fclose(f);
    if (!ok || size != image->size) return false;
    for (const unsigned char* p = (const unsigned char*)tag; *p; ++p) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
            (*p >= '0' && *p <= '9') || *p == '.' || *p == '_' || *p == '-' || *p == '+')) return false;
    }
    for (unsigned i = 0; i < 32; ++i) snprintf(expected + i * 2, 3, "%02x", image->hash[i]);
    if (strcmp(hash, expected)) return false;
    snprintf(image->version, sizeof(image->version), "%s", tag);
    return true;
}
static bool cache_matches(FILE* f, const fw_image_t* image, bool host) {
    fw_image_t actual;
    return inspect_file(f, host, &actual) && actual.size == image->size &&
        !memcmp(actual.hash, image->hash, 32);
}
static FILE* open_cache(void) {
    char path[192];
    cache_path(&s_journal.image, path);
    FILE* f = fopen(path, "rb");
    if (f && !cache_matches(f, &s_journal.image, false)) { fclose(f); f = NULL; }
    return f;
}
/* Content-addressed copies never overwrite an earlier valid saved firmware.
 * A journal points at a copy only after close, reopen and full verification.
 * host selects mOS images (the recovery app's update source) over firmware. */
static bool cache_copy(fw_read_fn read, void* source, const fw_image_t* image, bool host) {
    char path[192];
    cache_path(image, path);
    FILE* existing = fopen(path, "rb");
    if (existing) {
        bool ok = cache_matches(existing, image, host);
        fclose(existing);
        if (ok) return true;
    }
    if (mkdir(CACHE_DIR, 0775) && errno != EEXIST) return false;
    FILE* out = fopen(CACHE_DIR "/incoming.tmp", "wb");
    if (!out) return false;
    uint8_t buf[1024];
    bool ok = true;
    s_read_stage = NULL;
    progress("Saving recovery copy", 0, image->size);
    for (uint32_t pos = 0; ok && pos < image->size;) {
        size_t n = image->size - pos;
        if (n > sizeof(buf)) n = sizeof(buf);
        ok = read(source, pos, buf, n) && fwrite(buf, 1, n, out) == n;
        pos += n;
        if (ok) progress("Saving recovery copy", pos, image->size);
    }
    progress("Flushing recovery copy to SD", 0, 0);
    if (fflush(out) || fsync(fileno(out))) ok = false;
    if (fclose(out)) ok = false;
    if (!ok) return false;
    out = fopen(CACHE_DIR "/incoming.tmp", "rb");
    ok = out && cache_matches(out, image, host);
    if (out) fclose(out);
    if (!ok) return false;
    /* A damaged saved copy must not prevent reinstalling the original source.
     * Keep the damaged bytes aside; never overwrite a verified saved image. */
    struct stat st;
    if (stat(path, &st) == 0) {
        char damaged[224];
        bool moved = false;
        for (unsigned i = 0; i < 100 && !moved; ++i) {
            snprintf(damaged, sizeof(damaged), "%s.damaged-%u", path, i);
            if (stat(damaged, &st) != 0 && errno == ENOENT) moved = rename(path, damaged) == 0;
        }
        if (!moved) return false;
    }
    return rename(CACHE_DIR "/incoming.tmp", path) == 0;
}
static bool cache_source(FILE* source, const fw_image_t* image, bool host) {
    return cache_copy(file_read, source, image, host);
}
static bool installed(void) {
    const esp_partition_t* other = role_slot();
    fw_image_t actual;
    s_inspect_size = s_journal.image.size;
    read_progress_begin("Checking installed image", s_inspect_size);
    return other && s_journal.image.size &&
        fw_inspect(flash_read, (void*)other, s_journal.image.size, slot_cap(), false, digest, &actual) &&
        !memcmp(actual.hash, s_journal.image.hash, 32) && flash_verify((void*)other);
}
/* Refreshes one role's published fields; s_role is borrowed for the call. */
static void refresh_role(unsigned role) {
    const unsigned saved_role = s_role;
    s_role = role;
    const esp_partition_t* p = role_slot();
    bool valid = s_layout && role < s_fwl.roles && installed();
    portENTER_CRITICAL(&s_lock);
    mos_firmware_status_t* info = &s_info[role];
    info->enabled = s_layout && role < s_fwl.roles && s_store_ok;
    info->installed = valid;
    info->pending = s_journal.pending != PENDING_NONE;
    info->size = s_journal.image.size;
    info->slot = p ? p->address : 0;
    snprintf(info->name, sizeof(info->name), "%s", s_journal.image.marker.name);
    snprintf(info->id, sizeof(info->id), "%s", s_journal.image.marker.id);
    snprintf(info->version, sizeof(info->version), "%s", s_journal.image.version);
    snprintf(info->source, sizeof(info->source), "%s", s_journal.source);
    portEXIT_CRITICAL(&s_lock);
    s_role = saved_role;
}
static void refresh(void) {
    for (unsigned r = 0; r < FW_MAX_ROLES; ++r) refresh_role(r);
}
static bool write_image(FILE* f, const fw_image_t* image) {
    const esp_partition_t* other = role_slot();
    const esp_partition_t* running = esp_ota_get_running_partition();
    if (!s_layout || !s_ready || !other || !running || other->address == running->address ||
        other->size != slot_cap()) return false;
    fw_target_t target = { (void*)other, flash_erase, flash_write, flash_read, flash_verify };
    s_write_size = image->size;
    s_write_start = overall_progress();
    s_writing = true;
    write_range(0, 10);
    bool ok = fw_write(file_read, f, image, slot_cap(), digest, &target);
    s_writing = false;
    return ok;
}
static bool restore_allowed(void) {
    const esp_partition_t* run = esp_ota_get_running_partition();
    if (!run || !s_ready) return false;
    if (s_journal.pending == PENDING_INSTALL) return run->address == s_journal.origin;
    if (s_journal.pending != PENDING_UPDATE || run->address == s_journal.origin) return false;
    uint8_t hash[32];
    return s_journal.host_size >= FW_SECTOR && s_journal.host_size <= run->size &&
        digest(flash_read, (void*)run, s_journal.host_size, hash) &&
        !memcmp(hash, s_journal.host_hash, 32);
}
static bool restore(void) {
    if (!s_journal.image.size || !restore_allowed()) return false;
    bool installing = overall_progress() >= 30;
    progress_range(overall_progress(), installing ? 40 : 15);
    FILE* f = open_cache();
    if (!f) { message("Saved image missing or damaged. Reinsert the original SD card and retry."); return false; }
    progress_range(overall_progress(), installing ? 45 : 20);
    bool ok = installed() || write_image(f, &s_journal.image);
    fclose(f);
    if (ok) {
        journal_t next = s_journal;
        next.pending = PENDING_NONE;
        progress_range(95, 96);
        ok = save(&next);
    }
    message(ok ? "Firmware ready. Saved data kept." : "Reinstall pending. Retry from the original SD card.");
    return ok;
}
/* Reader+writer layout only: an image must declare the id of the role whose
 * slot it is going into. The peer layout (one role) stays permissive. */
static bool role_id_allowed(unsigned role, const char* id) {
    static const char* const reader[] = {"crosspoint", "crossink", NULL};
    static const char* const writer[] = {"microslate", "xtype", "draftling", NULL};
    if (s_fwl.kind != FW_LAYOUT_TRIPLE) return true;
    for (const char* const* p = role == 0 ? reader : writer; *p; ++p)
        if (!strcmp(id, *p)) return true;
    return false;
}
static bool install_source(void) {
    char path[192];
    snprintf(path, sizeof(path), SOURCE_DIR "/%s", s_source);
    FILE* f = fopen(path, "rb");
    fw_image_t image;
    progress_range(0, 10);
    bool ok = f && inspect_file(f, false, &image) && source_tag(path, &image);
    if (ok && !role_id_allowed(s_role, image.marker.id)) {
        fclose(f);
        message(s_role == 0 ? "Not a reader firmware. Choose a reader image. Slot unchanged." :
                              "Not a writer firmware. Choose a writer image. Slot unchanged.");
        return false;
    }
    progress_range(10, 30);
    if (ok) ok = cache_source(f, &image, false);
    if (f) fclose(f);
    if (!ok) { message("Image rejected or SD save failed. Slot unchanged."); return false; }
    journal_t next = { .format = 1, .pending = PENDING_INSTALL,
        .origin = esp_ota_get_running_partition()->address, .image = image };
    snprintf(next.source, sizeof(next.source), "%s", s_source);
    progress_range(30, 31);
    if (!save(&next)) { message("Could not save the install journal. Slot unchanged."); return false; }
    return restore();
}
static bool update_host(void) {
    /* A pending update on the old host can be retried; a pending install must
     * first finish so its saved image is known-good. */
    if (s_journal.pending == PENDING_INSTALL ||
        (s_journal.pending == PENDING_UPDATE && restore_allowed())) {
        message("Finish firmware reinstall before updating mOS."); return false;
    }
    progress_range(0, 15);
    FILE* saved = s_journal.image.size ? open_cache() : NULL;
    if (s_journal.image.size && !saved) {
        message("Restore the saved firmware copy on SD before updating mOS."); return false;
    }
    if (saved) fclose(saved);
    char path[192];
    snprintf(path, sizeof(path), SOURCE_DIR "/%s", s_source);
    FILE* f = fopen(path, "rb");
    fw_image_t image;
    progress_range(15, 30);
    if (!f || !inspect_file(f, true, &image)) {
        if (f) fclose(f);
        message("Not a valid mOS host image for this device."); return false;
    }
    journal_t next = s_journal;
    next.format = 1;
    next.pending = PENDING_UPDATE;
    next.origin = esp_ota_get_running_partition()->address;
    next.host_size = image.size;
    memcpy(next.host_hash, image.hash, 32);
    progress_range(30, 31);
    bool ok = save(&next) && write_image(f, &image);
    fclose(f);
    if (ok) ok = select_slot();
    if (ok) { progress_complete(); esp_restart(); }
    message("mOS update incomplete. Current mOS kept; retry the update.");
    return false;
}
static bool recovery_ready(void) {
    const esp_partition_t* p = esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                                       ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
    mos_fw_marker_t marker;
    return p && fw_part_is((fw_part_t){ p->address, p->size }, 0xf30000, FW_TRIPLE_RECOVERY) &&
        mos_fw_read_marker(p, &marker) && !strcmp(marker.id, MOS_FW_RECOVERY_ID) &&
        mos_fw_device_matches(&marker, MOS_FW_DEVICE);
}
static bool save_hostupd(const fw_hostupd_t* h) {
    progress("Saving update request", 0, 0);
    nvs_handle_t nvs;
    if (nvs_open("mos_fw", NVS_READWRITE, &nvs) != ESP_OK) return false;
    if (!mos_hal_panel_io_lock(5000)) { nvs_close(nvs); return false; }
    bool ok = nvs_set_blob(nvs, FW_HOSTUPD_KEY, h, sizeof(*h)) == ESP_OK && nvs_commit(nvs) == ESP_OK;
    mos_hal_panel_io_unlock();
    nvs_close(nvs);
    return ok;
}
static void running_elf(uint8_t out[32]) {
    memcpy(out, esp_app_get_description()->app_elf_sha256, 32);
}
static bool trial_load(fw_trial_t* t) {
    nvs_handle_t nvs;
    if (nvs_open("mos_fw", NVS_READONLY, &nvs) != ESP_OK) return false;
    size_t n = sizeof(*t);
    bool ok = nvs_get_blob(nvs, FW_TRIAL_KEY, t, &n) == ESP_OK && n == sizeof(*t) && t->format == 1;
    nvs_close(nvs);
    return ok;
}
static bool trial_store(const fw_trial_t* t) {
    nvs_handle_t nvs;
    if (nvs_open("mos_fw", NVS_READWRITE, &nvs) != ESP_OK) return false;
    if (!mos_hal_panel_io_lock(5000)) { nvs_close(nvs); return false; }
    bool ok = nvs_set_blob(nvs, FW_TRIAL_KEY, t, sizeof(*t)) == ESP_OK && nvs_commit(nvs) == ESP_OK;
    mos_hal_panel_io_unlock();
    nvs_close(nvs);
    return ok;
}
/* The running mOS, as it sits in flash, into the SD cache: the copy a failed
 * update is rolled back to. Skips the write when an identical copy is there. */
static bool backup_running(fw_image_t* prev) {
    const esp_partition_t* run = esp_ota_get_running_partition();
    if (!run) return false;
    esp_partition_pos_t pos = { .offset = run->address, .size = run->size };
    esp_image_metadata_t meta;
    memset(&meta, 0, sizeof(meta));
    if (!mos_hal_panel_io_lock(5000)) return false;
    bool ok = esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &meta) == ESP_OK;
    mos_hal_panel_io_unlock();
    if (!ok || meta.image_len == 0 || meta.image_len > host_cap()) return false;
    s_inspect_size = meta.image_len;
    read_progress_begin("Checking current mOS", meta.image_len);
    return fw_inspect(flash_read, (void*)run, meta.image_len, host_cap(), true, digest, prev) &&
        cache_copy(flash_read, (void*)run, prev, true);
}
static bool erase_otadata(void) {
    const esp_partition_t* otadata = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                                             ESP_PARTITION_SUBTYPE_DATA_OTA, NULL);
    if (!otadata || !mos_hal_panel_io_lock(5000)) return false;
    bool ok = esp_partition_erase_range(otadata, 0, otadata->size) == ESP_OK;
    mos_hal_panel_io_unlock();
    return ok;
}
/* Runs early in every start (mos_firmware_init). */
static void trial_boot(void) {
    fw_trial_t t;
    if (!trial_load(&t) || t.state == TRIAL_NONE) return;
    uint8_t elf[32];
    running_elf(elf);
    const bool previous = !memcmp(elf, t.prev_elf, 32);
    if (t.state == TRIAL_ROLLED_BACK || previous) {
        s_rolled_back = t.state == TRIAL_ROLLED_BACK && previous;
        if (s_rolled_back) ESP_LOGW(TAG, "rollback: previous mOS is running again");
        t.state = TRIAL_NONE;
        (void)trial_store(&t);
        return;
    }
    ++t.attempts;
    if (t.attempts <= FW_TRIAL_TRIES) {
        ESP_LOGI(TAG, "rollback: new mOS start %u of %u before it is accepted",
                 (unsigned)t.attempts, FW_TRIAL_TRIES);
        s_trial_active = trial_store(&t);
        return;
    }
    ESP_LOGE(TAG, "rollback: new mOS did not stay up for %u starts; restoring the previous mOS",
             FW_TRIAL_TRIES);
    fw_hostupd_t request = { .format = 1, .size = t.prev_size };
    memcpy(request.hash, t.prev_hash, 32);
    t.state = TRIAL_ROLLED_BACK;
    if (recovery_ready() && trial_store(&t) && save_hostupd(&request) && erase_otadata()) esp_restart();
    ESP_LOGE(TAG, "rollback: could not start the recovery app; keeping this mOS");
}
void mos_firmware_confirm_boot(void) {
    if (!s_trial_active) return;
    s_trial_active = false;
    fw_trial_t t;
    if (!trial_load(&t) || t.state != TRIAL_RUNNING) return;
    t.state = TRIAL_NONE;
    if (trial_store(&t)) ESP_LOGI(TAG, "rollback: new mOS accepted after %u start(s)", (unsigned)t.attempts);
}
bool mos_firmware_take_rollback_notice(void) {
    const bool was = s_rolled_back;
    s_rolled_back = false;
    return was;
}
/* mOS cannot overwrite the slot it is executing from. The verified image is saved
 * on SD, a request is journaled, and otadata is erased so the bootloader starts
 * the factory-slot recovery app, which writes ota_0, reads it back and selects it.
 * If the new image fails there, the recovery app stays in charge; if this path
 * is interrupted before the otadata erase, the current mOS keeps booting. */
static bool update_host_triple(void) {
    for (unsigned r = 0; r < s_fwl.roles; ++r)
        if (s_journals[r].pending) { message("Finish firmware reinstall before updating mOS."); return false; }
    if (!recovery_ready()) { message("mOS update needs the recovery image, which is not installed."); return false; }
    char path[192];
    snprintf(path, sizeof(path), SOURCE_DIR "/%s", s_source);
    FILE* f = fopen(path, "rb");
    fw_image_t image;
    progress_range(0, 30);
    if (!f || !inspect_file(f, true, &image)) {
        if (f) fclose(f);
        message("Not a valid mOS host image for this device."); return false;
    }
    progress_range(30, 60);
    bool ok = cache_source(f, &image, true);
    fclose(f);
    if (!ok) { message("Could not save the mOS image to SD. Current mOS kept."); return false; }
    /* A copy of the running mOS first: if the new one keeps failing to start,
     * trial_boot() puts this one back. No copy, no update. */
    progress_range(60, 80);
    fw_image_t prev;
    if (!backup_running(&prev)) {
        message("Could not save a copy of the current mOS to SD. Current mOS kept.");
        return false;
    }
    fw_trial_t trial = { .format = 1, .state = TRIAL_RUNNING, .prev_size = prev.size };
    memcpy(trial.prev_hash, prev.hash, 32);
    running_elf(trial.prev_elf);
    fw_hostupd_t request = { .format = 1, .size = image.size };
    memcpy(request.hash, image.hash, 32);
    progress_range(80, 90);
    ok = trial_store(&trial) && save_hostupd(&request);
    progress_range(90, 99);
    progress("Starting mOS updater", 0, 0);
    if (ok) ok = erase_otadata();
    if (ok) {
        /* The shell's Software update page sees 100% and draws its hand-off
         * screen; e-ink keeps it on show while the recovery app (no display
         * code) installs. otadata is already erased, so power loss in this
         * pause still lands in recovery with the request. */
        progress_range(99, 99);
        progress(MOS_FIRMWARE_STAGE_HANDOFF, 0, 0);
        vTaskDelay(pdMS_TO_TICKS(FW_HANDOFF_MS));
        progress_complete();
        esp_restart();
    }
    message("mOS update incomplete. Current mOS kept; retry the update.");
    return false;
}
static bool card_local(void) {
    mos_usbdisk_state_t state = mos_usbdisk_state();
    return (state == MOS_USBDISK_STATE_IDLE || state == MOS_USBDISK_STATE_UNSUPPORTED) &&
        mos_usbdisk_wait(0) && mos_hal_sd_ready();
}
static void worker(void* unused) {
    (void)unused;
    mos_svc_keep_awake(true);
    bool success = false;
    bool local_card = card_local();
    if (!local_card || mos_app_running_id() || mos_fileshare_stop() != 0) {
        message("Close apps and Transfer, eject USB, and insert the SD card first.");
    } else {
        switch (s_action) {
        case MOS_FIRMWARE_INSTALL: success = install_source(); break;
        case MOS_FIRMWARE_UPDATE_HOST:
            if (s_fwl.kind == FW_LAYOUT_TRIPLE) (void)update_host_triple();
            else (void)update_host();
            break;
        case MOS_FIRMWARE_RESTORE:
            if (!s_journal.image.size && s_journal.pending == PENDING_UPDATE && restore_allowed()) {
                journal_t next = s_journal;
                next.pending = PENDING_NONE;
                success = save(&next);
                message(success ? "mOS update complete." : "Could not finish the update journal.");
            } else if (!restore_allowed()) message("Reinstall unavailable until the new mOS boots successfully.");
            else success = restore();
            break;
        case MOS_FIRMWARE_REMOVE: {
            /* Keep cache and all firmware data. Erasing just the boot sector
             * uninstalls the image, without deleting files from SD. */
            if (s_journal.pending) { message("Finish the pending update before removal."); break; }
            const esp_partition_t* other = role_slot();
            mos_fw_marker_t marker;
            if (!other || !s_journal.image.size ||
                (mos_fw_read_marker(other, &marker) && !strcmp(marker.id, MOS_FW_HOST_ID))) {
                message("No hosted firmware to remove."); break;
            }
            journal_t empty = { .format = 1 };
            progress_range(0, 90);
            bool ok = flash_erase((void*)other, 0, FW_SECTOR) && save(&empty);
            success = ok;
            message(ok ? "Firmware removed. Saved image and data kept." : "Removal incomplete; retry.");
            break;
        }
        case MOS_FIRMWARE_LAUNCH:
            progress_range(0, 95);
            if (!s_journal.pending && installed() &&
                select_slot()) { progress_complete(); esp_restart(); }
            message("Firmware could not start. Check or reinstall its image.");
            break;
        }
    }
    progress_range(success ? 96 : overall_progress(), success ? 99 : overall_progress());
    refresh_role(s_role);
    if (success) progress_complete();
    mos_svc_keep_awake(false);
    atomic_store(&s_busy, false);
    vTaskDelete(NULL);
}
bool mos_firmware_busy(void) { return atomic_load(&s_busy); }
int mos_firmware_roles(void) { return (int)s_fwl.roles; }
void mos_firmware_role_status(mos_firmware_role_t role, mos_firmware_status_t* out) {
    if ((unsigned)role >= FW_MAX_ROLES) { memset(out, 0, sizeof(*out)); return; }
    portENTER_CRITICAL(&s_lock);
    *out = s_info[role];
    memcpy(out->stage, s_status.stage, sizeof(out->stage));
    memcpy(out->message, s_status.message, sizeof(out->message));
    out->completed = s_status.completed;
    out->total = s_status.total;
    out->percent = s_status.percent;
    portEXIT_CRITICAL(&s_lock);
    out->busy = mos_firmware_busy();
}
void mos_firmware_status(mos_firmware_status_t* out) {
    mos_firmware_role_status(MOS_FIRMWARE_ROLE_READER, out);
}
bool mos_firmware_role_start(mos_firmware_role_t role, mos_firmware_action_t action, const char* name) {
    if (!s_ready || !s_layout || !s_store_ok || (unsigned)role >= s_fwl.roles ||
        action < MOS_FIRMWARE_INSTALL || action > MOS_FIRMWARE_LAUNCH ||
        ((action == MOS_FIRMWARE_INSTALL || action == MOS_FIRMWARE_UPDATE_HOST) && !basename_valid(name)))
        return false;
    bool expected = false;
    if (!atomic_compare_exchange_strong(&s_busy, &expected, true)) return false;
    if (!mos_runtime_prepare_shutdown()) {
        message("Wait for the previous app to finish closing, then retry.");
        atomic_store(&s_busy, false);
        return false;
    }
    s_action = action;
    s_role = (unsigned)role;
    portENTER_CRITICAL(&s_lock);
    s_status.percent = 0;
    portEXIT_CRITICAL(&s_lock);
    progress_range(0, 0);
    snprintf(s_source, sizeof(s_source), "%s", name ? name : "");
    s_read_stage = NULL;
    progress("Preparing firmware operation", 0, 0);
    message("Keep power connected and leave the SD card inserted until finished.");
    if (xTaskCreate(worker, "mos_firmware", 12288, NULL, 3, NULL) != pdPASS) {
        message("Not enough memory to start. Try again after restarting mOS.");
        atomic_store(&s_busy, false);
        return false;
    }
    return true;
}
bool mos_firmware_start(mos_firmware_action_t action, const char* name) {
    return mos_firmware_role_start(MOS_FIRMWARE_ROLE_READER, action, name);
}
int mos_firmware_sources(char names[][96], int cap) {
    if (mos_firmware_busy() || !card_local()) return 0;
    DIR* dir = opendir(SOURCE_DIR);
    if (!dir) return 0;
    int n = 0;
    struct dirent* ent;
    while (n < cap && (ent = readdir(dir))) {
        if (basename_valid(ent->d_name)) snprintf(names[n++], 96, "%.95s", ent->d_name);
    }
    closedir(dir);
    return n;
}
static bool journal_invalid(const journal_t* j, esp_err_t err, size_t n, uint32_t cap) {
    return err != ESP_ERR_NVS_NOT_FOUND &&
        (err != ESP_OK || n != sizeof(*j) || j->format != 1 || j->pending > PENDING_UPDATE ||
         !memchr(j->source, 0, sizeof(j->source)) ||
         !memchr(j->image.version, 0, sizeof(j->image.version)) ||
         (j->image.size && (j->image.size < FW_SECTOR || j->image.size > cap ||
          !mos_fw_device_matches(&j->image.marker, MOS_FW_DEVICE) ||
          !strcmp(j->image.marker.id, MOS_FW_HOST_ID))));
}
/* Classify the partition table; anything unrecognized leaves hosting disabled. */
static void detect_layout(void) {
    const esp_partition_t* run = esp_ota_get_running_partition();
    const esp_partition_t* ota[3] = { NULL, NULL, NULL };
    fw_table_t table;
    memset(&table, 0, sizeof(table));
    memset(&s_fwl, 0, sizeof(s_fwl));
    memset(s_slot, 0, sizeof(s_slot));
    esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, NULL);
    for (; it; it = esp_partition_next(it)) {
        const esp_partition_t* p = esp_partition_get(it);
        if (p->subtype < ESP_PARTITION_SUBTYPE_APP_OTA_MIN ||
            p->subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_MAX) continue;
        ++table.ota_count;
        unsigned index = p->subtype - ESP_PARTITION_SUBTYPE_APP_OTA_MIN;
        if (index < 3) {
            ota[index] = p;
            table.ota[index] = (fw_part_t){ p->address, p->size };
            table.has_ota[index] = true;
        }
    }
    const esp_partition_t* font = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "font_data");
    const esp_partition_t* factory = esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                                             ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
    if (font) { table.has_font = true; table.font = (fw_part_t){ font->address, font->size }; }
    if (factory) { table.has_factory = true; table.factory = (fw_part_t){ factory->address, factory->size }; }
    s_fwl = fw_layout_classify(&table, run ? run->address : 0);
    ESP_LOGI(TAG, "layout %d roles %u: ota %u [%#lx/%#lx %#lx/%#lx %#lx/%#lx] font %d factory %d %#lx/%#lx run %#lx",
             (int)s_fwl.kind, s_fwl.roles, table.ota_count,
             (unsigned long)table.ota[0].address, (unsigned long)table.ota[0].size,
             (unsigned long)table.ota[1].address, (unsigned long)table.ota[1].size,
             (unsigned long)table.ota[2].address, (unsigned long)table.ota[2].size, (int)table.has_font,
             (int)table.has_factory, (unsigned long)table.factory.address, (unsigned long)table.factory.size,
             (unsigned long)(run ? run->address : 0));
    for (unsigned r = 0; r < s_fwl.roles; ++r)
        for (unsigned i = 0; i < 3; ++i)
            if (ota[i] && ota[i]->address == s_fwl.slot[r].address) s_slot[r] = ota[i];
    s_layout = s_fwl.kind != FW_LAYOUT_NONE;
    for (unsigned r = 0; r < s_fwl.roles; ++r) s_layout = s_layout && s_slot[r];
}
void mos_firmware_init(void) {
    mos_fw_switch_begin();
    detect_layout();
    const unsigned roles = s_fwl.roles ? s_fwl.roles : 1;
    for (unsigned r = 0; r < roles; ++r) s_journals[r].format = 1;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("mos_fw", NVS_READWRITE, &nvs);
    s_store_ok = err == ESP_OK;
    if (s_store_ok) {
        for (unsigned r = 0; r < roles; ++r) {
            size_t n = sizeof(journal_t);
            err = nvs_get_blob(nvs, JOURNAL_KEY[r], &s_journals[r], &n);
            const uint32_t cap = s_fwl.kind == FW_LAYOUT_NONE ? FW_PEER_SLOT : s_fwl.slot[r].size;
            if (journal_invalid(&s_journals[r], err, n, cap)) {
                memset(&s_journals[r], 0, sizeof(s_journals[r]));
                s_store_ok = false; /* fail closed, never repair by erasing NVS */
            } else if (s_journals[r].image.size && !role_id_allowed(r, s_journals[r].image.marker.id)) {
                /* Left by the single-slot layout before a migration (e.g. a writer
                 * recorded as the one "reader"). Its slot moved, so it describes
                 * nothing on flash: forget it in RAM; the next install rewrites it. */
                ESP_LOGW(TAG, "stale %s record (%s) ignored", r ? "writer" : "reader",
                         s_journals[r].image.marker.id);
                memset(&s_journals[r], 0, sizeof(s_journals[r]));
                s_journals[r].format = 1;
            }
        }
        nvs_close(nvs);
    }
    if (s_store_ok && s_fwl.kind == FW_LAYOUT_TRIPLE) trial_boot();
    s_role = 0;
    refresh();
    bool pending = false;
    for (unsigned r = 0; r < roles; ++r) pending = pending || s_journals[r].pending;
    message(!s_layout ? "Firmware hosting requires the peer-slot migration." :
            !s_store_ok ? "Firmware journal unreadable. Flash writes disabled." :
            pending ? "Reinstall pending." : "Choose a compatible image from /firmwares on SD.");
}
void mos_firmware_boot_ready(void) {
    if (!s_layout || !s_store_ok) return;
    const esp_partition_t* run = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    /* Even without bootloader rollback, pin the current accepted host before
     * destroying the previous one. */
    const esp_partition_t* boot = esp_ota_get_boot_partition();
    bool need_selection = !boot || boot->address != run->address ||
        esp_ota_get_state_partition(run, &state) != ESP_OK;
    if (need_selection && esp_ota_set_boot_partition(run) != ESP_OK) {
        message("Could not accept current mOS. Previous host preserved."); return;
    }
    /* set_boot_partition can mark even the current slot NEW. Accept AFTER
     * selection; otherwise a rollback-enabled bootloader could abandon it. */
    if (esp_ota_mark_app_valid_cancel_rollback() != ESP_OK) {
        message("mOS acceptance failed. Previous host preserved."); return;
    }
    s_ready = true;
    /* One worker at a time: retry the first role with a restorable install; the
     * other role stays pending and is retried from Settings. */
    for (unsigned r = 0; r < s_fwl.roles; ++r) {
        s_role = r;
        if (s_journal.pending &&
            (s_journal.pending == PENDING_INSTALL || restore_allowed())) {
            (void)mos_firmware_role_start((mos_firmware_role_t)r, MOS_FIRMWARE_RESTORE, NULL);
            break;
        }
    }
    if (!mos_firmware_busy()) s_role = 0;
}
#endif
