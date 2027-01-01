# Wi-Fi, the display and memory

Read this before changing the Wi-Fi, memory or optimization settings in `os/sdkconfig.470`. They depend on
each other, and the wrong mix leaves a grey screen. Measured on one device on 2026-12-19 and 2026-12-20.

## The problem

With ESP-IDF's default Wi-Fi settings, refreshes failed with `epd_lcd stream fault reason=4` and left a grey
screen with lines. Calling `esp_wifi_init()` was enough, even with the radio never started. With Wi-Fi up, the
recovery refresh failed too.

The display driver must be fed on time. The log value `eof_gap_max` is the longest wait, in microseconds. Good
runs stayed between 149 and 254; failed refreshes measured 268 to 323. Treat that as a guide, not an exact limit.

## What we tried

| change | result |
|---|---|
| ESP-IDF default Wi-Fi settings | 9 of 9 refreshes failed |
| Wi-Fi power save off, nothing else | 7 of 7 failed |
| Stock Wi-Fi buffer counts, 64 KB internal reserve, Wi-Fi code out of internal RAM | display works, but memory errors and severe button lag in use |
| Same, with a 32 KB reserve | display works, apps slow to open, one failed allocation |
| Same, plus allocations over 64 bytes in PSRAM and Wi-Fi code back in internal RAM | display works, apps open in about 1 s, no failed allocations |
| Same, plus partial refreshes for screen changes | return to Home in about 640 ms instead of 1090 ms |
| Same, plus `-O2` | return to Home in about 555 ms |
| Same, plus static data and Wi-Fi data in PSRAM | free internal RAM after start rises from about 55 KB to 138 KB |

The last row is today's default. The final step was only measured idle, and the device still runs out of
memory in everyday use (see [KNOWN-ISSUES.md](KNOWN-ISSUES.md)).

## What was ruled out

- **CPU clock:** it stayed at 320 MHz through every refresh.
- **Wi-Fi interrupts on the display's core:** they run on core 0, the display on core 1.
- **Power save:** turning it off did not help.

The exact cause is not proven. The Wi-Fi driver's use of memory is the best lead, because only those settings
made a difference.

## If you change these settings

1. Change one thing at a time, in a new build folder.
2. Keep `MOS_EPD_IRQ_DIAG` on. It logs free memory, failed allocations and `eof_gap_max` for each refresh.
3. Test with Wi-Fi connected **and** in use: open and close several apps. An idle test passed on settings that
   failed within minutes of real use.
4. Put the numbers from before and after in your pull request.

`MOS_EPD_IRQ_CONTAIN` and `MOS_WIFI_PS_NONE` are left over from these experiments and are off by default.
