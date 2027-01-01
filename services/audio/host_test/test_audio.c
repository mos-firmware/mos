/* Host test for the audio service's off-device logic: the AT reply parser and
 * the MP3 streaming/seeking reader (real minimp3, real files).
 *
 * Not covered here (needs the device): UART wiring, I2S slave timing, the
 * chip's mode acknowledgements, SD read timing.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "mos_audio.h"
#include "mos_audio_at_parse.h"
#include "mos_audio_mp3.h"

static int failures;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
            ++failures;                                                   \
        }                                                                 \
    } while (0)

#define CHECK_EQ_INT(a, b)                                                          \
    do {                                                                            \
        const long _a = (long)(a);                                                  \
        const long _b = (long)(b);                                                  \
        if (_a != _b) {                                                             \
            printf("FAIL %s:%d: %s=%ld != %s=%ld\n", __FILE__, __LINE__, #a, _a, #b, _b); \
            ++failures;                                                             \
        }                                                                           \
    } while (0)

static void feed(mos_at_state_t* st, const char* text) {
    mos_at_parse_feed(st, (const uint8_t*)text, strlen(text));
}

/* ---- parser --------------------------------------------------------------- */

static void test_parser(void) {
    mos_at_state_t st;
    mos_at_parse_init(&st);

    /* A chunk is not a message boundary: split in the middle of the command. */
    feed(&st, "SET MO");
    CHECK_EQ_INT(st.mode, 0);
    feed(&st, "DE 1\r");
    CHECK_EQ_INT(st.mode, 1);
    CHECK_EQ_INT(st.ack_gen, 1);
    feed(&st, "\n"); /* the LF of CRLF is an empty line */
    CHECK_EQ_INT(st.ack_gen, 1);

    /* CR-only replies (HID path) and mode 2. */
    feed(&st, "SET MODE 2\r");
    CHECK_EQ_INT(st.mode, 2);
    CHECK_EQ_INT(st.ack_gen, 2);

    /* Trailing text after the mode is accepted, leading spaces are noise. */
    feed(&st, "  SET MODE 3   \r\n");
    CHECK_EQ_INT(st.mode, 3);

    /* Version: valid characters only, "V" required, too-short rejected. */
    feed(&st, "AT+GVER=V1.08\r\n");
    CHECK(strcmp(st.version, "V1.08") == 0);
    const unsigned vgen = st.version_gen;
    feed(&st, "AT+GVER=V1.0$\r\n");
    CHECK_EQ_INT(st.version_gen, vgen);
    feed(&st, "AT+GVER=1.08\r\n");
    CHECK_EQ_INT(st.version_gen, vgen);

    /* Name: the rename echo must not become the name. */
    feed(&st, "AT+LOCAL_NAME=AT+SLBN=FOO\r\n");
    CHECK(st.name[0] == '\0');
    feed(&st, "AT+LOCAL_NAME=METALIO-E-INK4-PLUS\r\n");
    CHECK(strcmp(st.name, "METALIO-E-INK4-PLUS") == 0);

    /* Reconnect report names the headset. */
    feed(&st, "RECONNECT WH-1000XM4\r\n");
    CHECK(st.connected);
    CHECK(strcmp(st.device, "WH-1000XM4") == 0);

    /* Discovery line: 12 hex digits then the name, not a connection. */
    mos_at_state_t st2;
    mos_at_parse_init(&st2);
    feed(&st2, "AT+BT:363154329632ble_chip_CY\r\n");
    CHECK(st2.device[0] == '\0'); /* found is not connected */
    CHECK(!st2.connected);
    feed(&st2, "INQUIRING START\r\n");
    CHECK(st2.inquiring);
    feed(&st2, "INQ COMPLETE\r\n");
    CHECK(!st2.inquiring);
    feed(&st2, "CONNECT SUCCESS\r\n");
    CHECK(st2.connected);

    /* Errors. */
    feed(&st2, "ERROR\r\n");
    CHECK(st2.error);
    const unsigned egen = st2.error_gen;
    mos_at_clear_error(&st2);
    CHECK(!st2.error);
    feed(&st2, "FAIL\r\n");
    CHECK(st2.error_gen != egen);

    /* Over-long line resync: the next complete line is still parsed. */
    mos_at_state_t st3;
    mos_at_parse_init(&st3);
    char noise[300];
    memset(noise, 'A', sizeof(noise));
    mos_at_parse_feed(&st3, (const uint8_t*)noise, sizeof(noise));
    feed(&st3, "\r\nSET MODE 5\r\n");
    CHECK_EQ_INT(st3.mode, 5);

    /* Byte-at-a-time feed ends in the same state as one chunk. */
    mos_at_state_t a, b;
    mos_at_parse_init(&a);
    mos_at_parse_init(&b);
    const char* stream = "AT+GVER=V1.09\r\nSET MODE 2\r\nRECONNECT Buds\r\n";
    feed(&a, stream);
    for (size_t i = 0; i < strlen(stream); ++i) {
        mos_at_parse_feed(&b, (const uint8_t*)stream + i, 1);
    }
    CHECK_EQ_INT(a.mode, b.mode);
    CHECK(strcmp(a.version, b.version) == 0);
    CHECK(strcmp(a.device, b.device) == 0);
    CHECK_EQ_INT(a.connected, b.connected);
}

