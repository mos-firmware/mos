/* Host tests for os/components/services (no ESP-IDF, no device).
 *
 * Covers the parts that are pure logic:
 *   - logical key validation and NVS key mapping (15-byte limit),
 *   - settings defaults, string/int round-trips and a fake NVS persistence
 *     file that survives a store re-init,
 *   - civil-time conversion and clock formatting at fixed epochs/offsets.
 *
 * What still needs a device: real NVS behaviour on the shared partition, the
 * PCF8563 over I2C, SNTP, the TZ environment and mos_shell_toast().
 * Run with host_test/run.sh. */
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "mos_settings.h"
#include "mos_time_core.h"

static int g_failures;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            ++g_failures;                                               \
        }                                                               \
    } while (0)

#define CHECK_STR(got, want)                                                          \
    do {                                                                              \
        const char* g_ = (got);                                                       \
        const char* w_ = (want);                                                      \
        if (strcmp(g_, w_) != 0) {                                                    \
            printf("FAIL %s:%d: got \"%s\" want \"%s\"\n", __FILE__, __LINE__, g_, w_); \
            ++g_failures;                                                             \
        }                                                                             \
    } while (0)

/* ------------------------------------------------ fake, file-backed NVS --- */

#define FAKE_MAX_ENTRIES 32
#define FAKE_VALUE_MAX 256

typedef struct {
    char path[256];
    int count;
    struct {
        char key[MOS_SETTINGS_NVS_KEY_MAX];
        char value[FAKE_VALUE_MAX];
    } entries[FAKE_MAX_ENTRIES];
} fake_nvs_t;

static void copy_str(char* dst, size_t cap, const char* src) {
    size_t length = strlen(src);
    if (length >= cap) {
        length = cap - 1;
    }
    memcpy(dst, src, length);
    dst[length] = '\0';
}

static void fake_clear(fake_nvs_t* fake) {
    fake->count = 0;
    memset(fake->entries, 0, sizeof(fake->entries));
}

static int fake_find(fake_nvs_t* fake, const char* key) {
    for (int i = 0; i < fake->count; ++i) {
        if (strcmp(fake->entries[i].key, key) == 0) {
            return i;
        }
    }
    return -1;
}

static bool fake_save(fake_nvs_t* fake) {
    FILE* fp = fopen(fake->path, "w");
    if (fp == NULL) {
        return false;
    }
    for (int i = 0; i < fake->count; ++i) {
        fprintf(fp, "%s=%s\n", fake->entries[i].key, fake->entries[i].value);
    }
    fclose(fp);
    return true;
}

/* Simulates a reboot: the file is the only state that survives. */
static bool fake_load(fake_nvs_t* fake) {
    fake_clear(fake);
    FILE* fp = fopen(fake->path, "r");
    if (fp == NULL) {
        return true; /* no file yet = empty NVS */
    }
    char line[512];
    while (fgets(line, sizeof(line), fp) != NULL && fake->count < FAKE_MAX_ENTRIES) {
        char* newline = strchr(line, '\n');
        if (newline != NULL) {
            *newline = '\0';
        }
        char* equals = strchr(line, '=');
        if (equals == NULL || equals == line) {
            continue;
        }
        *equals = '\0';
        const char* key = line;
        const char* value = equals + 1;
        if (strlen(key) >= MOS_SETTINGS_NVS_KEY_MAX || strlen(value) >= FAKE_VALUE_MAX) {
            continue;
        }
        copy_str(fake->entries[fake->count].key, MOS_SETTINGS_NVS_KEY_MAX, key);
        copy_str(fake->entries[fake->count].value, FAKE_VALUE_MAX, value);
        ++fake->count;
    }
    fclose(fp);
    return true;
}

static bool fake_get(void* ctx, const char* key, char* out, uint32_t max_bytes) {
    fake_nvs_t* fake = ctx;
    const int index = fake_find(fake, key);
    if (index < 0) {
        out[0] = '\0';
        return false;
    }
    if (strlen(fake->entries[index].value) + 1 > max_bytes) {
        out[0] = '\0';
        return false;
    }
    copy_str(out, max_bytes, fake->entries[index].value);
    return true;
}

