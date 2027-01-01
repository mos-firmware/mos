#pragma once
/*
 * Mos application ABI 2 — the interface third-party apps compile against.
 *
 * Design rules
 *  - C at the boundary (C++ is fine inside the app). UTF-8 strings, opaque handles.
 *  - One versioned table of function pointers, grouped. Append-only: new functions go
 *    at the end of their group and are gated by capability bits; never reorder or resize.
 *  - The host owns widgets and memory; the app owns its data. Callbacks run on the UI
 *    thread unless the function says otherwise.
 *  - No direct LVGL in the ABI: widgets cover the common cases, `canvas` covers anything
 *    custom (draw pixels, blit, receive raw touch). That is the "full access" escape hatch.
 *  - No sandbox: apps share the address space. ABI access is permissioned; memory is not.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MOS_ABI_VERSION 2
#define MOS_APP_MAIN_NAME "mos_app_main"

/* Result codes: 0 is success, negative is a category, positive is errno-ish detail. */
typedef int32_t mos_result_t;
enum {
    MOS_OK = 0,
    MOS_ERR_INVALID = -1,
    MOS_ERR_NOMEM = -2,
    MOS_ERR_UNSUPPORTED = -3,
    MOS_ERR_DENIED = -4,
    MOS_ERR_IO = -5,
    MOS_ERR_BUSY = -6,
    MOS_ERR_TIMEOUT = -7,
};

/* Capability bits: what this host can do. Apps check before use. */
typedef uint64_t mos_caps_t;
enum {
    MOS_CAP_UI        = 1ull << 0,
    MOS_CAP_CANVAS    = 1ull << 1,
    MOS_CAP_FONTS     = 1ull << 2,
    MOS_CAP_TOUCH     = 1ull << 3,
    MOS_CAP_KEYBOARD  = 1ull << 4,   /* physical (BLE HID) + on-screen */
    MOS_CAP_STORAGE   = 1ull << 5,
    MOS_CAP_SHARED_FS = 1ull << 6,   /* read-only library (books, fonts) */
    MOS_CAP_NET       = 1ull << 7,
    MOS_CAP_TASKS     = 1ull << 8,
    MOS_CAP_AUDIO     = 1ull << 9,
    MOS_CAP_POWER     = 1ull << 10,
    MOS_CAP_NOTIFY    = 1ull << 11,
    MOS_CAP_DIALOGS   = 1ull << 12,
    MOS_CAP_SECRETS   = 1ull << 13,
    MOS_CAP_READING_CONTEXT = 1ull << 14, /* current reading snapshot; needs user-read or user-write */
    MOS_CAP_INTENTS   = 1ull << 15, /* typed public intents; per-action permissions apply */
    MOS_CAP_AUDIO_SESSION = 1ull << 16, /* service-owned audio session; needs audio permission */
    MOS_CAP_LOCAL_TIME = 1ull << 17, /* coherent UTC + fixed-offset local date/time snapshot */
    MOS_CAP_MICROPHONE = 1ull << 18, /* foreground capture/WAV; needs microphone permission */
    MOS_CAP_AUDIO_QUEUE = 1ull << 19, /* service-owned playback queue + next/prev/EOF; needs audio permission */
    MOS_CAP_INTENT_NOTE_HANDOFF = 1ull << 20, /* append-only: edit-note/edit-daily-note actions, CREATE_NEW and
                                               * RETURN_TO_ORIGIN flags, deferred Notes finish and shell
                                               * return-to-origin. Old hosts lack this bit; apps must
                                               * feature-check before submitting those actions/flags. */
    MOS_CAP_FILE_EXCLUSIVE = 1ull << 21, /* file_open supports MOS_FILE_EXCLUSIVE */
    MOS_CAP_WEB_FETCH = 1ull << 22, /* browser fetch path (web_fetch etc.); needs net permission */
};

typedef struct { int32_t x, y, w, h; } mos_rect_t;
typedef struct { uint8_t r, g, b; } mos_rgb_t;

/* Image formats the host accepts (matches the panel pipeline, not LVGL internals). */
typedef enum {
    MOS_FMT_I1 = 1,    /* 1 bit/px, MSB first, 0 = black */
    MOS_FMT_L8 = 2,    /* 8 bit grayscale, 0 = black */
    MOS_FMT_RGB565 = 3,
} mos_format_t;

typedef struct {
    const uint8_t* data;
    int32_t width;
    int32_t height;
    int32_t stride;      /* bytes per row */
    mos_format_t format;
} mos_bitmap_t;

typedef enum {
    MOS_ALIGN_LEFT = 0,
    MOS_ALIGN_CENTER = 1,
    MOS_ALIGN_RIGHT = 2,
} mos_align_t;

/* ------------------------------------------------------------------ input */

typedef enum {
    MOS_KEY_NONE = 0,
    MOS_KEY_ENTER, MOS_KEY_ESC, MOS_KEY_BACKSPACE, MOS_KEY_TAB,
    MOS_KEY_LEFT, MOS_KEY_RIGHT, MOS_KEY_UP, MOS_KEY_DOWN,
    MOS_KEY_HOME, MOS_KEY_END, MOS_KEY_PAGEUP, MOS_KEY_PAGEDOWN,
    MOS_KEY_DELETE,
    MOS_KEY_CHAR,      /* text[] holds the typed character(s) */
} mos_key_t;

enum {
    MOS_MOD_CTRL = 1 << 0,
    MOS_MOD_SHIFT = 1 << 1,
    MOS_MOD_ALT = 1 << 2,
    MOS_MOD_GUI = 1 << 3,
};

typedef struct {
    mos_key_t key;
    uint8_t mods;
    const char* text;   /* MOS_KEY_CHAR only, UTF-8, valid during the callback */
} mos_key_event_t;

typedef enum {
    MOS_TOUCH_DOWN, MOS_TOUCH_MOVE, MOS_TOUCH_UP,
} mos_touch_phase_t;

typedef struct {
    int32_t x, y;
    int32_t start_x, start_y;
    uint8_t fingers;
    mos_touch_phase_t phase;   /* which edge of the gesture this sample is */
    uint32_t time_ms;          /* monotonic host time of the sample */
} mos_touch_event_t;
/* phase and time_ms are guaranteed from ABI 2.1 hosts (no 2.0 host ships). */

/* ------------------------------------------------------------------- ui */

typedef struct {
    int32_t font_size;       /* host font size, or 0 to keep the current one */
    mos_align_t align;
    int32_t radius;          /* -1 keeps the style default */
    int32_t border;
    bool filled;             /* black background, white text */
} mos_style_t;

/* --- audio (ABI 2.3) --- */
typedef enum {
    MOS_AUDIO_IDLE = 0,
    MOS_AUDIO_PLAYING,
    MOS_AUDIO_PAUSED,
    MOS_AUDIO_ERROR,
} mos_audio_state_t;

enum {
    MOS_AUDIO_ROUTE_LOCAL = 0,   /* speaker / amp */
    MOS_AUDIO_ROUTE_BT = 1,      /* Bluetooth headphones/speakers through the audio chip */
};

