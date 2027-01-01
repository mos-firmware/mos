/*
 * mos_sim — headless Mos simulator: LVGL 9.5 in I1 at 684x1216, frames to PNG,
 * scripted input.
 *
 *   mos_sim --home --out build/frames
 *   mos_sim --app build/apps/hello.so --script scripts/hello.script \
 *           --out build/frames --prefix hello --app-id hello
 *
 * The app is a host .so built from the same sources as the device ELF (see
 * sdk/build_app.sh); only the API implementation differs.
 */
#include <dlfcn.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <lvgl.h>

#include "sim_api.h"
#include "sim_display.h"
#include "sim_draw.h"
#include "sim_home.h"

#define DEFAULT_WIDTH 684
#define DEFAULT_HEIGHT 1216

typedef int (*app_entry_t)(int, char **);

static bool make_dirs(const char *path) {
    char tmp[1024];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) {
        return false;
    }
    memcpy(tmp, path, len + 1);
    for (char *p = tmp + 1; *p != '\0'; ++p) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                return false;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        return false;
    }
    return true;
}

static void usage(void) {
    printf("usage:\n"
           "  mos_sim --home [--out DIR] [--prefix NAME] [--size WxH]\n"
           "  mos_sim --app FILE.so [--script FILE] [--out DIR] [--prefix NAME]\n"
           "          [--app-id ID] [--data DIR] [--size WxH] [--shot FILE]\n"
           "  mos_sim --selftest [--out DIR]    geometry + PNG writer sanity check\n"
           "\n"
           "commands in --script (one per line, # starts a comment):\n"
           "  shot NAME        write DIR/NAME.png\n"
           "  tap X Y          pointer down+up at screen coordinates\n"
           "  text STRING      type UTF-8 into the focused text area (quotes optional)\n"
           "  key NAME         enter esc backspace tab left right up down home end\n"
           "                   delete pageup pagedown char:<text>\n"
           "  wait MS          run timers (toasts, dialogs) for MS\n"
           "  exit             stop the script\n");
}

static char *trim(char *s) {
    while (*s == ' ' || *s == '\t') {
        ++s;
    }
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r' || s[len - 1] == '\n')) {
        s[--len] = '\0';
    }
    return s;
}

static void strip_quotes(char *s) {
    size_t len = strlen(s);
    if (len >= 2 && ((s[0] == '"' && s[len - 1] == '"') || (s[0] == '\'' && s[len - 1] == '\''))) {
        memmove(s, s + 1, len - 2);
        s[len - 2] = '\0';
    }
}

static bool shot(const char *out_dir, const char *name) {    char path[1024];
    if (snprintf(path, sizeof(path), "%s/%s.png", out_dir, name) >= (int)sizeof(path)) {
        fprintf(stderr, "mos_sim: output path too long\n");
        return false;
    }
    if (!sim_display_snapshot(path)) {
        fprintf(stderr, "mos_sim: cannot write %s\n", path);
        return false;
    }
    printf("%s\n", path);
    return true;
}