static bool fake_set(void* ctx, const char* key, const char* value) {
    fake_nvs_t* fake = ctx;
    int index = fake_find(fake, key);
    if (index < 0) {
        if (fake->count >= FAKE_MAX_ENTRIES) {
            return false;
        }
        index = fake->count++;
        copy_str(fake->entries[index].key, MOS_SETTINGS_NVS_KEY_MAX, key);
    }
    if (strlen(value) >= FAKE_VALUE_MAX) {
        return false;
    }
    copy_str(fake->entries[index].value, FAKE_VALUE_MAX, value);
    return fake_save(fake); /* NVS commit */
}

static const mos_settings_backend_t kFakeBackend = {
    .get = fake_get,
    .set = fake_set,
};

/* ------------------------------------------------------- key validation --- */

static void test_key_validation(void) {
    char nvs_key[MOS_SETTINGS_NVS_KEY_MAX];

    CHECK(!mos_settings_key_valid(NULL));
    CHECK(!mos_settings_key_valid(""));
    CHECK(mos_settings_key_valid("ui.clock24"));
    CHECK(mos_settings_key_valid("display.home_variant"));

    char max_key[MOS_SETTINGS_KEY_MAX + 2];
    memset(max_key, 'k', sizeof(max_key));
    max_key[MOS_SETTINGS_KEY_MAX] = '\0';
    CHECK(mos_settings_key_valid(max_key));
    max_key[MOS_SETTINGS_KEY_MAX] = 'k';
    max_key[MOS_SETTINGS_KEY_MAX + 1] = '\0';
    CHECK(!mos_settings_key_valid(max_key));

    CHECK(!mos_settings_key_valid("bad key"));      /* space is printable */
    CHECK(!mos_settings_key_valid("bad\nkey"));
    CHECK(!mos_settings_key_valid("caf\xc3\xa9"));  /* non-ASCII */

    /* A short safe key is stored verbatim. */
    CHECK(mos_settings_nvs_key("ui.clock24", nvs_key));
    CHECK_STR(nvs_key, "ui.clock24");

    /* display.home_variant (20 bytes) must not reach NVS. */
    CHECK(mos_settings_nvs_key("display.home_variant", nvs_key));
    CHECK(strlen(nvs_key) == 15);
    CHECK(nvs_key[0] == 'h');
    for (size_t i = 1; i < strlen(nvs_key); ++i) {
        CHECK((nvs_key[i] >= '0' && nvs_key[i] <= '9') || (nvs_key[i] >= 'a' && nvs_key[i] <= 'f'));
    }
    char other[MOS_SETTINGS_NVS_KEY_MAX];
    CHECK(mos_settings_nvs_key("display.home_variant_x", other));
    CHECK(strcmp(nvs_key, other) != 0);

    /* A short key that NVS would accept but we do not pass through is hashed
     * too, and the hash of a different key differs. */
    CHECK(mos_settings_nvs_key("a:b", nvs_key));
    CHECK(strlen(nvs_key) == 15);
    CHECK(mos_settings_nvs_key("a-b", other));
    CHECK(strcmp(nvs_key, other) != 0);

    CHECK(!mos_settings_nvs_key(NULL, nvs_key));
    CHECK(!mos_settings_nvs_key("", nvs_key));
}

/* ----------------------------------------------- defaults and round-trip --- */

static void test_defaults(fake_nvs_t* fake) {
    mos_settings_store_t store;
    mos_settings_store_init(&store, &kFakeBackend, fake);

    char out[32] = "garbage";
    CHECK(!mos_settings_store_get(&store, "missing.key", out, sizeof(out)));
    CHECK_STR(out, "");
    CHECK(mos_settings_store_get_int(&store, "missing.key", 0) == 0);
    CHECK(mos_settings_store_get_int(&store, "missing.key", -7) == -7);

    /* A malformed stored integer falls back instead of parsing a prefix. */
    CHECK(mos_settings_store_set(&store, "garbage", "12x"));
    CHECK(mos_settings_store_get_int(&store, "garbage", 99) == 99);
    CHECK(mos_settings_store_set(&store, "garbage", "-"));
    CHECK(mos_settings_store_get_int(&store, "garbage", 99) == 99);
}