static void test_bt_discovery(void) {
    static mos_at_found_t found[2];
    mos_at_state_t st;
    mos_at_parse_init(&st);
    st.found = found;
    st.found_cap = 2;

    CHECK(mos_at_address_valid("363154329632"));
    CHECK(!mos_at_address_valid("36315432963"));
    CHECK(!mos_at_address_valid("3631543296321"));
    CHECK(!mos_at_address_valid("36315432963\r"));
    CHECK(!mos_at_address_valid(NULL));

    feed(&st, "RECONNECT Old Buds\r\n");
    mos_at_scan_begin(&st);
    feed(&st, "INQUIRING START\r\nAT+BT:363154329632\r\nAT+BT:AABBCCDDEEFFDesk Speaker \r\n");
    CHECK(st.inquiring);
    CHECK_EQ_INT(st.found_count, 2);
    CHECK(found[0].name[0] == '\0');
    CHECK(strcmp(found[1].name, "Desk Speaker") == 0);
    CHECK(strcmp(st.device, "Old Buds") == 0); /* scan leaves the headset name */

    /* A repeat fills in the name; a third device does not overflow the list. */
    feed(&st, "AT+BT:363154329632Buds\r\nAT+BT:112233445566Extra\r\nAT+BT:11223Z445566Bad\r\n");
    CHECK_EQ_INT(st.found_count, 2);
    CHECK(strcmp(found[0].name, "Buds") == 0);
    feed(&st, "INQ COMPLETE\r\n");
    CHECK(!st.inquiring && !st.scan_failed);

    mos_at_connect_begin(&st, "363154329632");
    feed(&st, "CONNECTING\r\n");
    CHECK_EQ_INT(st.connect, MOS_AT_CONNECT_PENDING);
    CHECK(strcmp(st.device, "Old Buds") == 0);
    feed(&st, "CONNECT SUCCESS\r\n");
    CHECK_EQ_INT(st.connect, MOS_AT_CONNECT_OK);
    CHECK(st.connected);
    CHECK(strcmp(st.device, "Buds") == 0);

    mos_at_connect_begin(&st, "AABBCCDDEEFF");
    feed(&st, "CONNECT TIMEOUT\r\n");
    CHECK_EQ_INT(st.connect, MOS_AT_CONNECT_FAILED);
    CHECK(strcmp(st.device, "Buds") == 0);

    /* A new scan clears old results; errors and mode changes end it. */
    mos_at_scan_begin(&st);
    CHECK_EQ_INT(st.found_count, 0);
    CHECK_EQ_INT(st.connect, MOS_AT_CONNECT_IDLE);
    feed(&st, "ERROR\r\n");
    CHECK(!st.inquiring && st.scan_failed);
    mos_at_scan_begin(&st);
    CHECK(!st.scan_failed);
    feed(&st, "SET MODE 1\r\n");
    CHECK(!st.inquiring && st.scan_failed);

    /* The same mode again keeps the link; another mode drops it. */
    feed(&st, "SET MODE 2\r\nRECONNECT Buds\r\nSET MODE 2\r\n");
    CHECK(st.connected);
    feed(&st, "SET MODE 1\r\n");
    CHECK(!st.connected);

    /* Without a list the lines are harmless. */
    mos_at_state_t bare;
    mos_at_parse_init(&bare);
    feed(&bare, "AT+BT:363154329632Buds\r\n");
    CHECK_EQ_INT(bare.found_count, 0);
}

