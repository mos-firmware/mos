#pragma once
/* Audio service contract for the Mos core.
 *
 * The Metalio E-Ink 4 Plus has no codec of its own: an external BLE audio chip
 * owns the speaker, microphone and Bluetooth radio. The host talks to it over
 * two wires:
 *
 *   - UART1 @ 115200 8N1, AT commands: mode, pairing, name, version, media keys
 *   - I2S slave, 16 kHz, stereo 32-bit slots, clocked by the chip
 *
 * Modes (chip firmware, see vendor/docs/ble_chip-audio-protocol.en.md):
 *   1  local audio      amp + onboard mic, host streams PCM (boot default)
 *   2  Bluetooth transmit   host streams PCM, chip sends A2DP to a headset
 *   3  Bluetooth receive    phone streams to the chip, host may capture
 *
 * Everything here is non-blocking except mos_audio_read_mic(): route changes
 * and playback are handed to the audio worker tasks, and callers observe the
 * result through mos_audio_status() or the event callback. Never call the
 * service from an ISR. The event callback runs on an audio task: it must not
 * block and must not touch LVGL directly.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Result codes. POSIX-flavoured so callers can map them with a table. */
#define MOS_AUDIO_OK 0
#define MOS_AUDIO_ERR (-1)         /* generic failure */
#define MOS_AUDIO_EBUSY (-2)       /* another route change is running */
#define MOS_AUDIO_EINVAL (-3)      /* bad argument or no file playing */
#define MOS_AUDIO_ENOENT (-4)      /* file or SD card missing */
#define MOS_AUDIO_EIO (-5)         /* read/decode/I2S failure */
#define MOS_AUDIO_ENOTREADY (-6)   /* service not initialised or chip mute */
#define MOS_AUDIO_EUNSUPPORTED (-7)

/* Audio path. LOCAL is chip mode 1, BT is mode 2 (transmit to a headset),
 * BT_RECEIVE is mode 3 (a phone plays into the device). */
typedef enum {
    MOS_AUDIO_CHIP_ROUTE_LOCAL = 1,
    MOS_AUDIO_CHIP_ROUTE_BT = 2,
    MOS_AUDIO_CHIP_ROUTE_BT_RECEIVE = 3,
} mos_audio_chip_route_t;

/* Which source feeds the shared speaker amplifier (expander P06).
 * 0 = BLE audio chip (normal), 1 = cellular voice path (NT26/ES8311).
 * Cellular telephony (W24 phase 2) sets CELLULAR for the duration of a call. */
typedef enum {
    MOS_AUDIO_AMP_BT = 0,
    MOS_AUDIO_AMP_CELLULAR = 1,
} mos_audio_amp_source_t;

/* Chip media keys. These are the vendor's own AT sequences, applied to whatever
 * the chip is doing (mode 1/2/3), not to the local MP3 player. */
typedef enum {
    MOS_AUDIO_MEDIA_PLAY_PAUSE = 0, /* AT+PP */
    MOS_AUDIO_MEDIA_PREV = 1,       /* AT+PREV */
    MOS_AUDIO_MEDIA_NEXT = 2,       /* AT+NEXT */
    MOS_AUDIO_MEDIA_VOL_DOWN = 3,   /* AT+VOLDOWN */
    MOS_AUDIO_MEDIA_VOL_UP = 4,     /* AT+VOLUP - unconfirmed on this firmware */
} mos_audio_media_t;

typedef struct {
    /* Requested route and the mode the chip last reported (0 = unknown). */
    int route;
    int chip_mode;
    bool ready;      /* the chip acknowledged the last mode change */

    /* Local player (MP3 from SD). */
    bool playing;
    bool paused;
    bool ended;
    uint32_t position_ms;  /* played position, from the I2S side */
    uint32_t duration_ms;  /* 0 when the file carries no usable header */
    uint32_t sample_rate;  /* source rate of the current file */
    uint64_t byte_offset;  /* decoder byte position in the file */
    int volume;            /* 0..100 software gain (host side) */
    bool muted;

    /* Music-rate path (audiobooks over Bluetooth). */
    bool music_rate;       /* requested setting */
    int output_rate;       /* 16000, or the source rate when native */
    uint32_t measured_rate;/* I2S samples/second measured by the sink */
    uint32_t underruns;    /* stream-buffer starvations since boot */
    char sample_reply[64]; /* last AT+SAMPLE reply from the chip */

    /* Bluetooth link, as reported by the chip's serial lines. */
    bool bt_connected;
    char bt_device[64];    /* connected or last headset, "" when unknown */
    char chip_version[32]; /* AT+GVER=..., "" when unknown */

    char error[64];        /* last error, cleared by a successful call */
    uint32_t revision;     /* bumped on every state change */
} mos_audio_status_t;

