/*
 * Mos shell — LVGL bring-up on the 470 panel and the single UI task.
 *
 * Display path: LVGL renders into one full-screen I1 draw buffer (1 = white,
 * 0 = black, MSB first, exactly the panel/HAL format) in DIRECT mode, so only
 * invalidated areas are re-rendered; flush_cb copies those areas into
 * mos_hal_framebuffer() and the UI task submits it with mos_hal_flush() once
 * per rendered frame. Frames rendered while the panel is
 * still busy are simply kept in the HAL framebuffer: the next submit picks up
 * the newest pixels, so repaints coalesce instead of queueing.
 *
 * Input path: mos_hal_touch_poll() feeds the LVGL pointer indev, HAL keys drive
 * shell navigation, and physical/BLE keyboard events feed a keypad indev. All
 * of it happens inside the UI task; nothing else may touch LVGL.
 */
#include <string.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "mos_runtime.h"
#include "mos_services.h"
#include "shell_internal.h"
#include "shell_refresh.h"

static const char* TAG = "mos_shell";

#define UI_TASK_STACK  (16 * 1024) /* app on_start runs here; Vault overflowed 10 KB at -O2 */
#define UI_TASK_PRIO   4
#define LVGL_POOL_BYTES (384 * 1024)
/* A tap lifts within this window. Holding the frame until then makes press
 * and release one panel update instead of two back-to-back waveforms. */
#define TAP_COALESCE_US (180 * 1000)

static lv_display_t* s_disp;
static lv_indev_t* s_touch_indev;
static lv_indev_t* s_key_indev;
static lv_group_t* s_group;
static uint8_t* s_draw;
static uint32_t s_draw_size;
static SemaphoreHandle_t s_lock;
static TaskHandle_t s_ui_task;

static bool s_flush_pending;
static shell_refresh_t s_refresh = {.full = true};
static volatile bool s_refresh_request;

/* Tap-to-screen timing: when the input behind the next frame arrived, and
 * how long LVGL spent rendering since the last submit. */
static int64_t s_input_us;
static int64_t s_render_us;
/* Bounding box drawn since the last submit and the touch phase behind it
 * (-1 = none), both only for the latency log. */
static lv_area_t s_frame_area;
static bool s_frame_area_set;
static int s_input_phase = -1;
static int s_last_touch_phase = -1;
static int64_t s_touch_down_us; /* finger went down; 0 when lifted */

static lv_point_t s_touch_pos;
static bool s_touch_down;
static QueueHandle_t s_touch_queue;
static QueueHandle_t s_button_queue;
static bool s_wait_for_down;

/* Home page swipe, like a phone: a mostly sideways drag turns the page
 * (drag left = next). Decided in the touch read, applied on the UI loop so
 * the grid is never rebuilt inside LVGL's input processing. The same swipe
 * turns a book page in the reader, but only if it starts moving before a
 * long press (which selects words) could fire. */
#define HOME_SWIPE_MIN_PX 60
#define READER_SWIPE_MAX_US (350 * 1000)
static bool s_swipe_reader;
static bool s_swipe_armed;
static lv_point_t s_swipe_start;
static int s_swipe_page; /* -1, +1, 0 = none */
static bool s_sleep_drawn;
static bool s_was_asleep;

#define KEY_RING 32
static uint32_t s_key_ring[KEY_RING];
static volatile int s_key_head;
static volatile int s_key_tail;

/* ----------------------------------------------------------------- tick -- */

static uint32_t tick_cb(void) { return (uint32_t)(esp_timer_get_time() / 1000ULL); }

/* -------------------------------------------------------------- flushing -- */

