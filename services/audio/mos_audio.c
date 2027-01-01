/* Audio service (W20): chip mode control, local MP3 playback, status, events.
 *
 * Threads
 *   mos_audio_at   UART1 receive + AT reply parser            (mos_audio_at.c)
 *   mos_audio_svc  mode changes, identity queries, polling    (this file)
 *   mos_audio_dec  file decode -> PCM stream buffer           (this file)
 *   mos_audio_sink PCM stream buffer -> I2S -> amp            (this file)
 *
 * The decode and sink split keeps SD latency and MP3 work off the I2S timing
 * path, and bounds memory: one 16 KB stream buffer (0.5 s at 16 kHz mono) is
 * the only queue. Nothing here runs on the UI thread; the public API only
 * flips state and notifies.
 */
#include "mos_audio.h"
#include "mos_audio_microphone.h"
#include "mos_audio_session.h"

#include <stdatomic.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/stream_buffer.h>
#include <freertos/task.h>

#include "mos_board.h"
#include "mos_hal.h"
#include "mos_services.h"

#include "mos_audio_at.h"
#include "mos_audio_backend.h"
#include "mos_audio_i2s.h"
#include "mos_audio_mp3.h"
#include "mos_audio_session_model.h"
#include "mos_audio_wav.h"
#include "mos_audio_wavrec.h"

#define TAG "mos.audio"

#define PCM_RING_BYTES (16 * 1024) /* 8192 mono samples = 0.512 s at 16 kHz */
#define PCM_CHUNK 2304             /* worst case one 8 kHz MP3 frame upsampled */
#define PATH_MAX_LEN MOS_SESSION_PATH_BYTES /* 512 incl NUL, matches session model */
#define MIC_BLOCK_SAMPLES 640      /* 40 ms capture block at 16 kHz */
#define MIC_NO_DATA_READS 20       /* 5 s of 250 ms reads with no samples */
#define MIC_STOP_WAIT_MS 3000      /* bounded finalize wait for stop/hooks */

/* Board expander pins (mos_board.h); P04 is the NS4150 enable, P06 selects
 * which chip feeds the amplifier. Driven through the HAL's expander until a
 * public audio hook exists (reported as an interface need). */
extern esp_err_t mos_ioexp_set_output(int pin, bool high) __attribute__((weak));

typedef enum {
    OP_INIT = 0,
    OP_ROUTE,
    OP_MEDIA,
    OP_IDENTITY,
    OP_SAMPLE,   /* arg = rate: re-probe the chip after a music-rate change */
    OP_BT_SCAN,
    OP_BT_CONNECT, /* address is held by the AT layer */
} svc_op_t;

typedef struct {
    int op;
    int arg;
    bool resume_after; /* route restore for an ended interruption: resume only on success */
} svc_req_t;

typedef struct {
    SemaphoreHandle_t lock;
    SemaphoreHandle_t i2s_lock; /* TX/RX bus ownership: sink, mic task, read_mic */
    QueueHandle_t queue;
    StreamBufferHandle_t pcm;
    TaskHandle_t svc_task;
    TaskHandle_t dec_task;
    TaskHandle_t sink_task;
    TaskHandle_t mic_task;

    /* requested/observed chip state */
    mos_audio_chip_route_t route;
    int chip_mode;
    bool ready;
    bool bt_connected;
    char bt_device[64];
    char version[32];

    /* playback */
    bool playing;
    bool paused;
    bool ended;
    uint32_t play_gen;      /* bumped by play_file/stop, read by the decoder */
    bool run;               /* the decoder should be running */
    bool dec_idle;
    uint32_t seek_req_ms;   /* 0 = none */
    uint32_t loop_start_ms;
    bool loop;
    char path[PATH_MAX_LEN];

    uint32_t position_base_ms; /* position at the last seek/start */
    uint32_t played_samples;   /* written to I2S since that point */
    uint32_t duration_ms;
    uint32_t sample_rate;
    uint64_t byte_offset;

    /* Service-owned background audio session (P1-03). The pure policy model
     * owns source/state/path/title/position/duration and remembered music;
     * the service mirrors live decoder position into it under s.lock. */
    mos_session_model_t session;
    mos_audio_backend_t backend;
    uint32_t session_next_seq;
    uint32_t session_prev_seq;
    bool pending_resume_after_route;

    int volume;
    bool muted;
    char error[64];
    uint32_t revision;

    /* music-rate path */
    bool music_rate;        /* requested setting */
    bool chip_sample_ok;    /* false after an explicit AT+SAMPLE NAK */
    int chip_sample_rate;   /* last rate sent/accepted (0 unknown) */
    char sample_reply[64];  /* last AT+SAMPLE reply text */
    int output_rate;        /* output rate of the current file (16000 or native) */

    /* telephony hooks (shell call overlay) */
    bool ringing;
    bool call_muted;
    bool call_speaker;
    TaskHandle_t ring_task;

    /* microphone capture (P1-04). The worker task owns the temp WAV writer
     * while active; the other fields are updated under s.lock and copied into
     * the owned snapshot. A FINISHED/ERROR snapshot survives until next start. */
    bool mic_active;
    bool mic_paused;
    bool mic_stop_req;
    uint32_t mic_state;        /* mos_microphone_state_t */
    char mic_path[PATH_MAX_LEN];
    char mic_owner[48];
    char mic_error[64];
    uint32_t mic_elapsed_ms;
    uint32_t mic_level;
    uint32_t mic_gen;
    mos_wavrec_t* mic_rec;

    mos_audio_event_cb_t cb;
    void* cb_ctx;
} audio_state_t;

static audio_state_t s;
static bool s_inited;
static atomic_uint s_flush_gen;  /* bumped by the decoder: sink drops PCM */
static atomic_uint s_flush_ack;  /* sink completes the drop */
static atomic_bool s_amp_on;
static atomic_uint s_measured_rate; /* I2S samples/second, 1 s window */
static atomic_uint s_underruns;     /* stream buffer ran dry while playing */
static atomic_uint s_i2s_timeouts;  /* i2s write returned 0 (stalled clock) */
static atomic_ullong s_samples_total; /* samples written since boot */

#if defined(MOS_AUDIO_SELFTEST) || defined(MOS_AUDIO_SESSION_AUTOTEST)
static atomic_uint s_dec_stack_hwm; /* minimum observed decoder free stack */
static void record_dec_stack_hwm(void) {
    const unsigned hwm = (unsigned)uxTaskGetStackHighWaterMark(NULL);
    const unsigned prev = atomic_load(&s_dec_stack_hwm);
    if (prev == 0 || hwm < prev) {
        atomic_store(&s_dec_stack_hwm, hwm);
    }
}
#endif

#ifdef MOS_AUDIO_SELFTEST
static void selftest_task(void* arg); /* defined at the bottom of this file */
#endif
static void mic_task(void* arg);
static int interrupt_apply_locked(uint32_t reason, bool begin, bool* resumed_out,
                                  bool* route_changed_out, mos_audio_chip_route_t* restored_out);
static int capture_stop_internal(void);
#ifdef MOS_AUDIO_SESSION_AUTOTEST
static void session_autotest_task(void* arg); /* defined at the bottom of this file */
static atomic_bool s_autotest_hold_decode;
static atomic_bool s_autotest_no_sink;
static atomic_bool s_autotest_decoder_waiting;
#endif

/* ---- small helpers -------------------------------------------------------- */

static void set_error(const char* text) {
    snprintf(s.error, sizeof(s.error), "%s", text ? text : "");
    ++s.revision;
}

static void emit_locked(int type, int value, const char* text, uint32_t position_ms) {
    mos_audio_event_cb_t cb = s.cb;
    void* ctx = s.cb_ctx;
    if (cb == NULL) {
        return;
    }
    mos_audio_event_msg_t msg = {.type = type, .value = value, .position_ms = position_ms, .text = {0}};
    if (text != NULL) {
        snprintf(msg.text, sizeof(msg.text), "%s", text);
    }
    /* Copy under the lock, call outside: callbacks may call back into the API. */
    xSemaphoreGive(s.lock);
    cb(&msg, ctx);
    xSemaphoreTake(s.lock, portMAX_DELAY);
}