static void test_roundtrip(fake_nvs_t* fake) {
    mos_settings_store_t store;
    mos_settings_store_init(&store, &kFakeBackend, fake);

    char out[64];
    CHECK(mos_settings_store_set(&store, "locale.language", "zh-CN"));
    CHECK(mos_settings_store_get(&store, "locale.language", out, sizeof(out)));
    CHECK_STR(out, "zh-CN");

    CHECK(mos_settings_store_set(&store, "locale.language", ""));
    CHECK(mos_settings_store_get(&store, "locale.language", out, sizeof(out)));
    CHECK_STR(out, "");

    /* Buffer too small: no partial copy. */
    CHECK(mos_settings_store_set(&store, "reader.title", "abcdef"));
    memset(out, 'x', sizeof(out));
    CHECK(!mos_settings_store_get(&store, "reader.title", out, 4));
    CHECK_STR(out, "");

    /* Integers, including the two places the old stub got wrong: negative
     * values and INT32_MIN. */
    CHECK(mos_settings_store_set_int(&store, "ui.clock24", 1));
    CHECK(mos_settings_store_get_int(&store, "ui.clock24", 0) == 1);
    CHECK(mos_settings_store_set_int(&store, "reader.percent", 0));
    CHECK(mos_settings_store_get_int(&store, "reader.percent", 9) == 0);
    CHECK(mos_settings_store_set_int(&store, "locale.tz_offset_min", -300));
    CHECK(mos_settings_store_get_int(&store, "locale.tz_offset_min", 0) == -300);

    /* Long logical keys (NVS limit is 15 bytes) round-trip through the hash. */
    CHECK(mos_settings_store_set_int(&store, "display.home_variant", 2));
    CHECK(mos_settings_store_get_int(&store, "display.home_variant", 0) == 2);

    char nvs_key[MOS_SETTINGS_NVS_KEY_MAX];
    CHECK(mos_settings_nvs_key("display.home_variant", nvs_key));
    CHECK(fake_find(fake, nvs_key) >= 0);

    CHECK(mos_settings_store_set_int(&store, "int.min", INT32_MIN));
    CHECK(mos_settings_store_get_int(&store, "int.min", 0) == INT32_MIN);
    CHECK(mos_settings_store_set_int(&store, "int.max", INT32_MAX));
    CHECK(mos_settings_store_get_int(&store, "int.max", 0) == INT32_MAX);
}

static void test_persistence(const char* path) {
    fake_nvs_t first;
    copy_str(first.path, sizeof(first.path), path);
    fake_clear(&first);
    fake_save(&first); /* truncate any leftovers */

    mos_settings_store_t store;
    mos_settings_store_init(&store, &kFakeBackend, &first);
    CHECK(mos_settings_store_set(&store, "display.home_variant", "2"));
    CHECK(mos_settings_store_set(&store, "locale.language", "zh-CN"));
    CHECK(mos_settings_store_set_int(&store, "locale.tz_offset_min", 480));

    /* "Reboot": a fresh backend reads only the file. */
    fake_nvs_t second;
    copy_str(second.path, sizeof(second.path), path);
    CHECK(fake_load(&second));
    CHECK(second.count == 3);

    mos_settings_store_t rebooted;
    mos_settings_store_init(&rebooted, &kFakeBackend, &second);
    char out[16];
    CHECK(mos_settings_store_get(&rebooted, "display.home_variant", out, sizeof(out)));
    CHECK_STR(out, "2");
    CHECK(mos_settings_store_get_int(&rebooted, "display.home_variant", -1) == 2);
    CHECK(mos_settings_store_get(&rebooted, "locale.language", out, sizeof(out)));
    CHECK_STR(out, "zh-CN");
    CHECK(mos_settings_store_get_int(&rebooted, "locale.tz_offset_min", 0) == 480);
}

/* ---------------------------------------------------- integer conversion --- */