enum {
    MOS_AUDIO_LOOP = 1u << 0,
};

typedef struct {
    mos_audio_state_t state;
    uint32_t position_ms;
    uint32_t duration_ms;    /* 0 until the container is known */
    uint32_t source_rate;    /* decode/source rate, e.g. 44100 */
    uint32_t output_rate;    /* bus rate actually used */
    uint32_t route;
    int32_t volume;          /* 0..100 */
    const char* track;       /* last path passed to audio_play, valid during the call */
} mos_audio_info_t;

typedef enum {
    MOS_EVENT_CLICK = 0,
    MOS_EVENT_CHANGED,       /* text widgets */
    MOS_EVENT_SUBMIT,        /* Enter / ✓ */
    MOS_EVENT_FOCUS, MOS_EVENT_BLUR,
    MOS_EVENT_KEY,           /* mos_key_event_t* as data */
    MOS_EVENT_TOUCH,         /* canvas/text widgets: mos_touch_event_t* (phase + time_ms) */
    MOS_EVENT_SHOW, MOS_EVENT_HIDE,
    MOS_EVENT_DELETE,        /* widget is being destroyed */
} mos_event_t;

typedef void (*mos_event_cb)(void* widget, mos_event_t event, void* data, void* context);

/* --- reading context (appended; gated by MOS_CAP_READING_CONTEXT) --- */
/* Bounded, owned snapshot of the native mReader's current context. All strings
 * are NUL-terminated UTF-8 bounded arrays; host truncates at a UTF-8 boundary
 * and sets MOS_READING_CTX_TRUNCATED. Caller sets struct_size = sizeof(out) and
 * version = MOS_READING_CONTEXT_VERSION, and passes sizeof(out) as out_size. */
#define MOS_READING_CONTEXT_VERSION 1u
#define MOS_READING_CONTEXT_BOOK_ID_MAX 64
#define MOS_READING_CONTEXT_TITLE_MAX 128
#define MOS_READING_CONTEXT_AUTHOR_MAX 96
#define MOS_READING_CONTEXT_CHAPTER_MAX 128
#define MOS_READING_CONTEXT_QUOTE_MAX 256

enum {
    MOS_READING_CTX_ACTIVE       = 1u << 0, /* a book is open and published */
    MOS_READING_CTX_HAS_BOOK_ID  = 1u << 1, /* stable sidecar book_id is known */
    MOS_READING_CTX_HAS_CHAPTER  = 1u << 2, /* chapter_index is known (0-based) */
    MOS_READING_CTX_HAS_PAGE     = 1u << 3, /* page is known (1-based, current chapter) */
    MOS_READING_CTX_HAS_PERCENT  = 1u << 4, /* percent_x10 is known (0..1000) */
    MOS_READING_CTX_HAS_QUOTE    = 1u << 5, /* quote contains a selected passage */
    MOS_READING_CTX_HAS_OFFSET   = 1u << 6, /* offset is known (0-based scalar in chapter text) */
    MOS_READING_CTX_TRUNCATED    = 1u << 7, /* at least one string hit its array limit */
};

typedef struct {
    uint32_t struct_size;      /* input: sizeof(mos_reading_context_t) */
    uint32_t version;          /* input: MOS_READING_CONTEXT_VERSION */
    uint32_t flags;            /* MOS_READING_CTX_* */
    uint32_t revision;         /* increases whenever the context changes */
    int32_t chapter_index;     /* 0-based reading chapter index; -1 unknown */
    int32_t page;              /* 1-based page within the current chapter; -1 unknown */
    int32_t percent_x10;       /* 0..1000 (0.1% units); -1 unknown */
    int32_t reserved;          /* zero */
    int64_t offset;            /* 0-based Unicode scalar offset in extracted chapter text; -1 unknown */
    char book_id[MOS_READING_CONTEXT_BOOK_ID_MAX + 1];
    char title[MOS_READING_CONTEXT_TITLE_MAX + 1];
    char author[MOS_READING_CONTEXT_AUTHOR_MAX + 1];
    char chapter_title[MOS_READING_CONTEXT_CHAPTER_MAX + 1];
    char quote[MOS_READING_CONTEXT_QUOTE_MAX + 1];
} mos_reading_context_t;

/* --- typed public intents (P1-05; appended ABI fields, MOS_CAP_INTENTS) ---
 * A bounded, owned description of a cross-app action. Payload and result
 * structs contain only fixed arrays/scalars: no pointers or callbacks survive
 * a call. Callers zero the struct, set struct_size/version, then fill the
 * fields required for the action. Validation never silently truncates
 * word/definition drafts: over-long or malformed strings are rejected. */
#define MOS_INTENT_VERSION 1u
#define MOS_INTENT_PATH_MAX 200
#define MOS_INTENT_WORD_MAX 128
#define MOS_INTENT_DEFINITION_MAX 512
#define MOS_INTENT_DECK_MAX 64
#define MOS_INTENT_DATE_MAX 10
#define MOS_INTENT_PHONE_MAX 32
#define MOS_INTENT_QUOTE_MAX 256
#define MOS_INTENT_DETAIL_MAX 128

typedef enum {
    MOS_INTENT_NONE = 0,
    MOS_INTENT_OPEN_DAILY_NOTE = 1, /* date: YYYY-MM-DD */
    MOS_INTENT_OPEN_PATH = 2,        /* path: public user/ path */
    MOS_INTENT_OPEN_BOOK = 3,        /* path + optional chapter_index/quote */
    MOS_INTENT_ATTACH_VOICE_NOTE = 4,/* path: public user/ path + optional source */
    MOS_INTENT_LOOKUP_WORD = 5,      /* word */
    MOS_INTENT_CREATE_FLASHCARD = 6, /* word/definition/deck + optional source */
    MOS_INTENT_OPEN_FILE = 7,        /* path: public user/ path */
    MOS_INTENT_DIAL = 8,             /* number; UI confirmation only */
    MOS_INTENT_OPEN_SMS_THREAD = 9,  /* number; UI confirmation only */
    MOS_INTENT_EDIT_NOTE = 10,       /* path: user/notes/...md; Notes edits the existing file or,
                                      * with CREATE_NEW, creates it only on save; gated by
                                      * MOS_CAP_INTENT_NOTE_HANDOFF. */
    MOS_INTENT_EDIT_DAILY_NOTE = 11, /* date: YYYY-MM-DD; Notes edits/creates the exact daily path
                                      * user/notes/YYYY-MM-DD.md; gated by MOS_CAP_INTENT_NOTE_HANDOFF. */
} mos_intent_action_t;

enum {
    MOS_INTENT_FLAG_HAS_SOURCE = 1u << 0, /* source holds a P1-02 snapshot */
    /* Notebook handoff (valid only with EDIT_NOTE): the target file may be missing when the
     * intent is submitted; the host never creates it and Notes creates it only on a real
     * save. An existing file is never overwritten by this flag. */
    MOS_INTENT_FLAG_CREATE_NEW = 1u << 1,
    /* Notebook handoff (valid only with EDIT_NOTE/EDIT_DAILY_NOTE): while the edit session is
     * open the request stays pending; when Notes finishes (Save/back = OK, Cancel/close =
     * CANCELLED, open/save failure = FAILED) the shell reopens the originating app, or Home
     * if that app is gone or cannot launch. Without the flag Notes may finish after open. */
    MOS_INTENT_FLAG_RETURN_TO_ORIGIN = 1u << 2,
};

