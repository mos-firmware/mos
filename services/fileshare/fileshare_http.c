/* The file manager's HTTP surface.
 *
 * Endpoints (all require the access code, as ?k=... or the mosk cookie):
 *   GET  /                 the browser UI
 *   GET  /api/list?path=   JSON: path, free, total, entries[{n,d,s}]
 *   GET  /api/get?path=    file download (chunked)
 *   POST /api/put?path=    raw request body -> file (written as .mpt, renamed)
 *   POST /api/mkdir?path=
 *   POST /api/rm?path=     file, or a directory and everything inside it
 *   POST /api/mv?path=&to=
 *
 * Paths are absolute inside the SD root. fs_resolve() refuses anything that
 * escapes it. Uploads and downloads stream through a 4 KB buffer, so file size
 * is limited only by the card, not by RAM.
 *
 * Threading: handlers run on the httpd task; FatFS (through the VFS) serialises
 * access with the rest of the system, which is why network transfer can run
 * while apps keep reading the card. Nothing here touches LVGL.
 */
#include "fileshare_http.h"

#include <dirent.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"

#include "fileshare_page.h"
#include "fileshare_path.h"
#include "mos_fileshare.h"

#define TAG "fileshare.http"

#define IO_CHUNK 4096
#define PATH_MAX_BYTES 512
#define ENTRY_MAX 256
#define ENTRY_NAME_MAX 256
#define DIR_DEPTH_MAX 12
#define QUERY_MAX 640
#define JSON_MAX (48 * 1024)

typedef struct {
    char name[ENTRY_NAME_MAX];
    bool dir;
    uint32_t size;
} entry_t;

static httpd_handle_t s_server;
static char s_root[64];
static char s_code[8];
static atomic_uint s_requests;

/* --------------------------------------------------------------------- auth -- */

static bool authorized(httpd_req_t* req) {
    if (s_code[0] == '\0') return false;
    char q[QUERY_MAX];
    if (httpd_req_get_url_query_len(req) > 0 && httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        char v[16];
        if (httpd_query_key_value(q, "k", v, sizeof(v)) == ESP_OK && strcmp(v, s_code) == 0) {
            atomic_fetch_add(&s_requests, 1);
            return true;
        }
    }
    char cookie[24];
    size_t len = sizeof(cookie);
    if (httpd_req_get_cookie_val(req, "mosk", cookie, &len) == ESP_OK && strcmp(cookie, s_code) == 0) {
        atomic_fetch_add(&s_requests, 1);
        return true;
    }
    return false;
}

static esp_err_t deny(httpd_req_t* req) {
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, "Open the address shown on the device (it includes the code).\n",
                           HTTPD_RESP_USE_STRLEN);
}

/* --------------------------------------------------------------- parameters -- */

static int query_value(httpd_req_t* req, const char* key, char* out, size_t cap) {
    if (out == NULL || cap == 0) return -1;
    out[0] = '\0';
    if (httpd_req_get_url_query_len(req) <= 0) return -1;
    char q[QUERY_MAX];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) return -1;
    char raw[PATH_MAX_BYTES + 64];
    if (httpd_query_key_value(q, key, raw, sizeof(raw)) != ESP_OK) return -1;
    return fs_url_decode(raw, out, cap);
}

/* Resolve ?path= under the SD root. Missing "path" means "/". */
static int request_path(httpd_req_t* req, char* out, size_t cap, bool required) {
    char in[PATH_MAX_BYTES];
    if (query_value(req, "path", in, sizeof(in)) != 0) {
        if (required) return -1;
        in[0] = '\0';
    }
    return fs_resolve(s_root, in[0] ? in : "/", out, cap);
}

static esp_err_t send_text(httpd_req_t* req, const char* status, const char* body) {
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

/* ------------------------------------------------------------------- index -- */

static esp_err_t h_index(httpd_req_t* req) {
    if (!authorized(req)) return deny(req);
    char cookie[64];
    snprintf(cookie, sizeof(cookie), "mosk=%s; Path=/; Max-Age=86400; SameSite=Lax", s_code);
    httpd_resp_set_hdr(req, "Set-Cookie", cookie);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, kFilesharePage, HTTPD_RESP_USE_STRLEN);
}

/* -------------------------------------------------------------------- list -- */

static int entry_cmp(const void* a, const void* b) {
    const entry_t* x = (const entry_t*)a;
    const entry_t* y = (const entry_t*)b;
    if (x->dir != y->dir) return x->dir ? -1 : 1;
    return strcasecmp(x->name, y->name);
}