typedef enum {
    MOS_AUDIO_EV_READY = 0,   /* mode acknowledged; value = chip mode */
    MOS_AUDIO_EV_ROUTE,       /* value = requested route */
    MOS_AUDIO_EV_STARTED,     /* playback began */
    MOS_AUDIO_EV_PAUSED,
    MOS_AUDIO_EV_RESUMED,
    MOS_AUDIO_EV_ENDED,       /* file finished (loop off) */
    MOS_AUDIO_EV_STOPPED,     /* stop() or error; text may carry the reason */
    MOS_AUDIO_EV_BT,          /* chip reported a link change; text = name */
    MOS_AUDIO_EV_ERROR,       /* text = reason */
    MOS_AUDIO_EV_POSITION,    /* reserved: periodic position (1 Hz) */
} mos_audio_event_t;

typedef struct {
    int type;             /* mos_audio_event_t */
    int value;            /* meaning depends on type */
    uint32_t position_ms; /* position at the moment of the event */
    char text[64];        /* device name, error text, or "" */
} mos_audio_event_msg_t;

typedef void (*mos_audio_event_cb_t)(const mos_audio_event_msg_t* msg, void* ctx);

/* Bring-up. Safe to call once from app_main; returns immediately and lets the
 * worker apply the boot mode (local) and query the chip in the background.
 * Returns 0 when the service is running, MOS_AUDIO_EIO if the UART could not be
 * opened (the rest of the API then reports ENOTREADY). */
int mos_audio_init(void);

/* Route change: asynchronous. Returns MOS_AUDIO_EBUSY only if a change is
 * already queued and the new request could not be stored. Success means
 * "queued", not "applied"; watch status.ready / chip_mode. */
int mos_audio_route(mos_audio_chip_route_t route);

/* ---- Bluetooth headphones/speakers: find and connect -----------------------
 *
 * Audio devices only: this is the audio chip's radio, not the ESP32-S31's, so
 * keyboards do not belong here. The chip remembers paired devices itself. Its
 * firmware documents no command to forget, disconnect or stop a scan.
 *
 * Select MOS_AUDIO_CHIP_ROUTE_BT first and wait for status.chip_mode == 2.
 * Calls return at once; poll mos_audio_bt_list() and redraw when revision moves.
 */
#define MOS_AUDIO_BT_DEVICES_MAX 16

typedef enum {
    MOS_AUDIO_BT_IDLE = 0,
    MOS_AUDIO_BT_SCANNING,
    MOS_AUDIO_BT_CONNECTING,
    MOS_AUDIO_BT_SCAN_FAILED,
    MOS_AUDIO_BT_CONNECT_FAILED,
} mos_audio_bt_state_t;

typedef struct {
    char address[13]; /* 12 hex digits, passed back to mos_audio_bt_connect() */
    char name[64];    /* ASCII; "" when the device sent no usable name */
} mos_audio_bt_device_t;

/* About 1.3 KB: keep it static, not on a task stack. */
typedef struct {
    int state;       /* mos_audio_bt_state_t */
    bool connected;
    char device[64]; /* connected or last headset */
    int count;
    mos_audio_bt_device_t devices[MOS_AUDIO_BT_DEVICES_MAX];
    uint32_t revision;
} mos_audio_bt_list_t;

/* ENOTREADY: not in Bluetooth mode yet. EBUSY: a scan/connect or a call is
 * running. EINVAL: malformed address. Connecting during a scan is allowed. */
int mos_audio_bt_scan(void);
int mos_audio_bt_connect(const char* address);
int mos_audio_bt_list(mos_audio_bt_list_t* out);