/* ---- MP3 ------------------------------------------------------------------ */

static void test_mp3_16k(void) {
    mos_mp3_t* m = mos_mp3_open("fixtures/tone16k.mp3");
    CHECK(m != NULL);
    if (m == NULL) {
        return;
    }
    mos_mp3_info_t info;
    CHECK_EQ_INT(mos_mp3_get_info(m, &info), MOS_AUDIO_OK);
    CHECK_EQ_INT(info.sample_rate, 16000);
    CHECK_EQ_INT(info.channels, 1);
    CHECK_EQ_INT(info.bitrate_kbps, 32);
    CHECK(info.duration_ms > 2900 && info.duration_ms < 3400);

    static int16_t buf[2304];
    int total = 0;
    double energy = 0;
    int energy_n = 0;
    for (;;) {
        const int n = mos_mp3_next(m, buf, 2304);
        CHECK(n >= 0);
        if (n <= 0) {
            break;
        }
        for (int i = 0; i < n && energy_n < 8000; ++i) {
            energy += (double)buf[i] * buf[i];
            ++energy_n;
        }
        total += n;
    }
    /* 3 s at 16 kHz, within one MP3 frame. */
    CHECK(total > 46000 && total < 50000);
    const double rms = energy_n > 0 ? sqrt(energy / energy_n) : 0;
    CHECK(rms > 500); /* the fixture is a 1 kHz tone, not silence */
    CHECK_EQ_INT(mos_mp3_at_end(m), 1);
    CHECK(mos_mp3_position_ms(m) > 2900 && mos_mp3_position_ms(m) < 3400);
    CHECK(mos_mp3_byte_offset(m) > 10000);

    /* Seek by time maps to a byte offset; the position follows it. */
    CHECK_EQ_INT(mos_mp3_seek_ms(m, 1500), MOS_AUDIO_OK);
    const uint32_t pos = mos_mp3_position_ms(m);
    CHECK(pos >= 1400 && pos <= 1650);
    const uint64_t base = mos_mp3_byte_offset(m);
    CHECK(base > 4000 && base < 8000);
    int after = 0;
    for (;;) {
        const int n = mos_mp3_next(m, buf, 2304);
        if (n <= 0) {
            break;
        }
        after += n;
    }
    /* 1.5 s of material remains. */
    CHECK(after > 22000 && after < 26000);
    CHECK_EQ_INT(mos_mp3_at_end(m), 1);

    /* Back to the beginning is exact. */
    CHECK_EQ_INT(mos_mp3_seek_ms(m, 0), MOS_AUDIO_OK);
    CHECK_EQ_INT(mos_mp3_position_ms(m), 0);
    CHECK(mos_mp3_byte_offset(m) < 200);
    CHECK(mos_mp3_next(m, buf, 2304) > 0);

    /* A seek past the end clamps; playback reports EOF, not garbage. */
    CHECK_EQ_INT(mos_mp3_seek_ms(m, 60000), MOS_AUDIO_OK);
    int tail = mos_mp3_next(m, buf, 2304);
    CHECK(tail >= 0);

    mos_mp3_close(m);
}

static void test_mp3_44k(void) {
    mos_mp3_t* m = mos_mp3_open("fixtures/tone44k.mp3");
    CHECK(m != NULL);
    if (m == NULL) {
        return;
    }
    mos_mp3_info_t info;
    CHECK_EQ_INT(mos_mp3_get_info(m, &info), MOS_AUDIO_OK);
    CHECK_EQ_INT(info.sample_rate, 44100);
    CHECK_EQ_INT(info.channels, 2);
    CHECK(info.duration_ms > 1900 && info.duration_ms < 2300);

    static int16_t buf[2304];
    int total = 0;
    for (;;) {
        const int n = mos_mp3_next(m, buf, 2304);
        CHECK(n >= 0);
        if (n <= 0) {
            break;
        }
        total += n;
    }
    /* 2 s at 44.1 kHz downsampled to 16 kHz. */
    CHECK(total > 30000 && total < 34000);

    /* Mid-file seek on a 44.1 kHz stereo file: byte math + resampler reset. */
    CHECK_EQ_INT(mos_mp3_seek_ms(m, 1000), MOS_AUDIO_OK);
    CHECK(mos_mp3_position_ms(m) >= 900 && mos_mp3_position_ms(m) <= 1150);
    const int n = mos_mp3_next(m, buf, 2304);
    CHECK(n > 0);
    mos_mp3_close(m);
}

