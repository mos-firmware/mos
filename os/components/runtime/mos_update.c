/* Wi-Fi app updater: copies new and changed packages from an update server on
 * the home network (tools/update-server.py on your PC) into the SD catalog.
 *
 * It never installs. Add app lists what landed in metalio/e-ink/catalog and
 * installs it through the normal verified installer, one tap for all updates.
 *
 * Steps, on one worker task with an internal-RAM stack (it writes NVS):
 *   1. Server: the saved "update.server" (host:port) if it answers, otherwise
 *      a UDP broadcast "mos-update?" to port 8766; a found server is saved.
 *   2. GET /mos/apps.txt (mos_update_core.c parses and validates it).
 *   3. For each package whose catalog copy is missing or has other bytes
 *      (SHA-256), GET it into ".<id>.mospkg.part", check size and SHA-256,
 *      then replace "<id>.mospkg". A failed download leaves the old copy.
 *   4. Count installed apps whose listed version differs ("updates").
 *   5. Firmware: GET /mos/firmware.txt. When the offered mOS build (ELF
 *      SHA-256) differs from the running one, download it in 512 KB Range
 *      pieces (services/net caps one response at 1 MB) to
 *      /sdcard/firmwares/mos-wifi-<elf12>.bin with a "<tag> <size> <sha>"
 *      sidecar, which Settings > Firmwares > Update mOS from SD lists. Older
 *      mos-wifi-* downloads are removed. The verified firmware worker and the
 *      recovery app do the install, only when the user starts it.
 * Plain HTTP is accepted by services/net only for private (LAN) hosts. */
#include <dirent.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "mos_hash.h"
#include "mos_http.h"
#include "mos_rt.h"
#include "mos_services.h"
#include "mos_update_core.h"

#if defined(ESP_PLATFORM)
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "lwip/sockets.h"
#endif

#define UPDATE_SETTING "update.server"
#define UPDATE_DISCOVERY_PORT 8766
#define UPDATE_TIMEOUT_MS 20000

enum { UPDATE_IDLE = 0, UPDATE_RUNNING = 1, UPDATE_FINISHED = 2 };
static atomic_int s_state;
static mos_update_status_t s_status; /* written by the worker while RUNNING */
static mos_update_entry_t s_entries[MOS_UPDATE_MAX_APPS];

static void set_message(const char* text) {
    snprintf(s_status.message, sizeof(s_status.message), "%s", text);
}

/* ------------------------------------------------------------ discovery */

static bool discover(char* out, size_t cap) {
#if defined(ESP_PLATFORM)
    const int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        return false;
    }
    const int yes = 1;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));
    struct timeval tv = {.tv_sec = 0, .tv_usec = 500 * 1000};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in to = {0};
    to.sin_family = AF_INET;
    to.sin_port = htons(UPDATE_DISCOVERY_PORT);
    to.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    bool found = false;
    for (int attempt = 0; attempt < 4 && !found; ++attempt) {
        static const char k_ask[] = "mos-update?";
        sendto(sock, k_ask, sizeof(k_ask) - 1, 0, (struct sockaddr*)&to, sizeof(to));
        char reply[64];
        struct sockaddr_in from = {0};
        socklen_t from_len = sizeof(from);
        const int n = recvfrom(sock, reply, sizeof(reply) - 1, 0, (struct sockaddr*)&from,
                               &from_len);
        if (n <= 0) {
            continue;
        }
        const int port = mos_update_parse_discovery(reply, (size_t)n);
        if (port > 0) {
            char ip[16];
            inet_ntoa_r(from.sin_addr, ip, sizeof(ip));
            snprintf(out, cap, "%s:%d", ip, port);
            found = true;
        }
    }
    close(sock);
    return found;
#else
    (void)out;
    (void)cap;
    return false;
#endif
}

/* ------------------------------------------------------------ app list */

typedef struct {
    char* buf;
    size_t len;
    size_t cap;
    bool overflow;
} text_sink_t;

static void text_chunk(void* ctx, const uint8_t* data, uint32_t len) {
    text_sink_t* sink = (text_sink_t*)ctx;
    if (sink->len + len >= sink->cap) {
        sink->overflow = true;
        return;
    }
    memcpy(sink->buf + sink->len, data, len);
    sink->len += len;
}