static void flush_cb(lv_display_t* disp, const lv_area_t* area, uint8_t* px_map) {
    /* Indexed formats are prefixed with a 2-entry palette in the draw buffer;
     * lv_draw_buf_goto_xy() skips it when rendering, the raw area pointer here
     * does not, so skip it manually. */
    const uint32_t pal = (uint32_t)LV_COLOR_INDEXED_PALETTE_SIZE(LV_COLOR_FORMAT_I1) * sizeof(lv_color32_t);
    mos_hal_fb_t* fb = mos_hal_framebuffer();

    if (fb && fb->bits && fb->format == MOS_HAL_FMT_I1 && area) {
        /* DIRECT mode: px_map is the whole screen buffer and area is where
         * LVGL drew. I1 invalidation is already rounded to whole bytes in x. */
        const int32_t w = lv_area_get_width(area);
        const int32_t h = lv_area_get_height(area);
        const uint32_t src_stride = lv_draw_buf_width_to_stride((uint32_t)lv_display_get_horizontal_resolution(disp),
                                                                LV_COLOR_FORMAT_I1);
        const uint8_t* src = px_map + pal;
        const uint32_t nbytes = (uint32_t)(w + 7) / 8;

        for (int32_t row = 0; row < h; ++row) {
            const int32_t y = area->y1 + row;
            const int32_t x = area->x1;
            if (y < 0 || y >= fb->height || x < 0 || x >= fb->width) continue;
            const uint32_t dst_off = (uint32_t)y * (uint32_t)fb->stride + (uint32_t)(x / 8);
            const uint32_t src_off = (uint32_t)y * src_stride + (uint32_t)(x / 8);
            if ((uint32_t)x + nbytes * 8u > (uint32_t)fb->width) {
                /* right edge: byte-wise so we never write past the row */
                const uint32_t limit = ((uint32_t)fb->width + 7u) / 8u;
                for (uint32_t b = 0; b < nbytes && (uint32_t)(x / 8) + b < limit; ++b) {
                    fb->bits[dst_off + b] = src[src_off + b];
                }
            } else {
                memcpy(fb->bits + dst_off, src + src_off, nbytes);
            }
        }
        mos_hal_fb_dirty_rows(area->y1, area->y2);
        if (s_frame_area_set) {
            if (area->x1 < s_frame_area.x1) s_frame_area.x1 = area->x1;
            if (area->y1 < s_frame_area.y1) s_frame_area.y1 = area->y1;
            if (area->x2 > s_frame_area.x2) s_frame_area.x2 = area->x2;
            if (area->y2 > s_frame_area.y2) s_frame_area.y2 = area->y2;
        } else {
            s_frame_area = *area;
            s_frame_area_set = true;
        }
        s_flush_pending = true;
    }
    lv_display_flush_ready(disp);
}

/* Called on the UI task after lv_timer_handler(): one panel submit per batch. */
static void flush_service(void) {
    if (!s_flush_pending) return;
    /* Background app invalidations must not drive a static sleep page. */
    if (s_sleep_drawn && mos_screen_asleep()) {
        s_flush_pending = false;
        return;
    }
    if (mos_hal_panel_busy()) return; /* leave the pixels parked, retry next round */
    if (s_touch_down_us && esp_timer_get_time() - s_touch_down_us < TAP_COALESCE_US) return;

    const bool large = s_frame_area_set &&
                       lv_area_get_height(&s_frame_area) >= lv_display_get_vertical_resolution(s_disp) / 4;
    /* A book page is a safe cleanup point but counts as one partial, so
     * sustained reading does not inherit the faster menu cleanup cadence. */
    s_refresh.reading = s_refresh.transition && mos_shell_mode() == MOS_UI_APP &&
                        !mos_shell_shade_visible() && mos_shell_reader_can_turn();
    const mos_hal_refresh_t mode = shell_refresh_pick(&s_refresh, large);
    if (s_refresh.transition || mode == MOS_HAL_REFRESH_CLEAN) {
        ESP_LOGI(TAG, "screen change refresh=%s partial_score=%u",
                 mode == MOS_HAL_REFRESH_CLEAN ? "clean" :
                 mode == MOS_HAL_REFRESH_FULL ? "full" : "partial", s_refresh.partials);
    }
    const int64_t start_us = esp_timer_get_time();
    int rc = mos_hal_flush(mode);
    if (rc == 0 && s_input_us) {
        const int64_t end_us = esp_timer_get_time();
        static const char* const k_phase[] = {"down", "move", "up"};
        ESP_LOGI(TAG, "input to screen %lld ms (to submit %lld, render %lld, panel %lld) touch=%s area=%d,%d-%d,%d",
                 (long long)((end_us - s_input_us) / 1000), (long long)((start_us - s_input_us) / 1000),
                 (long long)(s_render_us / 1000), (long long)((end_us - start_us) / 1000),
                 s_input_phase >= 0 && s_input_phase <= 2 ? k_phase[s_input_phase] : "-",
                 (int)s_frame_area.x1, (int)s_frame_area.y1, (int)s_frame_area.x2, (int)s_frame_area.y2);
    }
    s_frame_area_set = false;
    s_input_us = 0;
    s_render_us = 0;
    s_sleep_drawn = rc == 0 && mos_screen_asleep();
    s_flush_pending = false;
    shell_refresh_done(&s_refresh, mode, rc);
}