typedef enum {
    MOS_INTENT_OUTCOME_NONE = 0,        /* pending / not finished */
    MOS_INTENT_OUTCOME_OK = 1,
    MOS_INTENT_OUTCOME_BUSY = 2,
    MOS_INTENT_OUTCOME_INVALID = 3,
    MOS_INTENT_OUTCOME_DENIED = 4,
    MOS_INTENT_OUTCOME_UNSUPPORTED = 5,
    MOS_INTENT_OUTCOME_UNAVAILABLE = 6, /* missing/old handler */
    MOS_INTENT_OUTCOME_CANCELLED = 7,
    MOS_INTENT_OUTCOME_FAILED = 8,      /* handler launch/handling failed */
} mos_intent_outcome_t;

typedef enum {
    MOS_INTENT_STATE_IDLE = 0,
    MOS_INTENT_STATE_PENDING = 1,
    MOS_INTENT_STATE_DONE = 2,
} mos_intent_state_t;

typedef struct {
    uint32_t struct_size;      /* input: sizeof(mos_intent_t) */
    uint32_t version;          /* input: MOS_INTENT_VERSION */
    uint32_t action;           /* mos_intent_action_t */
    uint32_t flags;            /* MOS_INTENT_FLAG_* */
    int32_t chapter_index;     /* OPEN_BOOK: 0-based; -1 unknown/unused */
    int32_t page;              /* reserved; -1 */
    int32_t reserved0;         /* zero */
    char date[MOS_INTENT_DATE_MAX + 1];             /* YYYY-MM-DD */
    char path[MOS_INTENT_PATH_MAX + 1];             /* public user/ path */
    char word[MOS_INTENT_WORD_MAX + 1];
    char definition[MOS_INTENT_DEFINITION_MAX + 1];
    char deck[MOS_INTENT_DECK_MAX + 1];             /* suggested deck */
    char number[MOS_INTENT_PHONE_MAX + 1];          /* prefilled number */
    char quote[MOS_INTENT_QUOTE_MAX + 1];
    mos_reading_context_t source; /* owned P1-02 snapshot when HAS_SOURCE */
} mos_intent_t;

typedef struct {
    uint32_t struct_size;      /* input: sizeof(mos_intent_result_t) */
    uint32_t version;          /* input: MOS_INTENT_VERSION */
    uint32_t request_id;       /* nonzero request this result describes */
    uint32_t action;           /* mos_intent_action_t */
    uint32_t state;            /* mos_intent_state_t */
    uint32_t outcome;          /* mos_intent_outcome_t */
    uint32_t reserved0;        /* zero */
    uint32_t reserved1;        /* zero */
    char detail[MOS_INTENT_DETAIL_MAX + 1]; /* deterministic status text */
} mos_intent_result_t;

/* --- service-owned audio session (P1-03; appended ABI fields,
 * gated by MOS_CAP_AUDIO_SESSION + manifest "audio") ---
 * One active source is owned by the audio service and survives app switches.
 * The snapshot is owned, bounded scalar/array data (no pointers); callers zero
 * it, set struct_size/version and pass sizeof(out). Title/path are byte
 * capacities including the trailing NUL. Interruption bits explain a PAUSED
 * state caused by call/ring/recording; the USER_PAUSED flag records an
 * explicit user pause. Music replaced by Book/Voice is remembered (position
 * and path) and can be restored with audio_restore_music(). */
#define MOS_AUDIO_SESSION_VERSION 1u
#define MOS_AUDIO_SESSION_TITLE_MAX 127 /* char title[128] including NUL */
#define MOS_AUDIO_SESSION_PATH_MAX 511  /* char path[512] including NUL */
#define MOS_AUDIO_SESSION_ERROR_MAX 63  /* char error[64] including NUL */

typedef enum {
    MOS_AUDIO_SOURCE_NONE = 0,
    MOS_AUDIO_SOURCE_MUSIC = 1,
    MOS_AUDIO_SOURCE_BOOK = 2,
    MOS_AUDIO_SOURCE_VOICE = 3,
} mos_audio_source_t;

typedef enum {
    MOS_AUDIO_PLAYBACK_IDLE = 0,
    MOS_AUDIO_PLAYBACK_PLAYING = 1,
    MOS_AUDIO_PLAYBACK_PAUSED = 2,
    MOS_AUDIO_PLAYBACK_STARTING = 3, /* accepted request; decoder not acknowledged yet */
    MOS_AUDIO_PLAYBACK_ERROR = 4,    /* decoder/backend failed; see error[] */
} mos_audio_playback_state_t;

enum {
    MOS_AUDIO_INTERRUPT_CALL = 1u << 0,
    MOS_AUDIO_INTERRUPT_RING = 1u << 1,
    MOS_AUDIO_INTERRUPT_RECORD = 1u << 2,
};

enum {
    MOS_AUDIO_SESSION_FLAG_USER_PAUSED = 1u << 0,     /* explicit user pause */
    MOS_AUDIO_SESSION_FLAG_MUSIC_REMEMBERED = 1u << 1,/* restore_music() available */
    MOS_AUDIO_SESSION_FLAG_INTERRUPTED = 1u << 2,     /* interruptions != 0 */
    MOS_AUDIO_SESSION_FLAG_ENDED = 1u << 3,           /* source set, state IDLE after EOF */
};

typedef struct {
    uint32_t struct_size;      /* input: sizeof(mos_audio_session_t) */
    uint32_t version;          /* input: MOS_AUDIO_SESSION_VERSION */
    uint32_t revision;         /* increases whenever the session snapshot changes */
    uint32_t source;           /* mos_audio_source_t */
    uint32_t state;            /* mos_audio_playback_state_t */
    uint32_t route;            /* MOS_AUDIO_ROUTE_LOCAL / MOS_AUDIO_ROUTE_BT */
    int32_t volume;            /* 0..100 */
    uint32_t position_ms;
    uint32_t duration_ms;      /* 0 until the decoder knows the duration */
    uint32_t interruptions;    /* active MOS_AUDIO_INTERRUPT_* bits */
    uint32_t next_request;     /* accepted audio_next() queue transitions (0 when no queue) */
    uint32_t prev_request;     /* accepted audio_prev() queue transitions (0 when no queue) */
    uint32_t flags;            /* MOS_AUDIO_SESSION_FLAG_* */
    char title[MOS_AUDIO_SESSION_TITLE_MAX + 1];
    char path[MOS_AUDIO_SESSION_PATH_MAX + 1];
    char error[MOS_AUDIO_SESSION_ERROR_MAX + 1]; /* owned text when state ERROR */
} mos_audio_session_t;

