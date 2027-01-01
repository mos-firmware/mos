/* I2S slave transport for the BLE audio chip.
 *
 * Ported from the vendor's BTAudioCodec (main/boards/common/audio/bluetooth/
 * bt_audio_codec.cc): the chip is the clock master, the host is a 16 kHz stereo
 * 32-bit-slot slave, playback feeds both slots from mono, capture shifts 32-bit
 * values right by 12 and clips to int16. Do not add MCLK or a clock divider:
 * BCLK/WS come from the chip.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Creates and enables TX (and RX, disabled until first capture) at 16 kHz.
 * Idempotent. */
int mos_audio_i2s_open(void);

/* Same, at an explicit rate: 16000 (voice/local), 44100 or 48000 (music).
 * In slave mode the chip drives BCLK/WS; the configured rate is the driver's
 * declaration of the bus and does not change what the chip actually clocks.
 * Reopens the channels if a different rate is already active. */
int mos_audio_i2s_open_rate(int rate);

/* Configured rate of the open channels, 0 when closed. */
int mos_audio_i2s_rate(void);

/* Disables and deletes both channels, releasing the bus and the DMA memory. */
void mos_audio_i2s_close(void);

bool mos_audio_i2s_ready(void);

/* Mono 16-bit PCM -> both 32-bit slots with the vendor's square-law host gain.
 * samples <= MOS_AUDIO_I2S_MAX_WRITE. Returns samples written or < 0. */
int mos_audio_i2s_write(const int16_t* mono, int samples, int volume);

/* Mic: captures stereo slots, keeps the mic slot, applies >>12 and clip.
 * Blocking up to timeout_ms. Returns mono samples or a negative code. */
int mos_audio_i2s_read_mic(int16_t* out, int samples, int timeout_ms);

#define MOS_AUDIO_I2S_MAX_WRITE 1024
#define MOS_AUDIO_I2S_MAX_MIC 1600

#ifdef __cplusplus
}
#endif