/* Geometry sanity check: black squares at known coordinates, then a PNG. */
static int selftest(const char *out_dir) {
    static const int32_t spots[4][2] = {{0, 0}, {8, 8}, {64, 64}, {600, 1100}};
    for (int i = 0; i < 4; ++i) {
        lv_obj_t *obj = lv_obj_create(lv_screen_active());
        lv_obj_remove_style_all(obj);
        lv_obj_set_pos(obj, spots[i][0], spots[i][1]);
        lv_obj_set_size(obj, 40, 40);
        lv_obj_set_style_bg_color(obj, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
        lv_area_t a;
        lv_obj_update_layout(obj);
        lv_obj_get_coords(obj, &a);
        printf("selftest: rect %d at %d,%d..%d,%d\n", i, (int)a.x1, (int)a.y1, (int)a.x2, (int)a.y2);
    }
    lv_draw_buf_t *buf = lv_display_get_buf_active(lv_display_get_default());
    printf("selftest: buffer %ux%u stride %u cf %d\n", (unsigned)buf->header.w, (unsigned)buf->header.h,
           (unsigned)buf->header.stride, (int)buf->header.cf);

    /* Bitmap presentation test: an I1 buffer shown at a known position. */
    {
        const int32_t w = 120, h = 60;
        int32_t stride = sim_bits_stride(w);
        uint8_t *bits = (uint8_t *)malloc((size_t)stride * (size_t)h);
        sim_bits view;
        sim_bits_init(&view, bits, w, h, stride);
        sim_bits_clear(&view, 255);
        mos_rect_t left = {0, 0, 60, 60};
        sim_bits_rect(&view, left, 0, 1, true);
        uint8_t *ink = (uint8_t *)malloc((size_t)w * (size_t)h);
        sim_bits_to_a8(&view, ink);
        lv_image_dsc_t *dsc = sim_image_dsc_create_a8(ink, w, h);
        lv_obj_t *img = lv_image_create(lv_screen_active());
        lv_image_set_src(img, dsc);
        lv_obj_set_size(img, w, h);
        lv_obj_set_style_image_recolor(img, lv_color_black(), 0);
        lv_obj_set_style_image_recolor_opa(img, LV_OPA_COVER, 0);
        lv_obj_set_pos(img, 300, 300);
        lv_obj_set_style_border_width(img, 2, 0);
        lv_obj_set_style_border_color(img, lv_color_black(), 0);
        lv_obj_update_layout(img);
        lv_area_t ia;
        lv_obj_get_coords(img, &ia);
        printf("selftest: image src %p self %d,%d dsc %dx%d stride %u size %u coords %d,%d..%d,%d\n",
               (void *)lv_image_get_src(img), (int)lv_obj_get_self_width(img), (int)lv_obj_get_self_height(img),
               (int)dsc->header.w, (int)dsc->header.h, (unsigned)dsc->header.stride, (unsigned)dsc->data_size,
               (int)ia.x1, (int)ia.y1, (int)ia.x2, (int)ia.y2);
    }

    sim_display_pump();
    int rc = shot(out_dir, "selftest") ? 0 : 1;

    const uint8_t *row = sim_display_buffer() + SIM_PALETTE_BYTES + (size_t)100 * (size_t)sim_display_stride();
    int first = -1;
    for (int i = 0; i < sim_display_stride(); ++i) {
        if (row[i] != 0xFF) {
            first = i;
            break;
        }
    }
    printf("selftest: row 100 first non-white byte %d (x=%d)\n", first, first * 8);
    return rc;
}

static mos_key_t key_from_name(const char *name) {
    if (strcmp(name, "enter") == 0) return MOS_KEY_ENTER;
    if (strcmp(name, "esc") == 0) return MOS_KEY_ESC;
    if (strcmp(name, "backspace") == 0) return MOS_KEY_BACKSPACE;
    if (strcmp(name, "tab") == 0) return MOS_KEY_TAB;
    if (strcmp(name, "left") == 0) return MOS_KEY_LEFT;
    if (strcmp(name, "right") == 0) return MOS_KEY_RIGHT;
    if (strcmp(name, "up") == 0) return MOS_KEY_UP;
    if (strcmp(name, "down") == 0) return MOS_KEY_DOWN;
    if (strcmp(name, "home") == 0) return MOS_KEY_HOME;
    if (strcmp(name, "end") == 0) return MOS_KEY_END;
    if (strcmp(name, "pageup") == 0) return MOS_KEY_PAGEUP;
    if (strcmp(name, "pagedown") == 0) return MOS_KEY_PAGEDOWN;
    if (strcmp(name, "delete") == 0) return MOS_KEY_DELETE;
    return MOS_KEY_NONE;
}

static int run_script(const char *path, const char *out_dir) {
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        fprintf(stderr, "mos_sim: cannot open script %s\n", path);
        return 1;
    }
    char line[1024];
    int line_no = 0;
    while (fgets(line, sizeof(line), f) != NULL) {
        ++line_no;
        char *text = trim(line);
        if (text[0] == '\0' || text[0] == '#') {
            continue;
        }
        char *save = NULL;
        char *cmd = strtok_r(text, " \t", &save);
        if (cmd == NULL) {
            continue;
        }
        if (strcmp(cmd, "shot") == 0) {
            char *name = strtok_r(NULL, " \t", &save);
            if (name == NULL || !shot(out_dir, name)) {
                fclose(f);
                return 1;
            }
        } else if (strcmp(cmd, "tap") == 0 || strcmp(cmd, "click") == 0) {
            char *xs = strtok_r(NULL, " \t", &save);
            char *ys = strtok_r(NULL, " \t", &save);
            if (xs == NULL || ys == NULL) {
                fprintf(stderr, "mos_sim: %s:%d: tap needs x y\n", path, line_no);
                continue;
            }
            sim_input_tap(atoi(xs), atoi(ys));
        } else if (strcmp(cmd, "text") == 0) {
            char *rest = save != NULL ? save : (char *)"";
            char *value = trim(rest);
            strip_quotes(value);
            sim_input_text(value);
        } else if (strcmp(cmd, "key") == 0) {
            char *name = strtok_r(NULL, " \t", &save);
            if (name == NULL) {
                continue;
            }
            if (strncmp(name, "char:", 5) == 0) {
                sim_input_key(MOS_KEY_CHAR, name + 5);
            } else {
                sim_input_key(key_from_name(name), NULL);
            }
        } else if (strcmp(cmd, "wait") == 0) {
            char *ms = strtok_r(NULL, " \t", &save);
            if (ms != NULL) {
                lv_delay_ms((uint32_t)atoi(ms));
                sim_display_pump();
            }
        } else if (strcmp(cmd, "exit") == 0) {
            break;
        } else {
            fprintf(stderr, "mos_sim: %s:%d: unknown command '%s'\n", path, line_no, cmd);
        }
    }
    fclose(f);
    sim_display_pump();
    return 0;
}