/* --- service-owned audio queue (P1-03c; appended ABI fields,
 * gated by MOS_CAP_AUDIO_QUEUE + manifest "audio") ---
 * The audio service owns a bounded queue of path/title entries per playback
 * source (MUSIC and BOOK), with a current index for the active source. Entries
 * are copied at set time: no app pointer, callback or poll survives the call,
 * and EOF advances under the service with no loaded source app. VOICE is
 * single-source: its queue is always empty and queue set/start/next/prev return
 * UNSUPPORTED. Paths use the audio_play rules (app-relative "user/..." and
 * read-only "shared/..." resolve in the runtime before the service sees them)
 * and are bounded to MOS_AUDIO_QUEUE_PATH_MAX bytes; titles are bounded to
 * MOS_AUDIO_QUEUE_TITLE_MAX bytes (empty derives the basename). */
#define MOS_AUDIO_QUEUE_VERSION 1u
#define MOS_AUDIO_QUEUE_MAX_ENTRIES 16
#define MOS_AUDIO_QUEUE_PATH_MAX MOS_AUDIO_SESSION_PATH_MAX   /* char path[512] incl NUL */
#define MOS_AUDIO_QUEUE_TITLE_MAX MOS_AUDIO_SESSION_TITLE_MAX /* char title[128] incl NUL */

/* Input to audio_queue_set(): count 0 clears the source's queue (start_index is
 * ignored). count > 0 requires start_index < count. flags must be 0. */
typedef struct {
    uint32_t struct_size;  /* input: sizeof(mos_audio_queue_t) */
    uint32_t version;      /* input: MOS_AUDIO_QUEUE_VERSION */
    uint32_t count;        /* 0..MOS_AUDIO_QUEUE_MAX_ENTRIES */
    uint32_t start_index;  /* input: 0..count-1 when count > 0 */
    uint32_t flags;        /* reserved, must be 0 */
    char paths[MOS_AUDIO_QUEUE_MAX_ENTRIES][MOS_AUDIO_QUEUE_PATH_MAX + 1];
    char titles[MOS_AUDIO_QUEUE_MAX_ENTRIES][MOS_AUDIO_QUEUE_TITLE_MAX + 1];
} mos_audio_queue_t;

/* Owned queue snapshot: which source's queue is current, how many entries it
 * holds and the active index (0 when count is 0). */
typedef struct {
    uint32_t struct_size;  /* input: sizeof(mos_audio_queue_info_t) */
    uint32_t version;      /* input: MOS_AUDIO_QUEUE_VERSION */
    uint32_t source;       /* active source, or NONE when idle */
    uint32_t count;        /* entries in the active source's queue */
    uint32_t index;        /* current entry index; 0 when count is 0 */
    uint32_t flags;        /* reserved, always 0 */
} mos_audio_queue_info_t;

/* --- public local-date/time snapshot (P1-09; appended ABI field,
 * gated by MOS_CAP_LOCAL_TIME) ---
 * One owned, versioned snapshot sampled coherently: trusted UTC epoch seconds,
 * the clamped fixed locale offset (minutes east of UTC, -840..840) and the
 * resulting local Gregorian civil fields/weekday. valid is 1 only when the
 * clock is set and the local date is in the supported range 1970..2099.
 * Unset clocks (UTC epoch <= 0) or out-of-supported-range extremes return
 * valid=0 with zero date fields and never invent "today". Callers zero the
 * struct, set struct_size/version, pass sizeof(out); invalid/short/size or
 * version errors leave the caller output untouched. No DST/timezone database
 * is applied: the offset is fixed. */
#define MOS_LOCAL_TIME_SNAPSHOT_VERSION 1u

typedef struct {
    uint32_t struct_size;   /* input: sizeof(mos_local_time_snapshot_t) */
    uint32_t version;       /* input: MOS_LOCAL_TIME_SNAPSHOT_VERSION */
    uint32_t valid;         /* 1 when local civil fields are usable, else 0 */
    int32_t offset_min;     /* fixed offset minutes east of UTC, clamped -840..840 */
    int64_t utc_epoch;      /* UTC seconds since 1970-01-01; 0 when unset */
    int32_t year;           /* local 1970..2099 when valid, else 0 */
    int32_t month;          /* local 1..12 when valid, else 0 */
    int32_t day;            /* local 1..31 when valid, else 0 */
    int32_t hour;           /* local 0..23 when valid, else 0 */
    int32_t minute;         /* local 0..59 when valid, else 0 */
    int32_t second;         /* local 0..59 when valid, else 0 */
    int32_t weekday;        /* 0 = Sunday .. 6 = Saturday when valid, else 0 */
} mos_local_time_snapshot_t;

/* --- microphone capture (P1-04; appended ABI fields, gated by
 * MOS_CAP_MICROPHONE + manifest "microphone") ---
 * The audio service owns foreground recording: start writes a canonical
 * 16 kHz mono signed 16-bit PCM WAV to the public user path the runtime
 * resolved (the caller needs "microphone" plus "user-write"; the WAV is
 * published transactionally on stop and never overwrites an existing file).
 * Capture pauses active playback through RECORD arbitration, is refused while
 * CALL/RING owns the mic, records silence while the in-call mute is set, is
 * capped at 30 minutes, and stops/finalizes automatically on app release,
 * call/ring, suspend, hide/close, limit or explicit stop. A finished or
 * errored capture's state/path/error stay visible until the next start. */
#define MOS_MICROPHONE_INFO_VERSION 1u
#define MOS_MICROPHONE_PATH_MAX 511  /* char path[512] including NUL */
#define MOS_MICROPHONE_ERROR_MAX 63  /* char error[64] including NUL */
#define MOS_MICROPHONE_MAX_MS 1800000u /* 30 minutes per note */

typedef enum {
    MOS_MICROPHONE_IDLE = 0,      /* no capture yet (or none since boot) */
    MOS_MICROPHONE_RECORDING = 1, /* capturing; elapsed/level live */
    MOS_MICROPHONE_PAUSED = 2,    /* paused without finalizing */
    MOS_MICROPHONE_FINISHED = 3,  /* finalized valid WAV at path[] */
    MOS_MICROPHONE_ERROR = 4,     /* stopped/failed; error[] text; see docs */
} mos_microphone_state_t;

enum {
    MOS_MICROPHONE_FLAG_MUTED = 1u << 0, /* in-call mute active: silence recorded */
};

typedef struct {
    uint32_t struct_size;    /* input: sizeof(mos_microphone_info_t) */
    uint32_t version;        /* input: MOS_MICROPHONE_INFO_VERSION */
    uint32_t state;          /* mos_microphone_state_t */
    uint32_t flags;          /* MOS_MICROPHONE_FLAG_* */
    uint32_t elapsed_ms;     /* recorded duration (WAV PCM written), 0..max_ms */
    uint32_t max_ms;         /* MOS_MICROPHONE_MAX_MS */
    uint32_t level;          /* peak amplitude of the last captured block, 0..32768 */
    char path[MOS_MICROPHONE_PATH_MAX + 1];  /* public user path of this/last capture */
    char error[MOS_MICROPHONE_ERROR_MAX + 1]; /* owned text when state ERROR */
} mos_microphone_info_t;

