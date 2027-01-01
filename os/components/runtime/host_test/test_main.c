/* Host tests for the runtime logic that does not need a device:
 * JSON, manifest validation, path rules, zip reading, install/remove/registry
 * and (when a RISC-V ELF is supplied) load + relocation.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "mos_elf.h"
#include "mos_hash.h"
#include "mos_json.h"
#include "mos_netpolicy.h"
#include "mos_redact.h"
#include "mos_rt.h"
#include "mos_zip.h"
#include "mos_audio_mock.h"

extern void mos_host_set_sd_root(const char* root);
extern int test_reading_context(const char* sd);
extern int test_intents(const char* sd);
extern int test_storage_replace(const char* sd);
extern void mos_host_set_fat_no_overwrite(bool enabled);

/* Inject failures at the activation/rollback rename and deletion boundaries. */
static int s_rename_fault;
static bool s_fat_no_overwrite;
static char s_unlink_fault[512];
int __real_rename(const char* from, const char* to);
int __real_unlink(const char* path);

static bool ends_with(const char* text, const char* suffix) {
    size_t n = strlen(text), m = strlen(suffix);
    return n >= m && strcmp(text + n - m, suffix) == 0;
}

int __wrap_rename(const char* from, const char* to) {
    if (s_fat_no_overwrite) {
        /* Emulate ESP-IDF FatFS f_rename: destination must not exist. */
        struct stat st;
        if (stat(to, &st) == 0) {
            errno = EEXIST;
            return -1;
        }
    }
    bool activation = strstr(from, "/.tmp.hello.") && ends_with(to, "/hello");
    bool backup_restore = strstr(from, "/.old.hello.") && ends_with(to, "/hello");
    bool data_restore = strstr(from, "/.tmp.hello.") && ends_with(to, "/hello/data");
    if (s_rename_fault && (activation || (s_rename_fault == 1 && backup_restore) ||
                           (s_rename_fault == 2 && data_restore))) {
        errno = EIO;
        return -1;
    }
    return __real_rename(from, to);
}

int __wrap_unlink(const char* path) {
    if (s_unlink_fault[0] != '\0' && strcmp(path, s_unlink_fault) == 0) {
        errno = EIO;
        return -1;
    }
    return __real_unlink(path);
}

static int s_failures;

void mos_host_set_fat_no_overwrite(bool enabled) {
    s_fat_no_overwrite = enabled;
}

#define CHECK(cond, ...)                                                        \
    do {                                                                        \
        if (!(cond)) {                                                          \
            ++s_failures;                                                       \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                \
            fprintf(stderr, __VA_ARGS__);                                       \
            fputc('\n', stderr);                                                \
        }                                                                       \
    } while (0)

static void test_json(void) {
    mos_json_doc_t doc;
    const char* text = "{\"a\":\"x\",\"n\":12,\"list\":[1,2],\"ok\":true}";
    int32_t root = mos_json_parse(&doc, text, strlen(text));
    CHECK(root >= 0, "valid json rejected: %s", doc.error);
    if (root < 0) {
        return;
    }
    uint32_t len = 0;
    const char* a = mos_json_string(&doc, mos_json_member(&doc, root, "a"), &len);
    CHECK(a != NULL && len == 1 && a[0] == 'x', "string member");
    int64_t n = 0;
    CHECK(mos_json_int(&doc, mos_json_member(&doc, root, "n"), &n) && n == 12,
          "integer member");
    int32_t list = mos_json_member(&doc, root, "list");
    int32_t first = mos_json_array_first(&doc, list);
    int64_t value = 0;
    CHECK(mos_json_int(&doc, first, &value) && value == 1, "array first");
    CHECK(mos_json_int(&doc, mos_json_next(&doc, first), &value) && value == 2,
          "array second");

    const char* broken = "{\"a\":}";
    CHECK(mos_json_parse(&doc, broken, strlen(broken)) < 0, "broken json accepted");
    const char* trailing = "{} x";
    CHECK(mos_json_parse(&doc, trailing, strlen(trailing)) < 0, "trailing data accepted");

    const char* escaped = "{\"a\":\"\\u00e9\"}";
    root = mos_json_parse(&doc, escaped, strlen(escaped));
    CHECK(root >= 0, "escaped json rejected");
    if (root >= 0) {
        const char* value_str =
            mos_json_string(&doc, mos_json_member(&doc, root, "a"), &len);
        CHECK(value_str != NULL && len == 2 && (uint8_t)value_str[0] == 0xC3 &&
                  (uint8_t)value_str[1] == 0xA9,
              "unicode escape");
    }
}

static const char* kValidManifest =
    "{\"id\":\"hello\",\"name\":\"你好\",\"nameEn\":\"Hello\","
    "\"description\":\"desc\",\"descriptionEn\":\"Desc en\","
    "\"version\":\"0.1.0\",\"abiVersion\":2,\"entry\":\"app.elf\","
    "\"permissions\":[\"shared-storage\",\"net\"],\"size\":1234,"
    "\"sha256\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"}";