/* Fetches the list from host:port. Returns entries (>= 0) or -1. */
static int fetch_index(const char* server, char* buf, size_t cap, char* err, size_t errlen) {
    char url[96];
    snprintf(url, sizeof(url), "http://%s/mos/apps.txt", server);
    text_sink_t sink = {.buf = buf, .len = 0, .cap = cap, .overflow = false};
    int32_t status = 0;
    const int32_t rc =
        mos_http_execute("GET", url, NULL, NULL, 0, UPDATE_TIMEOUT_MS, &status, text_chunk, &sink);
    if (rc != MOS_OK || status != 200) {
        snprintf(err, errlen, "update server did not answer (%d/%d)", (int)rc, (int)status);
        return -1;
    }
    if (sink.overflow) {
        snprintf(err, errlen, "app list is too large");
        return -1;
    }
    return mos_update_parse_index(buf, sink.len, s_entries, MOS_UPDATE_MAX_APPS, err, errlen);
}

/* ------------------------------------------------------------ packages */

static bool file_sha256(const char* path, char hex[65]) {
    FILE* f = fopen(path, "rb");
    if (f == NULL) {
        return false;
    }
    mos_sha256_t* sha = mos_sha256_new();
    uint8_t* chunk = (uint8_t*)mos_rt_alloc(4096);
    bool ok = sha != NULL && chunk != NULL;
    size_t n = 0;
    while (ok && (n = fread(chunk, 1, 4096, f)) > 0) {
        mos_sha256_update(sha, chunk, n);
    }
    ok = ok && !ferror(f);
    fclose(f);
    if (ok) {
        uint8_t digest[32];
        mos_sha256_final(sha, digest);
        mos_sha256_hex(digest, hex);
    }
    if (sha != NULL) {
        mos_sha256_free(sha);
    }
    if (chunk != NULL) {
        mos_rt_free(chunk);
    }
    return ok;
}

typedef struct {
    FILE* file;
    mos_sha256_t* sha;
    uint32_t bytes;
    uint32_t limit;
    bool failed;
} file_sink_t;

static void file_chunk(void* ctx, const uint8_t* data, uint32_t len) {
    file_sink_t* sink = (file_sink_t*)ctx;
    if (sink->failed) {
        return;
    }
    if (sink->bytes + len > sink->limit || fwrite(data, 1, len, sink->file) != len) {
        sink->failed = true;
        return;
    }
    if (sink->sha != NULL) mos_sha256_update(sink->sha, data, len);
    sink->bytes += len;
}

static bool download(const char* server, const char* root, const mos_update_entry_t* e) {
    /* root < 192 and file < 64 bytes, so these always fit. */
    char url[160];
    char part[288];
    char final_path[288];
    snprintf(url, sizeof(url), "http://%s/mos/apps/%s", server, e->file);
    snprintf(part, sizeof(part), "%s/.%s.part", root, e->file);
    snprintf(final_path, sizeof(final_path), "%s/%s", root, e->file);
    file_sink_t sink = {0};
    sink.limit = e->size;
    sink.file = fopen(part, "wb");
    sink.sha = mos_sha256_new();
    if (sink.file == NULL || sink.sha == NULL) {
        if (sink.file != NULL) {
            fclose(sink.file);
            unlink(part);
        }
        if (sink.sha != NULL) {
            mos_sha256_free(sink.sha);
        }
        RT_LOGE("operation=update stage=download app=%s result=open_failed", e->id);
        return false;
    }
    int32_t status = 0;
    const int32_t rc =
        mos_http_execute("GET", url, NULL, NULL, 0, UPDATE_TIMEOUT_MS, &status, file_chunk, &sink);
    const bool closed = fclose(sink.file) == 0;
    uint8_t digest[32];
    char hex[65];
    mos_sha256_final(sink.sha, digest);
    mos_sha256_free(sink.sha);
    mos_sha256_hex(digest, hex);
    const bool ok = rc == MOS_OK && status == 200 && closed && !sink.failed &&
                    sink.bytes == e->size && strcmp(hex, e->sha256) == 0;
    if (!ok) {
        unlink(part);
        RT_LOGE("operation=update stage=download app=%s result=failed rc=%d status=%d bytes=%u",
                e->id, (int)rc, (int)status, (unsigned)sink.bytes);
        return false;
    }
    /* FAT rename does not replace: drop the old copy only now that the new
     * one is complete and verified. */
    unlink(final_path);
    if (rename(part, final_path) != 0) {
        unlink(part);
        RT_LOGE("operation=update stage=publish app=%s result=rename_failed", e->id);
        return false;
    }
    RT_LOGI("operation=update stage=download app=%s version=%s bytes=%u result=ok", e->id,
            e->version, (unsigned)e->size);
    return true;
}

