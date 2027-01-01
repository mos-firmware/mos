/* {{NAME}} — Mos app skeleton.
 *
 * Rules of the road (docs/ARCHITECTURE.md):
 *  - check abi_version, MOS_HAS_FIELD and caps before using anything
 *  - use app-relative paths. Shared storage is read-only. User files need permissions.
 *  - e-ink: coalesced redraws, display_refresh() on view changes only
 *  - no libc beyond the runtime's exported mem/str helpers
 */
#include "mos_api.h"

static const struct mos_api* api;
static void* message;

static void OnTap(void* widget, mos_event_t event, void* data, void* context) {
    (void)widget;
    (void)data;
    (void)context;
    if (event != MOS_EVENT_CLICK) {
        return;
    }
    api->set_text(api->host_context, message, "It works.");
    if (MOS_HAS_FIELD(api, display_refresh) && api->display_refresh) {
        api->display_refresh(api->host_context, MOS_REFRESH_PARTIAL);
    }
}

int mos_app_main(int argc, char** argv) {
    if (argc != 1 || argv == NULL || argv[0] == NULL) {
        return 1;
    }
    api = (const struct mos_api*)argv[0];
    if (api->abi_version != 2 ||
        (api->caps & (MOS_CAP_UI | MOS_CAP_FONTS)) != (MOS_CAP_UI | MOS_CAP_FONTS)) {
        return 2;
    }

    void* host = api->host_context;
    void* root = api->root(host);
    const int w = api->width;

    api->label(host, root, (mos_rect_t){28, 28, w - 56, 40}, "{{NAME}}");
    message = api->label(host, root, (mos_rect_t){28, 84, w - 56, 40}, "Tap the button.");
    api->button(host, root, (mos_rect_t){28, 150, w - 56, 64}, "Tap me", OnTap, NULL);
    return 0;
}