static void test_int_conversion(void) {
    int32_t value = 0;

    CHECK(mos_settings_parse_int("0", &value) && value == 0);
    CHECK(mos_settings_parse_int("42", &value) && value == 42);
    CHECK(mos_settings_parse_int("-300", &value) && value == -300);
    CHECK(mos_settings_parse_int("2147483647", &value) && value == INT32_MAX);
    CHECK(mos_settings_parse_int("-2147483648", &value) && value == INT32_MIN);

    CHECK(!mos_settings_parse_int(NULL, &value));
    CHECK(!mos_settings_parse_int("", &value));
    CHECK(!mos_settings_parse_int("-", &value));
    CHECK(!mos_settings_parse_int("+5", &value));
    CHECK(!mos_settings_parse_int(" 7", &value));
    CHECK(!mos_settings_parse_int("7 ", &value));
    CHECK(!mos_settings_parse_int("12x", &value));
    CHECK(!mos_settings_parse_int("2147483648", &value));
    CHECK(!mos_settings_parse_int("-2147483649", &value));
    CHECK(!mos_settings_parse_int("1.5", &value));

    char text[16];
    CHECK(mos_settings_format_int(0, text, sizeof(text)));
    CHECK_STR(text, "0");
    CHECK(mos_settings_format_int(INT32_MIN, text, sizeof(text)));
    CHECK_STR(text, "-2147483648");
    CHECK(mos_settings_format_int(INT32_MAX, text, sizeof(text)));
    CHECK_STR(text, "2147483647");
    CHECK(!mos_settings_format_int(1, text, 1));  /* needs "1\0" */
    CHECK(!mos_settings_format_int(-1, text, 2)); /* needs "-1\0" */
}

/* ------------------------------------------------------------ civil time --- */

static void test_civil_time(void) {
    int64_t epoch = 0;

    CHECK(mos_time_from_civil(1970, 1, 1, 0, 0, 0, &epoch) && epoch == 0);
    CHECK(mos_time_from_civil(2026, 1, 1, 0, 0, 0, &epoch) && epoch == 1767225600LL);
    /* 2024-02-29T12:34:56Z, the leap day. */
    CHECK(mos_time_from_civil(2024, 2, 29, 12, 34, 56, &epoch) && epoch == 1709210096LL);

    CHECK(!mos_time_from_civil(2024, 2, 30, 0, 0, 0, &epoch));
    CHECK(!mos_time_from_civil(2023, 2, 29, 0, 0, 0, &epoch));
    CHECK(!mos_time_from_civil(2026, 13, 1, 0, 0, 0, &epoch));
    CHECK(!mos_time_from_civil(2026, 0, 1, 0, 0, 0, &epoch));
    CHECK(!mos_time_from_civil(2026, 1, 0, 0, 0, 0, &epoch));
    CHECK(!mos_time_from_civil(2026, 1, 1, 24, 0, 0, &epoch));
    CHECK(!mos_time_from_civil(2026, 1, 1, 0, 60, 0, &epoch));
    CHECK(!mos_time_from_civil(2026, 1, 1, 0, 0, 60, &epoch));
    CHECK(!mos_time_from_civil(1969, 12, 31, 23, 59, 59, &epoch));
    CHECK(!mos_time_from_civil(2100, 1, 1, 0, 0, 0, &epoch));

    CHECK(mos_time_days_in_month(2024, 2) == 29);
    CHECK(mos_time_days_in_month(2023, 2) == 28);
    CHECK(mos_time_days_in_month(2000, 2) == 29);
    CHECK(mos_time_days_in_month(1900, 2) == 28);
    CHECK(mos_time_days_in_month(2026, 4) == 30);

    mos_datetime_t dt;
    CHECK(mos_time_to_civil(1767225600LL, 0, &dt));
    CHECK(dt.year == 2026 && dt.month == 1 && dt.day == 1);
    CHECK(dt.hour == 0 && dt.minute == 0 && dt.second == 0);
    CHECK(dt.weekday == 4); /* Thursday */

    CHECK(mos_time_to_civil(1709210096LL, 0, &dt));
    CHECK(dt.year == 2024 && dt.month == 2 && dt.day == 29);
    CHECK(dt.hour == 12 && dt.minute == 34 && dt.second == 56);
    CHECK(dt.weekday == 4); /* Thursday */

    /* UTC-5 keeps the previous day. */
    CHECK(mos_time_to_civil(1767225600LL, -300, &dt));
    CHECK(dt.year == 2025 && dt.month == 12 && dt.day == 31);
    CHECK(dt.hour == 19 && dt.minute == 0);
    CHECK(dt.weekday == 3); /* Wednesday */

    /* UTC+5:30 crosses midnight the other way. */
    CHECK(mos_time_to_civil(1767225600LL, 330, &dt));
    CHECK(dt.year == 2026 && dt.month == 1 && dt.day == 1);
    CHECK(dt.hour == 5 && dt.minute == 30);

    CHECK(!mos_time_to_civil(0, 0, &dt));   /* "not set" sentinel */
    CHECK(!mos_time_to_civil(-1, 0, &dt));

    /* Every sampled date survives a round trip. */
    static const int32_t samples[][3] = {
        {1970, 1, 1}, {1999, 12, 31}, {2000, 2, 29}, {2026, 12, 31}, {2099, 12, 31},
    };
    for (size_t i = 0; i < sizeof(samples) / sizeof(samples[0]); ++i) {
        int64_t e = 0;
        mos_datetime_t back;
        CHECK(mos_time_from_civil(samples[i][0], samples[i][1], samples[i][2], 23, 59, 58, &e));
        CHECK(mos_time_to_civil(e, 0, &back));
        CHECK(back.year == samples[i][0] && back.month == samples[i][1] && back.day == samples[i][2]);
        CHECK(back.hour == 23 && back.minute == 59 && back.second == 58);
    }
}