/* --- browser fetch (appended ABI fields, gated by MOS_CAP_WEB_FETCH +
 * manifest "net") ---
 * The fetch path of the built-in browser, for a browser app: one validated,
 * bounded GET that follows redirects (http->https, www., shorteners), keeps a
 * session-only cookie jar, resolves relative Locations, and delivers only a
 * 2xx body with a text Content-Type (html, xhtml, plain). Same TLS/CA and
 * plain-HTTP policy as http_request_ex. */
#define MOS_WEB_FETCH_VERSION 1u
#define MOS_WEB_FETCH_URL_MAX 768          /* final_url[] and web_resolve_link() output */
#define MOS_WEB_FETCH_CONTENT_TYPE_MAX 128 /* content_type[] including NUL */
#define MOS_WEB_FETCH_MAX_BODY (1024u * 1024u) /* body cap; longer bodies are truncated */

/* web_fetch flags. A host rejects bits it does not implement with
 * MOS_ERR_UNSUPPORTED, so an app can probe for a newer behaviour. */
enum {
    MOS_WEB_FETCH_ALLOW_CSS = 1u << 0, /* also deliver text/css (stylesheets); not yet implemented */
};

typedef enum {
    MOS_WEB_CONTENT_NONE = 0,     /* no Content-Type on the final response */
    MOS_WEB_CONTENT_HTML = 1,     /* text/html */
    MOS_WEB_CONTENT_XHTML = 2,    /* application/xhtml+xml */
    MOS_WEB_CONTENT_TEXT = 3,     /* text/plain */
    MOS_WEB_CONTENT_UNSUPPORTED = 4,
} mos_web_content_t;

typedef struct {
    uint32_t struct_size;  /* input: sizeof(mos_web_fetch_result_t) */
    uint32_t version;      /* input: MOS_WEB_FETCH_VERSION */
    int32_t status;        /* final HTTP status, 0 when none arrived */
    uint32_t content;      /* mos_web_content_t of the final response */
    uint32_t rx_bytes;     /* body bytes delivered, <= MOS_WEB_FETCH_MAX_BODY */
    uint32_t elapsed_ms;
    uint32_t redirects;    /* redirects followed */
    uint32_t truncated;    /* 1: body cut at the cap; what was delivered is a prefix */
    char final_url[MOS_WEB_FETCH_URL_MAX];          /* last absolute URL addressed */
    char content_type[MOS_WEB_FETCH_CONTENT_TYPE_MAX]; /* final Content-Type, or "" */
    char error[32];        /* short reason for logs/UI ("too-many-redirects"), "" on success */
} mos_web_fetch_result_t;

/* ------------------------------------------------------------------ api */

struct mos_api {
    /* --- core (always present) --- */
    uint32_t abi_version;
    uint32_t struct_size;          /* sizeof(struct mos_api) at the host's build */
    mos_caps_t caps;
    const char* language;          /* "en-US" | "zh-CN" */
    int32_t width, height;         /* drawable area below the status bar */
    void* host_context;            /* pass back to every host call */

    /* --- ui --- */
    void*  (*root)(void* host);
    void*  (*label)(void* host, void* parent, mos_rect_t rect, const char* text);
    void*  (*button)(void* host, void* parent, mos_rect_t rect, const char* text,
                     mos_event_cb cb, void* context);
    void*  (*text_area)(void* host, void* parent, mos_rect_t rect, const char* text,
                        uint32_t max_bytes, mos_event_cb cb, void* context);
    void*  (*list)(void* host, void* parent, mos_rect_t rect, mos_event_cb cb, void* context);
    /* list click: MOS_EVENT_CLICK with data = const int32_t* row index (ABI 2.1). */
    int32_t(*list_row_add)(void* host, void* list, const char* text);
    void*  (*image)(void* host, void* parent, mos_rect_t rect, const mos_bitmap_t* bitmap);
    void*  (*canvas)(void* host, void* parent, mos_rect_t rect, mos_event_cb cb, void* context);
    void   (*set_text)(void* host, void* widget, const char* text);
    const char* (*get_text)(void* host, void* widget);           /* valid until next change */
    void   (*set_style)(void* host, void* widget, const mos_style_t* style);
    void   (*set_enabled)(void* host, void* widget, bool enabled);
    void   (*set_visible)(void* host, void* widget, bool visible);
    void   (*set_rect)(void* host, void* widget, mos_rect_t rect);
    void   (*clear)(void* host, void* widget);                   /* remove children */
    void   (*destroy)(void* host, void* widget);
    void   (*invalidate)(void* host, void* widget);
    /* Text area editing (caret / selection / insert), offsets in UTF-8 bytes. */
    int32_t(*get_cursor)(void* host, void* widget);
    void   (*set_cursor)(void* host, void* widget, int32_t byte_offset);
    void   (*insert_text)(void* host, void* widget, int32_t byte_offset, const char* text);
    void   (*replace_text)(void* host, void* widget, int32_t start, int32_t end, const char* text);
    void   (*focus)(void* host, void* widget);
    void   (*show_keyboard)(void* host, void* widget, bool show);
    /* Dialogs (host-owned, blocking-free: the answer arrives as MOS_EVENT_SUBMIT data=int*). */
    void   (*dialog_message)(void* host, const char* title, const char* text, mos_event_cb cb, void* context);
    void   (*dialog_confirm)(void* host, const char* title, const char* text, mos_event_cb cb, void* context);
    void   (*toast)(void* host, const char* text);

    /* --- text --- */
    const void* (*font_load)(void* host, const char* name_or_path, int32_t size);  /* NULL = default */
    /* font_load: size 0 = the family's default UI size. name_or_path accepts a family
     * name from font_name() or a "fonts/<file>.ttf" path under the shared library. */
    void   (*font_free)(void* host, const void* font);
    void   (*text_measure)(void* host, const void* font, const char* text, int32_t max_width,
                           int32_t* w, int32_t* h);
    int32_t(*text_wrap)(void* host, const void* font, const char* text, int32_t width,
                        int32_t* line_offsets, int32_t max_lines);
    /* text_wrap: breaks at `width`; a hard '\n' always ends a line; line_offsets[i] is
     * the byte offset where line i starts (line_offsets[0] = 0); returns the number of
     * lines written (<= max_lines) or the number needed when line_offsets is NULL.
     * The end of line i is line_offsets[i+1], and the last line ends at strlen(text). */    /* returns line count */

    /* --- canvas --- */
    void   (*canvas_clear)(void* host, void* canvas, uint8_t level);   /* 0 = black, 255 = white */
    void   (*canvas_pixel)(void* host, void* canvas, int32_t x, int32_t y, uint8_t level);
    void   (*canvas_line)(void* host, void* canvas, int32_t x0, int32_t y0, int32_t x1, int32_t y1, uint8_t level);
    void   (*canvas_rect)(void* host, void* canvas, mos_rect_t rect, uint8_t level, int32_t thickness, bool fill);
    void   (*canvas_text)(void* host, void* canvas, const void* font, int32_t x, int32_t y,
                          const char* text, uint8_t level);
    /* canvas_text: (x, y) is the top-left of the line box, not the baseline. */
    void   (*canvas_blit)(void* host, void* canvas, const mos_bitmap_t* bitmap, int32_t x, int32_t y,
                          uint8_t threshold);
    void   (*canvas_commit)(void* host, void* canvas);                 /* present now */

