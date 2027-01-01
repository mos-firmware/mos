/* AT reply parser for the BLE audio chip.
 *
 * Pure C, no ESP-IDF and no allocation: the UART task feeds arbitrary chunks
 * and the parser keeps one line of state. Every rule here comes from the
 * vendor's BluetoothAudio / bluetooth_control parsers (see the protocol doc);
 * the host test replays chunk boundaries, CR-only and CRLF traffic.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MOS_AT_LINE_MAX 128
#define MOS_AT_TEXT_MAX 64
#define MOS_AT_VERSION_MAX 32

/* One discovered device: 12 hex address digits and the name ("" if none). */
#define MOS_AT_ADDR_LEN 12
typedef struct {
    char address[MOS_AT_ADDR_LEN + 1];
    char name[MOS_AT_TEXT_MAX];
} mos_at_found_t;

typedef enum {
    MOS_AT_CONNECT_IDLE = 0,
    MOS_AT_CONNECT_PENDING,
    MOS_AT_CONNECT_OK,
    MOS_AT_CONNECT_FAILED,
} mos_at_connect_t;

typedef struct {
    /* line assembler */
    char line[MOS_AT_LINE_MAX];
    size_t len;
    bool overflow;

    /* parsed state */
    int mode;      /* last "SET MODE n" (0 = unknown) */
    unsigned ack_gen; /* bumped on every SET MODE line */
    bool error;    /* ERROR/FAIL seen since the caller cleared it */
    unsigned error_gen;
    bool connected;
    bool sco;
    bool inquiring;
    char device[MOS_AT_TEXT_MAX];   /* connected headset; discovery never sets it */
    int connect;                    /* mos_at_connect_t: last connect request */
    bool scan_failed;               /* last scan was rejected or never finished */
    char target[MOS_AT_TEXT_MAX];   /* name of the device being connected */
    mos_at_found_t* found;          /* caller-owned list, NULL = not collected */
    size_t found_cap;
    size_t found_count;
    unsigned bt_gen;                /* bumped on scan/connect/list changes */
    char version[MOS_AT_VERSION_MAX]; /* AT+GVER=V... */
    unsigned version_gen;
    char name[MOS_AT_TEXT_MAX];     /* AT+LOCAL_NAME=... */
    unsigned name_gen;
    char last_line[MOS_AT_LINE_MAX]; /* most recent reply line, for diagnostics */
    unsigned line_gen;
    unsigned revision; /* bumped whenever a field changed */

    /* optional raw line hook (diagnostics); called with a NUL-terminated line */
    void (*on_line)(void* ctx, const char* line);
    void* on_line_ctx;
} mos_at_state_t;

void mos_at_parse_init(mos_at_state_t* st);

/* Feed one UART read chunk of any size. */
void mos_at_parse_feed(mos_at_state_t* st, const uint8_t* data, size_t len);

/* Start a scan (clears the list) or a connect in the parsed state, and end
 * either one that never got its closing reply. Same locking rule as below. */
bool mos_at_address_valid(const char* address);
void mos_at_scan_begin(mos_at_state_t* st);
void mos_at_scan_abort(mos_at_state_t* st);
void mos_at_connect_begin(mos_at_state_t* st, const char* address);
void mos_at_connect_abort(mos_at_state_t* st);

/* Helpers for the command layer. Not thread safe: callers hold the state lock. */
void mos_at_clear_error(mos_at_state_t* st);
bool mos_at_error(const mos_at_state_t* st, unsigned* gen);

#ifdef __cplusplus
}
#endif