static void test_manifest(void) {
    mos_manifest_t manifest;
    char err[96];
    err[0] = '\0';
    CHECK(mos_manifest_parse(kValidManifest, strlen(kValidManifest), &manifest, err,
                             sizeof(err)) == 0,
          "valid manifest rejected: %s", err);
    CHECK(strcmp(manifest.id, "hello") == 0, "id");
    CHECK(strcmp(manifest.name_en, "Hello") == 0, "nameEn");
    CHECK(strcmp(manifest.description, "desc") == 0, "description");
    CHECK(strcmp(manifest.description_en, "Desc en") == 0, "descriptionEn");
    CHECK(manifest.abi_version == 2, "abiVersion");
    CHECK(manifest.size == 1234 && manifest.has_sha256, "size/sha");
    CHECK(manifest.permissions == (MOS_PERM_NET | MOS_PERM_SHARED_STORAGE),
          "permissions parsed to the wrong bits: %u", manifest.permissions);

    const char* cases[] = {
        "{\"id\":\"Hello\",\"name\":\"x\",\"version\":\"1.0.0\",\"abiVersion\":2,\"entry\":\"a\"}",
        "{\"id\":\"hello\",\"name\":\"x\",\"version\":\"1.0\",\"abiVersion\":2,\"entry\":\"a\"}",
        "{\"id\":\"hello\",\"name\":\"x\",\"version\":\"1.0.0\",\"abiVersion\":1,\"entry\":\"a\"}",
        "{\"id\":\"hello\",\"name\":\"x\",\"version\":\"1.0.0\",\"abiVersion\":2}",
        "{\"id\":\"hello\",\"name\":\"x\",\"version\":\"1.0.0\",\"abiVersion\":2,\"entry\":\"/a\"}",
        "{\"id\":\"hello\",\"name\":\"x\",\"version\":\"1.0.0\",\"abiVersion\":2,\"entry\":\"../a\"}",
        "{\"id\":\"hello\",\"name\":\"x\",\"version\":\"1.0.0\",\"abiVersion\":2,\"entry\":\"a\",\"permissions\":[\"root\"]}",
        "{\"id\":\"hello\",\"name\":\"x\",\"version\":\"1.0.0\",\"abiVersion\":2,\"entry\":\"a\",\"size\":0}",
        "{\"id\":\"hello\",\"name\":\"x\",\"version\":\"1.0.0\",\"abiVersion\":2,\"entry\":\"a\",\"sha256\":\"xyz\"}",
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        CHECK(mos_manifest_parse(cases[i], strlen(cases[i]), &manifest, err,
                                 sizeof(err)) != 0,
              "invalid manifest accepted (#%zu)", i);
    }

    const char* secrets_manifest =
        "{\"id\":\"vault\",\"name\":\"Vault\",\"version\":\"1.0.0\","
        "\"abiVersion\":2,\"entry\":\"app.elf\",\"permissions\":[\"secrets\",\"net\"]}";
    CHECK(mos_manifest_parse(secrets_manifest, strlen(secrets_manifest), &manifest, err,
                             sizeof(err)) == 0,
          "secrets permission rejected: %s", err);
    CHECK((manifest.permissions & (MOS_PERM_SECRETS | MOS_PERM_NET)) ==
              (MOS_PERM_SECRETS | MOS_PERM_NET),
          "secrets permission bits: %u", manifest.permissions);

    const char* user_manifest =
        "{\"id\":\"notes\",\"name\":\"Notes\",\"version\":\"1.0.0\","
        "\"abiVersion\":2,\"entry\":\"app.elf\","
        "\"permissions\":[\"user-read\",\"user-write\",\"shared-storage\"]}";
    CHECK(mos_manifest_parse(user_manifest, strlen(user_manifest), &manifest, err,
                             sizeof(err)) == 0,
          "user-area permissions rejected: %s", err);
    CHECK((manifest.permissions &
           (MOS_PERM_USER_READ | MOS_PERM_USER_WRITE | MOS_PERM_SHARED_STORAGE)) ==
              (MOS_PERM_USER_READ | MOS_PERM_USER_WRITE | MOS_PERM_SHARED_STORAGE),
          "user-area permission bits: %u", manifest.permissions);

    const char* bad_user_manifest =
        "{\"id\":\"notes\",\"name\":\"Notes\",\"version\":\"1.0.0\","
        "\"abiVersion\":2,\"entry\":\"app.elf\",\"permissions\":[\"user-delete\"]}";
    CHECK(mos_manifest_parse(bad_user_manifest, strlen(bad_user_manifest), &manifest,
                             err, sizeof(err)) != 0,
          "unknown user permission accepted");

    const char* audio_manifest =
        "{\"id\":\"player\",\"name\":\"Player\",\"version\":\"1.0.0\","
        "\"abiVersion\":2,\"entry\":\"app.elf\",\"permissions\":[\"audio\",\"user-read\"]}";
    CHECK(mos_manifest_parse(audio_manifest, strlen(audio_manifest), &manifest, err,
                             sizeof(err)) == 0,
          "audio permission rejected: %s", err);
    CHECK((manifest.permissions & (MOS_PERM_AUDIO | MOS_PERM_USER_READ)) ==
              (MOS_PERM_AUDIO | MOS_PERM_USER_READ),
          "audio permission bits: %u", manifest.permissions);

    const char* sd_manifest =
        "{\"id\":\"reader\",\"name\":\"Reader\",\"version\":\"1.0.0\","
        "\"abiVersion\":2,\"entry\":\"app.elf\",\"permissions\":[\"sd-read\"]}";
    CHECK(mos_manifest_parse(sd_manifest, strlen(sd_manifest), &manifest, err,
                             sizeof(err)) == 0,
          "sd-read permission rejected: %s", err);
    CHECK((manifest.permissions & MOS_PERM_SD_READ) == MOS_PERM_SD_READ,
          "sd-read permission bits: %u", manifest.permissions);
}

static void test_netpolicy(void) {
    CHECK(mos_url_allowed("https://example.com/path?q=1"), "https rejected");
    CHECK(!mos_url_allowed("http://example.com/path"), "public http allowed");
    CHECK(mos_url_allowed("http://192.168.1.5:8080/"), "LAN http rejected");
    CHECK(mos_url_allowed("http://localhost:5005/"), "localhost http rejected");
    CHECK(mos_url_allowed("http://10.0.0.9/"), "10/8 http rejected");
    CHECK(mos_url_allowed("http://172.16.3.4/"), "172.16/12 http rejected");
    CHECK(mos_url_allowed("http://[::1]:9000/"), "::1 http rejected");
    CHECK(!mos_url_allowed("http://user:pass@192.168.1.5/"), "userinfo accepted");
    CHECK(!mos_url_allowed("ftp://example.com/"), "ftp accepted");

    mos_url_t url;
    CHECK(mos_url_parse("https://[::1]:8443/a?b=c", &url), "ipv6 url parse");
    CHECK(url.https && url.port == 8443 && strcmp(url.path, "/a?b=c") == 0,
          "ipv6 url fields");
    CHECK(mos_url_parse("http://192.168.0.2", &url) && strcmp(url.path, "/") == 0,
          "empty path");
    CHECK(!mos_url_parse("https://host/bad path", &url), "space accepted");
}

static void test_redaction(void) {
    char out[512];
    mos_redact_url("https://h/p?token=abc&x=1&api_key=zzz#frag", out, sizeof(out));
    CHECK(strstr(out, "token=REDACTED") != NULL, "token not redacted: %s", out);
    CHECK(strstr(out, "api_key=REDACTED") != NULL, "api_key not redacted: %s", out);
    CHECK(strstr(out, "x=1") != NULL, "benign query param lost: %s", out);
    CHECK(strstr(out, "abc") == NULL && strstr(out, "zzz") == NULL,
          "secret leaked: %s", out);

    mos_redact_headers(
        "Authorization: Bearer abc\r\nX-Test: ok\r\nCookie: a=b\r\nX-Api-Key: k\r\n"
        "CF-Access-Client-Secret: s3cret\r\n",
        out, sizeof(out));
    CHECK(strstr(out, "Authorization: REDACTED") != NULL, "auth header: %s", out);
    CHECK(strstr(out, "Cookie: REDACTED") != NULL, "cookie header: %s", out);
    CHECK(strstr(out, "X-Api-Key: REDACTED") != NULL, "api key header: %s", out);
    CHECK(strstr(out, "CF-Access-Client-Secret: REDACTED") != NULL,
          "cf access secret header: %s", out);
    CHECK(strstr(out, "X-Test: ok") != NULL, "benign header lost: %s", out);
    CHECK(strstr(out, "Bearer") == NULL && strstr(out, "a=b") == NULL &&
              strstr(out, "s3cret") == NULL,
          "header secret leaked: %s", out);
}

static void test_paths(void) {
    const char* good[] = {"a.txt", "notes/x.md", "a/b/c", "assets/icon.png"};
    for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); ++i) {
        CHECK(mos_path_valid_rel(good[i]), "rejected a valid path: %s", good[i]);
    }
    const char* bad[] = {"", "/x", "../x", "a/../b", "a//b", "a\\b", "a:b",
                         "a/./b", "x/", "a*b", "a?b", "a\"b", NULL};
    for (size_t i = 0; bad[i] != NULL; ++i) {
        CHECK(!mos_path_valid_rel(bad[i]), "accepted an invalid path: %s", bad[i]);
    }
}

