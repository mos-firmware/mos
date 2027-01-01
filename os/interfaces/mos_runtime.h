#pragma once
/* App runtime contract: registry, packages, launch/close, ABI table. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "mos_api.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char id[48];
    char name[64];
    char version[16];
    uint32_t size;          /* ELF bytes */
    bool running;
} mos_app_info_t;

/* Prepare storage layout, scan installed apps, build the ABI table. 0 on success. */
int mos_runtime_init(void);

/* Install *.mospkg packages sitting in the apps folder (the "copy to the card
 * and reboot" flow), marking each one .installed when done. Also called after
 * USB disk mode, when the user has just copied packages from a PC. When names
 * is non-NULL, only those package file names (e.g. "timer.mospkg") are
 * attempted, so a caller can check the result for packages it wrote without
 * being affected by unrelated user packages. Returns true when every selected
 * package installed and was marked .installed; a selected package that is
 * missing counts as failure. */
bool mos_runtime_install_pending(const char* const* names, size_t name_count);

int mos_app_count(void);
bool mos_app_info(int32_t index, mos_app_info_t* out);
const char* mos_app_running_id(void);

/* Install a .mospkg (path relative to the SD root). Verifies manifest, ELF and hash.
 * Replaces an existing install of the same id after a successful verify. */
int mos_app_install(const char* mospkg_path);

/* Local app catalog: *.mospkg files in metalio/e-ink/catalog on the SD card.
 * This is the local source for the Home "Add app" picker until a remote
 * catalog arrives. */
#define MOS_CATALOG_MAX 32
typedef struct {
    char id[48];
    char name[64];
    char description[96];
    char version[16];
    char installed_version[16];
    char path[192]; /* SD-relative package path for mos_app_install_start() */
    bool installed;
} mos_catalog_item_t;

/* Scan the local catalog and fill up to cap entries. Invalid packages are
 * skipped. Returns the number written. */
int mos_catalog_scan(mos_catalog_item_t* out, int cap);

/* Asynchronous catalog scan for the UI: reads compressed manifests, which need
 * the large PSRAM-stack inflate task. `out` must stay valid until the scan
 * finishes. */
typedef struct {
    bool busy;
    int count;
} mos_catalog_status_t;
bool mos_catalog_scan_start(mos_catalog_item_t* out, int cap);
void mos_catalog_scan_status(mos_catalog_status_t* out);

/* Asynchronous install for the UI. Inflate needs a large stack, so the work
 * runs on a dedicated task with a PSRAM stack. Only one install runs at a time. */
typedef struct {
    bool busy;
    int result; /* MOS_OK after the last successful install */
    char message[96];
} mos_app_install_status_t;

/* Start installing a .mospkg (path relative to the SD root). Returns false when
 * another install is running or the worker could not start. */
bool mos_app_install_start(const char* mospkg_path);
/* Report the current/last asynchronous install. */
void mos_app_install_status(mos_app_install_status_t* out);

/* Wi-Fi app updates from an update server on the home network
 * (tools/update-server.py). A check copies new and changed packages into the
 * SD catalog; it never installs. Add app installs them. */
typedef struct {
    bool busy;
    bool finished;     /* a check has completed since boot */
    bool failed;       /* the last check (or a download in it) failed */
    int listed;        /* packages the server lists */
    int downloaded;    /* packages copied into the catalog by the last check */
    int updates;       /* installed apps whose server version differs */
    char server[64];   /* host:port used, "" when none was found */
    char message[96];  /* one line for the user */
    /* A different mOS build is on the card in /firmwares, ready for
     * Settings > Firmwares > Update mOS from SD. */
    bool firmware_ready;
    char firmware_tag[33];   /* e.g. mOS-20261220-1038 */
    char firmware_file[32];  /* basename under /firmwares */
} mos_update_status_t;
/* Starts a check on a worker task. False when one is already running. */
bool mos_update_check_start(void);
/* Download one SD vector font through the same serialized LAN worker. */
bool mos_update_font_start(const char* filename);
void mos_update_status(mos_update_status_t* out);
/* The running mOS as the update server names builds (tag "mOS-YYYYMMDD-HHMM")
 * plus the first 12 hex digits of its ELF SHA-256. False off device. */
bool mos_update_running_build(char tag[33], char elf12[13]);

/* Removes the app and (optionally) its data. */
int mos_app_remove(const char* id, bool keep_data);

/* Launch on the UI thread; the shell switches to a container and calls this.
 * Returns 0 when the app entry succeeded, negative otherwise. */
int mos_app_launch(const char* id);

/* Ask the running app to stop; the shell returns to home. */
void mos_app_close(void);
/* OS shutdown/maintenance gate. Call from the idle shell (or before apps start).
 * Refuses a running app or retained worker; closes leftover handles and unloads
 * a stopped image once its workers have drained. Does not request app shutdown. */
bool mos_runtime_prepare_shutdown(void);

/* The ABI table apps receive as argv[0]. */
const struct mos_api* mos_runtime_api(void);

/* Shell integration (W3). The shell fills the ui/text/canvas/input groups. */
void mos_runtime_set_ui_group(const struct mos_api* ui_group);

/* True when the running app asked to exit (HOME/back); the shell then closes it. */
bool mos_runtime_exit_requested(void);

/* Suspend/resume the running app for standby or a system overlay. */
void mos_runtime_suspend(void);
void mos_runtime_resume(void);

/* Set by the loader: crash detail for the next shell message (NULL if none). */
const char* mos_runtime_last_crash(void);

#ifdef __cplusplus
}
#endif
