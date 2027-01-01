/*
 * Mos shell — installed app artwork (icon.mosic).
 *
 * `mospkg.py pack` converts each app's icon.png into an 80x80 1-bit
 * `icon.mosic` (docs/DESIGN.md: ink, not glass; 1-bit first):
 *
 *     "MOSI"   u16 width   u16 height   rows...
 *
 * Rows are MSB first, 0 = black ink, 1 = white paper (the firmware's I1
 * convention), stride (width + 7) / 8, no padding past the last byte. The file
 * travels in the app directory the runtime already scans, so the shell needs no
 * ABI change and no new service.
 *
 * There is no PNG decoder on the device. The first time a tile asks for an app
 * we read the file once, expand it into an LVGL `lv_image_dsc_t` (the two I1
 * palette entries followed by the rows, one PSRAM allocation) and keep it. The
 * cache is small and fixed; the oldest entry is reused when it fills. Any
 * problem — missing file, bad magic, bad size, truncated rows — returns NULL
 * and the tile falls back to the glyph font.
 *
 * UI task only (the home screen builds there), like the rest of the shell.
 */
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "mos_rt.h"
#include "shell_internal.h"
#include "assets/firmware_crosspoint.h"
#include "assets/firmware_microslate.h"
#include "mos_placement.h"

const lv_image_dsc_t* mos_icon_for_firmware(const char* id) {
    if (id && !strcmp(id, "crosspoint")) return &s_firmware_crosspoint_icon;
    if (id && !strcmp(id, "microslate")) return &s_firmware_microslate_icon;
    return mos_icon_for_app(id); /* unknown firmware ids fall back to the generic tile */
}

static const char* TAG = "mos_icons";

#define MOS_ICON_CACHE_MAX 32
#define MOS_ICON_SIDE_MAX  128
#define MOS_ICON_HEADER    8
#define MOS_ICON_MAGIC     "MOSI"
/* LVGL I1 data starts with the palette: 2 x lv_color32_t (black, white). */
#define MOS_ICON_PALETTE   (2 * 4)

typedef struct {
    char id[48];
    lv_image_dsc_t dsc;
    uint8_t* data; /* palette + rows, one allocation */
} icon_t;

static icon_t s_icons[MOS_ICON_CACHE_MAX];
static int s_icon_count;
static int s_icon_next; /* FIFO cursor once the cache is full */
/* Ids with no decodable icon, so Home does not search the SD card for them on
 * every redraw. Cleared with the cache when an app is installed or removed. */
static MOS_PSRAM_BSS char s_icon_miss[MOS_ICON_CACHE_MAX][48];
static int s_icon_miss_count;
static int s_icon_disk_reads;

static uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }

/* App ids come from the registry (already validated), but recent-app ids come
 * from the settings store: never build a path from anything but [a-z0-9_-]. */
static bool icon_id_ok(const char* id) {
    if (id == NULL || id[0] == '\0') return false;
    size_t length = strlen(id);
    if (length >= sizeof(s_icons[0].id)) return false;
    for (size_t i = 0; i < length; ++i) {
        const char c = id[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) {
            return false;
        }
    }
    return true;
}