/* ------------------------------------------------------------ firmware */

#define FW_DIR_SUBDIR "firmwares" /* SOURCE_DIR of os/components/firmware */
/* Small pieces, each with its own deadline and retries, so a slow link
 * (16 KB/s seen on 2026-12-21, when 512 KB pieces missed the 20 s deadline
 * every time) still gets the build down. */
#define FW_PIECE (128u * 1024u)
#define FW_PIECE_TIMEOUT_MS 30000
#define FW_PIECE_TRIES 3

static bool running_elf_sha(char hex[65]) {
#if defined(ESP_PLATFORM)
    const esp_app_desc_t* desc = esp_app_get_description();
    if (desc == NULL) {
        return false;
    }
    mos_sha256_hex(desc->app_elf_sha256, hex);
    return true;
#else
    (void)hex;
    return false;
#endif
}

/* Old Wi-Fi downloads are ours to remove; anything else in the folder is not. */
static void remove_old_downloads(const char* dir, const char* keep) {
    DIR* d = opendir(dir);
    if (d == NULL) {
        return;
    }
    struct dirent* entry = NULL;
    while ((entry = readdir(d)) != NULL) {
        const char* name = entry->d_name;
        if (strncmp(name, "mos-wifi-", 9) != 0 || strncmp(name, keep, strlen(keep)) == 0) {
            continue;
        }
        char path[288];
        snprintf(path, sizeof(path), "%s/%.64s", dir, name);
        unlink(path);
        RT_LOGI("operation=update stage=firmware_cleanup file=%.64s", name);
    }
    closedir(d);
}

/* Keep paths off the internal stack while HTTP and FAT callbacks nest. */
typedef struct {
    char url[160];
    char part[288];
    char final_path[288];
    char range[64];
    char hex[65];
    char backup[288];
} range_work_t;

static bool transfer_ranges(const char* server, const char* dir, const char* group,
                            const char* name, uint32_t size, const char* expected,
                            range_work_t* w) {
    snprintf(w->url, sizeof(w->url), "http://%s/mos/%s/%s", server, group, name);
    snprintf(w->part, sizeof(w->part), "%s/.%s.part", dir, name);
    snprintf(w->final_path, sizeof(w->final_path), "%s/%s", dir, name);
    /* No running hash: a retried piece rewinds the file, so the finished file
     * is hashed instead. */
    file_sink_t sink = {0};
    sink.file = fopen(w->part, "wb");
    bool ok = sink.file != NULL;
    for (uint32_t off = 0; ok && off < size; off += FW_PIECE) {
        const uint32_t last = (off + FW_PIECE < size ? off + FW_PIECE : size) - 1;
        snprintf(w->range, sizeof(w->range), "Range: bytes=%u-%u\r\n", (unsigned)off, (unsigned)last);
        sink.limit = last + 1;
        ok = false;
        for (int attempt = 1; !ok && attempt <= FW_PIECE_TRIES; ++attempt) {
            /* A failed try may have written part of the piece: rewind to it. */
            sink.failed = false;
            if (sink.bytes != off) {
                if (fseek(sink.file, (long)off, SEEK_SET) != 0) break;
                sink.bytes = off;
            }
            int32_t status = 0;
            const int32_t rc = mos_http_execute("GET", w->url, w->range, NULL, 0, FW_PIECE_TIMEOUT_MS,
                                                &status, file_chunk, &sink);
            ok = rc == MOS_OK && status == 206 && !sink.failed && sink.bytes == last + 1;
            if (!ok) {
                RT_LOGE("operation=update stage=range_download result=failed try=%d rc=%d "
                        "status=%d offset=%u bytes=%u",
                        attempt, (int)rc, (int)status, (unsigned)off, (unsigned)sink.bytes);
            }
        }
    }
    if (sink.file != NULL && fclose(sink.file) != 0) {
        ok = false;
    }
    if (ok) {
        if (sink.bytes != size || !file_sha256(w->part, w->hex) || strcmp(w->hex, expected) != 0) {
            RT_LOGE("operation=update stage=range_verify result=hash_mismatch");
            ok = false;
        }
    }
    if (!ok) {
        unlink(w->part);
        return false;
    }
    if (strcmp(group, "fonts") == 0) {
        // FAT rename cannot replace an existing file. Preserve the previous
        // copy until the verified replacement has its final name.
        snprintf(w->backup, sizeof(w->backup), "%s/.%s.old", dir, name);
        struct stat st;
        bool replacing = stat(w->final_path, &st) == 0;
        if (replacing) {
            unlink(w->backup);
            if (rename(w->final_path, w->backup) != 0) { unlink(w->part); return false; }
        }
        if (rename(w->part, w->final_path) != 0) {
            if (replacing) rename(w->backup, w->final_path);
            unlink(w->part);
            return false;
        }
        unlink(w->backup);
        return true;
    }
    if (strcmp(group, "firmware") == 0) unlink(w->final_path);
    if (rename(w->part, w->final_path) != 0) {
        unlink(w->part);
        return false;
    }
    return true;
}

