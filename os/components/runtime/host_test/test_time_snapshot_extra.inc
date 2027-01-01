/* P1-09 public local-date/time snapshot runtime tests.
 * Included from test_main.c:
 *   #include "test_time_snapshot_extra.inc"
 *   test_time_snapshot(argv[3]);
 * Uses the shared CHECK macro/s_failures from test_main.c and controllable
 * runtime service stubs in mos_abi_stubs.c. */

extern void mos_host_set_time_epoch(int64_t epoch);
extern void mos_host_set_local_snapshot(const mos_local_time_snapshot_t* snapshot);

static void local_snapshot_init(mos_local_time_snapshot_t* snap) {
    memset(snap, 0, sizeof(*snap));
    snap->struct_size = (uint32_t)sizeof(*snap);
    snap->version = MOS_LOCAL_TIME_SNAPSHOT_VERSION;
}

static void test_time_snapshot(const char* sd_root) {
    make_app(sd_root, "localtime", "[]");
    mos_abi_init();
    CHECK(mos_registry_scan() >= 1, "local-time apps missing");
    CHECK(mos_registry_find("localtime") != NULL, "local-time app not registered");
    mos_host_set_time_epoch(1767225600LL);
    mos_host_set_local_snapshot(NULL);
    mos_abi_bind_app("localtime");
    const struct mos_api* api = mos_abi_table();

    CHECK((api->caps & MOS_CAP_LOCAL_TIME) != 0,
          "MOS_CAP_LOCAL_TIME missing from runtime caps");
    CHECK(MOS_HAS_FIELD(api, local_time_snapshot) && api->local_time_snapshot != NULL,
          "local_time_snapshot field missing/NULL");
    CHECK(api->time_epoch(NULL) == 1767225600LL,
          "native time_epoch semantics changed");

    mos_local_time_snapshot_t known;
    memset(&known, 0, sizeof(known));
    known.valid = 1;
    known.offset_min = 480;
    known.utc_epoch = 1767225600LL;
    known.year = 2026;
    known.month = 1;
    known.day = 1;
    known.hour = 8;
    known.minute = 0;
    known.second = 0;
    known.weekday = 4;
    mos_host_set_local_snapshot(&known);

    mos_local_time_snapshot_t info;
    local_snapshot_init(&info);
    CHECK(api->local_time_snapshot(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK,
          "valid snapshot failed");
    CHECK(info.struct_size == (uint32_t)sizeof(info) &&
              info.version == MOS_LOCAL_TIME_SNAPSHOT_VERSION && info.valid == 1 &&
              info.offset_min == 480 && info.utc_epoch == 1767225600LL &&
              info.year == 2026 && info.month == 1 && info.day == 1 &&
              info.hour == 8 && info.minute == 00 && info.second == 0 &&
              info.weekday == 4,
          "snapshot payload mismatch");
    CHECK(info.struct_size == (uint32_t)sizeof(mos_local_time_snapshot_t),
          "snapshot size mismatch");

    /* Invalid version/size requests leave the caller output untouched. */
    local_snapshot_init(&info);
    info.version = 99;
    info.year = 1234;
    info.valid = 7;
    CHECK(api->local_time_snapshot(NULL, &info, (uint32_t)sizeof(info)) ==
              MOS_ERR_UNSUPPORTED,
          "bad snapshot version accepted");
    CHECK(info.version == 99 && info.year == 1234 && info.valid == 7,
          "version error modified the output");

    local_snapshot_init(&info);
    info.year = 4321;
    CHECK(api->local_time_snapshot(NULL, &info, 8) == MOS_ERR_INVALID,
          "short snapshot buffer accepted");
    CHECK(info.year == 4321 && info.version == MOS_LOCAL_TIME_SNAPSHOT_VERSION,
          "short buffer modified the output");

    CHECK(api->local_time_snapshot(NULL, NULL, (uint32_t)sizeof(info)) == MOS_ERR_INVALID,
          "NULL snapshot output accepted");

    local_snapshot_init(&info);
    info.struct_size = 0;
    info.year = 555;
    CHECK(api->local_time_snapshot(NULL, &info, (uint32_t)sizeof(info)) == MOS_ERR_INVALID,
          "snapshot struct_size mismatch accepted");
    CHECK(info.year == 555, "struct_size error modified the output");

    local_snapshot_init(&info);
    info.year = 777;
    CHECK(api->local_time_snapshot(NULL, &info, (uint32_t)sizeof(info) + 8) ==
              MOS_ERR_INVALID,
          "oversized out_size accepted");
    CHECK(info.year == 777, "oversized request modified the output");

    struct mos_api* mutable_table = mos_abi_table();
    mutable_table->caps &= ~(mos_caps_t)MOS_CAP_LOCAL_TIME;
    local_snapshot_init(&info);
    info.year = 888;
    CHECK(api->local_time_snapshot(NULL, &info, (uint32_t)sizeof(info)) == MOS_ERR_DENIED,
          "snapshot allowed without MOS_CAP_LOCAL_TIME");
    CHECK(info.year == 888, "capability denial modified the output");
    mutable_table->caps |= MOS_CAP_LOCAL_TIME;

    /* Old shorter table: appended field is absent; audio_prev offset stays. */
    struct mos_api old = *api;
    old.struct_size = (uint32_t)offsetof(struct mos_api, local_time_snapshot);
    CHECK(!MOS_HAS_FIELD(&old, local_time_snapshot),
          "old table saw local_time_snapshot");
    CHECK(MOS_HAS_FIELD(&old, audio_prev), "old table lost audio_prev");
    CHECK(offsetof(struct mos_api, local_time_snapshot) >
              offsetof(struct mos_api, audio_prev),
          "local_time_snapshot is not appended after audio_prev");

    /* Explicit unknown/unset clock: OK with valid=0 and zero date fields. */
    mos_host_set_local_snapshot(NULL);
    local_snapshot_init(&info);
    CHECK(api->local_time_snapshot(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK,
          "unset-clock snapshot failed");
    CHECK(info.valid == 0 && info.utc_epoch == 0 && info.offset_min == 0 &&
              info.year == 0 && info.month == 0 && info.day == 0 &&
              info.hour == 0 && info.minute == 0 && info.second == 0 &&
              info.weekday == 0,
          "unset clock invented date fields");

    mos_abi_release_app();
    mos_host_set_time_epoch(0);
    mos_host_set_local_snapshot(NULL);
}