/* Reads one icon.mosic into `out`. The caller owns the allocation on success. */
static bool load_mosic(const char* id, const char* path, icon_t* out) {
    FILE* file = fopen(path, "rb");
    if (file == NULL) return false;

    uint8_t header[MOS_ICON_HEADER];
    const bool header_ok = fread(header, 1, sizeof(header), file) == sizeof(header) &&
                           memcmp(header, MOS_ICON_MAGIC, 4) == 0;
    const uint32_t w = header_ok ? le16(header + 4) : 0;
    const uint32_t h = header_ok ? le16(header + 6) : 0;
    if (w == 0 || h == 0 || w > MOS_ICON_SIDE_MAX || h > MOS_ICON_SIDE_MAX) {
        fclose(file);
        if (header_ok) ESP_LOGW(TAG, "icon %s: bad size %ux%u", id, (unsigned)w, (unsigned)h);
        return false;
    }

    const uint32_t stride = (w + 7) / 8;
    const uint32_t rows = stride * h;
    uint8_t* data = (uint8_t*)heap_caps_malloc(MOS_ICON_PALETTE + rows,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (data == NULL) data = (uint8_t*)heap_caps_malloc(MOS_ICON_PALETTE + rows, MALLOC_CAP_8BIT);
    if (data == NULL) {
        fclose(file);
        return false;
    }

    lv_color32_t* palette = (lv_color32_t*)data;
    palette[0] = (lv_color32_t){0, 0, 0, 0xFF};          /* index 0: ink   */
    palette[1] = (lv_color32_t){0xFF, 0xFF, 0xFF, 0xFF}; /* index 1: paper */

    bool ok = fread(data + MOS_ICON_PALETTE, 1, rows, file) == rows;
    if (ok) {
        uint8_t extra = 0;
        ok = fread(&extra, 1, 1, file) == 0; /* no trailing bytes */
    }
    fclose(file);
    if (!ok) {
        ESP_LOGW(TAG, "icon %s: truncated or has trailing data", id);
        heap_caps_free(data);
        return false;
    }

    memset(out, 0, sizeof(*out));
    snprintf(out->id, sizeof(out->id), "%s", id);
    out->data = data;
    out->dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    out->dsc.header.cf = LV_COLOR_FORMAT_I1;
    out->dsc.header.flags = 0;
    out->dsc.header.w = w;
    out->dsc.header.h = h;
    out->dsc.header.stride = stride;
    out->dsc.data_size = MOS_ICON_PALETTE + rows;
    out->dsc.data = data;
    return true;
}

const lv_image_dsc_t* mos_icon_for_app(const char* id) {
    if (!icon_id_ok(id)) return NULL;

    for (int i = 0; i < s_icon_count; ++i) {
        if (strcmp(s_icons[i].id, id) == 0) return &s_icons[i].dsc;
    }
    for (int i = 0; i < s_icon_miss_count; ++i) {
        if (strcmp(s_icon_miss[i], id) == 0) return NULL;
    }
    ++s_icon_disk_reads;

    char root[256];
    mos_app_root_path(root, sizeof(root), id);
    if (root[0] == '\0') return NULL;

    icon_t loaded;
    char path[320];
    bool ok = false;
    if (snprintf(path, sizeof(path), "%s/icon.mosic", root) < (int)sizeof(path)) {
        ok = load_mosic(id, path, &loaded);
    }
    if (!ok && snprintf(path, sizeof(path), "%s/assets/icon.mosic", root) < (int)sizeof(path)) {
        /* The current installer keeps icon.png and the assets directory; pack
         * puts the generated copy there as well as at the root. */
        ok = load_mosic(id, path, &loaded);
    }
    if (!ok) {
        if (s_icon_miss_count < MOS_ICON_CACHE_MAX) {
            snprintf(s_icon_miss[s_icon_miss_count++], sizeof(s_icon_miss[0]), "%s", id);
        }
        return NULL;
    }

    int slot;
    if (s_icon_count < MOS_ICON_CACHE_MAX) {
        slot = s_icon_count++;
    } else {
        slot = s_icon_next;
        s_icon_next = (s_icon_next + 1) % MOS_ICON_CACHE_MAX;
        heap_caps_free(s_icons[slot].data);
        memset(&s_icons[slot], 0, sizeof(s_icons[slot]));
    }
    s_icons[slot] = loaded;
    ESP_LOGD(TAG, "icon %s: %ux%u, %u B", id, (unsigned)loaded.dsc.header.w,
             (unsigned)loaded.dsc.header.h, (unsigned)loaded.dsc.data_size);
    return &s_icons[slot].dsc;
}

/* Drop every cached image. The caller must have destroyed the widgets that
 * still reference them (the home screen does this before rebuilding tiles). */
void mos_icons_reset(void) {
    for (int i = 0; i < s_icon_count; ++i) {
        heap_caps_free(s_icons[i].data);
        memset(&s_icons[i], 0, sizeof(s_icons[i]));
    }
    s_icon_count = 0;
    s_icon_next = 0;
    s_icon_miss_count = 0;
}

int mos_icons_cached(void) { return s_icon_count; }

int mos_icons_take_disk_reads(void) {
    const int n = s_icon_disk_reads;
    s_icon_disk_reads = 0;
    return n;
}
