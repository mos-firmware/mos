# `services/audio` — BLE chip audio + local MP3 player (W20)

The device has no audio codec on the ESP32-S31. An external BLE audio chip owns
the speaker, microphone and radio; the host talks to it over **UART1 AT commands**
and feeds it **I2S slave PCM at 16 kHz**. This component is the port of the
vendor's audio stack plus the player the audiobook/TTS/phone work needs.

Protocol reference: `vendor/docs/ble_chip-audio-protocol.en.md`. Public contract:
`os/interfaces/mos_audio.h`.

## Files

| file | role |
|---|---|
| `mos_audio.c` | service: route requests, volume, playback state, status, events, selftest |
| `mos_audio_at.{h,c}` | UART1 115200 8N1, one RX task, command mutex, vendor mode sequences, identity queries, media keys |
| `mos_audio_at_parse.{h,c}` | pure reply parser (CR **and** CRLF, chunk boundaries, echo rejection) — host-tested |
| `mos_audio_i2s.{h,c}` | I2S0 slave, stereo 32-bit slots, 16 kHz; mono→two slots with the vendor square-law gain; capture >>12 + clip |
| `mos_audio_mp3.{h,c}` | minimp3 streaming reader: no full-file scan, byte seek, CBR/VBRI duration, 64-phase/32-tap resampler to 16 kHz — host-tested |
| `third_party/minimp3/` | vendored minimp3 (same copy as `components/minimp3`, MIT/CC0) |
| `host_test/` | `run.sh` + parser/MP3 tests + two generated tone fixtures |

## Threads

```
mos_audio_at     UART1 receive -> parser                      (3 KB, internal)
mos_audio_svc    mode changes, identity, chip poll (1 Hz)     (4 KB, internal)
mos_audio_dec    SD -> minimp3 -> resample -> stream buffer   (8 KB, PSRAM)
mos_audio_sink   stream buffer -> I2S -> amp                  (4 KB, PSRAM)
```

Only the sink touches I2S; only the decoder owns the file. The public API flips
state under one mutex and notifies a task, so no call blocks the UI thread.
The only queue is a 16 KB PSRAM stream buffer (0.5 s at 16 kHz mono).

## Modes (vendor sequences)

| route | sequence |
|---|---|
| `LOCAL` (1) | `AT+RX=2`, wait 700 ms, `AT+MODE=1`, await `SET MODE 1` |
| `BT` (2) | `AT+TX=1`, wait 700 ms, `AT+MODE=2`, await `SET MODE 2` |
| `BT_RECEIVE` (3) | `AT+RX=1`, wait 700 ms, `AT+MODE=3`, await `SET MODE 3` |

One retry, no shared-rail reset (the rails belong to the HAL/power code;
the chip is already powered when the ESP32 boots). Boot applies mode 1 in the
background, as the vendor does.

Volume is a **host-side square-law gain** (vendor `BtAudioCodec::Write`), persisted
as `audio/volume`; the chip's A2DP volume belongs to the headset. `mos_audio_media()`
sends the chip's own `AT+PP/PREV/NEXT/VOLDOWN/VOLUP` (VOLUP is unconfirmed in the
protocol doc).

## Finding and connecting headphones

`mos_audio_bt_scan()`, `mos_audio_bt_connect(address)` and `mos_audio_bt_list()`
drive `AT+INQUIRING` and `AT+CONNECT=<12 hex>` in chip mode 2. Results are polled;
a scan or connect with no closing reply ends after 30 s (our limit, the chip's is
undocumented). Audio devices only: keyboards use the ESP32-S31 radio. The parser
drops non-ASCII bytes, so a device with a fully non-ASCII name has an empty name
and the UI should show its address. Not yet run on the device.

## Music rate (audiobooks)

Off by default. `audio/music_rate=1` (or `-DMOS_AUDIO_MUSIC_RATE_DEFAULT=ON`)
keeps 44.1/48 kHz MP3s at their native rate instead of resampling to 16 kHz, and
puts the I2S bus and the chip (`AT+SAMPLE=<rate>`) at that rate. The voice path
and the microphone stay at 16 kHz. A chip NAK falls back to 16 kHz + resampling
for the rest of the boot.

```c
mos_audio_music_rate(true);              /* persist + re-probe the chip */
bool on = mos_audio_music_rate_enabled();
/* status.output_rate (actual bus) vs status.sample_rate (file);
   status.measured_rate (I2S throughput = real BCLK);
   status.underruns; status.sample_reply (AT+SAMPLE reply text) */
```

## Power

* I2S channels are created on first playback and **deleted after 2 s of silence**
  (`mos_audio_i2s_close`), which releases the DMA buffers and the pins.
* The amplifier (P04) is on only while the sink is writing.
* Light sleep: the I2S slave depends on the chip's BCLK and the DMA engine.
  Both stop in light sleep, so **stop playback before any standby/light-sleep
  transition** (W26 owns the policy). There is no `esp_pm` lock in phase 1; the
  UART can still receive in light sleep if W26 enables UART wakeup, but the
  service does not rely on it.
* The chip's own mode 4 (low power) is not used here: wake needs GPIO20 low for
  700 ms on the **chip**, and a shared-rail reset would also drop the modem.

## Building and testing

Target build (Linux): `~/bin/mos-core-build 470`, or

```sh
cd os && . ~/esp-idf/export.sh && idf.py -B build/w20 -DIDF_TARGET=esp32s31 build
```

Host test (parser + MP3 decode/seek, real minimp3 and real files):

```sh
services/audio/host_test/run.sh      # needs only cc + libm
```

Device evidence hook (compiled out by default):

```sh
idf.py -B build/w20 -DMOS_AUDIO_SELFTEST=ON build
# put a 44.1 kHz stereo MP3 at /sdcard/audio-selftest.mp3, boot, read the log:
#   mos.audio.selftest: [voice16k] ... out=16000 measured=16000 underruns=0
#   mos.audio.selftest: [music44k] chip_reply="OK" ... out=44100 measured=44100
```

## Relations to other parts

* **W1 HAL**: the amp (P04) and the P06 source switch are driven through a weak
  reference to `mos_ioexp_set_output`; a public `mos_hal_audio_*` hook would be
  cleaner (reported).
* **W24 telephony**: the shell call overlay's weak hooks are implemented here —
  `mos_audio_ring_start/stop` (synthesised 440+480 Hz ring through the PCM path),
  `mos_audio_call_mute` (host capture returns silence; the modem must also mute
  its own mic), `mos_audio_call_speaker`, `mos_audio_amp_source(CELLULAR)` +
  `mos_audio_amp(true)` for the call. See `REPORT.md`.
* **W21 audiobook / TTS**: the `mOS` ABI needs thin wrappers over this header;
  see the ABI section of `REPORT.md`.