    /* --- storage (app-scoped; paths are relative, no "..", no absolute) --- */
    void*  (*file_open)(void* host, const char* path, uint32_t flags);  /* MOS_FILE_* */
    int32_t(*file_read)(void* host, void* file, void* buffer, uint32_t bytes);
    int32_t(*file_write)(void* host, void* file, const void* buffer, uint32_t bytes);
    int32_t(*file_seek)(void* host, void* file, int64_t offset, int whence);
    int64_t(*file_size)(void* host, void* file);
    void   (*file_close)(void* host, void* file);
    mos_result_t (*file_truncate)(void* host, const char* path, int64_t size);
    mos_result_t (*file_remove)(void* host, const char* path);
    /* If destination exists and both ends are regular files, this replaces it
     * safely on FAT as well as POSIX: previous complete bytes are retained in
     * an owned sibling/journal until the new source is published, and failures
     * restore or retain recoverable data (never unlink the live target merely
     * to force rename). Existing-directory destinations return
     * MOS_ERR_UNSUPPORTED; destination-absent renames keep legacy behavior.
     * No new ABI field/capability is needed. See docs/SAFE-SAVE-REPLACEMENT.md. */
    mos_result_t (*file_rename)(void* host, const char* from, const char* to);
    int32_t(*dir_list)(void* host, const char* path, void* out, uint32_t max_bytes); /* JSON entries */
    /* dir_list: writes a UTF-8 JSON array of {"name","type":"file"|"dir","size":number}
     * into `out`, NUL-terminated, at most max_bytes; returns the JSON length or a
     * negative error. Older hosts emitted {"name","dir":bool,"size"}; accept both. */
    mos_result_t (*shared_read)(void* host, const char* path, void* buffer, uint32_t bytes, uint32_t* read);

    /* --- system --- */
    int64_t(*time_epoch)(void* host);
    int32_t(*battery_percent)(void* host);
    void   (*notify)(void* host, const char* title, const char* text);
    void   (*vibrate)(void* host, uint32_t ms);
    void   (*keep_awake)(void* host, bool on);
    void   (*exit)(void* host, int32_t code);
    bool   (*setting_get)(void* host, const char* key, char* out, uint32_t max_bytes);
    bool   (*setting_set)(void* host, const char* key, const char* value);

    /* --- tasks (native FreeRTOS; use for long work, never for UI) --- */
    void*  (*task_spawn)(void* host, void (*fn)(void*), void* arg, const char* name,
                         uint32_t stack_bytes, int32_t priority);
    void   (*task_join)(void* host, void* task);
    void*  (*mutex_create)(void* host);
    bool   (*mutex_lock)(void* host, void* mutex, uint32_t timeout_ms);
    void   (*mutex_unlock)(void* host, void* mutex);
    void   (*sleep_ms)(void* host, uint32_t ms);

    /* --- network (coarse; advanced sockets come with ABI 2.1) --- */
    int32_t(*http_request)(void* host, const char* method, const char* url,
                           const char* headers, const uint8_t* body, uint32_t body_len,
                           void (*on_chunk)(void* ctx, const uint8_t* data, uint32_t len),
                           void* ctx);

    /* --- appended in ABI 2.1 (check MOS_HAS_FIELD before use) --- */
    /* Ask the host to repaint with a specific waveform: MOS_REFRESH_* below.
     * The mode applies to the next canvas commit / redraw, not to past frames. */
    void   (*display_refresh)(void* host, uint32_t mode);

    /* Storage helpers the first apps asked for. */
    int32_t(*dir_create)(void* host, const char* path);
    int32_t(*shared_read_at)(void* host, const char* path, int64_t offset, void* buffer,
                             uint32_t bytes, uint32_t* read);

    /* App-scoped secrets (NVS-backed, never enumerable, gated by MOS_CAP_SECRETS). */
    bool   (*secret_set)(void* host, const char* key, const char* value);
    bool   (*secret_get)(void* host, const char* key, char* out, uint32_t max_bytes);
    bool   (*secret_remove)(void* host, const char* key);

    /* Font enumeration: count/name of the families the host can load. */
    int32_t(*font_count)(void* host);
    const char* (*font_name)(void* host, int32_t index);
    bool   (*font_available)(void* host, const char* name);

    /* HTTP with headers, timeout, status and a streaming callback (Cloudflare Access). */
    int32_t(*http_request_ex)(void* host, const char* method, const char* url, const char* headers,
                              const uint8_t* body, uint32_t body_len, uint32_t timeout_ms,
                              int32_t* status_out,
                              void (*on_chunk)(void* ctx, const uint8_t* data, uint32_t len),
                              void* ctx);

    /* --- audio (ABI 2.3, gated by MOS_CAP_AUDIO + the "audio" permission) ---
     * `path` uses the same rules as file paths: app-relative, `user/...`, or
     * `shared/...` (read-only). Playback is asynchronous; use audio_info() to poll.
     */
    int32_t(*audio_play)(void* host, const char* path, uint32_t flags);
    int32_t(*audio_pause)(void* host);
    int32_t(*audio_resume)(void* host);
    int32_t(*audio_stop)(void* host);
    int32_t(*audio_seek_ms)(void* host, uint32_t position_ms);
    int32_t(*audio_volume)(void* host, int32_t percent);
    int32_t(*audio_route)(void* host, uint32_t route);
    int32_t(*audio_info)(void* host, mos_audio_info_t* out);

    /* --- appended in ABI 2.2 (check MOS_HAS_FIELD and non-NULL before use) --- */
    /* Text area with layout flags: MOS_TEXT_* below. A host that only knows 2.1 leaves
     * this NULL; keep using text_area() then. Same widget handle as text_area(). */
    void*  (*text_area_ex)(void* host, void* parent, mos_rect_t rect, const char* text,
                           uint32_t max_bytes, uint32_t flags, mos_event_cb cb, void* context);

    /* --- appended fields go below this line, gated by caps --- */
    /* Appended after text_area_ex: query the native mReader's current context.
     * Requires MOS_CAP_READING_CONTEXT plus manifest user-read (user-write
     * implies read). Returns MOS_OK with MOS_READING_CTX_ACTIVE clear when no
     * book is open; invalid/short/version-mismatched buffers return
     * MOS_ERR_INVALID / MOS_ERR_UNSUPPORTED without writing the buffer. */
    mos_result_t (*reading_context_get)(void* host, mos_reading_context_t* out, uint32_t out_size);

