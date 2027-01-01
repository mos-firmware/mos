#pragma once

#include "mos_hal.h"

/* Stock 470 allows a cleanup after 15 partials. Keep mOS's extra weight for
 * menu replacements and wait for a natural break, never a key or game tick. */
enum { REFRESH_LIMIT = 15, REFRESH_SCREEN_WEIGHT = 5 };

typedef struct {
    unsigned partials;
    bool full;
    bool clean;
    bool transition;
    bool reading;
    bool requested;
} shell_refresh_t;

static inline void shell_refresh_request(shell_refresh_t* r, mos_hal_refresh_t mode) {
    r->requested = true;
    /* Several callbacks can land in one LVGL frame. A late partial hint
     * must not cancel an erase, keyboard dismissal or recovery. */
    if (mode == MOS_HAL_REFRESH_CLEAN) r->clean = true;
    if (mode == MOS_HAL_REFRESH_FULL) r->full = true;
}

static inline mos_hal_refresh_t shell_refresh_pick(const shell_refresh_t* r, bool large) {
    if (r->clean) return MOS_HAL_REFRESH_CLEAN;
    if (r->full || (r->transition && r->partials >= REFRESH_LIMIT)) return MOS_HAL_REFRESH_FULL;
    if (r->transition) return MOS_HAL_REFRESH_PARTIAL;
    /* Canvas apps request PARTIAL for motion. Preserve their old timing.
     * Unhinted large draws (e.g. a keyboard opening) get balanced DU. */
    if (r->requested || !large) return MOS_HAL_REFRESH_FAST;
    return MOS_HAL_REFRESH_PARTIAL;
}

static inline void shell_refresh_done(shell_refresh_t* r, mos_hal_refresh_t mode, int rc) {
    unsigned count = r->partials;
    if (!rc) {
        if (mode == MOS_HAL_REFRESH_FULL || mode == MOS_HAL_REFRESH_CLEAN) count = 0;
        else if (count < REFRESH_LIMIT) count += (r->transition && !r->reading) ? REFRESH_SCREEN_WEIGHT : 1;
    }
    /* A failed physical update leaves the panel baseline unknown. As on
     * stock, recover from white on the next frame. -1 is the absent HAL. */
    *r = (shell_refresh_t){.partials = count, .clean = rc < -1};
}
