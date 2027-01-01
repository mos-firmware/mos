/*
 * Host implementation of the Mos app ABI (struct mos_api) on top of LVGL.
 *
 * This is the "device runtime" for desktop previews: widgets are real LVGL
 * objects, storage is a real directory, and callbacks fire exactly where the
 * firmware would fire them (UI thread, in response to events).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "mos_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Drawable area below the status bar: the Metalio panel is 684x1216 portrait. */
#define SIM_STATUS_BAR_HEIGHT 44
#define SIM_APP_WIDTH 684
#define SIM_APP_HEIGHT 1172

typedef struct {
    const char *app_id;  /* used as the data folder name, e.g. "hello" */
    const char *data_dir; /* root for app data and settings.ini */
    int32_t width;
    int32_t height;
} sim_api_config;

/* Creates the root container and returns the API table to hand to the app. */
const struct mos_api *sim_api_init(const sim_api_config *config);
void *sim_api_root(void);

/* Scripted input, called by sim_main between frames. */
void sim_input_tap(int32_t x, int32_t y);
void sim_input_text(const char *utf8);
void sim_input_key(mos_key_t key, const char *text);

/* True after the app called api->exit(). */
bool sim_exit_requested(void);

/* Number of host calls made so far, printed with --verbose. */
uint32_t sim_api_call_count(void);

#ifdef __cplusplus
}
#endif