    /* Appended after reading_context_get (P1-05 typed intents). Gated by
     * MOS_HAS_FIELD, non-NULL and MOS_CAP_INTENTS. Payload/result are owned
     * copies; routing happens on the UI pump after the submit callback returns.
     * intent_submit: copies/validates intent into the single in-flight slot;
     *   MOS_OK + *request_id_out nonzero, MOS_ERR_BUSY (one in flight),
     *   MOS_ERR_DENIED (app permission scope), MOS_ERR_INVALID/UNSUPPORTED.
     * intent_status: copies current/last request result (request_id prevents
     *   stale completion); output untouched on INVALID/UNSUPPORTED/DENIED.
     * intent_take: only the correct registered handler copies the owned
     *   payload for its matching request_id; other callers are DENIED.
     * intent_finish: only that handler completes matching request_id with a
     *   terminal outcome; stale/mismatched IDs return INVALID and do nothing. */
    mos_result_t (*intent_submit)(void* host, const mos_intent_t* intent,
                                  uint32_t intent_size, uint32_t* request_id_out);
    mos_result_t (*intent_status)(void* host, mos_intent_result_t* out,
                                  uint32_t out_size);
    mos_result_t (*intent_take)(void* host, uint32_t request_id,
                                mos_intent_t* out, uint32_t out_size);
    mos_result_t (*intent_finish)(void* host, uint32_t request_id, uint32_t outcome);

    /* --- audio session (P1-03; appended at the END after intent_finish) ---
     * Requires manifest "audio" plus MOS_CAP_AUDIO | MOS_CAP_AUDIO_SESSION
     * and non-NULL field (MOS_HAS_FIELD for old tables).
     * audio_play_session: path follows audio_play rules; title NULL/"" derives
     *   the basename. Replaces the active track per source policy (Music is
     *   remembered when Book starts); VOICE plays a canonical 16 kHz mono
     *   16-bit PCM WAV (P1-04; other formats/malformed files surface observed
     *   ERROR with text; raw headerless PCM is unsupported). Accepted
     *   requests report STARTING until the decoder acknowledges this
     *   generation, then PLAYING/PAUSED or ERROR (with owned error[] text).
     *   returns DENIED/INVALID/BUSY/UNSUPPORTED/IO.
     * audio_session_info: owned snapshot; caller sets struct_size/version and
     *   passes out_size = sizeof(out). Returns OK, INVALID (NULL/short/size
     *   mismatch), UNSUPPORTED (version), DENIED; output untouched on error.
     * audio_restore_music: restore remembered Music (OK/BUSY/INVALID/IO...).
     * audio_next / audio_prev: explicit queue transitions for the active
     *   source. With no service-owned queue (old host, no queue set, or VOICE)
     *   they return MOS_ERR_UNSUPPORTED with no state/counter mutation. BUSY
     *   during an interruption; INVALID at the first/last boundary; OK accepts
     *   the adjacent entry (observed STARTING then PLAYING/ERROR). Accepted
     *   transitions increment the snapshot's next_request/prev_request. EOF
     *   advances automatically to the next entry and the last-entry EOF ends
     *   the session as before; neither depends on an app callback or poll. */
    int32_t (*audio_play_session)(void* host, const char* path, const char* title,
                                  uint32_t source, uint32_t flags);
    mos_result_t (*audio_session_info)(void* host, mos_audio_session_t* out,
                                       uint32_t out_size);
    mos_result_t (*audio_restore_music)(void* host);
    mos_result_t (*audio_next)(void* host);
    mos_result_t (*audio_prev)(void* host);

    /* --- local-date/time snapshot (P1-09; appended at the END after audio_prev) ---
     * Requires MOS_HAS_FIELD, non-NULL and MOS_CAP_LOCAL_TIME.
     * local_time_snapshot: caller zeroes out, sets out->struct_size =
     *   sizeof(*out) and out->version = MOS_LOCAL_TIME_SNAPSHOT_VERSION and
     *   passes out_size = sizeof(*out). Returns MOS_OK with a fully owned
     *   snapshot (valid=0 + zero date fields when clock unset/out of range),
     *   MOS_ERR_INVALID (NULL/short/size mismatch), MOS_ERR_UNSUPPORTED
     *   (version), MOS_ERR_DENIED (capability missing). Output untouched on
     *   error. Native time_epoch() remains UTC-only and unchanged. */
    mos_result_t (*local_time_snapshot)(void* host, mos_local_time_snapshot_t* out,
                                        uint32_t out_size);

    /* --- microphone capture (P1-04; appended at the END after
     * local_time_snapshot) ---
     * Requires manifest "microphone" plus MOS_CAP_MICROPHONE and non-NULL
     * field (MOS_HAS_FIELD for old tables). WAV playback of a Voice Note uses
     * the existing audio group: audio_play_session(..., MOS_AUDIO_SOURCE_VOICE,
     * flags) with "audio" permission and audio caps; VOICE opens the canonical
     * WAV reader (16 kHz mono 16-bit), and a malformed/unsupported file is
     * observed as ERROR with bounded error text (never PLAYING). Raw
     * headerless PCM playback is unsupported in v1.
     * audio_mic_start: path must be a public "user/..." WAV destination and
     *   the app needs "user-write" in addition to "microphone"; flags must be
     *   0. Starts foreground recording owned by the service. Returns MOS_OK,
     *   MOS_ERR_DENIED (permission/cap), MOS_ERR_INVALID (path/flags),
     *   MOS_ERR_BUSY (capture/call/ring active), MOS_ERR_IO (no SD, storage or
     *   destination exists), MOS_ERR_UNSUPPORTED (Service/cap absent).
     * audio_mic_info: owned snapshot (caller zeroes, sets struct_size/version,
     *   passes out_size=sizeof(out)). NULL/short/size mismatch -> INVALID;
     *   wrong version -> UNSUPPORTED; output untouched on error.
     * audio_mic_pause: pause/resume the active capture without finalizing;
     *   MOS_ERR_INVALID when idle.
     * audio_mic_stop: finalize the WAV (idempotent; OK when nothing is
     *   recording); bounded wait; MOS_ERR_IO if finalization failed. */
    int32_t (*audio_mic_start)(void* host, const char* path, uint32_t flags);
    mos_result_t (*audio_mic_info)(void* host, mos_microphone_info_t* out,
                                   uint32_t out_size);
    int32_t (*audio_mic_pause)(void* host, bool paused);
    mos_result_t (*audio_mic_stop)(void* host);

    /* --- service-owned audio queue (P1-03c; appended at the END after
     * audio_mic_stop) ---
     * Requires manifest "audio" plus MOS_CAP_AUDIO | MOS_CAP_AUDIO_SESSION |
     * MOS_CAP_AUDIO_QUEUE and non-NULL fields (MOS_HAS_FIELD for old tables).
     * audio_queue_set: replaces (count > 0) or clears (count == 0) the owned
     *   queue for source MUSIC or BOOK. Entries are copied/resolved at call
     *   time; start_index becomes the current index when count > 0. It does not
     *   itself start or stop playback, is BUSY during an interruption, and
     *   VOICE queues are UNSUPPORTED (single-source). Direct audio_play_session
     *   / audio_play of a source clears that source's queue; set the queue first
     *   then audio_queue_start() to play a queued entry. Errors: DENIED (perm/
     *   cap/field), INVALID (size/version/count/index/path/title/flags),
     *   UNSUPPORTED (VOICE), BUSY, IO.
     * audio_queue_start(source, index): starts entry index of that source's
     *   queue (MUSIC/BOOK), setting the current index and replacing the active
     *   source. Accepted requests report STARTING then observed PLAYING/ERROR;
     *   a missing/unopenable entry surfaces ERROR with metadata/text and stays
     *   at the failed index. OK/INVALID (no queue or index out of range)/
     *   UNSUPPORTED (VOICE/absent service)/BUSY/IO.
     * audio_queue_info: owned snapshot (caller zeroes, sets struct_size/version,
     *   passes out_size=sizeof(out)): source, count, index, reserved flags.
     *   NULL/short/size mismatch -> INVALID; wrong version -> UNSUPPORTED;
     *   output untouched on error. Old hosts: check field, caps and non-NULL. */
    int32_t (*audio_queue_set)(void* host, const mos_audio_queue_t* queue,
                               uint32_t queue_size, uint32_t source, uint32_t flags);
    int32_t (*audio_queue_start)(void* host, uint32_t source, uint32_t index);
    mos_result_t (*audio_queue_info)(void* host, mos_audio_queue_info_t* out,
                                     uint32_t out_size);