static void test_mp3_errors(void) {
    CHECK(mos_mp3_open("fixtures/does-not-exist.mp3") == NULL);
    CHECK(mos_mp3_open(NULL) == NULL);
    mos_mp3_t* m = mos_mp3_open("fixtures/tone16k.mp3");
    CHECK(m != NULL);
    if (m != NULL) {
        CHECK_EQ_INT(mos_mp3_next(m, NULL, 1024), MOS_AUDIO_EINVAL);
        /* Any output size is legal: frames are decoded into an internal buffer
         * and handed out in pieces. */
        int16_t short_output[64];
        CHECK_EQ_INT(mos_mp3_next(m, short_output, 64), 64);
        mos_mp3_close(m);
    }
    mos_mp3_close(NULL); /* must not crash */
}

/* Music-rate path: native output at the file's rate (no resampling). */
static void test_mp3_native(void) {
    mos_mp3_t* m = mos_mp3_open("fixtures/tone44k.mp3");
    CHECK(m != NULL);
    if (m == NULL) {
        return;
    }
    CHECK_EQ_INT(mos_mp3_output_rate(m), 16000); /* default: resample to voice */
    CHECK_EQ_INT(mos_mp3_set_output_rate(m, 44100), MOS_AUDIO_OK);
    CHECK_EQ_INT(mos_mp3_output_rate(m), 44100);
    /* A rate that is neither 16 kHz nor the source rate is refused, so the
     * service can fall back to 16 kHz instead of emitting the wrong speed. */
    CHECK_EQ_INT(mos_mp3_set_output_rate(m, 48000), MOS_AUDIO_EUNSUPPORTED);

    static int16_t buf[2304];
    int total = 0;
    for (;;) {
        const int n = mos_mp3_next(m, buf, 2304);
        CHECK(n >= 0);
        if (n <= 0) {
            break;
        }
        total += n;
    }
    /* 2 s at 44.1 kHz, plus encoder padding. */
    CHECK(total > 86000 && total < 92000);
    CHECK(mos_mp3_position_ms(m) > 1900 && mos_mp3_position_ms(m) < 2200);

    /* Seek and native decode: one second of material. */
    CHECK_EQ_INT(mos_mp3_seek_ms(m, 1000), MOS_AUDIO_OK);
    CHECK(mos_mp3_position_ms(m) >= 900 && mos_mp3_position_ms(m) <= 1150);
    int after = 0;
    for (;;) {
        const int n = mos_mp3_next(m, buf, 2304);
        if (n <= 0) {
            break;
        }
        after += n;
    }
    /* ~1 s remains; a byte seek lands on a frame boundary and the first frames
     * after a reservoir jump may not decode, so allow ~100 ms of slack. */
    CHECK(after > 38000 && after < 47000);
    CHECK(mos_mp3_position_ms(m) > 1800 && mos_mp3_position_ms(m) < 2200);
    mos_mp3_close(m);

    /* A 16 kHz source at native is the same stream as the voice path. */
    mos_mp3_t* v = mos_mp3_open("fixtures/tone16k.mp3");
    CHECK(v != NULL);
    if (v != NULL) {
        CHECK_EQ_INT(mos_mp3_set_output_rate(v, 16000), MOS_AUDIO_OK);
        CHECK_EQ_INT(mos_mp3_set_output_rate(v, 44100), MOS_AUDIO_EUNSUPPORTED);
        int count = 0;
        for (;;) {
            const int n = mos_mp3_next(v, buf, 2304);
            if (n <= 0) {
                break;
            }
            count += n;
        }
        CHECK(count > 46000 && count < 50000);
        mos_mp3_close(v);
    }
}

int main(void) {
    test_parser();
    test_bt_discovery();
    test_mp3_16k();
    test_mp3_44k();
    test_mp3_errors();
    test_mp3_native();
    if (failures == 0) {
        printf("audio host test: all checks passed\n");
        return 0;
    }
    printf("audio host test: %d failure(s)\n", failures);
    return 1;
}