void mos_display_request_full(void) { s_refresh.full = true; }

void mos_display_request_transition(void) { s_refresh.transition = true; }

void mos_display_set_refresh_mode(mos_hal_refresh_t mode) {
    switch (mode) {
        case MOS_HAL_REFRESH_FULL:
        case MOS_HAL_REFRESH_PARTIAL:
        case MOS_HAL_REFRESH_FAST:
        case MOS_HAL_REFRESH_CLEAN:
            break;
        default:
            mode = MOS_HAL_REFRESH_PARTIAL;
            break;
    }
    /* ABI 2.1: display_refresh() applies to the next commit, so record the mode
     * and let the app's canvas_commit()/invalidate() produce the frame. */
    shell_refresh_request(&s_refresh, mode);
}

void mos_display_request_refresh(mos_hal_refresh_t mode) {
    mos_display_set_refresh_mode(mode);
    s_refresh_request = true;
}

/* ---------------------------------------------------------------- input --- */

static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

/* A synchronous panel refresh blocks the UI for ~700 ms. Sample on a
 * separate task and preserve press/release pairs across that interval. */
static void sample_input(void* arg) {
    (void)arg;
    for (;;) {
        mos_hal_key_t key;
        while (mos_hal_key_poll(&key)) {
            if (mos_side_gesture(&key, now_ms(), &key.id)) {
                key.pressed = true;
                xQueueSend(s_button_queue, &key, portMAX_DELAY);
            }
        }
        key.pressed = true;
        if (mos_side_gesture(NULL, now_ms(), &key.id)) xQueueSend(s_button_queue, &key, portMAX_DELAY);
        mos_hal_touch_t ev;
        if (mos_hal_touch_poll(&ev)) {
            if (ev.phase != MOS_HAL_TOUCH_MOVE || uxQueueSpacesAvailable(s_touch_queue) > 2)
                xQueueSend(s_touch_queue, &ev, portMAX_DELAY);
        }
        vTaskDelay(pdMS_TO_TICKS(12) + 1);
    }
}

static void home_swipe_track(const mos_hal_touch_t* ev) {
    if (ev->phase == MOS_HAL_TOUCH_DOWN) {
        s_swipe_reader = mos_shell_mode() == MOS_UI_APP && mos_shell_reader_can_turn();
        s_swipe_armed = (mos_shell_mode() == MOS_UI_HOME || s_swipe_reader) && !mos_ui_dialog_active() &&
                        !mos_wifi_visible() && !mos_shell_overlay_captures_input();
        s_swipe_start.x = ev->x;
        s_swipe_start.y = ev->y;
        return;
    }
    if (!s_swipe_armed) return;
    if (ev->phase == MOS_HAL_TOUCH_UP) {
        s_swipe_armed = false;
        return;
    }
    if (s_swipe_reader && s_touch_down_us && esp_timer_get_time() - s_touch_down_us > READER_SWIPE_MAX_US) {
        s_swipe_armed = false;
        return;
    }
    const int32_t dx = ev->x - s_swipe_start.x;
    const int32_t dy = ev->y - s_swipe_start.y;
    if (LV_ABS(dx) < HOME_SWIPE_MIN_PX || LV_ABS(dx) < 2 * LV_ABS(dy)) return;
    s_swipe_armed = false;
    s_swipe_page = dx < 0 ? +1 : -1;
    /* The finger is turning the page: the tile under it must not open. */
    mos_input_cancel_gesture();
}