static void test_user_paths(const char* sd) {
    char out[512];
    char expect[512];

    CHECK(mos_path_user_prefix("user", NULL), "bare user not recognised");
    CHECK(mos_path_user_prefix("user/vault/note.md", NULL), "user/ prefix not recognised");
    CHECK(!mos_path_user_prefix("users/x", NULL), "users/ treated as the user area");
    CHECK(!mos_path_user_prefix("userdata", NULL), "userdata treated as the user area");
    CHECK(!mos_path_user_prefix("vault/user/x", NULL), "nested user/ treated as the area");
    CHECK(!mos_path_user_prefix(NULL, NULL), "NULL treated as the user area");

    CHECK(mos_path_user_resolve(out, sizeof(out), "user/vault/note.md", false),
          "valid user path rejected");
    snprintf(expect, sizeof(expect), "%s/metalio/e-ink/user/vault/note.md", sd);
    CHECK(strcmp(out, expect) == 0, "mapped to %s (want %s)", out, expect);

    CHECK(mos_path_user_resolve(out, sizeof(out), "user", true), "bare user root rejected");
    snprintf(expect, sizeof(expect), "%s/metalio/e-ink/user", sd);
    CHECK(strcmp(out, expect) == 0, "user root mapped to %s (want %s)", out, expect);
    CHECK(!mos_path_user_resolve(out, sizeof(out), "user", false),
          "bare user accepted as a file path");

    const char* bad[] = {"user/", "user//x", "user/../x", "user/a/../b", "user/./x",
                         "user\\x", "user/a\\b", "/user/x", "user/a:b", "user/a*b",
                         "user/a?b", "user/a\"b", NULL};
    for (size_t i = 0; bad[i] != NULL; ++i) {
        CHECK(!mos_path_user_resolve(out, sizeof(out), bad[i], true),
              "accepted an unsafe user path: %s", bad[i]);
    }

    CHECK(!mos_user_access(0, false), "no permission reads");
    CHECK(!mos_user_access(0, true), "no permission writes");
    CHECK(mos_user_access(MOS_PERM_USER_READ, false), "user-read cannot read");
    CHECK(!mos_user_access(MOS_PERM_USER_READ, true), "user-read can write");
    CHECK(mos_user_access(MOS_PERM_USER_WRITE, true), "user-write cannot write");
    CHECK(mos_user_access(MOS_PERM_USER_WRITE, false), "user-write does not imply read");
}

static void test_sd_paths(const char* sd) {
    char out[512];
    char expect[512];

    CHECK(mos_path_sd_prefix("sd", NULL), "bare sd not recognised");
    CHECK(mos_path_sd_prefix("sd/Books/a.epub", NULL), "sd/ prefix not recognised");
    CHECK(!mos_path_sd_prefix("sdcard/x", NULL), "sdcard/ treated as the card root");
    CHECK(!mos_path_sd_prefix("Books/sd/x", NULL), "nested sd/ treated as the card root");
    CHECK(!mos_path_sd_prefix(NULL, NULL), "NULL treated as the card root");

    CHECK(mos_path_sd_resolve(out, sizeof(out), "sd/Books/a.epub", false),
          "valid sd path rejected");
    snprintf(expect, sizeof(expect), "%s/Books/a.epub", sd);
    CHECK(strcmp(out, expect) == 0, "mapped to %s (want %s)", out, expect);

    CHECK(mos_path_sd_resolve(out, sizeof(out), "sd", true), "bare sd root rejected");
    CHECK(strcmp(out, sd) == 0, "sd root mapped to %s (want %s)", out, sd);
    CHECK(!mos_path_sd_resolve(out, sizeof(out), "sd", false),
          "bare sd accepted as a file path");

    const char* bad[] = {"sd/", "sd//x", "sd/../x", "sd/a/../b", "sd/./x",
                         "sd\\x", "sd/a\\b", "/sd/x", "sd/a:b", "sd/a*b",
                         "sd/a?b", "sd/a\"b", NULL};
    for (size_t i = 0; bad[i] != NULL; ++i) {
        CHECK(!mos_path_sd_resolve(out, sizeof(out), bad[i], true),
              "accepted an unsafe sd path: %s", bad[i]);
    }

    CHECK(!mos_sd_access(0), "no permission reads the card");
    CHECK(!mos_sd_access(MOS_PERM_USER_READ), "user-read grants whole-card read");
    CHECK(mos_sd_access(MOS_PERM_SD_READ), "sd-read cannot read");
}

static void test_hash(void) {
    uint8_t digest[32];
    char hex[65];
    mos_sha256_t* sha = mos_sha256_new();
    CHECK(sha != NULL, "sha alloc");
    if (sha == NULL) {
        return;
    }
    mos_sha256_update(sha, "abc", 3);
    mos_sha256_final(sha, digest);
    mos_sha256_free(sha);
    mos_sha256_hex(digest, hex);
    CHECK(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0,
          "sha256(abc) = %s", hex);
    CHECK(mos_crc32_buf("123456789", 9) == 0xCBF43926u, "crc32");
}

static bool exists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0;
}

static void test_zip(const char* package) {
    mos_zip_t* zip = NULL;
    char err[96] = {0};
    CHECK(mos_zip_open(package, &zip, err, sizeof(err)) == 0, "zip open: %s", err);
    if (zip == NULL) {
        return;
    }
    CHECK(mos_zip_count(zip) >= 2, "zip count %d", mos_zip_count(zip));
    int manifest = mos_zip_find(zip, "manifest.json");
    CHECK(manifest >= 0, "manifest entry missing");
    int entry = mos_zip_find(zip, "app.elf");
    CHECK(entry >= 0, "app.elf entry missing");
    if (entry >= 0) {
        uint32_t size = mos_zip_size(zip, entry);
        uint8_t* buffer = (uint8_t*)malloc(size > 0 ? size : 1);
        CHECK(buffer != NULL, "zip buffer alloc");
        if (buffer != NULL) {
            int got = mos_zip_read(zip, entry, buffer, size, err, sizeof(err));
            CHECK(got == (int)size, "zip read failed: %s", err);
            if (got >= 4) {
                CHECK(memcmp(buffer, "\x7f" "ELF", 4) == 0, "entry bytes");
            }
            free(buffer);
        }
    }
    mos_zip_close(zip);
}

