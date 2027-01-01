/* Hello: the smallest real Mos app. Proves the ABI shape, not the looks. */
#include "mos_api.h"
#include <string.h>

static const struct mos_api* api;
static void* counter_label;
static int taps;

static void OnTap(void* widget, mos_event_t event, void* data, void* context) {
    (void)widget;
    (void)data;
    (void)context;
    if (event != MOS_EVENT_CLICK) {
        return;
    }
    ++taps;
    char text[32];
    int n = 0;
    text[n++] = 'T';
    text[n++] = 'a';
    text[n++] = 'p';
    text[n++] = 's';
    text[n++] = ':';
    text[n++] = ' ';
    text[n++] = (char)('0' + (taps % 10));
    text[n] = '\0';
    api->set_text(api->host_context, counter_label, text);
}

int mos_app_main(int argc, char** argv) {
    if (argc != 1 || argv == NULL || argv[0] == NULL) {
        return 1;
    }
    api = (const struct mos_api*)argv[0];
    if (api->abi_version != MOS_ABI_VERSION || !MOS_HAS_FIELD(api, text_area) ||
        (api->caps & (MOS_CAP_UI | MOS_CAP_FONTS)) != (MOS_CAP_UI | MOS_CAP_FONTS)) {
        return 2;
    }

    void* host = api->host_context;
    void* root = api->root(host);
    const int width = api->width;

    int32_t text_w = 0, text_h = 0;
    api->text_measure(host, NULL, "Hello from Mos", width, &text_w, &text_h);

    mos_rect_t title = {16, 16, width - 32, (int32_t)(text_h > 0 ? text_h : 24)};
    api->label(host, root, title, "Hello from Mos");

    mos_rect_t counter = {16, title.y + title.h + 12, width - 32, 24};
    counter_label = api->label(host, root, counter, "Taps: 0");

    mos_rect_t button = {16, counter.y + counter.h + 16, width - 32, 48};
    api->button(host, root, button, "Tap me", OnTap, NULL);

    api->toast(host, "Mos ABI 2");
    return 0;
}