static void touch_read_cb(lv_indev_t* indev, lv_indev_data_t* data) {
    (void)indev;
    mos_hal_touch_t ev;
    int32_t w = 0, h = 0;
    mos_hal_display_size(&w, &h);
    if (s_touch_queue ? xQueueReceive(s_touch_queue, &ev, 0) == pdTRUE : mos_hal_touch_poll(&ev)) {
        if (w > 0) {
            if (ev.x < 0) ev.x = 0;
            if (ev.y < 0) ev.y = 0;
            if (ev.x > w - 1) ev.x = w - 1;
            if (ev.y > h - 1) ev.y = h - 1;
        }
        /* The top-edge shade gesture is shell-owned: it decides before LVGL
         * sees the event, so an app never gets the DOWN that opened a sheet. */
        if (ev.phase == MOS_HAL_TOUCH_DOWN) s_wait_for_down = false;
        s_last_touch_phase = (int)ev.phase;
        if (ev.phase == MOS_HAL_TOUCH_DOWN) s_touch_down_us = esp_timer_get_time();
        if (ev.phase == MOS_HAL_TOUCH_UP) s_touch_down_us = 0;
        if (mos_screen_asleep() || s_wait_for_down || mos_volume_touch(&ev) ||
            mos_shell_shade_touch(&ev, w, h)) {
            s_touch_down = false;
        } else {
            s_touch_pos.x = ev.x;
            s_touch_pos.y = ev.y;
            s_touch_down = (ev.phase != MOS_HAL_TOUCH_UP);
            home_swipe_track(&ev);
        }
    }
    data->continue_reading = s_touch_queue && uxQueueMessagesWaiting(s_touch_queue) > 0;
    data->point = s_touch_pos;
    data->state = s_touch_down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static uint32_t map_hal_key(mos_hal_key_id_t id) {
    switch (id) {
        case MOS_HAL_KEY_UP: return LV_KEY_UP;
        case MOS_HAL_KEY_DOWN: return LV_KEY_DOWN;
        case MOS_HAL_KEY_BACK: return LV_KEY_ESC;
        case MOS_HAL_KEY_HOME: return LV_KEY_HOME;
        default: return 0;
    }
}

static uint32_t map_mos_key(const mos_key_event_t* ev) {
    switch (ev->key) {
        case MOS_KEY_ENTER: return LV_KEY_ENTER;
        case MOS_KEY_ESC: return LV_KEY_ESC;
        case MOS_KEY_BACKSPACE: return LV_KEY_BACKSPACE;
        case MOS_KEY_TAB: return LV_KEY_NEXT;
        case MOS_KEY_LEFT: return LV_KEY_LEFT;
        case MOS_KEY_RIGHT: return LV_KEY_RIGHT;
        case MOS_KEY_UP: return LV_KEY_UP;
        case MOS_KEY_DOWN: return LV_KEY_DOWN;
        case MOS_KEY_HOME: return LV_KEY_HOME;
        case MOS_KEY_END: return LV_KEY_END;
        case MOS_KEY_PAGEUP: return LV_KEY_PREV;
        case MOS_KEY_PAGEDOWN: return LV_KEY_NEXT;
        case MOS_KEY_DELETE: return LV_KEY_DEL;
        case MOS_KEY_CHAR: {
            const unsigned char* p = (const unsigned char*)ev->text;
            if (!p || !p[0]) return 0;
            if (p[0] < 0x80) return p[0];
            if ((p[0] & 0xE0) == 0xC0) return ((uint32_t)(p[0] & 0x1F) << 6) | (p[1] & 0x3F);
            if ((p[0] & 0xF0) == 0xE0) {
                return ((uint32_t)(p[0] & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
            }
            return 0;
        }
        default: return 0;
    }
}

void mos_input_push_key(uint32_t lv_key) {
    if (!lv_key) return;
    int next = (s_key_head + 1) % KEY_RING;
    if (next == s_key_tail) return; /* full: drop */
    s_key_ring[s_key_head] = lv_key;
    s_key_head = next;
}

static void key_read_cb(lv_indev_t* indev, lv_indev_data_t* data) {
    (void)indev;
    if (s_key_head == s_key_tail) {
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
    data->key = s_key_ring[s_key_tail];
    s_key_tail = (s_key_tail + 1) % KEY_RING;
    data->state = LV_INDEV_STATE_PRESSED;
    data->continue_reading = true; /* deliver the release on the next read */
}

/* Discard input captured for the previous screen state. A finger already on
 * the panel must lift before its movement can reach the newly visible screen. */
static void sync_sleep_input(void) {
    bool asleep = mos_screen_asleep();
    if (s_was_asleep == asleep) return;
    s_was_asleep = asleep;
    s_sleep_drawn = false;
    if (s_touch_down) mos_input_cancel_gesture();
    s_touch_down = false;
    s_wait_for_down = true;
    if (s_touch_queue) xQueueReset(s_touch_queue);
    if (s_button_queue) xQueueReset(s_button_queue);
    else {
        mos_hal_key_t key;
        while (mos_hal_key_poll(&key)) {}
    }
    s_key_tail = s_key_head;
    mos_key_event_t key;
    while (mos_svc_keyboard_poll(&key)) {}
}

void mos_display_sleep_redraw(void) {
    sync_sleep_input();
    s_sleep_drawn = false;
    s_flush_pending = false; /* parked pixels show the previous page */
    s_refresh.full = true;
    lv_obj_invalidate(lv_layer_sys());
    lv_refr_now(s_disp);
}

bool mos_display_sleep_drawn(void) { return s_sleep_drawn && mos_screen_asleep(); }

/* Polls everything that is not an LVGL indev. Returns true when input arrived. */
static bool input_poll(void) {
    bool active = false;
    mos_hal_key_t key;
    while (s_button_queue ? xQueueReceive(s_button_queue, &key, 0) == pdTRUE : mos_hal_key_poll(&key)) {
        if (!key.pressed) continue;
        active = true;
        if (mos_side_key(key.id)) {
            /* A power key can change state mid-batch. Do this before the
             * remaining keys are routed to the newly visible screen. */
            sync_sleep_input();
            continue;
        }
        if (key.id == MOS_HAL_KEY_TOP) key.id = MOS_HAL_KEY_HOME;
        /* A system overlay sees input first. While a call is up it takes every
         * key (HOME cannot dismiss a call, BACK declines a ringing one); the
         * missed-call notice takes only BACK, so the app stays usable. */
        if (mos_shell_overlay_handle_key(key.id)) continue;
        if (mos_shell_overlay_captures_input()) continue;
        /* Next in line: the system shade. While one is open it takes every
         * key (BACK closes it, HOME returns home), so nothing leaks down. */
        if (mos_shell_shade_handle_key(key.id)) continue;
        if (mos_wifi_visible() && key.id != MOS_HAL_KEY_BACK && key.id != MOS_HAL_KEY_HOME) continue;
        switch (key.id) {
            case MOS_HAL_KEY_HOME:
                if (!mos_wifi_visible() && !mos_ui_dialog_active() &&
                    mos_shell_mode() == MOS_UI_APP && mos_shell_reader_home_key()) break;
                mos_shell_home();
                break;
            case MOS_HAL_KEY_BACK:
                /* In a book the left cover key is "previous page"; the
                 * reading menu's Library button leaves the book. */
                if (mos_shell_mode() == MOS_UI_APP && mos_shell_reader_turn(false)) break;
                mos_shell_back();
                break;
            case MOS_HAL_KEY_UP:
            case MOS_HAL_KEY_DOWN:
                if (mos_shell_mode() == MOS_UI_APP &&
                    mos_shell_reader_turn(key.id == MOS_HAL_KEY_DOWN)) {
                    break;
                }
                if (mos_shell_mode() == MOS_UI_HOME) {
                    mos_home_page(key.id == MOS_HAL_KEY_UP ? -1 : +1);
                } else if (mos_shell_mode() == MOS_UI_APP) {
                    mos_input_push_key(map_hal_key(key.id));
                }
                break;
            default:
                break;
        }
    }

    mos_key_event_t kevent;
    while (mos_svc_keyboard_poll(&kevent)) {
        active = true;
        if (mos_screen_asleep()) continue;
        if (mos_shell_overlay_captures_input()) {
            if (kevent.key == MOS_KEY_ESC) {
                mos_shell_overlay_handle_key(MOS_HAL_KEY_BACK);
            } else if (kevent.key != MOS_KEY_HOME) {
                mos_input_push_key(map_mos_key(&kevent));
            }
            continue;
        }
        if (kevent.key == MOS_KEY_ESC && mos_shell_overlay_handle_key(MOS_HAL_KEY_BACK)) continue;
        if (mos_swupdate_visible()) {
            if (kevent.key == MOS_KEY_ESC) mos_swupdate_close();
            if (kevent.key == MOS_KEY_HOME) mos_shell_home();
            continue;
        }
        if (mos_addapp_visible()) {
            if (kevent.key == MOS_KEY_ESC) mos_addapp_close();
            if (kevent.key == MOS_KEY_HOME) mos_shell_home();
            continue;
        }
        if (mos_wifi_visible()) {
            if (kevent.key == MOS_KEY_ESC) mos_wifi_close();
            if (kevent.key == MOS_KEY_HOME) mos_shell_home();
            continue;
        }
        if (mos_shell_shade_visible()) {
            if (kevent.key == MOS_KEY_ESC) {
                mos_shell_shade_handle_key(MOS_HAL_KEY_BACK);
            } else if (kevent.key == MOS_KEY_HOME) {
                mos_shell_shade_handle_key(MOS_HAL_KEY_HOME);
            }
            continue;
        }
        if (mos_shell_mode() == MOS_UI_HOME) {
            if (kevent.key == MOS_KEY_ESC) mos_shell_back();
            continue;
        }
        mos_input_push_key(map_mos_key(&kevent));
    }
    return active;
}

#ifdef MOS_READER_AUTOTEST
/* Run with a book visible. A queued Back must not reach the reader on wake. */
bool mos_display_test_wake(void) {
    if (!s_button_queue || !s_touch_queue) return false;
    mos_hal_key_t power = {.id = MOS_HAL_KEY_POWER, .pressed = true};
    mos_hal_key_t back = {.id = MOS_HAL_KEY_BACK, .pressed = true};
    if (xQueueSend(s_button_queue, &power, 0) != pdTRUE || !input_poll() ||
        !mos_screen_asleep()) return false;
    if (xQueueSend(s_button_queue, &power, 0) != pdTRUE ||
        xQueueSend(s_button_queue, &back, 0) != pdTRUE || !input_poll() ||
        mos_screen_asleep()) return false;
    mos_hal_touch_t touch = {.x = 340, .y = 500, .phase = MOS_HAL_TOUCH_MOVE};
    lv_indev_data_t data = {0};
    if (xQueueSend(s_touch_queue, &touch, 0) != pdTRUE) return false;
    touch_read_cb(NULL, &data);
    if (data.state != LV_INDEV_STATE_RELEASED) return false;
    touch.phase = MOS_HAL_TOUCH_DOWN;
    if (xQueueSend(s_touch_queue, &touch, 0) != pdTRUE) return false;
    touch_read_cb(NULL, &data);
    if (data.state != LV_INDEV_STATE_PRESSED) return false;
    touch.phase = MOS_HAL_TOUCH_UP;
    if (xQueueSend(s_touch_queue, &touch, 0) != pdTRUE) return false;
    touch_read_cb(NULL, &data);
    return data.state == LV_INDEV_STATE_RELEASED;
}
#endif

/* ------------------------------------------------------------ ui task ----- */

typedef struct {
    mos_shell_worker_fn fn;
    void* arg;
} worker_boot_t;

static void worker_main(void* arg) {
    worker_boot_t boot = *(worker_boot_t*)arg;
    free(arg);
    boot.fn(boot.arg);
    vTaskDelete(NULL);
}

bool mos_shell_worker_start(mos_shell_worker_fn fn, const char* name, uint32_t stack, void* arg) {
    if (fn == NULL) {
        return false;
    }
    worker_boot_t* boot = malloc(sizeof(*boot));
    if (boot == NULL) {
        return false;
    }
    boot->fn = fn;
    boot->arg = arg;
    if (xTaskCreate(worker_main, name != NULL ? name : "mos_worker", stack, boot,
                    UI_TASK_PRIO - 1, NULL) != pdPASS) {
        free(boot);
        return false;
    }
    return true;
}

static void ui_task(void* arg) {
    (void)arg;
    for (;;) {
        bool busy = false;
        mos_display_lock();
        busy |= mos_shell_pump();
        sync_sleep_input();
        bool input = input_poll();
        if (input || (s_touch_queue && uxQueueMessagesWaiting(s_touch_queue) > 0)) mos_shell_power_input();
        mos_shell_power_poll();
        mos_shell_cable_poll();
        sync_sleep_input();
        /* Feed waiting touches and keys to LVGL now rather than on its next
         * 33 ms indev tick, and render the result in this same round. */
        if (s_touch_queue && uxQueueMessagesWaiting(s_touch_queue) > 0) {
            lv_indev_read(s_touch_indev);
            input = true;
        }
        if (s_key_head != s_key_tail) {
            lv_indev_read(s_key_indev);
            input = true;
        }
        /* Stamp the last input before a frame (a tap's lift), so the log
         * reads as the delay the user sees; keep the oldest while a frame waits. */
        if (input && !s_flush_pending) {
            s_input_us = esp_timer_get_time();
            s_input_phase = s_last_touch_phase;
        }
        busy |= input;
        if (s_swipe_page != 0) {
            const int delta = s_swipe_page;
            s_swipe_page = 0;
            if (mos_shell_mode() == MOS_UI_HOME) mos_home_page(delta);
            else if (s_swipe_reader && mos_shell_mode() == MOS_UI_APP) mos_shell_reader_turn(delta > 0);
        }
        if (s_refresh_request) {
            /* display_refresh()/canvas_commit() asked for a repaint: render one
             * frame, then flush it with the requested waveform. */
            s_refresh_request = false;
            lv_obj_invalidate(lv_screen_active());
            busy = true;
        }
        const int64_t render_start = esp_timer_get_time();
        lv_timer_handler();
        if (input) lv_refr_now(s_disp);
        if (s_flush_pending) s_render_us += esp_timer_get_time() - render_start;
        flush_service();
        if (!s_flush_pending) s_input_us = 0; /* input that drew nothing */
        busy |= s_flush_pending;
        mos_display_unlock();
        /* Idle round: 20 ms keeps e-ink power use sane while waking fast enough
         * for touch. Busy rounds (input, queued work, pending flush) spin at
         * 2 ms so a frame lands before the next panel update can start. */
        vTaskDelay(pdMS_TO_TICKS(busy ? 2 : 20));
    }
}

void mos_display_start(void) {
    if (s_ui_task) return;
    s_touch_queue = xQueueCreate(96, sizeof(mos_hal_touch_t));
    s_button_queue = xQueueCreate(16, sizeof(mos_hal_key_t));
    if (!s_touch_queue || !s_button_queue ||
        xTaskCreate(sample_input, "mos_input", 4096, NULL, UI_TASK_PRIO + 1, NULL) != pdPASS) {
        if (s_touch_queue) vQueueDelete(s_touch_queue);
        if (s_button_queue) vQueueDelete(s_button_queue);
        s_touch_queue = NULL;
        s_button_queue = NULL;
        ESP_LOGW(TAG, "touch sampler unavailable; polling on UI task");
    }
    xTaskCreate(ui_task, "mos_ui", UI_TASK_STACK, NULL, UI_TASK_PRIO, &s_ui_task);
}

/* ----------------------------------------------------------- public bits -- */

void mos_display_lock(void) {
    if (s_lock) xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
}

void mos_display_unlock(void) {
    if (s_lock) xSemaphoreGiveRecursive(s_lock);
}

bool mos_display_on_ui_task(void) {
    return s_ui_task != NULL && xTaskGetCurrentTaskHandle() == s_ui_task;
}

lv_display_t* mos_display_get(void) { return s_disp; }
lv_group_t* mos_input_app_group(void) { return s_group; }

void mos_input_cancel_gesture(void) {
    if (s_touch_indev) lv_indev_wait_release(s_touch_indev);
}

void mos_input_set_keypad_group(lv_group_t* group) {
    if (!s_key_indev) return;
    /* NULL means "back to the default owner": an open shade owns the keys,
     * otherwise the app group. That is what the call overlay restores to. */
    if (!group) group = mos_shell_shade_key_group();
    lv_indev_set_group(s_key_indev, group ? group : s_group);
}

int mos_display_init(void) {
    if (s_disp) return 0;

    if (!s_lock) s_lock = xSemaphoreCreateRecursiveMutex();
    if (!s_lock) {
        ESP_LOGE(TAG, "no ui mutex");
        return -1;
    }

    lv_init();

#if LV_USE_STDLIB_MALLOC == LV_STDLIB_BUILTIN
    /* Kconfig default is a 64 kB LVGL pool (CONFIG_LV_MEM_SIZE_KILOBYTES). A home
     * page of tiles plus a dialog does not fit comfortably, so add a PSRAM pool.
     * Prefer CONFIG_LV_USE_CLIB_MALLOC=y in the project; this keeps the shell
     * working either way. */
    void* pool = heap_caps_malloc(LVGL_POOL_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pool) pool = heap_caps_malloc(LVGL_POOL_BYTES, MALLOC_CAP_8BIT);
    if (pool) {
        if (!lv_mem_add_pool(pool, LVGL_POOL_BYTES)) ESP_LOGW(TAG, "lvgl pool add failed");
    } else {
        ESP_LOGW(TAG, "no %d B lvgl pool; using config default", LVGL_POOL_BYTES);
    }
#endif

    lv_tick_set_cb(tick_cb);

    int32_t w = 684, h = 1216;
    mos_hal_display_size(&w, &h);
    if (w <= 0 || h <= 0) return -1;

    s_disp = lv_display_create(w, h);
    if (!s_disp) {
        ESP_LOGE(TAG, "lv_display_create failed");
        return -1;
    }

    lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_I1);
    const uint32_t stride = lv_draw_buf_width_to_stride((uint32_t)w, LV_COLOR_FORMAT_I1);
    const uint32_t pal = (uint32_t)LV_COLOR_INDEXED_PALETTE_SIZE(LV_COLOR_FORMAT_I1) * sizeof(lv_color32_t);
    s_draw_size = pal + stride * (uint32_t)h;

    s_draw = heap_caps_malloc(s_draw_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_draw) s_draw = heap_caps_malloc(s_draw_size, MALLOC_CAP_8BIT);
    if (!s_draw) {
        ESP_LOGE(TAG, "display buffer %u B unavailable", (unsigned)s_draw_size);
        return -1;
    }
    memset(s_draw, 0xFF, s_draw_size); /* white, palette included */

    /* DIRECT keeps the single buffer as the screen image, so a key press
     * re-renders the key's area instead of the whole 684x1216 screen. */
    lv_display_set_buffers(s_disp, s_draw, NULL, s_draw_size, LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(s_disp, flush_cb);

    s_group = lv_group_create();

    s_touch_indev = lv_indev_create();
    lv_indev_set_type(s_touch_indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(s_touch_indev, touch_read_cb);
    lv_indev_set_display(s_touch_indev, s_disp);

    s_key_indev = lv_indev_create();
    lv_indev_set_type(s_key_indev, LV_INDEV_TYPE_KEYPAD);
    lv_indev_set_read_cb(s_key_indev, key_read_cb);
    lv_indev_set_display(s_key_indev, s_disp);
    lv_indev_set_group(s_key_indev, s_group);

    ESP_LOGI(TAG, "lvgl %dx%d I1, draw buffer %u B, pool %d B", (int)w, (int)h, (unsigned)s_draw_size,
             LVGL_POOL_BYTES);

#if LV_USE_STDLIB_MALLOC == LV_STDLIB_BUILTIN
    lv_mem_monitor_t mon;
    lv_mem_monitor(&mon);
    ESP_LOGI(TAG, "lvgl heap total %u B free %u B", (unsigned)mon.total_size, (unsigned)mon.free_size);
#endif
    return 0;
}