static void emit(int type, int value, const char* text) {
    if (s.lock == NULL) {
        return;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    const uint32_t pos = s.position_base_ms + (uint32_t)((uint64_t)s.played_samples * 1000u / 16000u);
    emit_locked(type, value, text, pos);
    xSemaphoreGive(s.lock);
}

static uint32_t position_locked(void) {
    const uint32_t rate = s.output_rate > 0 ? (uint32_t)s.output_rate : 16000u;
    return s.position_base_ms + (uint32_t)((uint64_t)s.played_samples * 1000u / rate);
}

/* ---- session policy glue (all called with s.lock held) ------------------- */

static int session_result_to_audio(int rc) {
    switch (rc) {
        case MOS_SESSION_OK:
            return MOS_AUDIO_OK;
        case MOS_SESSION_BUSY:
            return MOS_AUDIO_EBUSY;
        case MOS_SESSION_UNSUPPORTED:
            return MOS_AUDIO_EUNSUPPORTED;
        case MOS_SESSION_INVALID:
        default:
            return MOS_AUDIO_EINVAL;
    }
}

static bool session_active_locked(void) {
    return s.session.active.source != MOS_SESSION_NONE;
}

static void session_bump_revision_locked(void) {
    if (++s.session.revision == 0) {
        ++s.session.revision;
    }
}

/* Fatal backend/sink/route failure on an active track: stop decoder/sink
 * progress and expose observed ERROR with owned text, keeping model metadata
 * (source/title/path) useful instead of clearing it with a model stop. */
static void session_fail_locked(const char* text) {
    s.playing = false;
    s.run = false;
    s.paused = session_active_locked();
    s.pending_resume_after_route = false;
    set_error(text);
    if (mos_audio_backend_fail_current(&s.backend, text)) {
        session_bump_revision_locked();
    }
}

static void sync_session_position_locked(void) {
    if (!session_active_locked()) {
        return;
    }
    uint32_t pos = position_locked();
    if (s.duration_ms != 0 && pos > s.duration_ms) {
        pos = s.duration_ms;
    }
    const bool ended = s.session.active.state == MOS_SESSION_IDLE || s.ended;
    (void)mos_session_model_position(&s.session, pos, s.duration_ms, ended);
}

/* Commit a newly accepted track (session play/restore, owned-queue start,
 * next/prev or EOF advance) for the decoder task: new generation, observed
 * STARTING until the decoder acknowledges it, no leftover pause/seek/error. */
static void session_begin_decode_locked(void) {
    ++s.play_gen;
    mos_audio_backend_begin(&s.backend, s.play_gen);
    s.pending_resume_after_route = false;
    s.run = true;
    s.paused = false;
    s.ended = false;
    s.dec_idle = false;
    s.seek_req_ms = 0;
    s.position_base_ms = 0;
    s.played_samples = 0;
    s.duration_ms = 0;
    s.sample_rate = 0;
    s.byte_offset = 0;
    s.output_rate = 0;
    s.error[0] = '\0';
    s.ringing = false;
    ++s.revision;
}

/* Shared CALL/RING/RECORD interruption transition (called with s.lock held).
 * Mirrors the P1-03a session interrupt contract; route restore is reported to
 * the caller, which enqueues it / emits the decoder wake after unlock. */
static int interrupt_apply_locked(uint32_t reason, bool begin, bool* resumed_out,
                                  bool* route_changed_out, mos_audio_chip_route_t* restored_out) {
    if (resumed_out != NULL) *resumed_out = false;
    if (route_changed_out != NULL) *route_changed_out = false;
    if (restored_out != NULL) *restored_out = s.route;
    if (reason != MOS_AUDIO_INTERRUPT_CALL && reason != MOS_AUDIO_INTERRUPT_RING &&
        reason != MOS_AUDIO_INTERRUPT_RECORD) {
        return MOS_AUDIO_EINVAL;
    }
    if (begin && reason == MOS_AUDIO_INTERRUPT_RECORD &&
        (s.session.interruptions & (MOS_SESSION_CALL | MOS_SESSION_RING))) {
        return MOS_AUDIO_EBUSY;
    }
    sync_session_position_locked();
    const bool was_playing =
        session_active_locked() && s.session.active.state == MOS_SESSION_PLAYING;
    const uint32_t old_route = s.session.active.route;
    const uint32_t rev_before = s.session.revision;
    const int mrc = mos_session_model_interrupt(&s.session, reason, begin);
    if (mrc != MOS_SESSION_OK) {
        return session_result_to_audio(mrc);
    }
    bool resumed = false;
    bool route_changed = false;
    if (s.session.revision != rev_before) {
        if (!begin && old_route != s.session.active.route &&
            s.session.active.route >= 1u && s.session.active.route <= 2u &&
            (uint32_t)s.route != s.session.active.route) {
            s.route = (mos_audio_chip_route_t)s.session.active.route;
            route_changed = true;
        }
        if (session_active_locked()) {
            if (s.session.active.state == MOS_SESSION_PLAYING) {
                if (route_changed) {
                    /* Do not report resumed until the restored route is applied. */
                    s.paused = true;
                    s.pending_resume_after_route = true;
                } else {
                    s.paused = false;
                    if (!begin) {
                        resumed = true;
                    }
                }
            } else if (s.session.active.state == MOS_SESSION_PAUSED) {
                s.paused = true;
            } else {
                s.paused = false;
            }
        } else {
            s.paused = false;
        }
        ++s.revision;
        if (begin && was_playing) {
            emit_locked(MOS_AUDIO_EV_PAUSED, 0, NULL, position_locked());
        }
        if (resumed) {
            emit_locked(MOS_AUDIO_EV_RESUMED, 0, NULL, position_locked());
        }
    }
    if (resumed_out != NULL) *resumed_out = resumed;
    if (route_changed_out != NULL) *route_changed_out = route_changed;
    if (restored_out != NULL) *restored_out = s.route;
    return MOS_AUDIO_OK;
}

static void derive_title(const char* path, char* out, size_t cap) {
    if (out == NULL || cap == 0) {
        return;
    }
    const char* base = path != NULL ? path : "";
    const char* slash = strrchr(base, '/');
    if (slash != NULL) {
        base = slash + 1;
    }
    size_t n = 0;
    while (base[n] != '\0' && n + 1 < cap) {
        ++n;
    }
    memcpy(out, base, n);
    out[n] = '\0';
}

static bool amp_set(bool on) {
    if (mos_ioexp_set_output == NULL) {
        return false;
    }
    const esp_err_t err = mos_ioexp_set_output(MOS_IO_PA_EN, on);
    if (err == ESP_OK) {
        s_amp_on = on;
        return true;
    }
    ESP_LOGW(TAG, "amp %s failed: %s", on ? "on" : "off", esp_err_to_name(err));
    return false;
}

static int route_to_mode(mos_audio_chip_route_t route) {
    switch (route) {
        case MOS_AUDIO_CHIP_ROUTE_LOCAL:
        case MOS_AUDIO_CHIP_ROUTE_BT:
        case MOS_AUDIO_CHIP_ROUTE_BT_RECEIVE:
            return (int)route;
        default:
            return 0;
    }
}

/* ---- decoder -------------------------------------------------------------- */

/* Asks the sink to drop buffered PCM and waits (bounded) for it to do so. */
static void flush_pcm(void) {
    const unsigned gen = atomic_fetch_add(&s_flush_gen, 1u) + 1u;
    const int64_t deadline = esp_timer_get_time() + 500 * 1000;
    while (atomic_load(&s_flush_ack) != gen && esp_timer_get_time() < deadline) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

/* ---- decoder: MP3 (Music/Book) or canonical WAV (Voice) ------------------ */

typedef struct {
    mos_mp3_t* mp3;
    mos_wav_t* wav;
} audio_dec_t;

static void dec_close(audio_dec_t* d) {
    if (d->mp3 != NULL) {
        mos_mp3_close(d->mp3);
        d->mp3 = NULL;
    }
    if (d->wav != NULL) {
        mos_wav_close(d->wav);
        d->wav = NULL;
    }
}

static bool dec_is_open(const audio_dec_t* d) {
    return d->mp3 != NULL || d->wav != NULL;
}

static bool dec_open(audio_dec_t* d, const char* path, bool voice, char* err, size_t errlen) {
    d->mp3 = NULL;
    d->wav = NULL;
    if (err != NULL && errlen > 0) {
        err[0] = '\0';
    }
    if (voice) {
        d->wav = mos_wav_open(path, err, errlen);
        if (d->wav == NULL && err != NULL && errlen > 0 && err[0] == '\0') {
            snprintf(err, errlen, "%s", "cannot open WAV");
        }
        return d->wav != NULL;
    }
    d->mp3 = mos_mp3_open(path);
    if (d->mp3 == NULL) {
        if (err != NULL && errlen > 0) {
            snprintf(err, errlen, "%s", "cannot open MP3");
        }
        return false;
    }
    return true;
}

static int dec_get_info(audio_dec_t* d, mos_mp3_info_t* out, char* err, size_t errlen) {
    if (d->wav != NULL) {
        mos_wav_info_t wi;
        if (mos_wav_get_info(d->wav, &wi) != MOS_AUDIO_OK) {
            if (err != NULL && errlen > 0) {
                snprintf(err, errlen, "%s", "cannot read WAV header");
            }
            return MOS_AUDIO_EIO;
        }
        memset(out, 0, sizeof(*out));
        out->sample_rate = wi.sample_rate;
        out->channels = wi.channels;
        out->bitrate_kbps = 256;
        out->duration_ms = wi.duration_ms;
        out->file_size = wi.file_size;
        out->start_offset = wi.start_offset;
        return MOS_AUDIO_OK;
    }
    if (mos_mp3_get_info(d->mp3, out) != MOS_AUDIO_OK) {
        if (err != NULL && errlen > 0) {
            snprintf(err, errlen, "%s", "cannot read MP3 header");
        }
        return MOS_AUDIO_EIO;
    }
    return MOS_AUDIO_OK;
}

static int dec_set_output_rate(audio_dec_t* d, int rate) {
    return d->wav != NULL ? mos_wav_set_output_rate(d->wav, rate)
                          : mos_mp3_set_output_rate(d->mp3, rate);
}
static int dec_seek_ms(audio_dec_t* d, uint32_t ms) {
    return d->wav != NULL ? mos_wav_seek_ms(d->wav, ms) : mos_mp3_seek_ms(d->mp3, ms);
}
static uint32_t dec_position_ms(const audio_dec_t* d) {
    return d->wav != NULL ? mos_wav_position_ms(d->wav) : mos_mp3_position_ms(d->mp3);
}
static uint64_t dec_byte_offset(const audio_dec_t* d) {
    return d->wav != NULL ? mos_wav_byte_offset(d->wav) : mos_mp3_byte_offset(d->mp3);
}
static int dec_next(audio_dec_t* d, int16_t* out, int max_samples) {
    return d->wav != NULL ? mos_wav_next(d->wav, out, max_samples)
                          : mos_mp3_next(d->mp3, out, max_samples);
}
static const char* dec_error(const audio_dec_t* d) {
    return d->wav != NULL ? mos_wav_error(d->wav) : mos_mp3_error(d->mp3);
}

static void decode_task(void* arg) {
    (void)arg;
    audio_dec_t dec = {0};
    uint32_t seen_gen = 0;
    int16_t* chunk = heap_caps_malloc(PCM_CHUNK * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (chunk == NULL) {
        ESP_LOGE(TAG, "no PSRAM for the decode buffer");
        xSemaphoreTake(s.lock, portMAX_DELAY);
        set_error("no memory for decoder");
        s.run = false;
        s.dec_idle = true;
        xSemaphoreGive(s.lock);
        vTaskDelete(NULL);
        return;
    }

    for (;;) {
        uint32_t gen;
        bool run;
        bool paused;
        uint32_t seek_ms;
        bool loop;
        uint32_t loop_start;
        xSemaphoreTake(s.lock, portMAX_DELAY);
        gen = s.play_gen;
        run = s.run;
        paused = s.paused;
        seek_ms = s.seek_req_ms;
        loop = s.loop;
        loop_start = s.loop_start_ms;
        xSemaphoreGive(s.lock);

        if (!run) {
            dec_close(&dec);
            xSemaphoreTake(s.lock, portMAX_DELAY);
            if (gen == s.play_gen) {
                s.dec_idle = true;
                s.playing = false;
            }
            xSemaphoreGive(s.lock);
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }

        if (gen != seen_gen) {
            /* New file (or restart): open it here, off the caller's thread.
             * No state mutex is held across mos_mp3_open or AT commands.
             * Source VOICE selects the canonical WAV reader; Music/Book stay
             * on the MP3 path. */
            dec_close(&dec);
            char path[PATH_MAX_LEN];
            bool voice = false;
            xSemaphoreTake(s.lock, portMAX_DELAY);
            snprintf(path, sizeof(path), "%s", s.path);
            voice = s.session.active.source == MOS_SESSION_VOICE;
            seen_gen = gen;
            xSemaphoreGive(s.lock);

#ifdef MOS_AUDIO_SESSION_AUTOTEST
            while (atomic_load(&s_autotest_hold_decode)) {
                atomic_store(&s_autotest_decoder_waiting, true);
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            atomic_store(&s_autotest_decoder_waiting, false);
#endif
            mos_mp3_info_t info;
            char open_error[64];
            if (!dec_open(&dec, path, voice, open_error, sizeof(open_error))) {
                xSemaphoreTake(s.lock, portMAX_DELAY);
                if (gen == s.play_gen && s.run) {
                    set_error(open_error);
                    s.playing = false;
                    s.run = false;
                    s.dec_idle = true;
                    /* Keep the accepted session metadata for an ERROR snapshot
                     * (path/title/source); do not clear it with model stop. */
                    (void)mos_audio_backend_fail(&s.backend, seen_gen, open_error);
                    session_bump_revision_locked();
                    emit_locked(MOS_AUDIO_EV_ERROR, MOS_AUDIO_EIO, open_error,
                                position_locked());
                    emit_locked(MOS_AUDIO_EV_STOPPED, MOS_AUDIO_EIO, open_error,
                                position_locked());
                }
                xSemaphoreGive(s.lock);
                continue;
            }
            char info_error[64];
            if (dec_get_info(&dec, &info, info_error, sizeof(info_error)) != MOS_AUDIO_OK) {
                xSemaphoreTake(s.lock, portMAX_DELAY);
                if (gen == s.play_gen && s.run) {
                    set_error(info_error);
                    s.playing = false;
                    s.run = false;
                    s.dec_idle = true;
                    (void)mos_audio_backend_fail(&s.backend, seen_gen, info_error);
                    session_bump_revision_locked();
                    emit_locked(MOS_AUDIO_EV_ERROR, MOS_AUDIO_EIO, info_error,
                                position_locked());
                }
                xSemaphoreGive(s.lock);
                dec_close(&dec);
                continue;
            }
            {
                /* Choose the output rate. Music mode keeps 44.1/48 kHz sources
                 * native; everything else stays at 16 kHz. */
                int out_rate = 16000;
                bool music = false;
                int chip_rate = 0;
                char reply[64] = {0};
                xSemaphoreTake(s.lock, portMAX_DELAY);
                music = s.music_rate && s.chip_sample_ok;
                chip_rate = s.chip_sample_rate;
                xSemaphoreGive(s.lock);
                if (music && (info.sample_rate == 44100 || info.sample_rate == 48000)) {
                    out_rate = info.sample_rate;
                }
                int rc = MOS_AUDIO_OK;
                if (out_rate != chip_rate && !(out_rate == 16000 && chip_rate == 0)) {
                    rc = mos_audio_at_set_sample(out_rate, reply, sizeof(reply), 500);
                    ESP_LOGI(TAG, "AT+SAMPLE=%d -> rc=%d reply=\"%s\"", out_rate, rc, reply);
                    xSemaphoreTake(s.lock, portMAX_DELAY);
                    if (gen == s.play_gen && s.run) {
                        snprintf(s.sample_reply, sizeof(s.sample_reply), "%s", reply);
                        ++s.revision;
                    }
                    xSemaphoreGive(s.lock);
                }
                bool sample_ok = true;
                if (out_rate != 16000 && rc != MOS_AUDIO_OK && rc != MOS_AUDIO_EBUSY) {
                    ESP_LOGW(TAG, "chip refused %d Hz; falling back to 16 kHz and resampling",
                             out_rate);
                    xSemaphoreTake(s.lock, portMAX_DELAY);
                    if (gen == s.play_gen && s.run) {
                        s.chip_sample_ok = false;
                        ++s.revision;
                    }
                    xSemaphoreGive(s.lock);
                    if (chip_rate != 0 && chip_rate != 16000) {
                        char tmp[32];
                        (void)mos_audio_at_set_sample(16000, tmp, sizeof(tmp), 300);
                    }
                    out_rate = 16000;
                    sample_ok = false;
                } else if (out_rate != chip_rate && !(out_rate == 16000 && chip_rate == 0)) {
                    xSemaphoreTake(s.lock, portMAX_DELAY);
                    if (gen == s.play_gen && s.run) {
                        s.chip_sample_rate = out_rate;
                        ++s.revision;
                    }
                    xSemaphoreGive(s.lock);
                }
                if (dec_set_output_rate(&dec, out_rate) != MOS_AUDIO_OK) {
                    ESP_LOGW(TAG, "decoder output at %d Hz unsupported; using 16 kHz", out_rate);
                    out_rate = 16000;
                    (void)dec_set_output_rate(&dec, 16000);
                }
                xSemaphoreTake(s.lock, portMAX_DELAY);
                if (gen != s.play_gen || !s.run ||
                    !mos_audio_backend_open_ok(&s.backend, seen_gen)) {
                    xSemaphoreGive(s.lock);
                    dec_close(&dec);
                    continue;
                }
                s.output_rate = out_rate;
                s.duration_ms = info.duration_ms;
                s.sample_rate = (uint32_t)info.sample_rate;
                /* position_base_ms/played_samples are reset by the start or
                 * restore path (restore resumes at the remembered offset). */
                s.ended = false;
                s.playing = true;
                /* A restored remembered track can start paused (user pause). */
                s.paused = session_active_locked() &&
                           s.session.active.state == MOS_SESSION_PAUSED;
                s.error[0] = '\0';
                sync_session_position_locked();
                session_bump_revision_locked();
                ++s.revision;
                ESP_LOGI(TAG, "play %s: %d Hz %d ch %d kbps %u ms -> out %d Hz%s%s", path,
                         info.sample_rate, info.channels, info.bitrate_kbps,
                         (unsigned)info.duration_ms, out_rate,
                         out_rate == info.sample_rate ? "" : " (resampled)",
                         sample_ok ? "" : " (music rate fallback)");
                emit_locked(MOS_AUDIO_EV_STARTED, 0, path, 0);
#if defined(MOS_AUDIO_SELFTEST) || defined(MOS_AUDIO_SESSION_AUTOTEST)
                record_dec_stack_hwm();
#endif
                xSemaphoreGive(s.lock);
            }
        }

        if (!dec_is_open(&dec)) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        /* A seek wins over pause: the user may scrub while paused. */
        if (seek_ms != 0) {
            xSemaphoreTake(s.lock, portMAX_DELAY);
            if (gen != s.play_gen || !s.run) {
                xSemaphoreGive(s.lock);
                continue;
            }
            s.seek_req_ms = 0;
            xSemaphoreGive(s.lock);
            /* The old PCM leaves the ring before the new position is adopted,
             * so status and audio agree on where "now" is. */
            flush_pcm();
            const int rc = dec_seek_ms(&dec, seek_ms - 1);
            xSemaphoreTake(s.lock, portMAX_DELAY);
            if (gen == s.play_gen && s.run) {
                if (rc == MOS_AUDIO_OK) {
                    s.position_base_ms = dec_position_ms(&dec);
                    s.played_samples = 0;
                    s.byte_offset = dec_byte_offset(&dec);
                    s.ended = false;
                    sync_session_position_locked();
                    ESP_LOGI(TAG, "seek %u ms (byte %llu)", (unsigned)(seek_ms - 1),
                             (unsigned long long)dec_byte_offset(&dec));
                } else {
                    set_error("seek failed");
                }
            }
            xSemaphoreGive(s.lock);
            continue;
        }

        if (paused) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        const int n = dec_next(&dec, chunk, PCM_CHUNK);
#if defined(MOS_AUDIO_SELFTEST) || defined(MOS_AUDIO_SESSION_AUTOTEST)
        record_dec_stack_hwm();
#endif
        if (n > 0) {
            xSemaphoreTake(s.lock, portMAX_DELAY);
            const bool current = (gen == s.play_gen && s.run);
            if (current) {
                s.byte_offset = dec_byte_offset(&dec);
            }
            const bool ringing = s.ringing;
            xSemaphoreGive(s.lock);
            if (!current) {
                continue;
            }
            if (ringing) {
                /* The ring crosses the paused state; drop this chunk instead of
                 * mixing it under the ringtone. */
                continue;
            }
            size_t sent = 0;
            const size_t bytes = (size_t)n * sizeof(int16_t);
            while (sent < bytes) {
                const size_t put = xStreamBufferSend(s.pcm, (uint8_t*)chunk + sent, bytes - sent,
                                                     pdMS_TO_TICKS(100));
                sent += put;
                if (put == 0) {
                    bool still_run;
                    uint32_t current_gen;
                    xSemaphoreTake(s.lock, portMAX_DELAY);
                    still_run = s.run;
                    current_gen = s.play_gen;
                    xSemaphoreGive(s.lock);
                    if (!still_run || current_gen != seen_gen) {
                        break;
                    }
                }
            }
            continue;
        }

        if (n < 0) {
            const char* err = dec_error(&dec);
            xSemaphoreTake(s.lock, portMAX_DELAY);
            if (gen == s.play_gen && s.run) {
                snprintf(s.error, sizeof(s.error), "%s", err);
                s.playing = false;
                s.run = false;
                s.dec_idle = true;
                (void)mos_audio_backend_fail(&s.backend, seen_gen, err);
                session_bump_revision_locked();
                emit_locked(MOS_AUDIO_EV_ERROR, n, err, position_locked());
                emit_locked(MOS_AUDIO_EV_STOPPED, n, err, position_locked());
            }
            xSemaphoreGive(s.lock);
            dec_close(&dec);
            continue;
        }

        /* End of file: loop or finish. The decoder owns the loop seek so the
         * buffered tail keeps playing through the seam. */
        if (loop) {
            const int rc = dec_seek_ms(&dec, loop_start);
            xSemaphoreTake(s.lock, portMAX_DELAY);
            if (gen == s.play_gen && s.run) {
                if (rc == MOS_AUDIO_OK) {
                    s.position_base_ms = loop_start;
                    s.played_samples = 0;
                    s.ended = false;
                    sync_session_position_locked();
                } else {
                    set_error("loop seek failed");
                    s.run = false;
                }
            }
            xSemaphoreGive(s.lock);
            continue;
        }

        xSemaphoreTake(s.lock, portMAX_DELAY);
        if (gen != s.play_gen || !s.run) {
            xSemaphoreGive(s.lock);
            dec_close(&dec);
            continue;
        }
        if (mos_session_model_eof_advance(&s.session)) {
            /* Owned-queue EOF: advance to the next copied entry under the
             * service without any app callback or poll. The new generation is
             * observed STARTING until the decoder opens it; a missing/corrupt
             * entry surfaces ERROR through the normal open failure path and is
             * not silently skipped. */
            const uint32_t old_pos = position_locked();
            snprintf(s.path, sizeof(s.path), "%s", s.session.active.path);
            session_begin_decode_locked();
            emit_locked(MOS_AUDIO_EV_ENDED, 0, NULL, old_pos);
            xSemaphoreGive(s.lock);
            dec_close(&dec);
            flush_pcm();
            continue;
        }
        s.ended = true;
        s.playing = false;
        s.run = false;
        s.dec_idle = true;
        const uint32_t pos = position_locked();
        (void)mos_audio_backend_eof(&s.backend, seen_gen);
        session_bump_revision_locked();
        if (session_active_locked()) {
            (void)mos_session_model_position(&s.session, pos, s.duration_ms, true);
        }
        ++s.revision;
        emit_locked(MOS_AUDIO_EV_ENDED, 0, NULL, pos);
        xSemaphoreGive(s.lock);
        dec_close(&dec);
    }
}

/* ---- sink: PCM stream buffer -> I2S -------------------------------------- */

static void sink_task(void* arg) {
    (void)arg;
    int16_t* pcm = heap_caps_malloc(MOS_AUDIO_I2S_MAX_WRITE * sizeof(int16_t),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (pcm == NULL) {
        ESP_LOGE(TAG, "no PSRAM for the sink buffer");
        vTaskDelete(NULL);
        return;
    }
    int64_t last_data_us = 0;
    bool i2s_open = false;
    int64_t rate_t0 = 0;
    uint64_t rate_n0 = 0;

    for (;;) {
        const unsigned gen = atomic_load(&s_flush_gen);
        if (gen != atomic_load(&s_flush_ack)) {
            uint8_t drop[256];
            while (xStreamBufferReceive(s.pcm, drop, sizeof(drop), 0) > 0) {
            }
            atomic_store(&s_flush_ack, gen);
            continue;
        }

#ifdef MOS_AUDIO_SESSION_AUTOTEST
        if (atomic_load(&s_autotest_no_sink)) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
#endif
        const size_t got = xStreamBufferReceive(s.pcm, pcm, MOS_AUDIO_I2S_MAX_WRITE * sizeof(int16_t),
                                                pdMS_TO_TICKS(100));
        if (got == 0) {
            /* Starvation while audio should be flowing is an underrun; the
             * audiobook UI may show it and the selftest logs it. */
            xSemaphoreTake(s.lock, portMAX_DELAY);
            const bool running = s.playing && !s.paused && !s.ringing && s.run;
            xSemaphoreGive(s.lock);
            if (running) {
                atomic_fetch_add(&s_underruns, 1u);
            }
            if (i2s_open && last_data_us != 0 && esp_timer_get_time() - last_data_us > 2000000) {
                /* Idle: drop the clocks and the amplifier. Reopened on demand.
                 * A recording shares the bus: leave it open until it ends. */
                xSemaphoreTake(s.i2s_lock, portMAX_DELAY);
                xSemaphoreTake(s.lock, portMAX_DELAY);
                const bool mic_owns_bus = s.mic_active;
                xSemaphoreGive(s.lock);
                if (mic_owns_bus) {
                    xSemaphoreGive(s.i2s_lock);
                    continue;
                }
                mos_audio_i2s_close();
                i2s_open = false;
                amp_set(false);
                xSemaphoreGive(s.i2s_lock);
                last_data_us = 0;
                ESP_LOGI(TAG, "i2s idle, closed");
            }
            continue;
        }

        int volume;
        bool ringing;
        int want_rate;
        xSemaphoreTake(s.lock, portMAX_DELAY);
        volume = s.muted ? 0 : s.volume;
        ringing = s.ringing;
        want_rate = s.output_rate > 0 ? s.output_rate : 16000;
        xSemaphoreGive(s.lock);

        /* The bus lock also keeps the capture task (16 kHz RX) and the sink
         * from fighting over the shared I2S channels. While a capture owns the
         * mic, drop anything already drained from the PCM ring instead of
         * reopening the bus at the playback rate. */
        xSemaphoreTake(s.i2s_lock, portMAX_DELAY);
        xSemaphoreTake(s.lock, portMAX_DELAY);
        const bool mic_busy = s.mic_active;
        xSemaphoreGive(s.lock);
        if (mic_busy) {
            xSemaphoreGive(s.i2s_lock);
            continue;
        }
        if (i2s_open && mos_audio_i2s_rate() != want_rate) {
            mos_audio_i2s_close();
            i2s_open = false;
            amp_set(false);
            last_data_us = 0;
        }
        if (!i2s_open) {
            if (mos_audio_i2s_open_rate(want_rate) != MOS_AUDIO_OK) {
                xSemaphoreGive(s.i2s_lock);
                xSemaphoreTake(s.lock, portMAX_DELAY);
                const uint32_t pos = position_locked();
                s.ringing = false; /* stop ringtone producer */
                session_fail_locked("i2s unavailable");
                emit_locked(MOS_AUDIO_EV_ERROR, MOS_AUDIO_EIO, "i2s unavailable", pos);
                xSemaphoreGive(s.lock);
                atomic_fetch_add(&s_flush_gen, 1u); /* sink-owned async drain; never flush_pcm here */
                continue;
            }
            i2s_open = true;
            amp_set(true);
        }

        const int samples = (int)(got / sizeof(int16_t));
        const int written = mos_audio_i2s_write(pcm, samples, volume);
        xSemaphoreGive(s.i2s_lock);
        if (written > 0) {
            last_data_us = esp_timer_get_time();
            const uint64_t total = (uint64_t)atomic_fetch_add(&s_samples_total, (unsigned long long)written) +
                                   (uint64_t)written;
            /* Publishing the measured rate once a second answers the device
             * question "did the chip really move to 44.1 kHz?" without a scope:
             * in slave mode the write rate is the chip's actual BCLK rate. */
            if (rate_t0 == 0) {
                rate_t0 = last_data_us;
                rate_n0 = total;
            } else if (last_data_us - rate_t0 >= 1000000) {
                const uint32_t rate =
                    (uint32_t)((total - rate_n0) * 1000000ull / (uint64_t)(last_data_us - rate_t0));
                atomic_store(&s_measured_rate, rate);
                rate_t0 = last_data_us;
                rate_n0 = total;
            }
            /* Ringtone audio must not move the audiobook position. */
            if (!ringing) {
                xSemaphoreTake(s.lock, portMAX_DELAY);
                s.played_samples += (uint32_t)written;
                xSemaphoreGive(s.lock);
            }
        } else if (written == 0) {
            /* i2s_channel_write timed out: the slave clock stalled. Count it,
             * keep the block (it is lost) and let the idle policy react. */
            atomic_fetch_add(&s_i2s_timeouts, 1u);
        } else {
            /* The slave clock stopped: chip reset, low power or a mode change
             * in flight. Give up on this session instead of spinning. */
            xSemaphoreTake(s.lock, portMAX_DELAY);
            const uint32_t pos = position_locked();
            s.ringing = false; /* stop ringtone producer */
            session_fail_locked("i2s write failed");
            atomic_fetch_add(&s_flush_gen, 1u); /* sink-owned async drain; never flush_pcm here */
            emit_locked(MOS_AUDIO_EV_ERROR, MOS_AUDIO_EIO, "i2s write failed", pos);
            xSemaphoreGive(s.lock);
        }
    }
}

/* ---- service worker: chip modes and identity ----------------------------- */

/* Copies the AT parser's view into the service state. `notify` emits BT link
 * events; status polls pass false so a caller's task never runs a callback. */
static void poll_chip_state(bool notify) {
    mos_at_state_t st;
    mos_audio_at_snapshot(&st);
    xSemaphoreTake(s.lock, portMAX_DELAY);
    bool changed = false;
    bool bt_event = false;
    if (st.mode != 0 && st.mode != s.chip_mode) {
        s.chip_mode = st.mode;
        changed = true;
    }
    if (st.connected != s.bt_connected) {
        s.bt_connected = st.connected;
        changed = true;
        if (st.connected) {
            bt_event = true;
        }
    }
    if (st.device[0] != '\0' && strcmp(st.device, s.bt_device) != 0) {
        snprintf(s.bt_device, sizeof(s.bt_device), "%s", st.device);
        changed = true;
        if (st.connected) {
            bt_event = true;
        }
    }
    if (st.version[0] != '\0' && strcmp(st.version, s.version) != 0) {
        snprintf(s.version, sizeof(s.version), "%s", st.version);
        changed = true;
    }
    if (changed) {
        ++s.revision;
    }
    if (bt_event && notify) {
        emit_locked(MOS_AUDIO_EV_BT, 1, s.bt_device, position_locked());
    }
    xSemaphoreGive(s.lock);
}

static void apply_route(mos_audio_chip_route_t route, bool resume_after) {
    const int mode = route_to_mode(route);
    if (mode == 0) {
        xSemaphoreTake(s.lock, portMAX_DELAY);
        if (resume_after) {
            session_fail_locked("route restore failed");
            emit_locked(MOS_AUDIO_EV_ERROR, MOS_AUDIO_EIO, "route restore failed",
                        position_locked());
        } else {
            set_error("bad route");
        }
        ++s.revision;
        xSemaphoreGive(s.lock);
        return;
    }
    ESP_LOGI(TAG, "route %s -> chip mode %d", mode == 1 ? "local" : mode == 2 ? "bt" : "bt-rx", mode);
    int rc = mos_audio_at_set_mode(mode, 700, 1000);
    if (rc != MOS_AUDIO_OK) {
        ESP_LOGW(TAG, "mode %d: %s (%d), retrying once", mode, rc == MOS_AUDIO_EBUSY ? "no ack" : "error", rc);
        rc = mos_audio_at_set_mode(mode, 700, 1500);
    }
    bool resume_now = false;
    xSemaphoreTake(s.lock, portMAX_DELAY);
    s.route = route;
    s.ready = rc == MOS_AUDIO_OK;
    if (rc == MOS_AUDIO_OK) {
        s.chip_mode = mode;
        s.error[0] = '\0';
        emit_locked(MOS_AUDIO_EV_READY, mode, NULL, position_locked());
        if (resume_after && s.pending_resume_after_route) {
            s.pending_resume_after_route = false;
            if (session_active_locked() && s.session.active.state == MOS_SESSION_PLAYING) {
                s.paused = false;
                resume_now = true;
                emit_locked(MOS_AUDIO_EV_RESUMED, 0, NULL, position_locked());
            } else {
                s.paused = session_active_locked() &&
                           s.session.active.state == MOS_SESSION_PAUSED;
            }
        }
    } else {
        if (resume_after) {
            session_fail_locked("route restore failed");
        } else {
            set_error(rc == MOS_AUDIO_EBUSY ? "chip mode timeout" : "chip mode rejected");
        }
        emit_locked(MOS_AUDIO_EV_ERROR, rc, s.error, position_locked());
    }
    ++s.revision;
    xSemaphoreGive(s.lock);
    if (resume_now) {
        xTaskNotifyGive(s.dec_task);
    }

    if (rc == MOS_AUDIO_OK) {
        char text[32];
        if (mos_audio_at_query_version(text, sizeof(text), 1000) == MOS_AUDIO_OK) {
            xSemaphoreTake(s.lock, portMAX_DELAY);
            snprintf(s.version, sizeof(s.version), "%s", text);
            ++s.revision;
            xSemaphoreGive(s.lock);
            ESP_LOGI(TAG, "chip firmware %s", text);
        }
    }

    /* Music mode: put the chip on 44.1 kHz as soon as the playback mode is up,
     * as the protocol doc only ties AT+SAMPLE to a playback mode. The actual
     * per-file rate is re-negotiated by the decoder if a 48 kHz file arrives. */
    xSemaphoreTake(s.lock, portMAX_DELAY);
    const bool probe = rc == MOS_AUDIO_OK && s.music_rate && (mode == 1 || mode == 2);
    if (probe) {
        s.chip_sample_ok = true; /* give the chip another chance on a mode entry */
    }
    xSemaphoreGive(s.lock);
    if (probe) {
        char reply[64] = {0};
        const int srm = mos_audio_at_set_sample(44100, reply, sizeof(reply), 500);
        ESP_LOGI(TAG, "AT+SAMPLE=44100 (music mode) -> rc=%d reply=\"%s\"", srm, reply);
        xSemaphoreTake(s.lock, portMAX_DELAY);
        snprintf(s.sample_reply, sizeof(s.sample_reply), "%s", reply);
        if (srm == MOS_AUDIO_OK || srm == MOS_AUDIO_EBUSY) {
            s.chip_sample_rate = 44100;
        } else {
            s.chip_sample_ok = false;
        }
        ++s.revision;
        xSemaphoreGive(s.lock);
    }
}

static void svc_task(void* arg) {
    (void)arg;
    for (;;) {
        svc_req_t req;
        if (xQueueReceive(s.queue, &req, pdMS_TO_TICKS(500)) == pdTRUE) {
            switch (req.op) {
                case OP_INIT:
                case OP_ROUTE:
                    apply_route((mos_audio_chip_route_t)req.arg, req.resume_after);
                    break;
                case OP_MEDIA: {
                    const int rc = mos_audio_at_media((mos_audio_media_t)req.arg);
                    if (rc != MOS_AUDIO_OK) {
                        xSemaphoreTake(s.lock, portMAX_DELAY);
                        set_error("chip media key failed");
                        xSemaphoreGive(s.lock);
                    }
                    break;
                }
                case OP_IDENTITY: {
                    char text[32];
                    if (mos_audio_at_query_version(text, sizeof(text), 1000) == MOS_AUDIO_OK) {
                        xSemaphoreTake(s.lock, portMAX_DELAY);
                        snprintf(s.version, sizeof(s.version), "%s", text);
                        ++s.revision;
                        xSemaphoreGive(s.lock);
                    }
                    if (mos_audio_at_query_name(text, sizeof(text), 1000) == MOS_AUDIO_OK) {
                        ESP_LOGI(TAG, "chip name %s", text);
                    }
                    break;
                }
                case OP_SAMPLE: {
                    char reply[64] = {0};
                    const int rc = mos_audio_at_set_sample(req.arg, reply, sizeof(reply), 500);
                    ESP_LOGI(TAG, "AT+SAMPLE=%d (setting change) -> rc=%d reply=\"%s\"", req.arg, rc, reply);
                    xSemaphoreTake(s.lock, portMAX_DELAY);
                    snprintf(s.sample_reply, sizeof(s.sample_reply), "%s", reply);
                    if (rc == MOS_AUDIO_OK || rc == MOS_AUDIO_EBUSY) {
                        s.chip_sample_rate = req.arg;
                    }
                    ++s.revision;
                    xSemaphoreGive(s.lock);
                    break;
                }
                case OP_BT_SCAN:
                    mos_audio_at_scan_run();
                    break;
                case OP_BT_CONNECT:
                    mos_audio_at_connect_run();
                    break;
                default:
                    break;
            }
        }
        mos_audio_at_bt_tick();
        poll_chip_state(true);
    }
}

/* ---- ringtone ------------------------------------------------------------
 *
 * The shell's call overlay starts a ringtone on an incoming call and stops it
 * when the call is answered or missed. There is no ringtone asset pipeline yet,
 * so this synthesises a two-tone ring (440 + 480 Hz, 1 s on / 1 s off) into the
 * same PCM path as files. Replace with an SD asset once the asset API exists.
 */
static void ring_task(void* arg) {
    (void)arg;
    int16_t block[512];
    uint64_t n = 0;
    const double two_pi = 6.283185307179586;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        n = 0;
        for (;;) {
            xSemaphoreTake(s.lock, portMAX_DELAY);
            const bool ringing = s.ringing;
            /* Follow the bus rate: a ring started while an audiobook is paused
             * at 44.1 kHz must be generated at 44.1 kHz, not 16 kHz. */
            const uint32_t rate = s.output_rate > 0 ? (uint32_t)s.output_rate : 16000u;
            xSemaphoreGive(s.lock);
            if (!ringing) {
                break;
            }
            const bool tone = (n % (2u * rate)) < rate; /* 1 s on, 1 s off */
            for (int i = 0; i < 512; ++i) {
                if (!tone) {
                    block[i] = 0;
                    continue;
                }
                const double t = (double)(n + (uint64_t)i) / (double)rate;
                const double v = sin(two_pi * 440.0 * t) + sin(two_pi * 480.0 * t);
                block[i] = (int16_t)(v * 4000.0);
            }
            size_t sent = 0;
            const size_t bytes = sizeof(block);
            while (sent < bytes) {
                const size_t put = xStreamBufferSend(s.pcm, (uint8_t*)block + sent, bytes - sent,
                                                     pdMS_TO_TICKS(100));
                sent += put;
                if (put == 0) {
                    xSemaphoreTake(s.lock, portMAX_DELAY);
                    const bool still = s.ringing;
                    xSemaphoreGive(s.lock);
                    if (!still) {
                        break;
                    }
                }
            }
            n += 512;
        }
    }
}

/* ---- microphone capture worker (P1-04) ------------------------------------ */

/* Foreground-only recorder. The service owns the WAV: a capture task reads
 * 16 kHz mono blocks from the chip's I2S RX, honors the in-call mute (writes
 * silence, reports muted), and finalizes transactionally on explicit stop,
 * app release, suspend, call/ring beginning or the 30-minute limit. Stop and
 * lifecycle hooks wait a bounded time for the worker; no recording survives
 * app close. */
static void mic_task(void* arg) {
    (void)arg;
    int16_t* buf =
        heap_caps_malloc(MIC_BLOCK_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        ESP_LOGE(TAG, "no PSRAM for the microphone buffer");
    }
    /* Consecutive 250 ms reads with no data; a chip that never feeds RX would
     * otherwise hold the session in RECORDING with nothing captured. */
    unsigned empty_reads = 0;
    for (;;) {
        xSemaphoreTake(s.lock, portMAX_DELAY);
        const bool active = s.mic_active;
        const bool stop = s.mic_stop_req;
        const bool paused = s.mic_paused;
        xSemaphoreGive(s.lock);
        if (!active || paused) {
            empty_reads = 0;
        }
        if (!active) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        if (buf == NULL) {
            xSemaphoreTake(s.lock, portMAX_DELAY);
            if (s.mic_error[0] == '\0') {
                snprintf(s.mic_error, sizeof(s.mic_error), "%s", "microphone unavailable");
            }
            s.mic_stop_req = true;
            xSemaphoreGive(s.lock);
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (!stop && !paused) {
            xSemaphoreTake(s.i2s_lock, portMAX_DELAY);
            const int got = mos_audio_i2s_read_mic(buf, MIC_BLOCK_SAMPLES, 250);
            xSemaphoreGive(s.i2s_lock);
            if (got < 0) {
                xSemaphoreTake(s.lock, portMAX_DELAY);
                if (s.mic_active && s.mic_error[0] == '\0') {
                    snprintf(s.mic_error, sizeof(s.mic_error), "%s", "microphone read failed");
                }
                s.mic_stop_req = true;
                xSemaphoreGive(s.lock);
            } else if (got == 0) {
                if (++empty_reads >= MIC_NO_DATA_READS) {
                    xSemaphoreTake(s.lock, portMAX_DELAY);
                    if (s.mic_active && s.mic_error[0] == '\0') {
                        snprintf(s.mic_error, sizeof(s.mic_error), "%s", "microphone not responding");
                    }
                    s.mic_stop_req = true;
                    xSemaphoreGive(s.lock);
                }
            } else {
                empty_reads = 0;
                xSemaphoreTake(s.lock, portMAX_DELAY);
                const bool muted = s.call_muted;
                const bool stopping =
                    s.mic_stop_req ||
                    (s.session.interruptions &
                     (MOS_SESSION_CALL | MOS_SESSION_RING)) != 0;
                const bool paused_now = s.mic_paused;
                mos_wavrec_t* rec = s.mic_rec;
                xSemaphoreGive(s.lock);
                if (stopping || paused_now) {
                    /* A call/ring/stop/pause won the race with this block:
                     * drop it instead of capturing under a call or app exit. */
                    continue;
                }
                if (muted) {
                    memset(buf, 0, (size_t)got * sizeof(int16_t));
                }
                if (rec != NULL) {
                    const int wrc = mos_wavrec_write(rec, buf, (size_t)got);
                    xSemaphoreTake(s.lock, portMAX_DELAY);
                    if (s.mic_rec == rec) {
                        s.mic_elapsed_ms = mos_wavrec_elapsed_ms(rec);
                        s.mic_level = muted ? 0u : mos_wavrec_peak(rec);
                        if (wrc != MOS_WAVREC_OK) {
                            if (wrc == MOS_WAVREC_ERR && s.mic_error[0] == '\0') {
                                snprintf(s.mic_error, sizeof(s.mic_error), "%s",
                                         "storage write failed");
                            }
                            s.mic_stop_req = true;
                        } else if (mos_wavrec_full(rec)) {
                            s.mic_stop_req = true;
                        }
                    }
                    xSemaphoreGive(s.lock);
                }
            }
            continue;
        }
        if (paused && !stop) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (!stop) {
            continue; /* defensive: a requested stop is the only other exit */
        }

        /* Finalize: release the writer from the shared state, patch and publish
         * the WAV, then drop the 16 kHz bus and end the RECORD interruption. */
        char prior_error[64];
        xSemaphoreTake(s.lock, portMAX_DELAY);
        mos_wavrec_t* rec = s.mic_rec;
        s.mic_rec = NULL;
        snprintf(prior_error, sizeof(prior_error), "%s", s.mic_error);
        xSemaphoreGive(s.lock);

        char fin_error[64];
        fin_error[0] = '\0';
        int frc = MOS_WAVREC_OK;
        if (rec != NULL) {
            frc = mos_wavrec_finish(rec, fin_error, sizeof(fin_error));
        }
        xSemaphoreTake(s.i2s_lock, portMAX_DELAY);
        mos_audio_i2s_close();
        xSemaphoreGive(s.i2s_lock);

        bool resumed = false;
        bool route_changed = false;
        mos_audio_chip_route_t restored = s.route;
        xSemaphoreTake(s.lock, portMAX_DELAY);
        s.mic_active = false;
        s.mic_paused = false;
        s.mic_stop_req = false;
        if (frc != MOS_WAVREC_OK) {
            s.mic_state = MOS_MICROPHONE_ERROR;
            snprintf(s.mic_error, sizeof(s.mic_error), "%s",
                     fin_error[0] != '\0' ? fin_error : "cannot finalize WAV");
        } else if (prior_error[0] != '\0') {
            s.mic_state = MOS_MICROPHONE_ERROR;
            snprintf(s.mic_error, sizeof(s.mic_error), "%s", prior_error);
        } else {
            s.mic_state = MOS_MICROPHONE_FINISHED;
            s.mic_error[0] = '\0';
        }
        s.mic_level = 0;
        (void)interrupt_apply_locked(MOS_AUDIO_INTERRUPT_RECORD, false, &resumed, &route_changed,
                                     &restored);
        const uint32_t state = s.mic_state;
        const uint32_t elapsed = s.mic_elapsed_ms;
        xSemaphoreGive(s.lock);
        if (route_changed) {
            const svc_req_t req = {.op = OP_ROUTE, .arg = (int)restored, .resume_after = true};
            if (xQueueSend(s.queue, &req, 0) != pdTRUE) {
                xSemaphoreTake(s.lock, portMAX_DELAY);
                session_fail_locked("route restore failed");
                emit_locked(MOS_AUDIO_EV_ERROR, MOS_AUDIO_EIO, "route restore failed",
                            position_locked());
                xSemaphoreGive(s.lock);
            }
        } else if (resumed) {
            xTaskNotifyGive(s.dec_task);
        }
        ESP_LOGI(TAG, "microphone capture state=%u elapsed=%u ms", (unsigned)state,
                 (unsigned)elapsed);
    }
}

static int capture_stop_internal(void) {
    if (!s_inited) {
        return MOS_AUDIO_ENOTREADY;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    if (!s.mic_active) {
        xSemaphoreGive(s.lock);
        return MOS_AUDIO_OK; /* idempotent: nothing recording */
    }
    const uint32_t gen = s.mic_gen;
    s.mic_stop_req = true;
    xSemaphoreGive(s.lock);
    xTaskNotifyGive(s.mic_task);
    const int64_t deadline = esp_timer_get_time() + (int64_t)MIC_STOP_WAIT_MS * 1000;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(10));
        xSemaphoreTake(s.lock, portMAX_DELAY);
        const bool active = s.mic_active;
        const uint32_t cur_gen = s.mic_gen;
        const uint32_t state = s.mic_state;
        xSemaphoreGive(s.lock);
        if (!active) {
            return state == MOS_MICROPHONE_ERROR ? MOS_AUDIO_EIO : MOS_AUDIO_OK;
        }
        if (cur_gen != gen) {
            return MOS_AUDIO_OK; /* our capture finished; a new one started later */
        }
        if (esp_timer_get_time() >= deadline) {
            return MOS_AUDIO_EIO;
        }
    }
}

/* ---- public API ----------------------------------------------------------- */

bool mos_audio_capture_ready(void) {
    return s_inited;
}

int mos_audio_capture_start(const char* path, const char* owner, uint32_t flags) {
    if (!s_inited) {
        return MOS_AUDIO_ENOTREADY;
    }
    if (path == NULL || path[0] == '\0' || flags != 0 || strlen(path) >= PATH_MAX_LEN) {
        return MOS_AUDIO_EINVAL;
    }
    if (!mos_hal_sd_ready()) {
        return MOS_AUDIO_ENOENT;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    const bool busy = s.mic_active ||
                      (s.session.interruptions &
                       (MOS_SESSION_CALL | MOS_SESSION_RING | MOS_SESSION_RECORD)) != 0;
    xSemaphoreGive(s.lock);
    if (busy) {
        return MOS_AUDIO_EBUSY;
    }
    char err[MOS_WAVREC_ERROR_BYTES];
    mos_wavrec_t* rec = mos_wavrec_open(path, MOS_WAVREC_MAX_BYTES, err, sizeof(err));
    if (rec == NULL) {
        return MOS_AUDIO_EIO;
    }
    bool resumed = false;
    bool route_changed = false;
    mos_audio_chip_route_t restored = MOS_AUDIO_CHIP_ROUTE_LOCAL;
    xSemaphoreTake(s.lock, portMAX_DELAY);
    if (s.mic_active ||
        (s.session.interruptions &
         (MOS_SESSION_CALL | MOS_SESSION_RING | MOS_SESSION_RECORD)) != 0) {
        xSemaphoreGive(s.lock);
        mos_wavrec_abort(rec);
        return MOS_AUDIO_EBUSY;
    }
    const int irc =
        interrupt_apply_locked(MOS_AUDIO_INTERRUPT_RECORD, true, &resumed, &route_changed,
                               &restored);
    if (irc != MOS_AUDIO_OK) {
        xSemaphoreGive(s.lock);
        mos_wavrec_abort(rec);
        return irc;
    }
    s.mic_active = true;
    s.mic_paused = false;
    s.mic_stop_req = false;
    s.mic_state = MOS_MICROPHONE_RECORDING;
    snprintf(s.mic_path, sizeof(s.mic_path), "%s", path);
    snprintf(s.mic_owner, sizeof(s.mic_owner), "%s", owner != NULL ? owner : "");
    s.mic_error[0] = '\0';
    s.mic_elapsed_ms = 0;
    s.mic_level = 0;
    s.mic_rec = rec;
    if (++s.mic_gen == 0) {
        ++s.mic_gen;
    }
    xSemaphoreGive(s.lock);

    /* Drop the playback tail, then make sure the shared bus runs at 16 kHz
     * before the worker starts reading. Failure rolls the accepted start back
     * cleanly (RECORD ended, temp file removed, ERROR snapshot, no worker). */
    flush_pcm();
    xSemaphoreTake(s.i2s_lock, portMAX_DELAY);
    int open_rc = MOS_AUDIO_OK;
    if (mos_audio_i2s_ready() && mos_audio_i2s_rate() != 16000) {
        mos_audio_i2s_close();
    }
    if (!mos_audio_i2s_ready()) {
        open_rc = mos_audio_i2s_open_rate(16000);
    }
    xSemaphoreGive(s.i2s_lock);
    if (open_rc != MOS_AUDIO_OK) {
        xSemaphoreTake(s.lock, portMAX_DELAY);
        mos_wavrec_t* r = s.mic_rec;
        s.mic_rec = NULL;
        s.mic_active = false;
        s.mic_paused = false;
        s.mic_stop_req = false;
        s.mic_state = MOS_MICROPHONE_ERROR;
        snprintf(s.mic_error, sizeof(s.mic_error), "%s", "microphone unavailable");
        bool r_resumed = false;
        bool r_route = false;
        mos_audio_chip_route_t r_restored = s.route;
        (void)interrupt_apply_locked(MOS_AUDIO_INTERRUPT_RECORD, false, &r_resumed, &r_route,
                                     &r_restored);
        xSemaphoreGive(s.lock);
        if (r != NULL) {
            mos_wavrec_abort(r);
        }
        if (r_resumed) {
            xTaskNotifyGive(s.dec_task);
        }
        return MOS_AUDIO_ENOTREADY;
    }
    xTaskNotifyGive(s.mic_task);
    return MOS_AUDIO_OK;
}

int mos_audio_capture_pause(bool paused) {
    if (!s_inited) {
        return MOS_AUDIO_ENOTREADY;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    if (!s.mic_active) {
        xSemaphoreGive(s.lock);
        return MOS_AUDIO_EINVAL;
    }
    if (s.mic_paused != paused) {
        s.mic_paused = paused;
        s.mic_state = paused ? MOS_MICROPHONE_PAUSED : MOS_MICROPHONE_RECORDING;
        ++s.revision;
        xSemaphoreGive(s.lock);
        xTaskNotifyGive(s.mic_task);
        return MOS_AUDIO_OK;
    }
    xSemaphoreGive(s.lock);
    return MOS_AUDIO_OK;
}

mos_result_t mos_audio_capture_info(mos_microphone_info_t* out, uint32_t out_size) {
    if (out == NULL || out_size < (uint32_t)sizeof(mos_microphone_info_t)) {
        return MOS_ERR_INVALID;
    }
    if (out->version != MOS_MICROPHONE_INFO_VERSION) {
        return MOS_ERR_UNSUPPORTED;
    }
    if (out->struct_size != (uint32_t)sizeof(mos_microphone_info_t) ||
        out->struct_size != out_size) {
        return MOS_ERR_INVALID;
    }
    if (!s_inited) {
        return MOS_ERR_UNSUPPORTED;
    }
    mos_microphone_info_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.struct_size = (uint32_t)sizeof(snap);
    snap.version = MOS_MICROPHONE_INFO_VERSION;
    snap.max_ms = MOS_MICROPHONE_MAX_MS;
    xSemaphoreTake(s.lock, portMAX_DELAY);
    snap.state = s.mic_state;
    snap.elapsed_ms = s.mic_elapsed_ms;
    snap.level = s.mic_level;
    snap.flags = s.call_muted ? MOS_MICROPHONE_FLAG_MUTED : 0u;
    memcpy(snap.path, s.mic_path, sizeof(snap.path));
    if (s.mic_state == MOS_MICROPHONE_ERROR) {
        snprintf(snap.error, sizeof(snap.error), "%s", s.mic_error);
    }
    xSemaphoreGive(s.lock);
    memcpy(out, &snap, sizeof(snap));
    return MOS_OK;
}

int mos_audio_capture_stop(void) {
    return capture_stop_internal();
}

void mos_audio_capture_on_app_release(const char* app_id) {
    if (!s_inited || app_id == NULL || app_id[0] == '\0') {
        return;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    const bool mine = s.mic_active && strcmp(s.mic_owner, app_id) == 0;
    xSemaphoreGive(s.lock);
    if (mine) {
        (void)capture_stop_internal();
    }
}

void mos_audio_capture_on_suspend(void) {
    if (s_inited) {
        (void)capture_stop_internal();
    }
}

int mos_audio_init(void) {
    if (s_inited) {
        return MOS_AUDIO_OK;
    }
    memset(&s, 0, sizeof(s));
    s.lock = xSemaphoreCreateMutex();
    s.i2s_lock = xSemaphoreCreateMutex();
    s.queue = xQueueCreate(8, sizeof(svc_req_t));
    s.pcm = xStreamBufferCreateWithCaps(PCM_RING_BYTES, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s.lock == NULL || s.i2s_lock == NULL || s.queue == NULL || s.pcm == NULL) {
        ESP_LOGE(TAG, "no memory for audio service state");
        return MOS_AUDIO_ERR;
    }
    s.route = MOS_AUDIO_CHIP_ROUTE_LOCAL;
    s.volume = mos_svc_settings_get_int("audio/volume", 70);
    if (s.volume < 0 || s.volume > 100) {
        s.volume = 70;
    }
    /* Music-rate path: compile-time default, overridable by the persisted
     * setting (audio/music_rate) without a rebuild. */
#ifndef MOS_AUDIO_MUSIC_RATE_DEFAULT
#define MOS_AUDIO_MUSIC_RATE_DEFAULT 0
#endif
    s.music_rate = mos_svc_settings_get_int("audio/music_rate", MOS_AUDIO_MUSIC_RATE_DEFAULT) != 0;
    s.chip_sample_ok = true;
    s.dec_idle = true;
    mos_session_model_init(&s.session, (uint32_t)s.route, s.volume);
    mos_audio_backend_init(&s.backend);

    const int rc = mos_audio_at_init();
    if (rc != MOS_AUDIO_OK) {
        xSemaphoreTake(s.lock, portMAX_DELAY);
        set_error("uart unavailable");
        xSemaphoreGive(s.lock);
        return MOS_AUDIO_EIO;
    }

    if (/* RISC-V minimp3 frame is 16608 B (-fstack-usage); plus decoder
     * callers/RTOS reserve. Keep this bounded stack in PSRAM. */
    xTaskCreateWithCaps(decode_task, "mos_audio_dec", 24 * 1024, NULL, 5, &s.dec_task,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS ||
        xTaskCreateWithCaps(sink_task, "mos_audio_sink", 4096, NULL, 7, &s.sink_task,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS ||
        xTaskCreateWithCaps(mic_task, "mos_audio_mic", 6144, NULL, 5, &s.mic_task,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS ||
        xTaskCreate(svc_task, "mos_audio_svc", 4096, NULL, 5, &s.svc_task) != pdPASS ||
        xTaskCreate(ring_task, "mos_audio_ring", 3072, NULL, 6, &s.ring_task) != pdPASS) {
        ESP_LOGE(TAG, "task creation failed");
        return MOS_AUDIO_ERR;
    }

    s_inited = true;
    ESP_LOGI(TAG, "service ready volume=%d music_rate=%d (boot mode local)", s.volume, s.music_rate);
    const svc_req_t init = {.op = OP_INIT, .arg = (int)MOS_AUDIO_CHIP_ROUTE_LOCAL};
    xQueueSend(s.queue, &init, 0);
#ifdef MOS_AUDIO_SELFTEST
    xTaskCreate(selftest_task, "mos_audio_test", 4096, NULL, 4, NULL);
#endif
#ifdef MOS_AUDIO_SESSION_AUTOTEST
    xTaskCreate(session_autotest_task, "mos_audio_sess_at", 4096, NULL, 4, NULL);
#endif
    return MOS_AUDIO_OK;
}

int mos_audio_route(mos_audio_chip_route_t route) {
    if (!s_inited) {
        return MOS_AUDIO_ENOTREADY;
    }
    if (route_to_mode(route) == 0) {
        return MOS_AUDIO_EINVAL;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    if (s.session.interruptions) {
        xSemaphoreGive(s.lock);
        return MOS_AUDIO_EBUSY;
    }
    const svc_req_t req = {.op = OP_ROUTE, .arg = (int)route};
    if (xQueueSend(s.queue, &req, 0) != pdTRUE) {
        xSemaphoreGive(s.lock);
        return MOS_AUDIO_EBUSY;
    }
    /* The session route contract covers local/bt playback; legacy
     * BT_RECEIVE (chip mode 3) stays a raw chip route and leaves the
     * playback route untouched. */
    if (route == MOS_AUDIO_CHIP_ROUTE_LOCAL || route == MOS_AUDIO_CHIP_ROUTE_BT) {
        (void)mos_session_model_route(&s.session, (uint32_t)route);
    }
    s.route = route; /* requested; status.chip_mode confirms */
    ++s.revision;
    xSemaphoreGive(s.lock);
    emit(MOS_AUDIO_EV_ROUTE, (int)route, NULL);
    return MOS_AUDIO_OK;
}

/* Shared gate for scan and connect: chip mode 2 must be confirmed, and a call or
 * other interruption owns the chip until it ends. */
static int bt_submit(int op, const char* address) {
    if (!s_inited) {
        return MOS_AUDIO_ENOTREADY;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    int rc = MOS_AUDIO_OK;
    if (s.session.interruptions) {
        rc = MOS_AUDIO_EBUSY;
    } else if (s.route != MOS_AUDIO_CHIP_ROUTE_BT || s.chip_mode != 2 || !s.ready) {
        rc = MOS_AUDIO_ENOTREADY;
    }
    xSemaphoreGive(s.lock);
    if (rc == MOS_AUDIO_OK) {
        rc = op == OP_BT_SCAN ? mos_audio_at_scan_begin() : mos_audio_at_connect_begin(address);
    }
    if (rc != MOS_AUDIO_OK) {
        return rc;
    }
    const svc_req_t req = {.op = op};
    if (xQueueSend(s.queue, &req, 0) != pdTRUE) {
        mos_audio_at_bt_cancel();
        return MOS_AUDIO_EBUSY;
    }
    return MOS_AUDIO_OK;
}

int mos_audio_bt_scan(void) {
    return bt_submit(OP_BT_SCAN, NULL);
}

int mos_audio_bt_connect(const char* address) {
    return bt_submit(OP_BT_CONNECT, address);
}

int mos_audio_bt_list(mos_audio_bt_list_t* out) {
    if (out == NULL) {
        return MOS_AUDIO_EINVAL;
    }
    mos_audio_at_bt_list(out);
    return s_inited ? MOS_AUDIO_OK : MOS_AUDIO_ENOTREADY;
}

int mos_audio_volume_preview(int percent) {
    if (!s_inited) {
        return MOS_AUDIO_ENOTREADY;
    }
    if (percent < 0 || percent > 100) {
        return MOS_AUDIO_EINVAL;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    s.volume = percent;
    (void)mos_session_model_volume(&s.session, percent);
    ++s.revision;
    xSemaphoreGive(s.lock);
    return MOS_AUDIO_OK;
}

int mos_audio_volume(int percent) {
    int rc = mos_audio_volume_preview(percent);
    if (rc != MOS_AUDIO_OK) return rc;
    mos_svc_settings_set_int("audio/volume", percent);
    return MOS_AUDIO_OK;
}

bool mos_audio_music_rate_enabled(void) {
    return s_inited && s.music_rate;
}

int mos_audio_music_rate(bool on) {
    if (!s_inited) {
        return MOS_AUDIO_ENOTREADY;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    const bool route_ready = s.ready;
    const bool changed = s.music_rate != on;
    s.music_rate = on;
    /* A mode entry re-arms a NAKed probe; do the same on an explicit toggle so a
     * chip glitch does not disable music mode until the next reboot. */
    s.chip_sample_ok = true;
    ++s.revision;
    xSemaphoreGive(s.lock);
    if (changed) {
        mos_svc_settings_set_int("audio/music_rate", on ? 1 : 0);
    }
    if (route_ready) {
        /* Put the chip's bus back to a known rate for the new setting. The next
         * play re-negotiates if the file's rate differs. */
        const svc_req_t req = {.op = OP_SAMPLE, .arg = on ? 44100 : 16000};
        if (xQueueSend(s.queue, &req, 0) != pdTRUE) {
            return MOS_AUDIO_EBUSY;
        }
    }
    ESP_LOGI(TAG, "music rate %s (persisted)", on ? "on" : "off");
    return MOS_AUDIO_OK;
}

int mos_audio_mute(bool on) {    if (!s_inited) {
        return MOS_AUDIO_ENOTREADY;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    s.muted = on;
    ++s.revision;
    xSemaphoreGive(s.lock);
    return MOS_AUDIO_OK;
}

int mos_audio_session_play(mos_audio_source_t source, const char* path, const char* title) {
    if (!s_inited) {
        return MOS_AUDIO_ENOTREADY;
    }
    if (source < MOS_AUDIO_SOURCE_MUSIC || source > MOS_AUDIO_SOURCE_VOICE) {
        return MOS_AUDIO_EINVAL;
    }
    if (path == NULL || path[0] == '\0') {
        return MOS_AUDIO_EINVAL;
    }
    if (!mos_hal_sd_ready()) {
        xSemaphoreTake(s.lock, portMAX_DELAY);
        set_error("no SD card");
        xSemaphoreGive(s.lock);
        return MOS_AUDIO_ENOENT;
    }
    char full[PATH_MAX_LEN];
    int n = 0;
    if (path[0] == '/') {
        n = snprintf(full, sizeof(full), "%s", path);
    } else {
        n = snprintf(full, sizeof(full), "%s/%s", mos_hal_sd_root(), path);
    }
    if (n < 0 || (size_t)n >= sizeof(full)) {
        xSemaphoreTake(s.lock, portMAX_DELAY);
        set_error("path too long");
        xSemaphoreGive(s.lock);
        return MOS_AUDIO_EINVAL;
    }
    if (access(full, 0) != 0) { /* F_OK: let the decoder report format issues */
        xSemaphoreTake(s.lock, portMAX_DELAY);
        set_error("file not found");
        xSemaphoreGive(s.lock);
        return MOS_AUDIO_ENOENT;
    }

    char derived[MOS_AUDIO_SESSION_TITLE_MAX + 1];
    const char* effective_title = title;
    if (effective_title == NULL || effective_title[0] == '\0') {
        derive_title(full, derived, sizeof(derived));
        effective_title = derived;
    }
    /* Reject model validation failures before touching observed state/revision. */
    if (strlen(effective_title) >= MOS_SESSION_TITLE_BYTES) {
        return MOS_AUDIO_EINVAL;
    }

    xSemaphoreTake(s.lock, portMAX_DELAY);
    if (s.session.interruptions) {
        xSemaphoreGive(s.lock);
        return MOS_AUDIO_EBUSY;
    }
    /* Capture the current live position/duration into the model before a
     * replacement can remember Music at a stale position. */
    sync_session_position_locked();
    const int mrc = mos_session_model_start(&s.session, (mos_session_source_t)source, full,
                                            effective_title);
    if (mrc != MOS_SESSION_OK) {
        xSemaphoreGive(s.lock);
        return session_result_to_audio(mrc);
    }
    snprintf(s.path, sizeof(s.path), "%s", full);
    ++s.play_gen;
    mos_audio_backend_begin(&s.backend, s.play_gen);
    s.pending_resume_after_route = false;
    s.run = true;
    s.paused = false;
    s.ended = false;
    s.dec_idle = false;
    s.seek_req_ms = 0;
    s.position_base_ms = 0;
    s.played_samples = 0;
    s.duration_ms = 0;
    s.sample_rate = 0;
    s.byte_offset = 0;
    s.output_rate = 0;
    s.error[0] = '\0';
    s.ringing = false;
    ++s.revision;
    xSemaphoreGive(s.lock);
    /* Drop any tail of the previous file before the decoder starts. */
    flush_pcm();
    xTaskNotifyGive(s.dec_task);
    return MOS_AUDIO_OK;
}

int mos_audio_play_file(const char* path) {
    /* Legacy ABI field: keep old players working, recorded as Music with the
     * filename-derived title. New callers use mos_audio_session_play(). */
    return mos_audio_session_play(MOS_AUDIO_SOURCE_MUSIC, path, NULL);
}

int mos_audio_session_pause(void) {
    if (!s_inited) {
        return MOS_AUDIO_ENOTREADY;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    if (!session_active_locked() || s.session.active.state == MOS_SESSION_IDLE) {
        xSemaphoreGive(s.lock);
        return MOS_AUDIO_EINVAL;
    }
    if (mos_audio_backend_error(&s.backend)) {
        xSemaphoreGive(s.lock);
        return MOS_AUDIO_EIO;
    }
    if (s.session.active.user_paused) {
        xSemaphoreGive(s.lock);
        return MOS_AUDIO_EINVAL;
    }
    sync_session_position_locked();
    const bool was_playing = s.session.active.state == MOS_SESSION_PLAYING;
    const int mrc = mos_session_model_pause(&s.session);
    if (mrc == MOS_SESSION_OK) {
        s.paused = true;
        ++s.revision;
        if (was_playing) {
            emit_locked(MOS_AUDIO_EV_PAUSED, 0, NULL, position_locked());
        }
    }
    xSemaphoreGive(s.lock);
    return session_result_to_audio(mrc);
}

int mos_audio_pause(void) {
    return mos_audio_session_pause();
}

int mos_audio_session_resume(void) {
    if (!s_inited) {
        return MOS_AUDIO_ENOTREADY;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    if (!session_active_locked() || s.session.active.state == MOS_SESSION_IDLE) {
        xSemaphoreGive(s.lock);
        return MOS_AUDIO_EINVAL;
    }
    if (mos_audio_backend_error(&s.backend)) {
        xSemaphoreGive(s.lock);
        return MOS_AUDIO_EIO;
    }
    if (s.session.active.state == MOS_SESSION_PLAYING && !s.session.active.user_paused) {
        xSemaphoreGive(s.lock);
        return MOS_AUDIO_EINVAL;
    }
    sync_session_position_locked();
    const int mrc = mos_session_model_resume(&s.session);
    if (mrc == MOS_SESSION_OK) {
        s.paused = false;
        ++s.revision;
        emit_locked(MOS_AUDIO_EV_RESUMED, 0, NULL, position_locked());
    }
    xSemaphoreGive(s.lock);
    if (mrc == MOS_SESSION_OK) {
        xTaskNotifyGive(s.dec_task);
    }
    return session_result_to_audio(mrc);
}

int mos_audio_resume(void) {
    return mos_audio_session_resume();
}

int mos_audio_session_stop(void) {
    if (!s_inited) {
        return MOS_AUDIO_ENOTREADY;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    sync_session_position_locked();
    const bool was = s.playing || s.run;
    const bool was_ringing = s.ringing || (s.session.interruptions & MOS_SESSION_RING) != 0;
    s.run = false;
    s.paused = false;
    s.playing = false;
    s.seek_req_ms = 0;
    s.ringing = false;
    s.pending_resume_after_route = false;
    (void)mos_session_model_stop(&s.session);
    mos_audio_backend_stop(&s.backend);
    if (was_ringing) {
        (void)mos_session_model_interrupt(&s.session, MOS_SESSION_RING, false);
    }
    if (was) {
        ++s.revision;
        emit_locked(MOS_AUDIO_EV_STOPPED, 0, NULL, position_locked());
    }
    xSemaphoreGive(s.lock);
    xTaskNotifyGive(s.dec_task);
    flush_pcm();
    return MOS_AUDIO_OK;
}

int mos_audio_stop(void) {
    return mos_audio_session_stop();
}

int mos_audio_session_seek(uint32_t position_ms) {
    if (!s_inited) {
        return MOS_AUDIO_ENOTREADY;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    if (!session_active_locked() || s.session.active.state == MOS_SESSION_IDLE || !s.playing) {
        xSemaphoreGive(s.lock);
        return MOS_AUDIO_EINVAL;
    }
    if (mos_audio_backend_error(&s.backend)) {
        xSemaphoreGive(s.lock);
        return MOS_AUDIO_EIO;
    }
    if (s.session.interruptions) {
        xSemaphoreGive(s.lock);
        return MOS_AUDIO_EBUSY;
    }
    if (s.duration_ms != 0 && position_ms > s.duration_ms) {
        position_ms = s.duration_ms;
    }
    s.seek_req_ms = position_ms + 1; /* 0 means "no request" */
    xSemaphoreGive(s.lock);
    xTaskNotifyGive(s.dec_task);
    return MOS_AUDIO_OK;
}

int mos_audio_seek(uint32_t position_ms) {
    return mos_audio_session_seek(position_ms);
}

int mos_audio_session_restore_music(void) {
    if (!s_inited) {
        return MOS_AUDIO_ENOTREADY;
    }
    char full[PATH_MAX_LEN];
    uint32_t start_ms = 0;
    uint32_t duration_ms = 0;
    const mos_session_track_t* remembered = NULL;

    xSemaphoreTake(s.lock, portMAX_DELAY);
    if (!s.session.music_available) {
        xSemaphoreGive(s.lock);
        return MOS_AUDIO_EINVAL;
    }
    if (s.session.interruptions) {
        xSemaphoreGive(s.lock);
        return MOS_AUDIO_EBUSY;
    }
    remembered = &s.session.remembered_music;
    snprintf(full, sizeof(full), "%s", remembered->path);
    start_ms = remembered->position_ms;
    duration_ms = remembered->duration_ms;
    /* Commit the candidate only after the remembered file still exists. */
    if (!mos_hal_sd_ready()) {
        set_error("no SD card");
        xSemaphoreGive(s.lock);
        return MOS_AUDIO_ENOENT;
    }
    if (full[0] == '\0' || access(full, 0) != 0) {
        set_error("file not found");
        xSemaphoreGive(s.lock);
        return MOS_AUDIO_ENOENT;
    }
    const int mrc = mos_session_model_restore_music(&s.session);
    if (mrc != MOS_SESSION_OK) {
        xSemaphoreGive(s.lock);
        return session_result_to_audio(mrc);
    }
    snprintf(s.path, sizeof(s.path), "%s", full);
    ++s.play_gen;
    mos_audio_backend_begin(&s.backend, s.play_gen);
    s.pending_resume_after_route = false;
    s.run = true;
    s.paused = s.session.active.state == MOS_SESSION_PAUSED;
    s.ended = false;
    s.dec_idle = false;
    /* Encode the initial offset the same way the seek API does; the decoder
     * seeks right after opening the file. */
    s.seek_req_ms = (start_ms > 0 && start_ms < 0xFFFFFFFFu) ? start_ms + 1 : 0;
    s.position_base_ms = start_ms;
    s.played_samples = 0;
    s.duration_ms = duration_ms;
    s.sample_rate = 0;
    s.byte_offset = 0;
    s.output_rate = 0;
    s.error[0] = '\0';
    s.ringing = false;
    ++s.revision;
    xSemaphoreGive(s.lock);
    flush_pcm();
    xTaskNotifyGive(s.dec_task);
    return MOS_AUDIO_OK;
}

/* Shared accepted-queue transition: commit the model's new active entry for
 * the decoder. Called with no lock held; the model call happens under s.lock. */
static int session_queue_commit_locked(int mrc) {
    if (mrc != MOS_SESSION_OK) {
        return session_result_to_audio(mrc);
    }
    snprintf(s.path, sizeof(s.path), "%s", s.session.active.path);
    session_begin_decode_locked();
    return MOS_AUDIO_OK;
}

int mos_audio_session_next(void) {
    if (!s_inited) {
        return MOS_AUDIO_ENOTREADY;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    const int rc = session_queue_commit_locked(mos_session_model_next(&s.session));
    xSemaphoreGive(s.lock);
    if (rc == MOS_AUDIO_OK) {
        flush_pcm();
        xTaskNotifyGive(s.dec_task);
    }
    return rc;
}

int mos_audio_session_prev(void) {
    if (!s_inited) {
        return MOS_AUDIO_ENOTREADY;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    const int rc = session_queue_commit_locked(mos_session_model_prev(&s.session));
    xSemaphoreGive(s.lock);
    if (rc == MOS_AUDIO_OK) {
        flush_pcm();
        xTaskNotifyGive(s.dec_task);
    }
    return rc;
}

/* Bounded check for app-supplied queue strings stored in fixed-size arrays. */
static bool queue_text_fits(const char* text, unsigned cap) {
    if (text == NULL) return false;
    unsigned i = 0;
    while (i < cap && text[i]) ++i;
    return i < cap;
}

int mos_audio_session_queue_set(mos_audio_source_t source, const mos_audio_queue_t* queue,
                                uint32_t flags) {
    if (!s_inited) {
        return MOS_AUDIO_ENOTREADY;
    }
    if (source < MOS_AUDIO_SOURCE_MUSIC || source > MOS_AUDIO_SOURCE_BOOK) {
        return source == MOS_AUDIO_SOURCE_VOICE ? MOS_AUDIO_EUNSUPPORTED : MOS_AUDIO_EINVAL;
    }
    if (queue == NULL || flags != 0 || queue->count > MOS_AUDIO_QUEUE_MAX_ENTRIES ||
        (queue->count > 0 && queue->start_index >= queue->count)) {
        return MOS_AUDIO_EINVAL;
    }
    const uint32_t count = queue->count;
    const uint32_t start_index = queue->start_index;
    const char* root = mos_hal_sd_root();
    char full[PATH_MAX_LEN];
    char derived[MOS_SESSION_TITLE_BYTES];
    /* Validate every entry (path length/title) before replacing anything. */
    for (uint32_t i = 0; i < count; ++i) {
        const char* path = queue->paths[i];
        if (path[0] == '\0' || !queue_text_fits(path, PATH_MAX_LEN)) {
            return MOS_AUDIO_EINVAL;
        }
        int n = 0;
        if (path[0] == '/') {
            n = snprintf(full, sizeof(full), "%s", path);
        } else {
            n = snprintf(full, sizeof(full), "%s/%s", root, path);
        }
        if (n < 0 || (size_t)n >= sizeof(full)) {
            return MOS_AUDIO_EINVAL;
        }
        const char* title = queue->titles[i];
        if (title[0] == '\0') {
            derive_title(full, derived, sizeof(derived));
            title = derived;
        }
        if (!queue_text_fits(title, MOS_SESSION_TITLE_BYTES)) {
            return MOS_AUDIO_EINVAL;
        }
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    const int mrc = mos_session_model_queue_reset(&s.session, (mos_session_source_t)source,
                                                  count, start_index);
    if (mrc != MOS_SESSION_OK) {
        xSemaphoreGive(s.lock);
        return session_result_to_audio(mrc);
    }
    for (uint32_t i = 0; i < count; ++i) {
        const char* path = queue->paths[i];
        int n = 0;
        if (path[0] == '/') {
            n = snprintf(full, sizeof(full), "%s", path);
        } else {
            n = snprintf(full, sizeof(full), "%s/%s", root, path);
        }
        if (n < 0 || (size_t)n >= sizeof(full)) {
            xSemaphoreGive(s.lock);
            return MOS_AUDIO_EINVAL;
        }
        const char* title = queue->titles[i];
        if (title[0] == '\0') {
            derive_title(full, derived, sizeof(derived));
            title = derived;
        }
        const int prc = mos_session_model_queue_put(&s.session, (mos_session_source_t)source,
                                                    i, full, title);
        if (prc != MOS_SESSION_OK) {
            xSemaphoreGive(s.lock);
            return session_result_to_audio(prc);
        }
    }
    xSemaphoreGive(s.lock);
    return MOS_AUDIO_OK;
}

int mos_audio_session_queue_start(mos_audio_source_t source, uint32_t index) {
    if (!s_inited) {
        return MOS_AUDIO_ENOTREADY;
    }
    if (source < MOS_AUDIO_SOURCE_MUSIC || source > MOS_AUDIO_SOURCE_BOOK) {
        return source == MOS_AUDIO_SOURCE_VOICE ? MOS_AUDIO_EUNSUPPORTED : MOS_AUDIO_EINVAL;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    /* Capture the live position before a Book queue start can remember Music. */
    sync_session_position_locked();
    const int rc = session_queue_commit_locked(
        mos_session_model_queue_play(&s.session, (mos_session_source_t)source, index));
    xSemaphoreGive(s.lock);
    if (rc == MOS_AUDIO_OK) {
        flush_pcm();
        xTaskNotifyGive(s.dec_task);
    }
    return rc;
}

mos_result_t mos_audio_session_queue_info(mos_audio_queue_info_t* out, uint32_t out_size) {
    if (out == NULL || out_size < (uint32_t)sizeof(mos_audio_queue_info_t)) {
        return MOS_ERR_INVALID;
    }
    if (out->version != MOS_AUDIO_QUEUE_VERSION) {
        return MOS_ERR_UNSUPPORTED;
    }
    if (out->struct_size != (uint32_t)sizeof(mos_audio_queue_info_t) ||
        out->struct_size != out_size) {
        return MOS_ERR_INVALID;
    }
    mos_audio_queue_info_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.struct_size = (uint32_t)sizeof(snap);
    snap.version = MOS_AUDIO_QUEUE_VERSION;
    if (s_inited) {
        xSemaphoreTake(s.lock, portMAX_DELAY);
        const uint32_t source = (uint32_t)s.session.active.source;
        snap.source = source;
        if (s.session.active.source == MOS_SESSION_MUSIC) {
            snap.count = s.session.music_queue.count;
            snap.index = s.session.music_queue.index;
        } else if (s.session.active.source == MOS_SESSION_BOOK) {
            snap.count = s.session.book_queue.count;
            snap.index = s.session.book_queue.index;
        }
        xSemaphoreGive(s.lock);
    }
    memcpy(out, &snap, sizeof(snap));
    return MOS_OK;
}

bool mos_audio_session_queue_ready(void) {
    return s_inited;
}

int mos_audio_session_interrupt(uint32_t reason, bool begin) {
    if (reason != MOS_AUDIO_INTERRUPT_CALL && reason != MOS_AUDIO_INTERRUPT_RING &&
        reason != MOS_AUDIO_INTERRUPT_RECORD) {
        return MOS_AUDIO_EINVAL;
    }
    if (!s_inited) {
        return MOS_AUDIO_ENOTREADY;
    }
    bool resumed = false;
    bool route_changed = false;
    bool stop_capture = false;
    mos_audio_chip_route_t restored = MOS_AUDIO_CHIP_ROUTE_LOCAL;
    xSemaphoreTake(s.lock, portMAX_DELAY);
    const int rc = interrupt_apply_locked(reason, begin, &resumed, &route_changed, &restored);
    if (rc == MOS_AUDIO_OK && begin &&
        (reason == MOS_AUDIO_INTERRUPT_CALL || reason == MOS_AUDIO_INTERRUPT_RING) &&
        s.mic_active) {
        /* A call/ring owns the mic: the capture worker finalizes the WAV on
         * its next loop and ends the RECORD interruption (never captures call
         * audio). Explicit stop uses the same flag. */
        s.mic_stop_req = true;
        stop_capture = true;
    }
    xSemaphoreGive(s.lock);
    if (rc != MOS_AUDIO_OK) {
        return rc;
    }
    if (stop_capture) {
        xTaskNotifyGive(s.mic_task);
    }
    if (route_changed) {
        const svc_req_t req = {.op = OP_ROUTE, .arg = (int)restored, .resume_after = true};
        if (xQueueSend(s.queue, &req, 0) != pdTRUE) {
            xSemaphoreTake(s.lock, portMAX_DELAY);
            session_fail_locked("route restore failed");
            emit_locked(MOS_AUDIO_EV_ERROR, MOS_AUDIO_EIO, "route restore failed",
                        position_locked());
            xSemaphoreGive(s.lock);
            return MOS_AUDIO_EIO;
        }
    } else if (resumed) {
        xTaskNotifyGive(s.dec_task);
    }
    return MOS_AUDIO_OK;
}

mos_result_t mos_audio_session_get(mos_audio_session_t* out, uint32_t out_size) {
    if (out == NULL || out_size < (uint32_t)sizeof(mos_audio_session_t)) {
        return MOS_ERR_INVALID;
    }
    if (out->version != MOS_AUDIO_SESSION_VERSION) {
        return MOS_ERR_UNSUPPORTED;
    }
    if (out->struct_size != (uint32_t)sizeof(mos_audio_session_t) ||
        out->struct_size != out_size) {
        return MOS_ERR_INVALID;
    }
    mos_audio_session_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.struct_size = (uint32_t)sizeof(snap);
    snap.version = MOS_AUDIO_SESSION_VERSION;
    if (s_inited) {
        xSemaphoreTake(s.lock, portMAX_DELAY);
        sync_session_position_locked();
        const mos_session_track_t* t = &s.session.active;
        snap.source = (uint32_t)t->source;
        if (t->source == MOS_SESSION_NONE) {
            snap.state = MOS_AUDIO_PLAYBACK_IDLE;
        } else if (mos_audio_backend_error(&s.backend)) {
            snap.state = MOS_AUDIO_PLAYBACK_ERROR;
            snprintf(snap.error, sizeof(snap.error), "%s",
                     mos_audio_backend_error_text(&s.backend));
        } else if (mos_audio_backend_starting(&s.backend)) {
            snap.state = MOS_AUDIO_PLAYBACK_STARTING;
        } else if (s.pending_resume_after_route) {
            snap.state = MOS_AUDIO_PLAYBACK_PAUSED;
        } else {
            snap.state = (uint32_t)t->state;
        }
        snap.route = t->route == 2u ? (uint32_t)MOS_AUDIO_ROUTE_BT
                                    : (uint32_t)MOS_AUDIO_ROUTE_LOCAL;
        snap.volume = t->volume;
        snap.position_ms = t->position_ms;
        snap.duration_ms = t->duration_ms;
        snap.interruptions = s.session.interruptions;
        snap.next_request = s.session.next_requests;
        snap.prev_request = s.session.prev_requests;
        snap.revision = s.session.revision;
        if (t->user_paused) {
            snap.flags |= MOS_AUDIO_SESSION_FLAG_USER_PAUSED;
        }
        if (s.session.music_available) {
            snap.flags |= MOS_AUDIO_SESSION_FLAG_MUSIC_REMEMBERED;
        }
        if (s.session.interruptions) {
            snap.flags |= MOS_AUDIO_SESSION_FLAG_INTERRUPTED;
        }
        if (t->source != MOS_SESSION_NONE && snap.state == MOS_AUDIO_PLAYBACK_IDLE &&
            t->state == MOS_SESSION_IDLE) {
            snap.flags |= MOS_AUDIO_SESSION_FLAG_ENDED;
        }
        memcpy(snap.title, t->title, sizeof(snap.title));
        memcpy(snap.path, t->path, sizeof(snap.path));
        xSemaphoreGive(s.lock);
    } else {
        snap.revision = 1;
    }
    memcpy(out, &snap, sizeof(snap));
    return MOS_OK;
}

bool mos_audio_session_ready(void) {
    return s_inited;
}

int mos_audio_set_loop(bool on, uint32_t loop_start_ms) {
    if (!s_inited) {
        return MOS_AUDIO_ENOTREADY;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    s.loop = on;
    s.loop_start_ms = loop_start_ms;
    ++s.revision;
    xSemaphoreGive(s.lock);
    return MOS_AUDIO_OK;
}

int mos_audio_status(mos_audio_status_t* out) {
    if (out == NULL) {
        return MOS_AUDIO_EINVAL;
    }
    memset(out, 0, sizeof(*out));
    if (!s_inited) {
        return MOS_AUDIO_OK;
    }
    /* A status poll must not run an event callback on the caller's task. */
    poll_chip_state(false);
    xSemaphoreTake(s.lock, portMAX_DELAY);
    sync_session_position_locked();
    out->route = (int)s.route;
    out->chip_mode = s.chip_mode;
    out->ready = s.ready;
    out->playing = s.playing;
    out->paused = s.paused;
    out->ended = s.ended;
    out->position_ms = position_locked();
    if (out->duration_ms != 0 && out->position_ms > out->duration_ms) {
        out->position_ms = out->duration_ms;
    }
    out->music_rate = s.music_rate;
    out->output_rate = s.output_rate;
    out->measured_rate = atomic_load(&s_measured_rate);
    out->underruns = atomic_load(&s_underruns);
    snprintf(out->sample_reply, sizeof(out->sample_reply), "%s", s.sample_reply);
    out->duration_ms = s.duration_ms;
    out->sample_rate = s.sample_rate;
    out->byte_offset = s.byte_offset;
    out->volume = s.volume;
    out->muted = s.muted;
    out->bt_connected = s.bt_connected;
    snprintf(out->bt_device, sizeof(out->bt_device), "%s", s.bt_device);
    snprintf(out->chip_version, sizeof(out->chip_version), "%s", s.version);
    snprintf(out->error, sizeof(out->error), "%s", s.error);
    out->revision = s.revision;
    xSemaphoreGive(s.lock);
    return MOS_AUDIO_OK;
}

void mos_audio_set_event_cb(mos_audio_event_cb_t cb, void* ctx) {
    if (!s_inited) {
        return;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    s.cb = cb;
    s.cb_ctx = ctx;
    xSemaphoreGive(s.lock);
}

int mos_audio_media(mos_audio_media_t op) {
    if (!s_inited) {
        return MOS_AUDIO_ENOTREADY;
    }
    if (op < MOS_AUDIO_MEDIA_PLAY_PAUSE || op > MOS_AUDIO_MEDIA_VOL_UP) {
        return MOS_AUDIO_EINVAL;
    }
    const svc_req_t req = {.op = OP_MEDIA, .arg = (int)op};
    return xQueueSend(s.queue, &req, 0) == pdTRUE ? MOS_AUDIO_OK : MOS_AUDIO_EBUSY;
}

int mos_audio_amp_source(mos_audio_amp_source_t source) {
    if (mos_ioexp_set_output == NULL) {
        return MOS_AUDIO_ENOTREADY;
    }
    if (source != MOS_AUDIO_AMP_BT && source != MOS_AUDIO_AMP_CELLULAR) {
        return MOS_AUDIO_EINVAL;
    }
    const esp_err_t err = mos_ioexp_set_output(MOS_IO_AUDIO_SEL, source == MOS_AUDIO_AMP_CELLULAR);
    if (err != ESP_OK) {
        return MOS_AUDIO_EIO;
    }
    /* Selecting the cellular source means a call is being routed: turn the
     * amplifier on so the call is audible without a second hook call. Switch
     * back to BT leaves the amp to the playback path. */
    if (source == MOS_AUDIO_AMP_CELLULAR) {
        amp_set(true);
    }
    return MOS_AUDIO_OK;
}

int mos_audio_amp(bool on) {
    return amp_set(on) ? MOS_AUDIO_OK : MOS_AUDIO_ENOTREADY;
}

int mos_audio_ring_start(void) {
    if (!s_inited) {
        return MOS_AUDIO_ENOTREADY;
    }
    bool stop_capture = false;
    xSemaphoreTake(s.lock, portMAX_DELAY);
    if (s.ringing) {
        xSemaphoreGive(s.lock);
        return MOS_AUDIO_OK;
    }
    sync_session_position_locked();
    const bool was_playing =
        session_active_locked() && s.session.active.state == MOS_SESSION_PLAYING;
    const int mrc = mos_session_model_interrupt(&s.session, MOS_SESSION_RING, true);
    if (mrc != MOS_SESSION_OK) {
        xSemaphoreGive(s.lock);
        return session_result_to_audio(mrc);
    }
    s.ringing = true;
    /* Ring owns the mic as well as the speaker: stop any foreground capture. */
    if (s.mic_active) {
        s.mic_stop_req = true;
        stop_capture = true;
    }
    /* The ring owns the speaker while it runs; the session model paused the
     * playing track without marking it as a user pause. */
    if (session_active_locked() && s.session.active.state == MOS_SESSION_PAUSED) {
        s.paused = true;
    }
    if (was_playing) {
        emit_locked(MOS_AUDIO_EV_PAUSED, 0, NULL, position_locked());
    }
    ++s.revision;
    xSemaphoreGive(s.lock);
    flush_pcm();
    if (stop_capture) {
        xTaskNotifyGive(s.mic_task);
    }
    xTaskNotifyGive(s.ring_task);
    ESP_LOGI(TAG, "ring start");
    return MOS_AUDIO_OK;
}

void mos_audio_ring_stop(void) {
    if (!s_inited) {
        return;
    }
    bool resumed = false;
    bool route_changed = false;
    mos_audio_chip_route_t restored = MOS_AUDIO_CHIP_ROUTE_LOCAL;
    xSemaphoreTake(s.lock, portMAX_DELAY);
    /* The sink clears s.ringing on an I2S failure without ending the model
     * interruption; end it here too or every audio call stays EBUSY. */
    const bool was = s.ringing || (s.session.interruptions & MOS_SESSION_RING) != 0;
    s.ringing = false;
    if (was) {
        sync_session_position_locked();
        const uint32_t old_route = s.session.active.route;
        const int old_state = (int)s.session.active.state;
        (void)mos_session_model_interrupt(&s.session, MOS_SESSION_RING, false);
        if (old_route != s.session.active.route &&
            s.session.active.route >= 1u && s.session.active.route <= 2u &&
            (uint32_t)s.route != s.session.active.route) {
            s.route = (mos_audio_chip_route_t)s.session.active.route;
            route_changed = true;
        }
        if (session_active_locked()) {
            if (s.session.active.state == MOS_SESSION_PLAYING) {
                if (route_changed) {
                    s.paused = true;
                    s.pending_resume_after_route = true;
                } else {
                    s.paused = false;
                    if (old_state != MOS_SESSION_PLAYING) {
                        resumed = true;
                    }
                }
            } else if (s.session.active.state == MOS_SESSION_PAUSED) {
                s.paused = true;
            } else {
                s.paused = false;
            }
        } else {
            s.paused = false;
        }
        ++s.revision;
        if (resumed) {
            emit_locked(MOS_AUDIO_EV_RESUMED, 0, NULL, position_locked());
        }
        restored = s.route;
    }
    xSemaphoreGive(s.lock);
    if (was) {
        if (route_changed) {
            const svc_req_t req = {.op = OP_ROUTE, .arg = (int)restored, .resume_after = true};
            if (xQueueSend(s.queue, &req, 0) != pdTRUE) {
                xSemaphoreTake(s.lock, portMAX_DELAY);
                session_fail_locked("route restore failed");
                emit_locked(MOS_AUDIO_EV_ERROR, MOS_AUDIO_EIO, "route restore failed",
                            position_locked());
                xSemaphoreGive(s.lock);
            }
        } else if (resumed) {
            xTaskNotifyGive(s.dec_task);
        }
        flush_pcm();
        ESP_LOGI(TAG, "ring stop");
    }
}

int mos_audio_call_mute(bool muted) {
    if (!s_inited) {
        return MOS_AUDIO_ENOTREADY;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    s.call_muted = muted;
    ++s.revision;
    xSemaphoreGive(s.lock);
    ESP_LOGI(TAG, "call mic mute=%d", muted);
    return MOS_AUDIO_OK;
}

int mos_audio_call_speaker(bool on) {
    if (!s_inited) {
        return MOS_AUDIO_ENOTREADY;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    s.call_speaker = on;
    ++s.revision;
    xSemaphoreGive(s.lock);
    /* One speaker behind one amplifier, no earpiece: "off" must not cut the
     * call. Enabling it is all this board can do from the host. */
    if (on) {
        amp_set(true);
    }
    ESP_LOGI(TAG, "call speaker=%d (single speaker path)", on);
    return MOS_AUDIO_OK;
}

int mos_audio_read_mic(int16_t* out, int samples) {
    if (!s_inited || out == NULL || samples <= 0) {
        return MOS_AUDIO_EINVAL;
    }
    /* Capture is a 16 kHz path. If music playback left the bus at 44.1/48 kHz
     * and nothing is playing, reopen; if something is, the caller must stop it
     * first (a call pauses the audiobook via the shell). */
    xSemaphoreTake(s.i2s_lock, portMAX_DELAY);
    if (mos_audio_i2s_ready() && mos_audio_i2s_rate() != 16000) {
        xSemaphoreTake(s.lock, portMAX_DELAY);
        const bool busy = s.run || s.ringing;
        xSemaphoreGive(s.lock);
        if (busy) {
            xSemaphoreGive(s.i2s_lock);
            return MOS_AUDIO_EBUSY;
        }
        mos_audio_i2s_close();
    }
    if (!mos_audio_i2s_ready() && mos_audio_i2s_open() != MOS_AUDIO_OK) {
        xSemaphoreGive(s.i2s_lock);
        return MOS_AUDIO_ENOTREADY;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    const bool muted = s.call_muted;
    xSemaphoreGive(s.lock);
    int total = 0;
    while (total < samples) {
        int want = samples - total;
        if (want > 512) {
            want = 512;
        }
        const int got = mos_audio_i2s_read_mic(out + total, want, 250);
        if (got < 0) {
            xSemaphoreGive(s.i2s_lock);
            return total > 0 ? total : got;
        }
        if (got == 0) {
            break;
        }
        if (muted) {
            memset(out + total, 0, (size_t)got * sizeof(int16_t));
        }
        total += got;
    }
    xSemaphoreGive(s.i2s_lock);
    return total;
}

/* ---- device self test ------------------------------------------------------
 *
 * Build with -DMOS_AUDIO_SELFTEST=ON around idf.py (see the README) and put a
 * short MP3 at MOS_AUDIO_SELFTEST_PATH on the card. The task waits for the boot
 * mode, optionally switches to Bluetooth transmit, then plays the same file
 * twice: once with music rate off (16 kHz, resampled) and once on (native,
 * AT+SAMPLE), logging the configured rate, the rate measured from the I2S write
 * throughput (i.e. the chip's actual BCLK), underruns and stalled writes. That
 * makes the 44.1 kHz question answerable in one flash.
 * Compiled out of normal images; never calls into a UI. */
#ifdef MOS_AUDIO_SELFTEST
#ifndef MOS_AUDIO_SELFTEST_PATH
#define MOS_AUDIO_SELFTEST_PATH "/sdcard/audio-selftest.mp3"
#endif
#ifndef MOS_AUDIO_SELFTEST_ROUTE
#define MOS_AUDIO_SELFTEST_ROUTE MOS_AUDIO_CHIP_ROUTE_BT
#endif
#ifndef MOS_AUDIO_SELFTEST_SECONDS
#define MOS_AUDIO_SELFTEST_SECONDS 8
#endif

static void selftest_phase(const char* name, bool music) {
    mos_audio_status_t st;
    mos_audio_music_rate(music);
    vTaskDelay(pdMS_TO_TICKS(500)); /* let the AT+SAMPLE probe run */
    mos_audio_status(&st);
    ESP_LOGI("mos.audio.selftest", "[%s] music=%d chip_reply=\"%s\" mode=%d measured_prev=%u", name, music,
             st.sample_reply, st.chip_mode, (unsigned)st.measured_rate);
    /* Loop the file so a short fixture covers the measurement window and the
     * loop path is exercised too. */
    mos_audio_set_loop(true, 0);
    const int rc = mos_audio_play_file(MOS_AUDIO_SELFTEST_PATH);
    ESP_LOGI("mos.audio.selftest", "[%s] play rc=%d", name, rc);
    for (int i = 0; i < MOS_AUDIO_SELFTEST_SECONDS; ++i) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        mos_audio_status(&st);
        ESP_LOGI("mos.audio.selftest",
                 "[%s] t=%ds playing=%d pos=%u/%u src=%u out=%d measured=%u underruns=%u err=%s", name, i + 1,
                 st.playing, (unsigned)st.position_ms, (unsigned)st.duration_ms, (unsigned)st.sample_rate,
                 st.output_rate, (unsigned)st.measured_rate, (unsigned)st.underruns, st.error);
    }
    mos_audio_set_loop(false, 0);
    mos_audio_stop();
    vTaskDelay(pdMS_TO_TICKS(2500)); /* sink closes I2S after 2 s of silence */
}

static void selftest_task(void* arg) {
    (void)arg;
    mos_audio_status_t st;
    int i;
    for (i = 0; i < 20; ++i) {
        mos_audio_status(&st);
        if (st.ready) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    ESP_LOGI("mos.audio.selftest", "ready=%d mode=%d version=%s sd=%d", st.ready, st.chip_mode,
             st.chip_version, mos_hal_sd_ready());
    if (MOS_AUDIO_SELFTEST_ROUTE != MOS_AUDIO_CHIP_ROUTE_LOCAL) {
        mos_audio_route(MOS_AUDIO_SELFTEST_ROUTE);
        vTaskDelay(pdMS_TO_TICKS(3000));
    }
    mos_audio_status(&st);
    const bool saved = st.music_rate;

    selftest_phase("voice16k", false);
    selftest_phase("music44k", true);

    mos_audio_music_rate(saved);
    mos_audio_status(&st);
    ESP_LOGI("mos.audio.selftest", "done music_restored=%d underruns=%u measured=%u dec_hwm=%u err=%s",
             st.music_rate, (unsigned)st.underruns, (unsigned)st.measured_rate,
             (unsigned)atomic_load(&s_dec_stack_hwm), st.error);
    vTaskDelete(NULL);
}
#endif /* MOS_AUDIO_SELFTEST */

/* ---- production session acceptance diagnostic (P1-03a) -------------------
 * Build with -DMOS_AUDIO_SESSION_AUTOTEST=ON. Off by default. Read-only over
 * an isolated SD directory guarded by an explicit marker; never creates,
 * writes or deletes SD files. Sink is held off (no chip clock/I2S reliance).
 * Isolated SD setup (marker is mandatory; otherwise task logs SKIP):
 *   /sdcard/audio_session_autotest/ALLOW       (any content)
 *   /sdcard/audio_session_autotest/fixture.mp3 (copy host_test/fixtures/tone16k.mp3)
 *   /sdcard/audio_session_autotest/corrupt.mp3 (any non-MP3 bytes)
 * Expected success log: "mos.audio.session_autotest: PASS ...".
 */
#ifdef MOS_AUDIO_SESSION_AUTOTEST
#ifndef MOS_AUDIO_SESSION_AUTOTEST_DIR
#define MOS_AUDIO_SESSION_AUTOTEST_DIR "/sdcard/audio_session_autotest"
#endif

static unsigned autotest_checks;
static unsigned autotest_failures;
static bool autotest_seen_playing;

static bool autotest_wait_decoder_waiting(uint32_t timeout_ms) {
    const uint32_t start = (uint32_t)(esp_timer_get_time() / 1000);
    for (;;) {
        if (atomic_load(&s_autotest_decoder_waiting)) return true;
        if ((uint32_t)(esp_timer_get_time() / 1000) - start >= timeout_ms) return false;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

#define AT_CHECK(cond, name)                                                   \
    do {                                                                       \
        ++autotest_checks;                                                     \
        if (!(cond)) {                                                         \
            ++autotest_failures;                                               \
            ESP_LOGE("mos.audio.session_autotest", "FAIL check=%s line=%d",    \
                     (name), __LINE__);                                        \
        }                                                                      \
    } while (0)

static bool autotest_wait_state(uint32_t want_state, uint32_t timeout_ms,
                                mos_audio_session_t* out) {
    const uint32_t start = (uint32_t)(esp_timer_get_time() / 1000);
    for (;;) {
        mos_audio_session_t snap;
        memset(&snap, 0, sizeof(snap));
        snap.struct_size = (uint32_t)sizeof(snap);
        snap.version = MOS_AUDIO_SESSION_VERSION;
        if (mos_audio_session_get(&snap, (uint32_t)sizeof(snap)) == MOS_OK) {
            if (snap.state == MOS_AUDIO_PLAYBACK_PLAYING) {
                autotest_seen_playing = true;
            }
            if (out != NULL) {
                *out = snap;
            }
            if (snap.state == want_state) {
                return true;
            }
        }
        if ((uint32_t)(esp_timer_get_time() / 1000) - start >= timeout_ms) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

static void autotest_session_poll(mos_audio_session_t* out) {
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->version = MOS_AUDIO_SESSION_VERSION;
    (void)mos_audio_session_get(out, (uint32_t)sizeof(*out));
}

static void session_autotest_task(void* arg) {
    (void)arg;
    char marker[160], fixture[160], corrupt[160], missing[160];
    snprintf(marker, sizeof(marker), "%s/ALLOW", MOS_AUDIO_SESSION_AUTOTEST_DIR);
    snprintf(fixture, sizeof(fixture), "%s/fixture.mp3", MOS_AUDIO_SESSION_AUTOTEST_DIR);
    snprintf(corrupt, sizeof(corrupt), "%s/corrupt.mp3", MOS_AUDIO_SESSION_AUTOTEST_DIR);
    snprintf(missing, sizeof(missing), "%s/missing.mp3", MOS_AUDIO_SESSION_AUTOTEST_DIR);

    for (int i = 0; i < 100; ++i) {
        if (s_inited && mos_hal_sd_ready()) break;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (!s_inited || !mos_hal_sd_ready() || access(marker, 0) != 0) {
        ESP_LOGW("mos.audio.session_autotest", "SKIP marker/sd unavailable marker=%s sd=%d",
                 marker, mos_hal_sd_ready());
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI("mos.audio.session_autotest", "start dir=%s marker=ok",
             MOS_AUDIO_SESSION_AUTOTEST_DIR);

    atomic_store(&s_autotest_no_sink, true);   /* no I2S/chip-clock reliance */
    atomic_store(&s_autotest_hold_decode, true);
    mos_audio_session_t snap;

    /* 1. Real fixture MP3: deterministic STARTING before decoder acknowledge,
     *    then observed PLAYING and interruption pause/resume arbitration. */
    AT_CHECK(mos_audio_session_play(MOS_AUDIO_SOURCE_MUSIC, fixture, "Fixture") == MOS_AUDIO_OK,
             "play fixture");
    autotest_session_poll(&snap);
    AT_CHECK(snap.source == MOS_AUDIO_SOURCE_MUSIC &&
                 snap.state == MOS_AUDIO_PLAYBACK_STARTING && snap.error[0] == '\0',
             "observed STARTING before decoder ack");
    AT_CHECK(strcmp(snap.title, "Fixture") == 0, "owned title");
    atomic_store(&s_autotest_hold_decode, false);
    AT_CHECK(autotest_wait_state(MOS_AUDIO_PLAYBACK_PLAYING, 5000, &snap),
             "fixture decoder ack PLAYING");
    AT_CHECK(snap.source == MOS_AUDIO_SOURCE_MUSIC && snap.duration_ms > 0,
             "fixture observed duration");

    AT_CHECK(mos_audio_session_interrupt(MOS_AUDIO_INTERRUPT_CALL, true) == MOS_AUDIO_OK,
             "call begin");
    autotest_session_poll(&snap);
    AT_CHECK(snap.state == MOS_AUDIO_PLAYBACK_PAUSED &&
                 snap.interruptions == MOS_AUDIO_INTERRUPT_CALL,
             "call interruption PAUSED");
    AT_CHECK(mos_audio_session_resume() == MOS_AUDIO_EBUSY, "resume busy in call");
    AT_CHECK(mos_audio_session_interrupt(MOS_AUDIO_INTERRUPT_CALL, false) == MOS_AUDIO_OK,
             "call end");
    AT_CHECK(autotest_wait_state(MOS_AUDIO_PLAYBACK_PLAYING, 1000, &snap),
             "call end resume");

    /* 2. Book replaces Music and remembers it; restore brings Music back. */
    atomic_store(&s_autotest_hold_decode, true);
    AT_CHECK(mos_audio_session_play(MOS_AUDIO_SOURCE_BOOK, fixture, "Chapter") == MOS_AUDIO_OK,
             "play book fixture");
    autotest_session_poll(&snap);
    AT_CHECK(snap.source == MOS_AUDIO_SOURCE_BOOK &&
                 snap.state == MOS_AUDIO_PLAYBACK_STARTING &&
                 (snap.flags & MOS_AUDIO_SESSION_FLAG_MUSIC_REMEMBERED) != 0,
             "book STARTING remembers Music");
    atomic_store(&s_autotest_hold_decode, false);
    AT_CHECK(autotest_wait_state(MOS_AUDIO_PLAYBACK_PLAYING, 5000, &snap),
             "book decoder ack PLAYING");
    atomic_store(&s_autotest_hold_decode, true);
    AT_CHECK(mos_audio_session_restore_music() == MOS_AUDIO_OK, "restore remembered Music");
    autotest_session_poll(&snap);
    AT_CHECK(snap.source == MOS_AUDIO_SOURCE_MUSIC &&
                 snap.state == MOS_AUDIO_PLAYBACK_STARTING &&
                 strcmp(snap.title, "Fixture") == 0 &&
                 (snap.flags & MOS_AUDIO_SESSION_FLAG_MUSIC_REMEMBERED) == 0,
             "restore STARTING metadata");
    atomic_store(&s_autotest_hold_decode, false);
    AT_CHECK(autotest_wait_state(MOS_AUDIO_PLAYBACK_PLAYING, 5000, &snap),
             "restore decoder ack PLAYING");
    AT_CHECK(mos_audio_session_stop() == MOS_AUDIO_OK, "stop active fixture");
    autotest_session_poll(&snap);
    AT_CHECK(snap.source == MOS_AUDIO_SOURCE_NONE &&
                 snap.state == MOS_AUDIO_PLAYBACK_IDLE,
             "stop observed IDLE");

    /* 3. Corrupt file: observed ERROR with useful metadata/text. */
    atomic_store(&s_autotest_hold_decode, true);
    AT_CHECK(mos_audio_session_play(MOS_AUDIO_SOURCE_BOOK, corrupt, "Corrupt") == MOS_AUDIO_OK,
             "play corrupt fixture");
    AT_CHECK(autotest_wait_decoder_waiting(1000), "corrupt decoder reached open gate");
    autotest_session_poll(&snap);
    AT_CHECK(snap.state == MOS_AUDIO_PLAYBACK_STARTING, "corrupt STARTING");
    autotest_seen_playing = false;
    atomic_store(&s_autotest_hold_decode, false);
    AT_CHECK(autotest_wait_state(MOS_AUDIO_PLAYBACK_ERROR, 5000, &snap), "corrupt ERROR");
    autotest_session_poll(&snap);
    AT_CHECK(!autotest_seen_playing && snap.source == MOS_AUDIO_SOURCE_BOOK &&
                 strcmp(snap.title, "Corrupt") == 0 && snap.error[0] != '\0',
             "corrupt ERROR metadata/text");
    ESP_LOGI("mos.audio.session_autotest", "corrupt error=\"%s\"", snap.error);
    AT_CHECK(mos_audio_session_pause() == MOS_AUDIO_EIO, "pause on ERROR returns EIO");
    AT_CHECK(mos_audio_session_stop() == MOS_AUDIO_OK, "stop corrupt error");
    autotest_session_poll(&snap);
    AT_CHECK(snap.state == MOS_AUDIO_PLAYBACK_IDLE, "error cleared by stop");

    /* 4. Rapid replacement while old open is in flight: stale success must not
     *    apply; new corrupt generation surfaces ERROR. */
    atomic_store(&s_autotest_hold_decode, true);
    AT_CHECK(mos_audio_session_play(MOS_AUDIO_SOURCE_MUSIC, fixture, "Old") == MOS_AUDIO_OK,
             "rapid old fixture");
    AT_CHECK(autotest_wait_decoder_waiting(1000), "old fixture open in flight");
    AT_CHECK(mos_audio_session_play(MOS_AUDIO_SOURCE_BOOK, corrupt, "New Corrupt") == MOS_AUDIO_OK,
             "rapid replace corrupt");
    autotest_session_poll(&snap);
    AT_CHECK(snap.source == MOS_AUDIO_SOURCE_BOOK &&
                 snap.state == MOS_AUDIO_PLAYBACK_STARTING &&
                 strcmp(snap.title, "New Corrupt") == 0,
             "rapid replace STARTING new metadata");
    autotest_seen_playing = false;
    atomic_store(&s_autotest_hold_decode, false);
    AT_CHECK(autotest_wait_state(MOS_AUDIO_PLAYBACK_ERROR, 5000, &snap),
             "rapid replace eventual ERROR");
    AT_CHECK(!autotest_seen_playing && snap.source == MOS_AUDIO_SOURCE_BOOK &&
                 snap.error[0] != '\0',
             "rapid replace stale fixture suppressed, new ERROR kept");
    AT_CHECK(mos_audio_session_stop() == MOS_AUDIO_OK, "stop rapid replace");

    /* 5. Rapid stop while open is in flight: stale open must stay suppressed. */
    atomic_store(&s_autotest_hold_decode, true);
    AT_CHECK(mos_audio_session_play(MOS_AUDIO_SOURCE_MUSIC, fixture, "Stopped") == MOS_AUDIO_OK,
             "rapid stop fixture");
    AT_CHECK(autotest_wait_decoder_waiting(1000), "stop fixture open in flight");
    autotest_session_poll(&snap);
    AT_CHECK(snap.state == MOS_AUDIO_PLAYBACK_STARTING, "rapid stop STARTING");
    AT_CHECK(mos_audio_session_stop() == MOS_AUDIO_OK, "rapid stop");
    autotest_seen_playing = false;
    atomic_store(&s_autotest_hold_decode, false);
    vTaskDelay(pdMS_TO_TICKS(300));
    autotest_session_poll(&snap);
    AT_CHECK(!autotest_seen_playing && snap.source == MOS_AUDIO_SOURCE_NONE &&
                 snap.state == MOS_AUDIO_PLAYBACK_IDLE && snap.error[0] == '\0',
             "rapid stop stale open suppressed");

    /* 6. Missing file validation fails without mutating preserved idle state. */
    const uint32_t rev_before = snap.revision;
    AT_CHECK(mos_audio_session_play(MOS_AUDIO_SOURCE_MUSIC, missing, "Missing") ==
                 MOS_AUDIO_ENOENT,
             "missing file ENOENT");
    autotest_session_poll(&snap);
    AT_CHECK(snap.source == MOS_AUDIO_SOURCE_NONE &&
                 snap.state == MOS_AUDIO_PLAYBACK_IDLE &&
                 snap.revision == rev_before && snap.error[0] == '\0',
             "missing file preserved state/revision");

    /* 7. Voice/WAV (P1-04): source VOICE opens the canonical WAV reader. The
     *    MP3 fixture is not a WAV, so the accepted request must surface
     *    observed ERROR with text (never PLAYING); next/prev stay unsupported. */
    atomic_store(&s_autotest_hold_decode, true);
    AT_CHECK(mos_audio_session_play(MOS_AUDIO_SOURCE_VOICE, fixture, "Voice") == MOS_AUDIO_OK,
             "Voice WAV request accepted");
    AT_CHECK(autotest_wait_decoder_waiting(1000), "Voice decoder reached open gate");
    autotest_session_poll(&snap);
    AT_CHECK(snap.source == MOS_AUDIO_SOURCE_VOICE &&
                 snap.state == MOS_AUDIO_PLAYBACK_STARTING,
             "Voice STARTING before WAV open");
    autotest_seen_playing = false;
    atomic_store(&s_autotest_hold_decode, false);
    AT_CHECK(autotest_wait_state(MOS_AUDIO_PLAYBACK_ERROR, 5000, &snap),
             "malformed Voice WAV ERROR");
    AT_CHECK(!autotest_seen_playing && snap.source == MOS_AUDIO_SOURCE_VOICE &&
                 snap.error[0] != '\0',
             "malformed Voice WAV ERROR metadata/text");
    ESP_LOGI("mos.audio.session_autotest", "voice wav error=\"%s\"", snap.error);
    AT_CHECK(mos_audio_session_stop() == MOS_AUDIO_OK, "stop Voice error");
    AT_CHECK(mos_audio_session_next() == MOS_AUDIO_EUNSUPPORTED &&
                 mos_audio_session_prev() == MOS_AUDIO_EUNSUPPORTED,
             "next/prev unsupported");
    autotest_session_poll(&snap);
    AT_CHECK(snap.next_request == 0 && snap.prev_request == 0,
             "reserved counters untouched");

    atomic_store(&s_autotest_no_sink, false);
    atomic_store(&s_autotest_hold_decode, false);
    if (autotest_failures == 0) {
        ESP_LOGI("mos.audio.session_autotest",
                 "PASS checks=%u dec_hwm=%u fixture=%s corrupt=%s", autotest_checks,
                 (unsigned)atomic_load(&s_dec_stack_hwm), fixture, corrupt);
    } else {
        ESP_LOGE("mos.audio.session_autotest", "FAIL checks=%u failures=%u dec_hwm=%u",
                 autotest_checks, autotest_failures, (unsigned)atomic_load(&s_dec_stack_hwm));
    }
    vTaskDelete(NULL);
}
#endif /* MOS_AUDIO_SESSION_AUTOTEST */