static bool download_ranges(const char* server, const char* dir, const char* group,
                            const char* name, uint32_t size, const char* expected) {
#if defined(ESP_PLATFORM)
    range_work_t* work = heap_caps_malloc(sizeof(*work), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    range_work_t* work = mos_rt_alloc(sizeof(*work));
#endif
    if (!work) {
        RT_LOGE("operation=update stage=range_allocate result=no_memory");
        return false;
    }
    const bool ok = transfer_ranges(server, dir, group, name, size, expected, work);
    mos_rt_free(work);
    return ok;
}

/* Returns true when a different mOS build is ready on the card. */
static bool check_firmware(const char* server) {
    char text[512];
    text_sink_t sink = {.buf = text, .len = 0, .cap = sizeof(text), .overflow = false};
    char url[96];
    snprintf(url, sizeof(url), "http://%s/mos/firmware.txt", server);
    int32_t status = 0;
    if (mos_http_execute("GET", url, NULL, NULL, 0, UPDATE_TIMEOUT_MS, &status, text_chunk,
                         &sink) != MOS_OK ||
        status != 200 || sink.overflow) {
        RT_LOGW("operation=update stage=firmware_list result=unavailable status=%d", (int)status);
        return false;
    }
    mos_update_firmware_t fw;
    char err[96] = {0};
    const int found = mos_update_parse_firmware(text, sink.len, &fw, err, sizeof(err));
    if (found <= 0) {
        if (found < 0) {
            RT_LOGW("operation=update stage=firmware_list result=invalid reason=%s", err);
        }
        return false;
    }
    char running[65];
    if (!running_elf_sha(running) || strcmp(running, fw.elf_sha256) == 0) {
        RT_LOGI("operation=update stage=firmware result=current tag=%s", fw.tag);
        return false;
    }
    char dir[192];
    snprintf(dir, sizeof(dir), "%s/%s", mos_rt_sd_root(), FW_DIR_SUBDIR);
    struct stat st;
    if (stat(dir, &st) != 0 && mkdir(dir, 0775) != 0) {
        return false;
    }
    char path[288];
    char hex[65];
    snprintf(path, sizeof(path), "%s/%s", dir, fw.file);
    bool ready = file_sha256(path, hex) && strcmp(hex, fw.sha256) == 0;
    if (!ready) {
        RT_LOGI("operation=update stage=firmware_download tag=%s bytes=%u", fw.tag,
                (unsigned)fw.size);
        ready = download_ranges(server, dir, "firmware", fw.file, fw.size, fw.sha256);
    }
    if (!ready) {
        return false;
    }
    /* Sidecar: Settings shows the tag instead of a bare build hash. */
    char meta[296];
    snprintf(meta, sizeof(meta), "%s.txt", path);
    FILE* f = fopen(meta, "wb");
    if (f != NULL) {
        fprintf(f, "%s %u %s\n", fw.tag, (unsigned)fw.size, fw.sha256);
        fclose(f);
    }
    remove_old_downloads(dir, fw.file);
    snprintf(s_status.firmware_tag, sizeof(s_status.firmware_tag), "%s", fw.tag);
    snprintf(s_status.firmware_file, sizeof(s_status.firmware_file), "%s", fw.file);
    RT_LOGI("operation=update stage=firmware result=ready tag=%s file=%s", fw.tag, fw.file);
    return true;
}

/* Optional reader data, independent of the firmware and app catalogs.
 * Names are fixed locally. An absent bundle on an older server is normal. */
static int check_fonts(const char* server) {
    static const char* const names[] = {"OFL.txt", "noto.bin"};
    char url[96], index[192] = {0};
    snprintf(url, sizeof(url), "http://%s/mos/fonts.txt", server);
    text_sink_t sink = {.buf = index, .cap = sizeof(index)};
    int32_t status = 0;
    int32_t rc = mos_http_execute("GET", url, NULL, NULL, 0, UPDATE_TIMEOUT_MS,
                                  &status, text_chunk, &sink);
    if (status == 404) return 0;
    if (rc != MOS_OK || status != 200 || sink.overflow ||
        strncmp(index, "mos-fonts 1\n", 12) != 0) return -1;
    char* cursor = index + 12;
    uint32_t sizes[2];
    char* hashes[2];
    for (int i = 0; i < 2; ++i) {
        char* end;
        if (*cursor < '1' || *cursor > '9') return -1;
        unsigned long n = strtoul(cursor, &end, 10);
        if (n > 0x7fffffffUL || *end != ' ') return -1;
        sizes[i] = (uint32_t)n;
        cursor = end + 1;
        if (strspn(cursor, "0123456789abcdef") != 64 || cursor[64] != '\n') return -1;
        hashes[i] = cursor;
        cursor[64] = 0;
        cursor += 65;
    }
    if (cursor != index + sink.len) return -1;
    char dir[192];
    if (!mos_path_join(dir, sizeof(dir), mos_rt_sd_root(), "metalio/e-ink/fonts")) return -1;
    struct stat st;
    if (stat(dir, &st) != 0 && mkdir(dir, 0775) != 0) return -1;
    // Keep the license and backup files separate from other SD font families.
    if (!mos_path_join(dir, sizeof(dir), mos_rt_sd_root(), "metalio/e-ink/fonts/noto")) return -1;
    if (stat(dir, &st) != 0 && mkdir(dir, 0775) != 0) return -1;
    int changed = 0;
    for (int i = 0; i < 2; ++i) {
        char path[288], hex[65];
        snprintf(path, sizeof(path), "%s/%s", dir, names[i]);
        if (file_sha256(path, hex) && strcmp(hex, hashes[i]) == 0) continue;
        if (!download_ranges(server, dir, "fonts", names[i], sizes[i], hashes[i])) return -1;
        changed = 1;
    }
    return changed;
}

/* ------------------------------------------------------------ worker */

static char s_requested_font[48];

static bool fetch_vector(const char* server) {
    char url[160], index[96] = {0};
    snprintf(url, sizeof(url), "http://%s/mos/vector/%s.txt", server, s_requested_font);
    text_sink_t sink = {.buf = index, .cap = sizeof(index)};
    int32_t status = 0;
    if (mos_http_execute("GET", url, NULL, NULL, 0, UPDATE_TIMEOUT_MS, &status,
                         text_chunk, &sink) != MOS_OK || status != 200 || sink.overflow) return false;
    char* end;
    unsigned long size = strtoul(index, &end, 10);
    if (sink.len < 66 || !size || size > 0x7fffffffUL || *end != ' ' || end + 1 != index + (sink.len - 64) ||
        strspn(end+1, "0123456789abcdef") != 64) return false;
    char dir[192], path[256];
    if (!mos_path_join(dir, sizeof(dir), mos_rt_sd_root(), "metalio/e-ink/fonts") ||
        !mos_path_join(path, sizeof(path), dir, s_requested_font)) return false;
    struct stat st;
    if (stat(dir, &st) != 0 && mkdir(dir, 0775) != 0) return false;
    // A manually installed file always belongs to the user.
    if (stat(path, &st) == 0) return false;
    return download_ranges(server, dir, "vector", s_requested_font, size, end+1);
}

static void run_update(void) {
    if (s_requested_font[0]) {
        char host[64] = {0};
        bool ok = mos_svc_settings_get(UPDATE_SETTING, host, sizeof(host)) &&
                  host[0] && fetch_vector(host);
        if (!ok) {
            char found[64] = {0};
            if (discover(found, sizeof(found)) && strcmp(host, found)) ok = fetch_vector(found);
        }
        s_status.failed = !ok;
        set_message(ok ? "SD font installed." : "Font unavailable. Check Wi-Fi and PC catalog.");
        return;
    }
    char err[96] = {0};
    char root[192];
    mos_catalog_root_path(root, sizeof(root));
    struct stat st;
    if (root[0] == '\0' || (stat(root, &st) != 0 && mkdir(root, 0775) != 0)) {
        set_message("The SD card catalog folder is not available.");
        s_status.failed = true;
        return;
    }
    char* buf = (char*)mos_rt_alloc(MOS_UPDATE_INDEX_MAX + 1);
    if (buf == NULL) {
        set_message("Not enough memory to check for updates.");
        s_status.failed = true;
        return;
    }
    char server[64] = {0};
    int count = -1;
    if (mos_svc_settings_get(UPDATE_SETTING, server, sizeof(server)) && server[0] != '\0') {
        count = fetch_index(server, buf, MOS_UPDATE_INDEX_MAX, err, sizeof(err));
    }
    if (count < 0) {
        char found[64] = {0};
        if (discover(found, sizeof(found))) {
            RT_LOGI("operation=update stage=discover server=%s result=ok", found);
            count = fetch_index(found, buf, MOS_UPDATE_INDEX_MAX, err, sizeof(err));
            if (count >= 0) {
                snprintf(server, sizeof(server), "%s", found);
                mos_svc_settings_set(UPDATE_SETTING, server);
            }
        } else if (server[0] == '\0') {
            snprintf(err, sizeof(err), "no update server found on this network");
        }
    }
    mos_rt_free(buf);
    snprintf(s_status.server, sizeof(s_status.server), "%s", server);
    if (count < 0) {
        RT_LOGW("operation=update stage=index result=failed reason=%s", err);
        set_message(strstr(err, "no update server") != NULL
                        ? "No update server found. Start tools/update-server.py on the PC."
                        : "The update server could not be read.");
        s_status.failed = true;
        return;
    }
    s_status.listed = count;
    RT_LOGI("operation=update stage=index server=%s apps=%d result=ok", server, count);

    int failed = 0;
    for (int i = 0; i < count; ++i) {
        const mos_update_entry_t* e = &s_entries[i];
        char path[288];
        char hex[65];
        snprintf(path, sizeof(path), "%s/%s", root, e->file);
        if (file_sha256(path, hex) && strcmp(hex, e->sha256) == 0) {
            continue;
        }
        if (download(server, root, e)) {
            ++s_status.downloaded;
        } else {
            ++failed;
        }
    }

    const int apps = mos_app_count();
    for (int i = 0; i < count; ++i) {
        for (int a = 0; a < apps; ++a) {
            mos_app_info_t info;
            if (mos_app_info(a, &info) && strcmp(info.id, s_entries[i].id) == 0) {
                if (strcmp(info.version, s_entries[i].version) != 0) {
                    ++s_status.updates;
                }
                break;
            }
        }
    }
    s_status.firmware_ready = check_firmware(server);
    const int fonts = check_fonts(server);
    if (failed > 0) {
        snprintf(s_status.message, sizeof(s_status.message), "%d download(s) failed.", failed);
        s_status.failed = true;
    } else if (s_status.updates > 0) {
        snprintf(s_status.message, sizeof(s_status.message), "%d app update(s) ready.",
                 s_status.updates);
    } else if (s_status.firmware_ready) {
        set_message("Apps are up to date. An mOS update is ready.");
    } else {
        set_message(fonts > 0 ? "Reader fonts installed on SD." :
                    fonts < 0 ? "Apps up to date. Font download failed." :
                                "All apps are up to date.");
    }
    if (fonts < 0) {
        RT_LOGW("operation=update stage=fonts result=failed");
    }
    RT_LOGI("operation=update stage=done downloaded=%d updates=%d failed=%d",
            s_status.downloaded, s_status.updates, failed);
}

bool mos_update_running_build(char tag[33], char elf12[13]) {
    tag[0] = '\0';
    elf12[0] = '\0';
#if defined(ESP_PLATFORM)
    const esp_app_desc_t* desc = esp_app_get_description();
    char hex[65];
    if (desc == NULL || !running_elf_sha(hex)) {
        return false;
    }
    /* Same tag the update server derives from the image: mOS-YYYYMMDD-HHMM. */
    static const char k_months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    char mon[4] = {0};
    int day = 0;
    int year = 0;
    int month = 0;
    if (sscanf(desc->date, "%3s %d %d", mon, &day, &year) == 3) {
        const char* m = strstr(k_months, mon);
        month = m != NULL ? (int)(m - k_months) / 3 + 1 : 0;
    }
    if (month > 0 && strlen(desc->time) >= 5) {
        snprintf(tag, 33, "mOS-%04d%02d%02d-%.2s%.2s", year, month, day, desc->time,
                 desc->time + 3);
    } else {
        snprintf(tag, 33, "mOS-unknown");
    }
    memcpy(elf12, hex, 12);
    elf12[12] = '\0';
    return true;
#else
    return false;
#endif
}

#if defined(ESP_PLATFORM)
static void update_task(void* arg) {
    (void)arg;
    run_update();
    RT_LOGI("operation=update stack_free_min=%u", (unsigned)uxTaskGetStackHighWaterMark(NULL));
    atomic_store_explicit(&s_state, UPDATE_FINISHED, memory_order_release);
    vTaskDelete(NULL);
}
#endif

static bool start_worker(const char* font) {
    int expected = atomic_load_explicit(&s_state, memory_order_acquire);
    if (expected == UPDATE_RUNNING) {
        return false;
    }
    if (!atomic_compare_exchange_strong(&s_state, &expected, UPDATE_RUNNING)) {
        return false;
    }
    snprintf(s_requested_font, sizeof(s_requested_font), "%s", font);
    memset(&s_status, 0, sizeof(s_status));
    set_message("Checking for updates...");
#if defined(ESP_PLATFORM)
    /* Internal stack: the worker saves the server to NVS (flash writes cannot
     * run on a PSRAM stack). */
    if (xTaskCreate(update_task, "mos_update", 16 * 1024, NULL, 4, NULL) != pdPASS) {
        RT_LOGE("operation=update stage=start largest_internal=%u",
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        set_message("Could not start the update check.");
        s_status.failed = true;
        atomic_store_explicit(&s_state, UPDATE_FINISHED, memory_order_release);
        return false;
    }
#else
    run_update();
    atomic_store_explicit(&s_state, UPDATE_FINISHED, memory_order_release);
#endif
    return true;
}

bool mos_update_check_start(void) { return start_worker(""); }

bool mos_update_font_start(const char* filename) {
    if (!filename || strlen(filename) >= sizeof(s_requested_font)) return false;
    size_t stem = strspn(filename, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789");
    if (!stem || (strcmp(filename+stem, ".ttf") && strcmp(filename+stem, ".otf"))) return false;
    return start_worker(filename);
}

void mos_update_status(mos_update_status_t* out) {
    if (out == NULL) {
        return;
    }
    const int state = atomic_load_explicit(&s_state, memory_order_acquire);
    if (state == UPDATE_RUNNING) {
        memset(out, 0, sizeof(*out));
        out->busy = true;
        snprintf(out->message, sizeof(out->message), "Checking for updates...");
        return;
    }
    *out = s_status;
    out->busy = false;
    out->finished = state == UPDATE_FINISHED;
}
