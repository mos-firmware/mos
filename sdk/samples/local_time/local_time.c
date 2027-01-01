/* Public local-date/time snapshot consumer (P1-09).
 *
 * Exercises the append-only ABI field after audio_prev: feature/cap/NULL
 * fallbacks, old shorter table, version/size validation with untouched output,
 * offset clamp, valid/invalid clock policy and UTC time_epoch coexistence.
 * Uses only the public SDK header. */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "mos_api.h"

static bool local_time_ready(const struct mos_api* api) {
    if (api == NULL || api->abi_version < MOS_ABI_VERSION) return false;
    if (!MOS_HAS_FIELD(api, local_time_snapshot)) return false;
    if ((api->caps & MOS_CAP_LOCAL_TIME) == 0) return false;
    return api->local_time_snapshot != NULL;
}

static void snapshot_init(mos_local_time_snapshot_t* snap) {
    memset(snap, 0, sizeof(*snap));
    snap->struct_size = (uint32_t)sizeof(*snap);
    snap->version = MOS_LOCAL_TIME_SNAPSHOT_VERSION;
}

int mos_app_main(int argc, char** argv) {
    if (argc != 1 || argv == NULL || argv[0] == NULL) return 1;
    const struct mos_api* api = (const struct mos_api*)argv[0];

#define CHECK(cond, code)           \
    do {                            \
        if (!(cond)) return (code); \
    } while (0)

    CHECK(local_time_ready(api), 2);

    /* Old shorter table / missing cap / missing callback keep fallback. */
    struct mos_api old = *api;
    old.struct_size = (uint32_t)offsetof(struct mos_api, local_time_snapshot);
    CHECK(!MOS_HAS_FIELD(&old, local_time_snapshot), 3);
    CHECK(!local_time_ready(&old), 4);
    old = *api;
    old.caps &= ~(mos_caps_t)MOS_CAP_LOCAL_TIME;
    CHECK(!local_time_ready(&old), 5);
    old = *api;
    old.local_time_snapshot = NULL;
    CHECK(!local_time_ready(&old), 6);

    void* host = api->host_context;
    mos_local_time_snapshot_t snap;

    /* Validation errors leave the caller output untouched. */
    snapshot_init(&snap);
    snap.version = 99;
    snap.year = 1234;
    snap.valid = 9;
    CHECK(api->local_time_snapshot(host, &snap, (uint32_t)sizeof(snap)) ==
              MOS_ERR_UNSUPPORTED,
          7);
    CHECK(snap.version == 99 && snap.year == 1234 && snap.valid == 9, 8);

    snapshot_init(&snap);
    snap.year = 4321;
    CHECK(api->local_time_snapshot(host, &snap, 8) == MOS_ERR_INVALID, 9);
    CHECK(snap.year == 4321, 10);
    CHECK(api->local_time_snapshot(host, NULL, (uint32_t)sizeof(snap)) == MOS_ERR_INVALID,
          11);
    snapshot_init(&snap);
    snap.struct_size = 0;
    snap.year = 555;
    CHECK(api->local_time_snapshot(host, &snap, (uint32_t)sizeof(snap)) == MOS_ERR_INVALID,
          12);
    CHECK(snap.year == 555, 13);

    /* Known fixed offset: local date/time is coherent and UTC stays untouched. */
    const bool can_set = api->setting_set != NULL;
    if (can_set) {
        CHECK(api->setting_set(host, "locale.tz_offset_min", "480"), 14);
    }
    snapshot_init(&snap);
    CHECK(api->local_time_snapshot(host, &snap, (uint32_t)sizeof(snap)) == MOS_OK, 15);
    CHECK(snap.struct_size == (uint32_t)sizeof(snap) &&
              snap.version == MOS_LOCAL_TIME_SNAPSHOT_VERSION,
          16);
    CHECK(snap.offset_min == (can_set ? 480 : 0), 17);
    if (snap.valid != 0) {
        CHECK(snap.valid == 1 && snap.utc_epoch > 0, 18);
        CHECK(snap.year >= 1970 && snap.year <= 2099 && snap.month >= 1 &&
                  snap.month <= 12 && snap.day >= 1 && snap.day <= 31 &&
                  snap.hour >= 0 && snap.hour <= 23 && snap.minute >= 0 &&
                  snap.minute <= 59 && snap.second >= 0 && snap.second <= 59 &&
                  snap.weekday >= 0 && snap.weekday <= 6,
              19);
    } else {
        CHECK(snap.year == 0 && snap.month == 0 && snap.day == 0 && snap.hour == 0 &&
                  snap.minute == 0 && snap.second == 0 && snap.weekday == 0,
              20);
    }

    if (can_set) {
        CHECK(api->setting_set(host, "locale.tz_offset_min", "2000"), 21);
        snapshot_init(&snap);
        CHECK(api->local_time_snapshot(host, &snap, (uint32_t)sizeof(snap)) == MOS_OK &&
                  snap.offset_min == 840,
              22);
        CHECK(api->setting_set(host, "locale.tz_offset_min", "-2000"), 23);
        snapshot_init(&snap);
        CHECK(api->local_time_snapshot(host, &snap, (uint32_t)sizeof(snap)) == MOS_OK &&
                  snap.offset_min == -840,
              24);
        CHECK(api->setting_set(host, "locale.tz_offset_min", "0"), 25);
        snapshot_init(&snap);
        CHECK(api->local_time_snapshot(host, &snap, (uint32_t)sizeof(snap)) == MOS_OK &&
                  snap.offset_min == 0,
              26);
    }

    CHECK(api->time_epoch != NULL && api->time_epoch(host) >= 0, 27);

    if (api->label != NULL && api->root != NULL) {
        mos_rect_t rect = {24, 24, api->width - 48, 64};
        api->label(host, api->root(host), rect, "Local time API: passed");
    }
    return 0;
#undef CHECK
}