/* Software output gain 0..100, persisted as audio/volume. Applies to the local
 * PCM stream (and therefore to what the chip forwards in mode 2). The chip's
 * own A2DP volume is controlled by the headset. */
int mos_audio_volume(int percent);
/* Live gain for a slider. Commit the final level with mos_audio_volume(). */
int mos_audio_volume_preview(int percent);
int mos_audio_mute(bool on);

/* Music-rate path (default off; persisted as audio/music_rate).
 *
 * Off: everything is resampled to 16 kHz, the chip's documented default for
 * mode 1 and the rate the cellular/voice path needs.
 *
 * On: an MP3 whose source rate is 44.1 or 48 kHz is decoded natively and the
 * I2S bus is declared at that rate, after sending AT+SAMPLE=<rate> to the chip.
 * No resampling, so an audiobook keeps its full bandwidth instead of ~8 kHz.
 * A 16 kHz source still plays at 16 kHz in this mode.
 *
 * Takes effect on the next play (or route change). Returns EBUSY only when the
 * chip probe could not be queued. */
int mos_audio_music_rate(bool on);
bool mos_audio_music_rate_enabled(void);

/* Play an MP3 from the SD card ("/sdcard/..." or a path relative to the SD
 * root). Replaces any current file. Returns after the file is opened by the
 * decoder, not after playback ends. */
int mos_audio_play_file(const char* path);

/* Playback control. pause() keeps the file open and the position; stop()
 * closes it and releases I2S. seek() takes milliseconds from the start.
 * resume() continues after pause or a rewind. */
int mos_audio_pause(void);
int mos_audio_resume(void);
int mos_audio_stop(void);

/* Seek by time. Implemented as a byte-offset seek in the file (CBR-exact,
 * frame-aligned). No-op (EINVAL) when nothing is playing. */
int mos_audio_seek(uint32_t position_ms);

/* Loop the current file from loop_start_ms (0 by default). */
int mos_audio_set_loop(bool on, uint32_t loop_start_ms);

/* Snapshot of the service state. Safe from any task; returns 0 always. */
int mos_audio_status(mos_audio_status_t* out);

/* Register (or clear) the state-change callback. */
void mos_audio_set_event_cb(mos_audio_event_cb_t cb, void* ctx);

/* Chip media keys (AT+PP / PREV / NEXT / VOLDOWN / VOLUP). */
int mos_audio_media(mos_audio_media_t op);

/* Speaker amplifier source (expander P06). Not the same thing as the route:
 * the route picks what the chip does, this picks which chip reaches the amp.
 * MOS_AUDIO_AMP_CELLULAR is for the telephony workstream. */
int mos_audio_amp_source(mos_audio_amp_source_t source);

/* Speaker amplifier enable (expander P04). Local playback switches this itself;
 * the telephony path needs it explicitly while a call is up. */
int mos_audio_amp(bool on);

/* ---- telephony hooks (W24 / shell call overlay) ----------------------------
 *
 * The shell's call overlay declares these as weak symbols; these are the real
 * implementations. They are safe to call when the service is not initialised
 * (they return MOS_AUDIO_ENOTREADY / do nothing).
 */

/* Ringtone through the normal speaker path. Synthesised two-tone pattern, no SD
 * asset; pauses a playing file first. stop() cuts it immediately. */
int mos_audio_ring_start(void);
void mos_audio_ring_stop(void);

/* In-call microphone mute. The host capture path (mos_audio_read_mic) returns
 * silence while muted. In the NT26 voice path the modem owns the mic, so the
 * telephony service must also send its own mute command. */
int mos_audio_call_mute(bool muted);

/* In-call loudspeaker toggle. This board has one speaker behind the amplifier:
 * on = amplifier enabled, off leaves it enabled for a cellular call (there is no
 * earpiece to fall back to). Routing a BT SCO call to the local speaker is not
 * exposed by the chip firmware; the flag is kept for W24. */
int mos_audio_call_speaker(bool on);

/* Microphone: reads 16 kHz mono from the chip (mode 1/2/3 capture path),
 * applying the chip's 12-bit shift and clip. samples <= 1600 (100 ms).
 * Blocking for at most ~250 ms. Returns samples read, or a negative error. */
int mos_audio_read_mic(int16_t* out, int samples);

#ifdef __cplusplus
}
#endif