static void test_install(const char* package, const char* badsha, const char* sd) {
    mos_host_set_sd_root(sd);
    mos_registry_scan();
    CHECK(mos_registry_count() == 0, "started with apps: %d", mos_registry_count());

    /* The public API takes a path relative to the SD root. */
    const char* package_rel = strrchr(package, '/');
    const char* badsha_rel = strrchr(badsha, '/');
    package_rel = package_rel != NULL ? package_rel + 1 : package;
    badsha_rel = badsha_rel != NULL ? badsha_rel + 1 : badsha;

    char app_dir[256];
    char manifest_path[300];
    char elf_path[300];
    char data_dir[300];
    char data_file[320];
    snprintf(app_dir, sizeof(app_dir), "%s/metalio/e-ink/apps/hello", sd);
    snprintf(manifest_path, sizeof(manifest_path), "%s/manifest.json", app_dir);
    snprintf(elf_path, sizeof(elf_path), "%s/app.elf", app_dir);
    snprintf(data_dir, sizeof(data_dir), "%s/data", app_dir);
    snprintf(data_file, sizeof(data_file), "%s/notes.txt", data_dir);

    char err[96];
    int rc = mos_pkg_install(package_rel, err, sizeof(err));
    CHECK(rc == 0, "install failed: %s", err);
    CHECK(exists(manifest_path), "manifest not installed");
    CHECK(exists(elf_path), "elf not installed");
    char enabled_path[340];
    snprintf(enabled_path, sizeof(enabled_path), "%s/%s", app_dir, ".enabled");
    CHECK(exists(enabled_path), "enabled marker not installed");

    CHECK(mos_registry_scan() == 1, "registry count after install: %d",
          mos_registry_count());
    const mos_app_record_t* record = mos_registry_find("hello");
    CHECK(record != NULL, "registry lookup");
    if (record != NULL) {
        CHECK(strcmp(record->info.version, "0.1.0") == 0, "registry version");
        CHECK(strcmp(record->entry, "app.elf") == 0, "registry entry");
    }

    /* Old data survives an upgrade. */
    mos_mkdir_p(data_dir);
    FILE* file = fopen(data_file, "wb");
    CHECK(file != NULL, "create data file");
    if (file != NULL) {
        fputs("keep me", file);
        fclose(file);
    }
    CHECK(mos_pkg_install(package_rel, err, sizeof(err)) == 0, "reinstall: %s", err);
    CHECK(exists(data_file), "data lost on upgrade");

    /* A tampered package must not disturb the working install. */
    rc = mos_pkg_install(badsha_rel, err, sizeof(err));
    CHECK(rc != 0, "tampered package accepted");
    CHECK(exists(elf_path), "failed install damaged the old app");
    CHECK(exists(data_file), "failed install damaged the app data");

    /* A failed rollback must retain the only copies for recovery. */
    for (int fault = 1; fault <= 2; ++fault) {
        char staging[320], staged_data[350], backup[320];
        snprintf(staging, sizeof(staging), "%s/metalio/e-ink/apps/.tmp.hello.0", sd);
        snprintf(staged_data, sizeof(staged_data), "%s/data", staging);
        snprintf(backup, sizeof(backup), "%s/metalio/e-ink/apps/.old.hello.0", sd);
        s_rename_fault = fault;
        rc = mos_pkg_install(package_rel, err, sizeof(err));
        s_rename_fault = 0;
        CHECK(rc != 0, "activation failure accepted");
        CHECK(exists(staged_data), "rollback discarded the only data copy");
        if (fault == 1) {
            CHECK(exists(backup), "rollback discarded the old app");
            CHECK(rename(backup, app_dir) == 0, "restore old app");
        }
        CHECK(exists(elf_path), "old app missing after recovery");
        CHECK(rename(staged_data, data_dir) == 0, "restore app data");
        CHECK(exists(data_file), "old data missing after recovery");
        mos_rm_rf(staging);
    }

    /* A failed deletion during keep-data removal must report failure, keep the
     * data and rescan the registry even though other files were removed. */
    char extra_path[320];
    snprintf(extra_path, sizeof(extra_path), "%s/asset.txt", app_dir);
    FILE* extra = fopen(extra_path, "wb");
    CHECK(extra != NULL, "create extra app file");
    if (extra != NULL) {
        fputs("asset", extra);
        fclose(extra);
    }
    snprintf(s_unlink_fault, sizeof(s_unlink_fault), "%s", extra_path);
    err[0] = '\0';
    rc = mos_pkg_remove("hello", true, err, sizeof(err));
    s_unlink_fault[0] = '\0';
    CHECK(rc != 0, "remove reported success after a failed deletion");
    CHECK(err[0] != '\0', "failed remove left err empty");
    CHECK(exists(extra_path), "failed file was removed anyway");
    CHECK(exists(data_file), "data lost after failed keep-data remove");
    CHECK(mos_registry_count() == 0, "registry still lists app after manifest removal: %d",
          mos_registry_count());

    /* Uninstall keeping data (the retry must now succeed). */
    CHECK(mos_pkg_remove("hello", true, err, sizeof(err)) == 0, "remove keep_data: %s",
          err);
    CHECK(!exists(extra_path), "failed file survived retry");
    CHECK(!exists(manifest_path), "manifest still present after remove");
    CHECK(exists(data_file), "data removed despite keep_data");
    CHECK(mos_registry_scan() == 0, "registry not empty after remove");

    /* Reinstall and uninstall for real. */
    CHECK(mos_pkg_install(package_rel, err, sizeof(err)) == 0, "install #3: %s", err);
    CHECK(mos_pkg_remove("hello", false, err, sizeof(err)) == 0, "remove: %s", err);
    CHECK(!exists(app_dir), "app directory survived remove");
}

static bool write_text(const char* path, const char* text) {
    FILE* file = fopen(path, "wb");
    if (file == NULL) {
        return false;
    }
    fputs(text, file);
    fclose(file);
    return true;
}

static bool copy_file(const char* source, const char* target) {
    FILE* in = fopen(source, "rb");
    if (in == NULL) {
        return false;
    }
    FILE* out = fopen(target, "wb");
    if (out == NULL) {
        fclose(in);
        return false;
    }
    char buffer[4096];
    size_t got = 0;
    bool ok = true;
    while ((got = fread(buffer, 1, sizeof(buffer), in)) > 0) {
        if (fwrite(buffer, 1, got, out) != got) {
            ok = false;
            break;
        }
    }
    if (ferror(in)) {
        ok = false;
    }
    if (fclose(out) != 0) {
        ok = false;
    }
    fclose(in);
    return ok;
}

static void test_catalog(const char* package, const char* sd) {
    mos_host_set_sd_root(sd);
    char catalog_dir[512];
    char package_path[600];
    char junk_path[600];
    snprintf(catalog_dir, sizeof(catalog_dir), "%s/metalio/e-ink/catalog", sd);
    CHECK(mos_mkdir_p(catalog_dir), "create catalog dir");
    snprintf(package_path, sizeof(package_path), "%s/hello.mospkg", catalog_dir);
    CHECK(copy_file(package, package_path), "copy catalog package");
    snprintf(junk_path, sizeof(junk_path), "%s/junk.mospkg", catalog_dir);
    CHECK(write_text(junk_path, "not a package"), "write junk catalog file");

    mos_catalog_item_t items[4];
    int n = mos_catalog_scan(items, 4);
    CHECK(n == 1, "catalog count: %d", n);
    if (n == 1) {
        CHECK(strcmp(items[0].id, "hello") == 0, "catalog id: %s", items[0].id);
        CHECK(strcmp(items[0].name, "Hello") == 0, "catalog name: %s", items[0].name);
        CHECK(strcmp(items[0].version, "0.1.0") == 0, "catalog version: %s",
              items[0].version);
        CHECK(strcmp(items[0].path, "metalio/e-ink/catalog/hello.mospkg") == 0,
              "catalog path: %s", items[0].path);
        CHECK(!items[0].installed, "catalog item already installed");
        CHECK(items[0].description[0] == '\0', "catalog description: %s",
              items[0].description);
    }
    char err[96] = {0};
    CHECK(mos_pkg_install(items[0].path, err, sizeof(err)) == 0,
          "catalog install failed: %s", err);
    n = mos_catalog_scan(items, 4);
    CHECK(n == 1 && items[0].installed &&
              strcmp(items[0].installed_version, "0.1.0") == 0,
          "catalog installed state: n=%d installed=%d version=%s", n,
          n > 0 ? items[0].installed : 0,
          n > 0 ? items[0].installed_version : "");
    CHECK(mos_pkg_remove("hello", false, err, sizeof(err)) == 0,
          "catalog cleanup remove: %s", err);
    n = mos_catalog_scan(items, 4);
    CHECK(n == 1 && !items[0].installed, "catalog still installed after remove");
}

