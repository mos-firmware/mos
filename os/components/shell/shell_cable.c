/*
 * mOS shell — commands over the USB cable, so a script or coding agent can turn
 * file transfer on and off. tools/device.py is the other end.
 *
 * Only the cable can do this, never the network: whoever holds the cable can
 * already read and replace everything on the device with esptool. The answer
 * goes only to the cable console, and includes the transfer code.
 *
 * There is no task and no USB driver. The UI loop looks at the receive buffer
 * every 100 ms; USB holds back the computer until the bytes have been read.
 */
#include <stdio.h>

#include "esp_log.h"
#include "hal/usb_serial_jtag_ll.h"
#include "soc/usb_serial_jtag_struct.h"

#include "mos_fileshare.h"
#include "mos_usbdisk.h"
#include "shell_cable_line.h"
#include "shell_internal.h"

static const char* TAG = "mos.cable";

#define POLL_MS 100u
#define GONE_MS 1000u
#define ON_BATTERY_MA (-15) /* an awake device always uses more */
#define READ_MAX 64u /* one USB packet per look, so a flood cannot hold the UI */

static cable_line_t s_line;
static uint32_t s_polled;
static uint32_t s_frame;
static uint32_t s_frame_moved;
static uint32_t s_battery_read;
static bool s_quiet;
static bool s_connected;

static void answer(unsigned id, const char* error) {
    char url[48];
    mos_fileshare_url(url, sizeof(url));
    const bool on = mos_fileshare_running();
    /* On its own line. Another task can still log in the middle of it, so "end"
     * tells the script that the answer is whole. */
    if (error) printf("\n@mos %u error %s end\n", id, error);
    else if (!on) printf("\n@mos %u ok transfer=off end\n", id);
    else printf("\n@mos %u ok transfer=on url=%s code=%s end\n", id, url[0] ? url : "none", mos_fileshare_code());
    fflush(stdout);
}

static const char* start(void) {
#ifdef MOS_MINIMAL
    return "not-in-this-build";
#else
    if (mos_fileshare_running()) return NULL;
    switch (mos_fileshare_start()) {
        case MOS_FILESHARE_OK: break;
        case MOS_FILESHARE_ERR_NO_CARD: return "no-sd-card";
        case MOS_FILESHARE_ERR_BUSY: return "usb-drive-active";
        default: return "could-not-start";
    }
    ESP_LOGI(TAG, "transfer on");
    if (!mos_screen_asleep()) mos_ui_toast("File transfer turned on over USB");
    return NULL;
#endif
}

static void stop(void) {
    if (!mos_fileshare_running()) return;
    (void)mos_fileshare_stop();
    ESP_LOGI(TAG, "transfer off");
    if (!mos_screen_asleep()) mos_ui_toast("File transfer turned off");
}

/* A computer numbers a USB frame every millisecond; a wall charger does not.
 * The charger chip cannot tell: it reports nothing once the battery is full.
 * Windows stops the frames of an idle device, just as unplugging does, but only
 * unplugging makes the battery drain. So the computer counts as gone when both
 * happen. The chip stays awake until then, which keeps the reading meaningful. */
static void watch_computer(uint32_t now) {
    const uint32_t frame = USB_SERIAL_JTAG.fram_num.sof_frame_index;
    if (frame != s_frame) {
        s_frame = frame;
        s_frame_moved = now;
        s_connected = true;
        s_quiet = false;
    } else if (s_connected && now - s_frame_moved >= GONE_MS && now - s_battery_read >= GONE_MS) {
        s_battery_read = now;
        const int ma = mos_hal_battery_ma();
        s_connected = ma > ON_BATTERY_MA;
        if (!s_connected || !s_quiet) ESP_LOGI(TAG, "computer %s, battery %d mA", s_connected ? "idle" : "gone", ma);
        s_quiet = true;
    }
}

bool mos_shell_cable_connected(void) { return s_connected; }

void mos_shell_cable_poll(void) {
    const uint32_t now = lv_tick_get();
    if (now - s_polled < POLL_MS) return;
    s_polled = now;
    watch_computer(now);
    /* In USB drive mode the connector belongs to another USB controller. */
    const mos_usbdisk_state_t disk = mos_usbdisk_state();
    if (disk != MOS_USBDISK_STATE_IDLE && disk != MOS_USBDISK_STATE_UNSUPPORTED &&
        disk != MOS_USBDISK_STATE_ERROR) return;

    for (unsigned i = 0; i < READ_MAX && usb_serial_jtag_ll_rxfifo_data_available(); ++i) {
        uint8_t c = 0;
        if (usb_serial_jtag_ll_read_rxfifo(&c, 1) != 1) return;
        unsigned id = 0;
        const cable_cmd_t cmd = cable_feed(&s_line, (char)c, &id);
        if (cmd == CABLE_NONE) continue;
        const char* error = NULL;
        if (cmd == CABLE_TRANSFER_ON) error = start();
        else if (cmd == CABLE_TRANSFER_OFF) stop();
        else if (cmd == CABLE_UNKNOWN) error = "unknown-command";
        answer(id, error);
    }
}
