/* UART1 AT transport to the BLE audio chip.
 *
 * Direct port of the vendor's SimpleUart + BluetoothAudio reply handling: one
 * receive task, chunked reads (a read is not a message boundary), CR or CRLF
 * terminated replies, and one command mutex so mode changes, identity queries
 * and the factory tools cannot interleave. All functions here block; the
 * service calls them from its worker task only.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mos_audio.h"
#include "mos_audio_at_parse.h"

#ifdef __cplusplus
extern "C" {
#endif

int mos_audio_at_init(void);
bool mos_audio_at_ready(void);

/* Vendor mode sequences. mode 1: AT+RX=2 -> AT+MODE=1; mode 2: AT+TX=1 ->
 * AT+MODE=2; mode 3: AT+RX=1 -> AT+MODE=3. Waits settle_ms after the first
 * command and up to ack_timeout_ms for "SET MODE n". */
int mos_audio_at_set_mode(int mode, int settle_ms, int ack_timeout_ms);

int mos_audio_at_query_version(char* out, size_t cap, int timeout_ms);
int mos_audio_at_query_name(char* out, size_t cap, int timeout_ms);

/* Chip media keys (AT+PP / AT+PREV / AT+NEXT / AT+VOLDOWN / AT+VOLUP). */
int mos_audio_at_media(mos_audio_media_t op);

/* AT+SAMPLE=<hz> (8000/16000/44100/48000/88200/96000). The protocol doc only
 * lists the command for mode 1 and does not define the reply, so this returns:
 *   OK    - a non-error reply line arrived (copied to out)
 *   EIO   - ERROR/FAIL (NAK; copied to out)
 *   EBUSY - no reply within timeout (out gets the last unrelated line, if any)
 * The caller decides whether to trust an unconfirmed rate; the measured I2S
 * throughput in the sink is the ground truth. */
int mos_audio_at_set_sample(int hz, char* out, size_t cap, int timeout_ms);

/* Bluetooth discovery and connect (chip mode 2). begin_* validates and marks the
 * operation at once so callers see it in the next list; run_* sends the command
 * from the worker. bt_tick ends an operation whose closing reply never came. */
int mos_audio_at_scan_begin(void);
int mos_audio_at_connect_begin(const char* address);
void mos_audio_at_scan_run(void);
void mos_audio_at_connect_run(void);
void mos_audio_at_bt_cancel(void);
void mos_audio_at_bt_tick(void);
void mos_audio_at_bt_list(mos_audio_bt_list_t* out);

/* Most recent reply line, for logs and the status report. */
void mos_audio_at_last_line(char* out, size_t cap);

/* Copy of the parser state (mutex protected). */
void mos_audio_at_snapshot(mos_at_state_t* out);

/* Raw send, for diagnostics; CRLF is not appended. */
int mos_audio_at_send(const char* bytes);

#ifdef __cplusplus
}
#endif