int main(int argc, char **argv) {
    const char *app_path = NULL;
    const char *script_path = NULL;
    const char *out_dir = "build/frames";
    const char *prefix = NULL;
    const char *app_id = NULL;
    const char *data_dir = NULL;
    const char *initial_shot = NULL;
    bool home = false;
    bool selftest_mode = false;
    int32_t width = DEFAULT_WIDTH;
    int32_t height = DEFAULT_HEIGHT;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--home") == 0) {
            home = true;
        } else if (strcmp(argv[i], "--app") == 0 && i + 1 < argc) {
            app_path = argv[++i];
        } else if (strcmp(argv[i], "--script") == 0 && i + 1 < argc) {
            script_path = argv[++i];
        } else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            out_dir = argv[++i];
        } else if (strcmp(argv[i], "--prefix") == 0 && i + 1 < argc) {
            prefix = argv[++i];
        } else if (strcmp(argv[i], "--app-id") == 0 && i + 1 < argc) {
            app_id = argv[++i];
        } else if (strcmp(argv[i], "--data") == 0 && i + 1 < argc) {
            data_dir = argv[++i];
        } else if (strcmp(argv[i], "--shot") == 0 && i + 1 < argc) {
            initial_shot = argv[++i];
        } else if (strcmp(argv[i], "--size") == 0 && i + 1 < argc) {
            int w = 0, h = 0;
            if (sscanf(argv[++i], "%dx%d", &w, &h) == 2 && w > 0 && h > 0) {
                width = w;
                height = h;
            }
        } else if (strcmp(argv[i], "--selftest") == 0) {
            selftest_mode = true;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage();
            return 0;
        } else {
            fprintf(stderr, "mos_sim: unknown argument %s\n", argv[i]);
            usage();
            return 2;
        }
    }

    if (!home && app_path == NULL && !selftest_mode) {
        usage();
        return 2;
    }
    make_dirs(out_dir);

    if (data_dir != NULL) {
        make_dirs(data_dir);
    }
    if (!sim_display_init(width, height)) {
        fprintf(stderr, "mos_sim: display init failed\n");
        return 1;
    }

    if (selftest_mode) {
        return selftest(out_dir);
    }

    if (home) {
        const char *name = prefix != NULL ? prefix : "home";
        sim_home_create(width, height);
        sim_display_pump();
        return shot(out_dir, name) ? 0 : 1;
    }

    char namebuf[256];
    if (prefix == NULL) {
        const char *base = strrchr(app_path, '/');
        base = base != NULL ? base + 1 : app_path;
        snprintf(namebuf, sizeof(namebuf), "%s", base);
        char *dot = strrchr(namebuf, '.');
        if (dot != NULL) {
            *dot = '\0';
        }
        prefix = namebuf;
    }
    if (app_id == NULL) {
        app_id = prefix;
    }

    if (home == false) {
        sim_status_bar_create(lv_screen_active(), width);
    }

    sim_api_config config;
    config.app_id = app_id;
    config.data_dir = data_dir != NULL ? data_dir : "build/data";
    config.width = width;
    config.height = height - SIM_STATUS_BAR_HEIGHT;
    const struct mos_api *api = sim_api_init(&config);
    if (api == NULL) {
        fprintf(stderr, "mos_sim: api init failed\n");
        return 1;
    }

    void *handle = dlopen(app_path, RTLD_NOW | RTLD_LOCAL);
    if (handle == NULL) {
        fprintf(stderr, "mos_sim: dlopen(%s): %s\n", app_path, dlerror());
        return 1;
    }
    app_entry_t entry = (app_entry_t)dlsym(handle, "mos_app_main");
    if (entry == NULL) {
        fprintf(stderr, "mos_sim: %s does not export mos_app_main\n", app_path);
        dlclose(handle);
        return 1;
    }

    char *app_argv[1] = {(char *)api};    int rc = entry(1, app_argv);
    printf("mos_app_main -> %d  (abi %u, %dx%d, %u host calls)\n", rc, api->abi_version, api->width, api->height,
           sim_api_call_count());
    sim_display_pump();

    if (initial_shot != NULL) {
        char path[1024];
        snprintf(path, sizeof(path), "%s/%s.png", out_dir, initial_shot);
        if (!sim_display_snapshot(path)) {
            fprintf(stderr, "mos_sim: cannot write %s\n", path);
        } else {
            printf("%s\n", path);
        }
    }

    int script_rc = 0;
    if (script_path != NULL) {
        script_rc = run_script(script_path, out_dir);
    }

    char final_name[300];
    snprintf(final_name, sizeof(final_name), "%s-last", prefix);
    shot(out_dir, final_name);

    if (sim_exit_requested()) {
        printf("app requested exit\n");
    }
    dlclose(handle);
    return rc == 0 && script_rc == 0 ? 0 : 1;
}