    /* --- browser fetch: appended after audio_queue_info. Requires MOS_HAS_FIELD,
     * non-NULL, MOS_CAP_WEB_FETCH and manifest "net" (else MOS_ERR_DENIED).
     *
     * web_fetch: blocking GET; call it from a task_spawn worker, never the UI
     *   thread. One fetch at a time per host (a second concurrent call returns
     *   MOS_ERR_BUSY). Caller zeroes *out, sets struct_size/version and passes
     *   out_size = sizeof(*out); out is filled on every return except INVALID /
     *   UNSUPPORTED / DENIED / BUSY. timeout_ms is the whole-fetch budget (0 =
     *   30000, clamped 1000..120000). on_chunk (may be NULL) receives body bytes
     *   of the final 2xx response on the worker; return false to stop.
     *   Returns MOS_OK (complete, or truncated == 1 at the cap), MOS_ERR_IO
     *   (non-2xx, unsupported content, redirect loop, TLS/DNS/connect; see
     *   status/content/error), MOS_ERR_TIMEOUT, MOS_ERR_DENIED (policy, or no
     *   permission), MOS_ERR_BUSY (cancelled, stopped by on_chunk, or another
     *   fetch running), MOS_ERR_INVALID (url/out), MOS_ERR_UNSUPPORTED (version
     *   or flags), MOS_ERR_NOMEM.
     * web_fetch_cancel: any thread; makes the running fetch return BUSY soon.
     *   No-op when idle. Call it before task_join in mos_app_pause.
     * web_resolve_link: resolve a link (relative, root-relative, protocol-
     *   relative or absolute; fragment stripped) against base_url into a
     *   canonical absolute http(s) URL. MOS_OK, MOS_ERR_DENIED (other scheme or
     *   policy-refused http), MOS_ERR_INVALID (malformed, or longer than cap).
     * web_clear_session: drop the session cookies (also done when the app is
     *   released). Ignored while a fetch is running. */
    mos_result_t (*web_fetch)(void* host, const char* url, uint32_t timeout_ms, uint32_t flags,
                              bool (*on_chunk)(void* ctx, const uint8_t* data, uint32_t len),
                              void* ctx, mos_web_fetch_result_t* out, uint32_t out_size);
    void (*web_fetch_cancel)(void* host);
    mos_result_t (*web_resolve_link)(void* host, const char* base_url, const char* link,
                                     char* out, uint32_t cap);
    void (*web_clear_session)(void* host);
};

/* text_area_ex flags (ABI 2.2). Unknown bits are ignored by hosts. */
enum {
    /* Multi-line editor: fixed height, text wraps at the widget width and scrolls
     * vertically, and the caret follows the text. Without it the widget is a
     * single-line field, identical to text_area(). */
    MOS_TEXT_MULTILINE = 1u << 0,
    /* Soft wrap long lines at the widget width. Multiline always wraps today;
     * the flag is accepted so an app can say it needs wrapping without relying
     * on that default, and for a future non-wrapping host. */
    MOS_TEXT_WRAP = 1u << 1,
};

/* text_area_ex behaviour
 *  - Editing uses the existing text-area calls: get_text/set_text, focus, and
 *    get_cursor/set_cursor/insert_text/replace_text with offsets in UTF-8 BYTES
 *    (0 = before the first byte, strlen(get_text()) = end). An offset inside a
 *    multi-byte character is rounded down to the start of that character, so the
 *    text never becomes invalid UTF-8.
 *  - Events are the same as text_area(): MOS_EVENT_CHANGED after an edit,
 *    MOS_EVENT_SUBMIT on Enter / the keyboard's ✓, MOS_EVENT_KEY for hardware
 *    keys, MOS_EVENT_FOCUS/BLUR on focus changes, MOS_EVENT_DELETE on destroy.
 *  - max_bytes is a hard UTF-8 byte cap; 0 means no cap. Text longer than the cap
 *    is truncated at a character boundary (on creation, set_text and edits). The
 *    cap counts bytes, not characters: CJK text hits it sooner.
 *  - The on-screen keyboard (show_keyboard) binds to this widget. While it is
 *    visible the host may shrink the text area so the caret stays above it.
 *  - The returned handle is an ordinary text-area handle, so destroy/set_rect/
 *    set_style/set_enabled/set_visible work on it unchanged.
 */

/* display_refresh modes (distinct from the HAL enum). */
enum {
    MOS_REFRESH_FULL = 0,
    MOS_REFRESH_PARTIAL = 1,
    MOS_REFRESH_FAST = 2,
    MOS_REFRESH_CLEAN = 3,
};

enum {
    MOS_FILE_READ = 1 << 0,
    MOS_FILE_WRITE = 1 << 1,
    MOS_FILE_CREATE = 1 << 2,
    MOS_FILE_TRUNCATE = 1 << 3,
    MOS_FILE_APPEND = 1 << 4,
    /* Require MOS_CAP_FILE_EXCLUSIVE first. With WRITE | CREATE only,
     * atomically fail if the path exists. Older hosts may ignore this bit. */
    MOS_FILE_EXCLUSIVE = 1 << 5,
};

/* App entry point: returns 0 on success. argc == 1, argv[0] is `const struct mos_api*`. */
int mos_app_main(int argc, char** argv);

/* Optional exports an app may provide (checked via dlsym-like lookup).
 * build_app.sh compiles with -fvisibility=hidden; the attribute here exports
 * any definition of these hooks, so the runtime can find and call them. An
 * app that keeps a worker running without them can never be closed. */
#if defined(__GNUC__)
#define MOS_APP_EXPORT __attribute__((visibility("default")))
#else
#define MOS_APP_EXPORT
#endif
MOS_APP_EXPORT void mos_app_pause(void* host);    /* standby / another app took the screen */
MOS_APP_EXPORT void mos_app_resume(void* host);

/* Convenience macro mirroring the old XZ_APP_HAS_FIELD. */
#define MOS_HAS_FIELD(api, field) \
    ((api)->struct_size >= (uint32_t)(offsetof(struct mos_api, field) + sizeof((api)->field)))

#ifdef __cplusplus
}
#endif