static void make_app(const char* sd, const char* id, const char* permissions) {
    char app_root[512];
    char path[600];
    snprintf(app_root, sizeof(app_root), "%s/metalio/e-ink/apps/%s", sd, id);
    CHECK(mos_mkdir_p(app_root), "mkdir %s", app_root);
    snprintf(path, sizeof(path), "%s/app.elf", app_root);
    CHECK(write_text(path, "not really an elf"), "write %s", path);
    snprintf(path, sizeof(path), "%s/manifest.json", app_root);
    char manifest[512];
    snprintf(manifest, sizeof(manifest),
             "{\"id\":\"%s\",\"name\":\"%s\",\"version\":\"1.0.0\",\"abiVersion\":2,"
             "\"entry\":\"app.elf\",\"permissions\":%s}",
             id, id, permissions);
    CHECK(write_text(path, manifest), "write %s", path);
}

static const char* read_user_file(const char* sd, const char* rel, char* out,
                                  size_t cap) {
    char path[700];
    snprintf(path, sizeof(path), "%s/metalio/e-ink/user/%s", sd, rel);
    FILE* file = fopen(path, "rb");
    if (file == NULL) {
        out[0] = '\0';
        return out;
    }
    size_t got = fread(out, 1, cap - 1, file);
    out[got] = '\0';
    fclose(file);
    return out;
}

static void test_user_area(const char* sd) {
    char user_root[512];
    char vault[600];
    char note[700];
    mos_user_root_path(user_root, sizeof(user_root));
    snprintf(vault, sizeof(vault), "%s/vault", user_root);
    snprintf(note, sizeof(note), "%s/note.md", vault);
    CHECK(mos_mkdir_p(vault), "create user vault");
    CHECK(write_text(note, "hello"), "seed user note");

    make_app(sd, "reader", "[\"user-read\"]");
    make_app(sd, "writer", "[\"user-write\"]");
    make_app(sd, "plain", "[]");
    mos_abi_init();
    mos_registry_scan();
    CHECK(mos_registry_count() == 3, "user-area apps: %d", mos_registry_count());

    char list[2048];
    char buffer[32];

    /* --- user-read only ------------------------------------------------ */
    mos_abi_bind_app("reader");
    const struct mos_api* api = mos_abi_table();
    int32_t n = api->dir_list(NULL, "user", list, sizeof(list));
    CHECK(n > 0 && strstr(list, "\"name\":\"vault\"") != NULL,
          "user-read dir_list failed (%d): %s", (int)n, n > 0 ? list : "");

    n = api->dir_list(NULL, "user/vault", list, sizeof(list));
    CHECK(n > 0 && strstr(list, "\"name\":\"note.md\"") != NULL &&
              strstr(list, "\"type\":\"file\"") != NULL &&
              strstr(list, "\"size\":5") != NULL,
          "user-read subdir listing: %s", n > 0 ? list : "");

    void* file = api->file_open(NULL, "user/vault/note.md", MOS_FILE_READ);
    CHECK(file != NULL, "user-read open failed");
    if (file != NULL) {
        memset(buffer, 0, sizeof(buffer));
        int32_t got = api->file_read(NULL, file, buffer, sizeof(buffer) - 1);
        CHECK(got == 5 && strcmp(buffer, "hello") == 0, "user-read content: %d '%s'",
              (int)got, buffer);
        CHECK(api->file_size(NULL, file) == 5, "user-read file_size");
        CHECK(api->file_write(NULL, file, "X", 1) == MOS_ERR_DENIED,
              "write through a read-only handle was not denied");
        api->file_close(NULL, file);
    }

    CHECK(api->file_open(NULL, "user/vault/note.md", MOS_FILE_WRITE) == NULL,
          "user-read opened a write handle");
    CHECK(api->file_open(NULL, "user/vault/new.md",
                         MOS_FILE_WRITE | MOS_FILE_CREATE) == NULL,
          "user-read created a file");
    CHECK(api->file_truncate(NULL, "user/vault/note.md", 0) == MOS_ERR_DENIED,
          "user-read truncated a file");
    CHECK(api->file_remove(NULL, "user/vault/note.md") == MOS_ERR_DENIED,
          "user-read removed a file");
    CHECK(api->file_rename(NULL, "user/vault/note.md", "user/vault/renamed.md") ==
              MOS_ERR_DENIED,
          "user-read renamed a file");
    CHECK(api->dir_create(NULL, "user/vault/tmp") == MOS_ERR_DENIED,
          "user-read created a directory");
    CHECK(exists(note), "user-read damaged the file it could not write");

    /* --- user-write (implies read) ------------------------------------- */
    mos_abi_bind_app("writer");
    api = mos_abi_table();
    CHECK(api->dir_create(NULL, "user/vault/tmp") == MOS_OK, "user-write dir_create");
    {
        char tmp[700];
        snprintf(tmp, sizeof(tmp), "%s/vault/tmp", user_root);
        CHECK(mos_dir_exists(tmp), "user-write dir_create did not create %s", tmp);
    }

    CHECK((api->caps & MOS_CAP_FILE_EXCLUSIVE) != 0, "exclusive creation advertised");
    const uint32_t exclusive = MOS_FILE_WRITE | MOS_FILE_CREATE | MOS_FILE_EXCLUSIVE;
    file = api->file_open(NULL, "user/vault/tmp/w.txt", exclusive);
    CHECK(file != NULL, "user-write create failed");
    if (file != NULL) {
        CHECK(api->file_write(NULL, file, "abc", 3) == 3, "user-write write");
        api->file_close(NULL, file);
    }
    file = api->file_open(NULL, "user/vault/tmp/w.txt", MOS_FILE_READ);
    CHECK(api->file_open(NULL, "user/vault/tmp/w.txt", exclusive) == NULL,
          "exclusive create refused a collision");
    CHECK(file != NULL, "user-write cannot read its own file");
    char kept[3];
    CHECK(file && api->file_read(NULL, file, kept, sizeof(kept)) == 3 &&
          memcmp(kept, "abc", 3) == 0, "exclusive collision preserved bytes");
    if (file != NULL) {
        api->file_close(NULL, file);
    }
    CHECK(api->file_truncate(NULL, "user/vault/tmp/w.txt", 1) == MOS_OK,
          "user-write truncate");
    CHECK(api->file_rename(NULL, "user/vault/tmp/w.txt", "user/vault/tmp/w2.txt") ==
              MOS_OK,
          "user-write rename");
    CHECK(api->file_remove(NULL, "user/vault/tmp/w2.txt") == MOS_OK,
          "user-write remove");

    n = api->dir_list(NULL, "user/vault/tmp", list, sizeof(list));
    CHECK(n == 2 && strcmp(list, "[]") == 0, "empty user dir listing: %s",
          n >= 0 ? list : "");

    /* Prefix boundary and path safety through the real wrappers. */
    file = api->file_open(NULL, "userx/y.txt", MOS_FILE_WRITE | MOS_FILE_CREATE);
    CHECK(file != NULL, "userx/ must stay app-relative");
    if (file != NULL) {
        api->file_close(NULL, file);
    }
    {
        char app_data[512];
        char app_file[600];
        mos_app_data_path(app_data, sizeof(app_data), "writer");
        snprintf(app_file, sizeof(app_file), "%s/userx/y.txt", app_data);
        CHECK(exists(app_file), "userx/ did not land in app data");
    }
    char outside[600];
    snprintf(outside, sizeof(outside), "%s/metalio/e-ink/evil.txt", sd);
    remove(outside);
    CHECK(api->file_open(NULL, "user/../evil.txt",
                         MOS_FILE_WRITE | MOS_FILE_CREATE) == NULL,
          "user/.. escaped the area");
    CHECK(!exists(outside), "user/.. wrote outside the area");
    CHECK(api->file_open(NULL, "user//x", MOS_FILE_WRITE | MOS_FILE_CREATE) == NULL,
          "user// accepted");
    CHECK(api->file_open(NULL, "user", MOS_FILE_READ) == NULL,
          "bare user opened as a file");
    CHECK(api->dir_create(NULL, "user/a/../../b") == MOS_ERR_INVALID,
          "dir_create accepted ..");

    /* --- no permissions: no change for app paths, DENIED for user ----- */
    mos_abi_bind_app("plain");
    api = mos_abi_table();
    CHECK(api->dir_list(NULL, "user", list, sizeof(list)) == MOS_ERR_DENIED,
          "app without user-read listed the user area");
    CHECK(api->file_open(NULL, "user/vault/note.md", MOS_FILE_READ) == NULL,
          "app without user-read opened a user file");
    CHECK(api->file_truncate(NULL, "user/vault/note.md", 0) == MOS_ERR_DENIED,
          "app without user-write truncated a user file");
    CHECK(api->file_remove(NULL, "user/vault/note.md") == MOS_ERR_DENIED,
          "app without user-write removed a user file");
    CHECK(api->file_rename(NULL, "user/vault/note.md", "user/vault/x.md") ==
              MOS_ERR_DENIED,
          "app without user-write renamed a user file");
    CHECK(api->dir_create(NULL, "user/nope") == MOS_ERR_DENIED,
          "app without user-write created a user directory");

    file = api->file_open(NULL, "local.txt", MOS_FILE_WRITE | MOS_FILE_CREATE);
    CHECK(file != NULL, "app-relative create changed for apps without permissions");
    if (file != NULL) {
        api->file_close(NULL, file);
    }
    n = api->dir_list(NULL, "", list, sizeof(list));
    CHECK(n > 0 && strstr(list, "\"name\":\"local.txt\"") != NULL,
          "app-relative listing changed: %s", n > 0 ? list : "");

    char check[16];
    CHECK(strcmp(read_user_file(sd, "vault/note.md", check, sizeof(check)), "hello") == 0,
          "user file content changed unexpectedly");
    mos_abi_release_app();
}