static esp_err_t h_list(httpd_req_t* req) {
    if (!authorized(req)) return deny(req);
    char path[PATH_MAX_BYTES];
    if (request_path(req, path, sizeof(path), false) != 0) {
        return send_text(req, "400 Bad Request", "bad path\n");
    }

    DIR* d = opendir(path);
    if (d == NULL) {
        return send_text(req, "404 Not Found", "no such folder\n");
    }

    entry_t* entries = heap_caps_malloc(ENTRY_MAX * sizeof(entry_t), MALLOC_CAP_SPIRAM);
    if (entries == NULL) entries = heap_caps_malloc(ENTRY_MAX * sizeof(entry_t), MALLOC_CAP_DEFAULT);
    int count = 0;
    bool truncated = false;
    if (entries != NULL) {
        struct dirent* de;
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
            if (!fs_name_ok(de->d_name)) continue;
            if (count >= ENTRY_MAX) {
                truncated = true;
                break;
            }
            char full[PATH_MAX_BYTES];
            if (snprintf(full, sizeof(full), "%s/%s", path, de->d_name) >= (int)sizeof(full)) continue;
            struct stat st;
            if (stat(full, &st) != 0) continue;
            entry_t* e = &entries[count];
            snprintf(e->name, sizeof(e->name), "%s", de->d_name);
            e->dir = S_ISDIR(st.st_mode);
            e->size = e->dir ? 0 : (uint32_t)st.st_size;
            ++count;
        }
        closedir(d);
    } else {
        closedir(d);
        return send_text(req, "500 Internal Server Error", "out of memory\n");
    }

    if (count > 1) qsort(entries, (size_t)count, sizeof(entry_t), entry_cmp);

    char* buf = heap_caps_malloc(JSON_MAX, MALLOC_CAP_SPIRAM);
    if (buf == NULL) buf = heap_caps_malloc(JSON_MAX, MALLOC_CAP_DEFAULT);
    if (buf == NULL) {
        heap_caps_free(entries);
        return send_text(req, "500 Internal Server Error", "out of memory\n");
    }

    uint64_t total = 0, freeb = 0;
    (void)esp_vfs_fat_info(s_root, &total, &freeb);

    char rel[PATH_MAX_BYTES];
    fs_relative(s_root, path, rel, sizeof(rel));

    size_t o = 0;
    char esc[ENTRY_NAME_MAX * 2 + 8];
    fs_json_escape(rel, esc, sizeof(esc));
    o += (size_t)snprintf(buf + o, JSON_MAX - o, "{\"path\":%s,\"free\":%llu,\"total\":%llu,\"trunc\":%d,\"entries\":[",
                          esc, (unsigned long long)freeb, (unsigned long long)total, truncated ? 1 : 0);
    for (int i = 0; i < count && o + 400 < JSON_MAX; ++i) {
        fs_json_escape(entries[i].name, esc, sizeof(esc));
        o += (size_t)snprintf(buf + o, JSON_MAX - o, "%s{\"n\":%s,\"d\":%d,\"s\":%lu}", i ? "," : "", esc,
                              entries[i].dir ? 1 : 0, (unsigned long)entries[i].size);
    }
    if (o + 8 < JSON_MAX) o += (size_t)snprintf(buf + o, JSON_MAX - o, "]}");
    heap_caps_free(entries);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, buf, (ssize_t)o);
    heap_caps_free(buf);
    return err;
}

/* ---------------------------------------------------------------- download -- */

static void header_filename(const char* path, char* out, size_t cap) {
    const char* base = strrchr(path, '/');
    base = base != NULL ? base + 1 : path;
    size_t o = 0;
    for (const char* p = base; *p != '\0' && o + 1 < cap; ++p) {
        const unsigned char c = (unsigned char)*p;
        out[o++] = (c < 0x20 || c == 0x7f || c == '"' || c == '\\') ? '_' : (char)c;
    }
    out[o] = '\0';
    if (o == 0) snprintf(out, cap, "download");
}

