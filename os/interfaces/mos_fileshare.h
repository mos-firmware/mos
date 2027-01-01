#pragma once
/* File sharing over the network: the microSD card served to a browser on
 * another computer, over whatever link the device has (Wi-Fi, or the modem's
 * internal net on 4G).
 *
 * This is one of the two transports behind the shell's "Transfer" screen; the
 * other one is USB disk mode (mos_usbdisk.h). They are different in one
 * important way:
 *
 *   USB disk mode   the card is handed to the PC. Exclusive: /sdcard is not
 *                   mounted on the device and the USB console disappears.
 *   Network mode    the card stays mounted. The browser talks to the device
 *                   through FatFS while apps keep reading the same card; the
 *                   device works normally (books, audio, packages) during a
 *                   transfer.
 *
 * Only reachable networks are served. On Wi-Fi that is the LAN address shown on
 * the Transfer screen. On 4G the modem puts the device behind carrier NAT
 * (an address like 192.168.10.2), so a computer on the internet cannot connect
 * to it: 4G lets the device *initiate* traffic, not accept it. See
 * docs/TRANSFER.md for the relay options that would change that.
 *
 * Security: every request needs the 4-digit code shown on the device. The
 * server binds all interfaces but exposes exactly one directory tree (the SD
 * root) and rejects any path that escapes it. There is no TLS on the LAN link.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MOS_FILESHARE_PORT 8080

/* Return values of start(). */
#define MOS_FILESHARE_OK 0
#define MOS_FILESHARE_ERR_ARG (-1)
#define MOS_FILESHARE_ERR_NO_CARD (-2)  /* no SD card mounted */
#define MOS_FILESHARE_ERR_BUSY (-3)     /* USB disk mode owns the card */
#define MOS_FILESHARE_ERR_SERVER (-4)   /* esp_http_server failed to start */

/* Start the HTTP server (idempotent). Returns MOS_FILESHARE_*.
 * Safe from any task; the server runs on its own task. Does not block on the
 * network: it serves whoever can reach the device. */
int mos_fileshare_start(void);

/* Stop the server and close the open sockets (idempotent). In-flight requests
 * are finished or aborted by esp_http_server. */
int mos_fileshare_stop(void);

bool mos_fileshare_running(void);

/* The 4-digit access code, generated on first use and persisted in
 * "transfer.code". Never NULL; "" before the first start(). */
const char* mos_fileshare_code(void);

/* "http://192.168.1.57:8080" for the connected Wi-Fi address, or "" when there
 * is no Wi-Fi link. The code is not included. */
void mos_fileshare_url(char* out, size_t cap);

/* Number of requests served since start (diagnostics/status line). */
uint32_t mos_fileshare_requests(void);

#ifdef __cplusplus
}
#endif