static void test_sd_area(const char* sd) {
    char books[600];
    char book[700];
    snprintf(books, sizeof(books), "%s/Books", sd);
    snprintf(book, sizeof(book), "%s/Device.epub", books);
    CHECK(mos_mkdir_p(books), "create sd Books dir");
    CHECK(write_text(book, "PK-epub"), "seed sd book");

    make_app(sd, "scanner", "[\"sd-read\"]");
    make_app(sd, "nocard", "[\"user-read\"]");
    mos_abi_init();
    mos_registry_scan();

    char list[2048];
    char buffer[32];

    mos_abi_bind_app("scanner");
    const struct mos_api* api = mos_abi_table();
    int32_t n = api->dir_list(NULL, "sd", list, sizeof(list));
    CHECK(n > 0 && strstr(list, "\"name\":\"Books\"") != NULL &&
              strstr(list, "\"type\":\"dir\"") != NULL,
          "sd-read dir_list failed (%d): %s", (int)n, n > 0 ? list : "");

    n = api->dir_list(NULL, "sd/Books", list, sizeof(list));
    CHECK(n > 0 && strstr(list, "\"name\":\"Device.epub\"") != NULL &&
              strstr(list, "\"size\":7") != NULL,
          "sd-read subdir listing: %s", n > 0 ? list : "");

    void* file = api->file_open(NULL, "sd/Books/Device.epub", MOS_FILE_READ);
    CHECK(file != NULL, "sd-read open failed");
    if (file != NULL) {
        memset(buffer, 0, sizeof(buffer));
        int32_t got = api->file_read(NULL, file, buffer, sizeof(buffer) - 1);
        CHECK(got == 7 && strcmp(buffer, "PK-epub") == 0, "sd-read content: %d '%s'",
              (int)got, buffer);
        CHECK(api->file_size(NULL, file) == 7, "sd-read file_size");
        CHECK(api->file_write(NULL, file, "X", 1) == MOS_ERR_DENIED,
              "write through an sd-read handle was not denied");
        api->file_close(NULL, file);
    }

    CHECK(api->file_open(NULL, "sd/Books/Device.epub", MOS_FILE_WRITE) == NULL,
          "sd-read opened a write handle");
    CHECK(api->file_open(NULL, "sd/Books/new.epub",
                         MOS_FILE_WRITE | MOS_FILE_CREATE) == NULL,
          "sd-read created a file");
    CHECK(api->file_truncate(NULL, "sd/Books/Device.epub", 0) == MOS_ERR_DENIED,
          "sd-read truncated a file");
    CHECK(api->file_remove(NULL, "sd/Books/Device.epub") == MOS_ERR_DENIED,
          "sd-read removed a file");
    CHECK(api->file_rename(NULL, "sd/Books/Device.epub", "sd/Books/x.epub") ==
              MOS_ERR_DENIED,
          "sd-read renamed a file");
    CHECK(api->dir_create(NULL, "sd/Books/tmp") == MOS_ERR_DENIED,
          "sd-read created a directory");
    CHECK(exists(book), "sd-read damaged the file it could not write");
    file = api->file_open(NULL, "sd/Books/Device.epub", MOS_FILE_READ);
    CHECK(file != NULL, "sd-read could not reopen after denied writes");
    if (file != NULL) {
        api->file_close(NULL, file);
    }
    CHECK(api->file_open(NULL, "sd/../evil.txt", MOS_FILE_WRITE | MOS_FILE_CREATE) == NULL,
          "sd/.. escaped the card root");
    CHECK(api->file_open(NULL, "sd//x", MOS_FILE_READ) == NULL, "sd// accepted");
    CHECK(api->file_open(NULL, "sd", MOS_FILE_READ) == NULL,
          "bare sd opened as a file");

    /* sdx/... must remain app-relative. */
    file = api->file_open(NULL, "sdx/y.txt", MOS_FILE_WRITE | MOS_FILE_CREATE);
    CHECK(file != NULL, "sdx/ must stay app-relative");
    if (file != NULL) {
        api->file_close(NULL, file);
    }

    mos_abi_bind_app("nocard");
    api = mos_abi_table();
    CHECK(api->dir_list(NULL, "sd", list, sizeof(list)) == MOS_ERR_DENIED,
          "app without sd-read listed the card");
    CHECK(api->file_open(NULL, "sd/Books/Device.epub", MOS_FILE_READ) == NULL,
          "app without sd-read opened a card file");
    mos_abi_release_app();
}