static esp_err_t h_get(httpd_req_t* req) {
    if (!authorized(req)) return deny(req);
    char path[PATH_MAX_BYTES];
    if (request_path(req, path, sizeof(path), true) != 0) {
        return send_text(req, "400 Bad Request", "bad path\n");
    }
    FILE* f = fopen(path, "rb");
    if (f == NULL) {
        return send_text(req, "404 Not Found", "no such file\n");
    }
    char name[ENTRY_NAME_MAX];
    header_filename(path, name, sizeof(name));
    char disp[ENTRY_NAME_MAX + 40];
    snprintf(disp, sizeof(disp), "attachment; filename=\"%s\"", name);
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", disp);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    uint8_t* chunk = heap_caps_malloc(IO_CHUNK, MALLOC_CAP_SPIRAM);
    if (chunk == NULL) chunk = malloc(IO_CHUNK);
    if (chunk == NULL) {
        fclose(f);
        return send_text(req, "500 Internal Server Error", "out of memory\n");
    }
    size_t n;
    esp_err_t err = ESP_OK;
    while ((n = fread(chunk, 1, IO_CHUNK, f)) > 0) {
        err = httpd_resp_send_chunk(req, (const char*)chunk, (ssize_t)n);
        if (err != ESP_OK) break; /* client went away */
    }
    free(chunk);
    fclose(f);
    if (err == ESP_OK) err = httpd_resp_send_chunk(req, NULL, 0);
    return err;
}

/* ------------------------------------------------------------------ upload -- */

static esp_err_t h_put(httpd_req_t* req) {
    if (!authorized(req)) return deny(req);
    char path[PATH_MAX_BYTES];
    if (request_path(req, path, sizeof(path), true) != 0) {
        return send_text(req, "400 Bad Request", "bad path\n");
    }
    const char* base = strrchr(path, '/');
    if (base == NULL || !fs_name_ok(base + 1)) {
        return send_text(req, "400 Bad Request", "bad file name\n");
    }
    /* Leave room for the .mpt suffix within the 255-byte FatFS limit. */
    if (strlen(path) + 5 >= 256) {
        return send_text(req, "400 Bad Request", "file name too long\n");
    }

    if (req->content_len > 0) {
        uint64_t total = 0, freeb = 0;
        if (esp_vfs_fat_info(s_root, &total, &freeb) == ESP_OK &&
            (uint64_t)req->content_len + 65536ULL > freeb) {
            return send_text(req, "507 Insufficient Storage", "not enough space on the card\n");
        }
    }

    char tmp[PATH_MAX_BYTES + 8];
    snprintf(tmp, sizeof(tmp), "%s.mpt", path);
    FILE* f = fopen(tmp, "wb");
    if (f == NULL) {
        return send_text(req, "507 Insufficient Storage", "cannot create the file\n");
    }

    uint8_t* buf = heap_caps_malloc(IO_CHUNK, MALLOC_CAP_SPIRAM);
    if (buf == NULL) buf = malloc(IO_CHUNK);
    if (buf == NULL) {
        fclose(f);
        remove(tmp);
        return send_text(req, "500 Internal Server Error", "out of memory\n");
    }

    size_t written = 0;
    bool ok = true;
    for (;;) {
        const int r = httpd_req_recv(req, (char*)buf, IO_CHUNK);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) {
            ok = (r == 0);
            break;
        }
        if (fwrite(buf, 1, (size_t)r, f) != (size_t)r) {
            ok = false;
            break;
        }
        written += (size_t)r;
    }
    fclose(f);
    free(buf);

    if (!ok) {
        remove(tmp);
        return send_text(req, "500 Internal Server Error", "write failed\n");
    }
    /* FatFS will not rename over an existing target. */
    remove(path);
    if (rename(tmp, path) != 0) {
        remove(tmp);
        return send_text(req, "500 Internal Server Error", "rename failed\n");
    }
    ESP_LOGI(TAG, "upload %s (%u bytes)", path, (unsigned)written);
    return send_text(req, "201 Created", "ok\n");
}

/* ------------------------------------------------------------- mkdir/rm/mv -- */

static esp_err_t h_mkdir(httpd_req_t* req) {
    if (!authorized(req)) return deny(req);
    char path[PATH_MAX_BYTES];
    if (request_path(req, path, sizeof(path), true) != 0) {
        return send_text(req, "400 Bad Request", "bad path\n");
    }
    if (strcmp(path, s_root) == 0) {
        return send_text(req, "400 Bad Request", "cannot create the root\n");
    }
    if (mkdir(path, 0777) != 0) {
        return send_text(req, "409 Conflict", "cannot create the folder\n");
    }
    return send_text(req, "201 Created", "ok\n");
}

static int remove_tree(const char* path, int depth) {
    if (depth > DIR_DEPTH_MAX) return -1;
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) return remove(path) == 0 ? 0 : -1;

    DIR* d = opendir(path);
    if (d == NULL) return -1;
    struct dirent* de;
    char child[PATH_MAX_BYTES];
    int rc = 0;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        if (snprintf(child, sizeof(child), "%s/%s", path, de->d_name) >= (int)sizeof(child)) {
            rc = -1;
            continue;
        }
        if (remove_tree(child, depth + 1) != 0) rc = -1;
    }
    closedir(d);
    if (remove(path) != 0) rc = -1;
    return rc;
}