static void test_clock_formatting(void) {
    char out[8];
    const int64_t new_year_2026 = 1767225600LL;

    CHECK(mos_time_format_clock(new_year_2026, 0, true, out, sizeof(out)));
    CHECK_STR(out, "00:00");
    CHECK(mos_time_format_clock(new_year_2026, 0, false, out, sizeof(out)));
    CHECK_STR(out, "12:00"); /* midnight in 12-hour form */

    CHECK(mos_time_format_clock(new_year_2026, 480, true, out, sizeof(out)));
    CHECK_STR(out, "08:00");
    CHECK(mos_time_format_clock(new_year_2026, 330, true, out, sizeof(out)));
    CHECK_STR(out, "05:30");
    CHECK(mos_time_format_clock(new_year_2026, -300, true, out, sizeof(out)));
    CHECK_STR(out, "19:00");
    CHECK(mos_time_format_clock(new_year_2026, -300, false, out, sizeof(out)));
    CHECK_STR(out, "7:00"); /* the shell's 12-hour style, no AM/PM */

    CHECK(mos_time_format_clock(new_year_2026 + 12 * 3600, 0, false, out, sizeof(out)));
    CHECK_STR(out, "12:00"); /* noon */
    CHECK(mos_time_format_clock(new_year_2026 + 12 * 3600, 0, true, out, sizeof(out)));
    CHECK_STR(out, "12:00");
    CHECK(mos_time_format_clock(new_year_2026 + 23 * 3600 + 59 * 60, 0, true, out, sizeof(out)));
    CHECK_STR(out, "23:59");

    /* Unset clock. */
    CHECK(!mos_time_format_clock(0, 480, true, out, sizeof(out)));
    CHECK_STR(out, "--:--");
    CHECK(!mos_time_format_clock(-1, 0, true, out, sizeof(out)));
    CHECK_STR(out, "--:--");

    /* Buffer too small for "HH:MM" + NUL. */
    CHECK(!mos_time_format_clock(new_year_2026, 0, true, out, 5));
}

int main(int argc, char** argv) {
    const char* persistence_path = argc > 1 ? argv[1] : "mos_services_test_nvs.txt";

    fake_nvs_t fake;
    copy_str(fake.path, sizeof(fake.path), persistence_path);
    fake_clear(&fake);

    test_key_validation();
    test_defaults(&fake);
    test_roundtrip(&fake);
    test_persistence(persistence_path);
    test_int_conversion();
    test_civil_time();
    test_clock_formatting();

    if (g_failures != 0) {
        printf("services host tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("services host tests: OK (%s)\n", persistence_path);
    return 0;
}