static void test_audio(const char* sd) {
    char user_root[512];
    char shared_root[512];
    char app_data[512];
    char expect[700];
    mos_audio_info_t info;

    mos_user_root_path(user_root, sizeof(user_root));
    mos_shared_root_path(shared_root, sizeof(shared_root));

    make_app(sd, "mute", "[]");
    make_app(sd, "player", "[\"audio\"]");
    make_app(sd, "readerplayer", "[\"audio\",\"user-read\"]");
    mos_abi_init();
    CHECK(mos_registry_scan() >= 3, "audio apps missing: %d", mos_registry_count());
    CHECK(mos_registry_find("player") != NULL, "player not registered");

    /* --- no manifest permission: the whole group is denied -------------- */
    mos_audio_mock_reset();
    mos_abi_bind_app("mute");
    const struct mos_api* api = mos_abi_table();
    CHECK((api->caps & MOS_CAP_AUDIO) == 0,
          "MOS_CAP_AUDIO advertised without the permission");
    CHECK(api->audio_play(NULL, "song.mp3", 0) == MOS_ERR_DENIED, "play not denied");
    CHECK(api->audio_pause(NULL) == MOS_ERR_DENIED, "pause not denied");
    CHECK(api->audio_resume(NULL) == MOS_ERR_DENIED, "resume not denied");
    CHECK(api->audio_stop(NULL) == MOS_ERR_DENIED, "stop not denied");
    CHECK(api->audio_seek_ms(NULL, 1000) == MOS_ERR_DENIED, "seek not denied");
    CHECK(api->audio_volume(NULL, 50) == MOS_ERR_DENIED, "volume not denied");
    CHECK(api->audio_route(NULL, MOS_AUDIO_ROUTE_LOCAL) == MOS_ERR_DENIED,
          "route not denied");
    CHECK(api->audio_info(NULL, &info) == MOS_ERR_DENIED, "info not denied");
    CHECK(mos_audio_mock.calls == 0, "denied app reached the audio service (%d calls)",
          mos_audio_mock.calls);

    /* --- paths: app-relative, shared/ (read-only), user/ (user-read) ---- */
    mos_abi_bind_app("player");
    api = mos_abi_table();
    CHECK((api->caps & MOS_CAP_AUDIO) != 0, "MOS_CAP_AUDIO missing with the permission");

    /* Both gates are required: with the permission present, removing the
     * capability must still deny. */
    struct mos_api* mutable_table = mos_abi_table();
    mutable_table->caps &= ~MOS_CAP_AUDIO;
    CHECK(api->audio_play(NULL, "music/song.mp3", 0) == MOS_ERR_DENIED,
          "play allowed without MOS_CAP_AUDIO");
    mutable_table->caps |= MOS_CAP_AUDIO;

    CHECK(api->audio_play(NULL, "music/song.mp3", 0) == MOS_OK, "app-relative play");
    mos_app_data_path(app_data, sizeof(app_data), "player");
    snprintf(expect, sizeof(expect), "%s/music/song.mp3", app_data);
    CHECK(strcmp(mos_audio_mock.last_path, expect) == 0, "app path %s (want %s)",
          mos_audio_mock.last_path, expect);
    CHECK(!mos_audio_mock.loop_on, "loop leaked from a flags=0 play");

    CHECK(api->audio_play(NULL, "shared/books/a.mp3", 0) == MOS_OK, "shared play");
    snprintf(expect, sizeof(expect), "%s/books/a.mp3", shared_root);
    CHECK(strcmp(mos_audio_mock.last_path, expect) == 0, "shared path %s (want %s)",
          mos_audio_mock.last_path, expect);

    CHECK(api->audio_play(NULL, "loop.mp3", MOS_AUDIO_LOOP) == MOS_OK, "loop play");
    CHECK(mos_audio_mock.loop_on, "MOS_AUDIO_LOOP not applied");
    CHECK(mos_audio_mock.loop_start_ms == 0, "loop start %u",
          (unsigned)mos_audio_mock.loop_start_ms);
    CHECK(api->audio_play(NULL, "loop.mp3", 0) == MOS_OK, "play after loop");
    CHECK(!mos_audio_mock.loop_on, "loop stayed on for a flags=0 play");

    int calls = mos_audio_mock.calls;
    const char* bad[] = {"", "shared", "shared/", "shared/../x", "shared/a//b",
                         "/music/a.mp3", "../a.mp3", "a/./b", "a\\b", "a:b", NULL};
    for (size_t i = 0; bad[i] != NULL; ++i) {
        CHECK(api->audio_play(NULL, bad[i], 0) == MOS_ERR_INVALID,
              "accepted a bad play path: %s", bad[i]);
    }
    CHECK(api->audio_play(NULL, "song.mp3", 0x80000000u) == MOS_ERR_INVALID,
          "unknown play flags accepted");
    CHECK(mos_audio_mock.calls == calls, "an invalid path reached the service");

    CHECK(api->audio_play(NULL, "user/books/b.mp3", 0) == MOS_ERR_DENIED,
          "user/ allowed without user-read");
    mos_abi_bind_app("readerplayer");
    api = mos_abi_table();
    CHECK(api->audio_play(NULL, "user/books/b.mp3", 0) == MOS_OK, "user-read play");
    snprintf(expect, sizeof(expect), "%s/books/b.mp3", user_root);
    CHECK(strcmp(mos_audio_mock.last_path, expect) == 0, "user path %s (want %s)",
          mos_audio_mock.last_path, expect);
    CHECK(api->audio_play(NULL, "user", 0) == MOS_ERR_INVALID,
          "bare user accepted as a play path");
    CHECK(api->audio_play(NULL, "user/", 0) == MOS_ERR_INVALID, "user/ accepted");

    /* --- state + info --------------------------------------------------- */
    mos_abi_bind_app("player");
    api = mos_abi_table();
    mos_audio_mock_reset();
    CHECK(api->audio_play(NULL, "state.mp3", 0) == MOS_OK, "state play");
    mos_audio_mock.status.duration_ms = 5000;
    mos_audio_mock.status.sample_rate = 44100;
    mos_audio_mock.status.output_rate = 16000;
    mos_audio_mock.status.route = MOS_AUDIO_CHIP_ROUTE_BT; /* chip mode 2 */
    mos_audio_mock.status.volume = 42;

    CHECK(api->audio_info(NULL, &info) == MOS_OK, "info playing");
    CHECK(info.state == MOS_AUDIO_PLAYING, "state %d", (int)info.state);
    CHECK(info.position_ms == 0 && info.duration_ms == 5000, "pos %u dur %u",
          (unsigned)info.position_ms, (unsigned)info.duration_ms);
    CHECK(info.source_rate == 44100 && info.output_rate == 16000, "rates %u/%u",
          (unsigned)info.source_rate, (unsigned)info.output_rate);
    CHECK(info.route == MOS_AUDIO_ROUTE_BT, "route %u", (unsigned)info.route);
    CHECK(info.volume == 42, "volume %d", (int)info.volume);
    CHECK(info.track != NULL && strcmp(info.track, "state.mp3") == 0, "track %s",
          info.track != NULL ? info.track : "(null)");

    CHECK(api->audio_pause(NULL) == MOS_OK, "pause");
    CHECK(api->audio_info(NULL, &info) == MOS_OK && info.state == MOS_AUDIO_PAUSED,
          "not PAUSED after pause");
    CHECK(api->audio_resume(NULL) == MOS_OK, "resume");
    CHECK(api->audio_info(NULL, &info) == MOS_OK && info.state == MOS_AUDIO_PLAYING,
          "not PLAYING after resume");
    CHECK(api->audio_seek_ms(NULL, 2500) == MOS_OK, "seek");
    CHECK(api->audio_info(NULL, &info) == MOS_OK && info.position_ms == 2500,
          "position %u after seek", (unsigned)info.position_ms);
    CHECK(api->audio_stop(NULL) == MOS_OK, "stop");
    CHECK(api->audio_info(NULL, &info) == MOS_OK && info.state == MOS_AUDIO_IDLE,
          "not IDLE after stop");

    /* The service keeps the last state error; the ABI reports ERROR. */
    mos_audio_mock.status.error[0] = '\0';
    snprintf(mos_audio_mock.status.error, sizeof(mos_audio_mock.status.error),
             "cannot open MP3");
    CHECK(api->audio_info(NULL, &info) == MOS_OK && info.state == MOS_AUDIO_ERROR,
          "not ERROR after a decode failure");

    /* --- volume / route, and idle control errors ------------------------ */
    CHECK(api->audio_volume(NULL, 101) == MOS_ERR_INVALID, "volume > 100 accepted");
    CHECK(api->audio_volume(NULL, -1) == MOS_ERR_INVALID, "volume < 0 accepted");
    CHECK(api->audio_volume(NULL, 55) == MOS_OK, "volume");
    CHECK(mos_audio_mock.status.volume == 55, "volume not applied");

    CHECK(api->audio_route(NULL, MOS_AUDIO_ROUTE_LOCAL) == MOS_OK, "route local");
    CHECK(mos_audio_mock.last_route == (int)MOS_AUDIO_CHIP_ROUTE_LOCAL,
          "local mapped to chip mode %d", mos_audio_mock.last_route);
    CHECK(api->audio_route(NULL, MOS_AUDIO_ROUTE_BT) == MOS_OK, "route bt");
    CHECK(mos_audio_mock.last_route == (int)MOS_AUDIO_CHIP_ROUTE_BT,
          "bt mapped to chip mode %d", mos_audio_mock.last_route);
    CHECK(api->audio_route(NULL, 2) == MOS_ERR_INVALID, "unknown route accepted");

    CHECK(api->audio_pause(NULL) == MOS_ERR_INVALID, "pause while idle accepted");
    CHECK(api->audio_seek_ms(NULL, 10) == MOS_ERR_INVALID, "seek while idle accepted");

    /* --- error mapping -------------------------------------------------- */
    mos_audio_mock_reset();
    CHECK(api->audio_play(NULL, "mapped.mp3", 0) == MOS_OK, "mapping baseline");
    CHECK(api->audio_info(NULL, &info) == MOS_OK, "info after mapping play");
    const char* track = info.track;

    struct {
        int service;
        int32_t abi;
    } const play_cases[] = {
        {MOS_AUDIO_ENOENT, MOS_ERR_IO},
        {MOS_AUDIO_EIO, MOS_ERR_IO},
        {MOS_AUDIO_ERR, MOS_ERR_IO},
        {MOS_AUDIO_EINVAL, MOS_ERR_INVALID},
        {MOS_AUDIO_EBUSY, MOS_ERR_BUSY},
        {MOS_AUDIO_ENOTREADY, MOS_ERR_UNSUPPORTED},
        {MOS_AUDIO_EUNSUPPORTED, MOS_ERR_UNSUPPORTED},
    };
    for (size_t i = 0; i < sizeof(play_cases) / sizeof(play_cases[0]); ++i) {
        mos_audio_mock.play_rc = play_cases[i].service;
        CHECK(api->audio_play(NULL, "mapped-fail.mp3", 0) == play_cases[i].abi,
              "service %d mapped to the wrong code", play_cases[i].service);
    }
    CHECK(api->audio_info(NULL, &info) == MOS_OK && strcmp(info.track, track) == 0,
          "a failed play replaced track");

    mos_audio_mock.control_rc = MOS_AUDIO_EBUSY;
    CHECK(api->audio_route(NULL, MOS_AUDIO_ROUTE_BT) == MOS_ERR_BUSY,
          "route busy not mapped");
    mos_audio_mock.control_rc = MOS_AUDIO_ENOTREADY;
    CHECK(api->audio_stop(NULL) == MOS_ERR_UNSUPPORTED, "not-ready not mapped");
    mos_audio_mock.control_rc = MOS_AUDIO_OK;
    mos_audio_mock.play_rc = MOS_AUDIO_OK;

    /* --- release clears the bounded track copy -------------------------- */
    mos_abi_release_app();
    mos_abi_bind_app("player");
    api = mos_abi_table();
    CHECK(api->audio_info(NULL, &info) == MOS_OK && info.track[0] == '\0',
          "track survived release: %s", info.track);
    mos_abi_release_app();
}