static esp_err_t h_rm(httpd_req_t* req) {
    if (!authorized(req)) return deny(req);
    char path[PATH_MAX_BYTES];
    if (request_path(req, path, sizeof(path), true) != 0) {
        return send_text(req, "400 Bad Request", "bad path\n");
    }
    if (strcmp(path, s_root) == 0) {
        return send_text(req, "400 Bad Request", "refusing to delete the card root\n");
    }
    if (remove_tree(path, 0) != 0) {
        return send_text(req, "500 Internal Server Error", "delete failed\n");
    }
    ESP_LOGW(TAG, "delete %s", path);
    return send_text(req, "200 OK", "ok\n");
}

static esp_err_t h_mv(httpd_req_t* req) {
    if (!authorized(req)) return deny(req);
    char from[PATH_MAX_BYTES];
    char to_in[PATH_MAX_BYTES];
    char to[PATH_MAX_BYTES];
    if (request_path(req, from, sizeof(from), true) != 0 ||
        query_value(req, "to", to_in, sizeof(to_in)) != 0 ||
        fs_resolve(s_root, to_in, to, sizeof(to)) != 0) {
        return send_text(req, "400 Bad Request", "bad path\n");
    }
    const char* base = strrchr(to, '/');
    if (base == NULL || !fs_name_ok(base + 1)) {
        return send_text(req, "400 Bad Request", "bad name\n");
    }
    if (strcmp(from, s_root) == 0 || strcmp(to, s_root) == 0) {
        return send_text(req, "400 Bad Request", "refusing to move the card root\n");
    }
    if (strcmp(from, to) == 0) {
        return send_text(req, "200 OK", "ok\n"); /* rename to the same name: never remove it */
    }
    remove(to); /* FatFS will not rename over an existing target */
    if (rename(from, to) != 0) {
        return send_text(req, "409 Conflict", "rename failed\n");
    }
    return send_text(req, "200 OK", "ok\n");
}

/* --------------------------------------------------------------- lifecycle -- */

static const httpd_uri_t kRoutes[] = {
    {.uri = "/", .method = HTTP_GET, .handler = h_index},
    {.uri = "/api/list", .method = HTTP_GET, .handler = h_list},
    {.uri = "/api/get", .method = HTTP_GET, .handler = h_get},
    {.uri = "/api/put", .method = HTTP_POST, .handler = h_put},
    {.uri = "/api/mkdir", .method = HTTP_POST, .handler = h_mkdir},
    {.uri = "/api/rm", .method = HTTP_POST, .handler = h_rm},
    {.uri = "/api/mv", .method = HTTP_POST, .handler = h_mv},
};

int fileshare_http_start(const char* root, const char* code) {
    if (root == NULL || code == NULL || code[0] == '\0') return MOS_FILESHARE_ERR_ARG;
    if (s_server != NULL) return MOS_FILESHARE_OK;

    snprintf(s_root, sizeof(s_root), "%s", root);
    snprintf(s_code, sizeof(s_code), "%s", code);

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = MOS_FILESHARE_PORT;
    cfg.max_uri_handlers = (uint16_t)(sizeof(kRoutes) / sizeof(kRoutes[0]));
    cfg.max_open_sockets = 3;
    cfg.stack_size = 8192;
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = 20;
    cfg.send_wait_timeout = 20;
    /* Exact matches only: a wildcard "/" would swallow every /api/... route. */

    esp_err_t err = httpd_start(&s_server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        s_server = NULL;
        return MOS_FILESHARE_ERR_SERVER;
    }
    for (size_t i = 0; i < sizeof(kRoutes) / sizeof(kRoutes[0]); ++i) {
        err = httpd_register_uri_handler(s_server, &kRoutes[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register %s failed: %s", kRoutes[i].uri, esp_err_to_name(err));
            httpd_stop(s_server);
            s_server = NULL;
            return MOS_FILESHARE_ERR_SERVER;
        }
    }
    atomic_store(&s_requests, 0);
    ESP_LOGI(TAG, "serving %s on port %d", s_root, MOS_FILESHARE_PORT);
    return MOS_FILESHARE_OK;
}

uint32_t fileshare_http_requests(void) {
    return (uint32_t)atomic_load(&s_requests);
}

int fileshare_http_stop(void) {
    if (s_server == NULL) return MOS_FILESHARE_OK;
    httpd_stop(s_server);
    s_server = NULL;
    ESP_LOGI(TAG, "server stopped");
    return MOS_FILESHARE_OK;
}
