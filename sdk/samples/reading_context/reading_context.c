/* Simulator contract regression consumer; no reader implementation or private API. */
#include "mos_api.h"
#include <string.h>
static mos_result_t query(const struct mos_api* api, mos_reading_context_t* out, uint32_t bytes) {
    if (!MOS_HAS_FIELD(api, reading_context_get) || !(api->caps & MOS_CAP_READING_CONTEXT) ||
        !api->reading_context_get) return MOS_ERR_UNSUPPORTED;
    return api->reading_context_get(api->host_context, out, bytes);
}
int mos_app_main(int argc, char** argv) {
    if (argc != 1 || !argv || !argv[0]) return 1;
    const struct mos_api* api = (const struct mos_api*)argv[0];
    mos_reading_context_t out = {0};
    out.struct_size = sizeof(out); out.version = MOS_READING_CONTEXT_VERSION;
    if (query(api, &out, sizeof(out)) != MOS_OK || (out.flags & MOS_READING_CTX_ACTIVE) ||
        out.title[0] || out.quote[0]) return 2;
    out.version = 99; out.flags = 0x12345678;
    if (query(api, &out, sizeof(out)) != MOS_ERR_UNSUPPORTED || out.flags != 0x12345678) return 3;
    out.version = MOS_READING_CONTEXT_VERSION;
    if (query(api, &out, 8) != MOS_ERR_INVALID || out.flags != 0x12345678) return 4;
    if (query(api, 0, sizeof(out)) != MOS_ERR_INVALID) return 5;
    struct mos_api old = *api;
    old.struct_size = offsetof(struct mos_api, reading_context_get);
    if (query(&old, &out, sizeof(out)) != MOS_ERR_UNSUPPORTED) return 6;
    old = *api; old.reading_context_get = 0;
    if (query(&old, &out, sizeof(out)) != MOS_ERR_UNSUPPORTED) return 7;
    old = *api; old.caps &= ~(mos_caps_t)MOS_CAP_READING_CONTEXT;
    if (query(&old, &out, sizeof(out)) != MOS_ERR_UNSUPPORTED) return 8;
    if (api->label && api->root) {
        mos_rect_t rect = {24,24,600,160};
        api->label(api->host_context, api->root(api->host_context), rect,
                   "Reading context API: 7 checks passed");
    }
    return 0;
}