static void test_elf(const char* elf_path) {
    mos_elf_image_t* image = NULL;
    char err[96] = {0};
    CHECK(mos_elf_load(elf_path, &image, err, sizeof(err)) == 0, "elf load: %s", err);
    if (image == NULL) {
        return;
    }
    static const mos_elf_sym_t kImports[] = {
        {"memcpy", (void*)(uintptr_t)memcpy},
        {"memset", (void*)(uintptr_t)memset},
        {"memmove", (void*)(uintptr_t)memmove},
    };
    mos_elf_symtab_t imports = {.syms = kImports, .count = 3};
    CHECK(mos_elf_relocate(image, &imports, err, sizeof(err)) == 0,
          "elf relocate: %s (missing=%s)", err,
          mos_elf_missing_symbol(image) != NULL ? mos_elf_missing_symbol(image) : "-");
    CHECK(mos_elf_export(image, "mos_app_main") != NULL ||
              mos_elf_missing_symbol(image) == NULL,
          "entry lookup");
    mos_elf_unload(image);
}

#include "test_audio_session_extra.inc"
#include "test_time_snapshot_extra.inc"
#include "test_microphone_extra.inc"
#include "test_web_fetch_extra.inc"

int main(int argc, char** argv) {
    if (argc < 4) {
        fprintf(stderr,
                "usage: %s <package.mospkg> <badsha.mospkg> <sd-root> [hello.elf]\n",
                argv[0]);
        return 2;
    }
    mos_host_set_sd_root(argv[3]);
    test_json();
    test_manifest();
    test_paths();
    test_user_paths(argv[3]);
    test_sd_paths(argv[3]);
    test_hash();
    test_netpolicy();
    test_redaction();
    test_zip(argv[1]);
    test_install(argv[1], argv[2], argv[3]);
    test_catalog(argv[1], argv[3]);
    test_user_area(argv[3]);
    test_sd_area(argv[3]);
    test_audio(argv[3]);
    test_audio_session(argv[3]);
    test_audio_queue(argv[3]);
    test_microphone(argv[3]);
    test_web_fetch(argv[3]);
    test_time_snapshot(argv[3]);
    s_failures += test_reading_context(argv[3]);
    s_failures += test_intents(argv[3]);
    s_failures += test_storage_replace(argv[3]);
    if (argc > 4) {
        test_elf(argv[4]);
    } else {
        fprintf(stderr, "note: no ELF supplied, loader test skipped\n");
    }
    if (s_failures != 0) {
        fprintf(stderr, "%d test(s) failed\n", s_failures);
        return 1;
    }
    printf("all runtime host tests passed\n");
    return 0;
}
