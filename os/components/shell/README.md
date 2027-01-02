# Mos shell (W3)

The LVGL UI that owns the screen when no app is in front: bring-up, home,
settings, app switching, dialogs/toasts, and the `ui`/`text`/`canvas` groups of
the app ABI. Design rules: `docs/DESIGN.md` (ink on paper, hairlines, radius 6/10,
type-led, no animation).

## Build

LVGL is declared in `idf_component.yml` (`lvgl/lvgl ==9.5.0`), so the component
manager fetches the same version the vendor tree uses into `os/managed_components`.
The component `REQUIRES lvgl mos_hal services runtime`; nothing else in core needs
to know about LVGL.

```sh
cd os && . ~/esp-idf/export.sh
idf.py -B build/470 -DIDF_TARGET=esp32s31 build
```

## Display path

- One LVGL display, `LV_COLOR_FORMAT_I1`, one full-screen I1 draw buffer in PSRAM
  (palette + bits, `LV_DISPLAY_RENDER_MODE_FULL`).
- `flush_cb` copies rendered bits into `mos_hal_framebuffer()`; the UI task calls
  `mos_hal_flush()` once per rendered frame, and skips the call while
  `mos_hal_panel_busy()` — frames rendered meanwhile stay parked in the HAL
  framebuffer, so repaints coalesce instead of queueing.
- Mode policy: `PARTIAL` for ordinary frames, `FULL` on screen changes and every
  20 partials (ghosting), `FAST`/`CLEAN` only when an app asks via
  `display_refresh()`. `display_refresh` is recorded and applied to the next
  commit, as ABI 2.1 documents.
- Input: `mos_hal_touch_poll()` drives the pointer indev, `mos_hal_key_poll()`
  drives navigation (HOME/BACK/UP/DOWN), `mos_svc_keyboard_poll()` feeds the
  keypad indev. All LVGL calls happen on the single `mos_ui` task; other tasks
  post to the shell queue.

## Home layout (runtime setting)

All three layouts are compiled in. The choice is the persisted setting
`display.home_variant` (int 0/1/2), default **0** on first run:

| value | layout | preview |
|---|---|---|
| 0 (default) | **A** — pure 4-column grid + status line (the phone home) | `preview/home-A-grid.png` |
| 1 | **B** — grid + a "continue reading" card at the top | `preview/home-B-reading-card.png` |
| 2 | **C** — grid + a recent-apps row above the pinned row | `preview/home-C-recent-row.png` |

Change it in **Settings → Home layout**, which cycles the three names ("Grid",
"Reading card", "Recent row"), writes the setting with `mos_svc_settings_set_int`
and rebuilds the home screen immediately (`mos_home_set_variant()`); the app list,
page and pinned row are rebuilt in that same pass. The layout is re-read on every
boot (`mos_home_build()` → `mos_home_variant()`), so the persisted choice is used
on every home build. `-DMOS_HOME_VARIANT=0|1|2` only seeds the first run, when the
setting is still unset.

W34 flipped the default from B to A and added a one-time migration
(`display.home_variant.default_v2`): a value persisted by an earlier build or by
layout testing is replaced with A once, then the normal setting wins.

All variants share: 44 px status line with a hairline, 32 px margins, 80 px tiles,
150 px row pitch, page dots (only when >1 page), and a pinned row of four 80 px
icons above a hairline rule. App labels use the 24 px caption face: at four
columns the 28 px body face makes two long names ("Flashcards" / "Dictionary")
collide at 684 px.

### App artwork (`icon.mosic`)

A tile shows the artwork the app ships, not a keyword glyph, when the package
contains one. `tools/mospkg/mospkg.py pack` converts `icon.png` at pack time —
Python/zlib only, no Pillow — into a 1-bit 80x80 `icon.mosic`:

```
"MOSI"   u16le width   u16le height   rows...
```

Rows are MSB first, `0` = black ink, `1` = white paper (LVGL's I1 convention),
stride `(width + 7) / 8`, no padding past the last byte. The converter handles
the PNGs the apps actually use (1-bit grayscale today, plus gray/palette/RGB
with and without alpha) with all five row filters, downscales by nearest
neighbour and thresholds with a light 4x4 ordered dither. A PNG it cannot
decode only omits `icon.mosic`; `pack` still succeeds and the tile keeps the
glyph.

On the device `shell_icons.c` reads `<apps root>/<id>/icon.mosic` (falling back
to `assets/icon.mosic`, where today's installer puts package assets), expands it
into an `lv_image_dsc_t` (palette + rows, one PSRAM allocation) and caches up to
32 of them, evicting FIFO. There is no PNG decoder and no scaling: the image is
drawn 1:1 inside the 80 px tile, with the tile hairline as a separate frame so
LVGL never has to transform an I1 source. Missing file, bad header, truncated
rows — anything unexpected returns NULL and the tile falls back to
`mos_icon_glyph()` / the initial letter. The cache is dropped when the app list
signature (id + version + size) changes, so a reinstall picks up new art.

Apps installed before this existed have only `icon.png` (the installer keeps
it) and show glyphs. Either reinstall the repacked package, or run
`python tools/mospkg/mospkg.py icons <apps-root>` over the card (USB disk mode)
and restart: it writes `icon.mosic` next to each `icon.png` without touching
the app.

### Empty first run

With no packages installed the grid is an intentional two-tile page, not an empty
card: **Install apps** (opens the install instructions) and **Settings**, followed
by one caption line naming the SD path `/metalio/e-ink/apps`. The pinned row shows
Settings only. See `preview/home-A-empty-state.png`.

The previews come from a host harness (real shell sources + bundled fonts +
LVGL 9.5 + stub HAL/services, `/tmp/mos-preview` on Linux) — not from the device.
`preview/app-icons.png` is the pack-time converter's contact sheet for every
`apps/*/icon.png` at 80x80. The W31 overlays add `preview/overlay-incoming.png`,
`overlay-in-call.png` and `overlay-missed.png` from the same harness (the audio
hooks are stubbed there, so the pause/route/resume calls are visible in its log).

## ABI ui group

Registered with the runtime through `mos_runtime_set_ui_group()` (weak reference;
the shell still boots before the hook exists). Covered: `root`, labels, buttons,
text areas (caret/selection, byte offsets), lists (click payload is
`const int32_t*`), images (I1/L8 copied, RGB565 dithered to L8), canvas
(pixel/line/rect/text/blit/commit, 8-bit surface), dialogs, toast, style/rect/
visibility/enable/clear/destroy/invalidate, focus, font enumeration, text
measure/wrap, `display_refresh`.

Known gaps (reported, not faked): on-screen keyboard (`show_keyboard` is a no-op),
TTF/OTF font loading (no loader yet), and `dialog_*` callbacks arrive on the UI
task only.

## System overlays and call interruption (W31)

An incoming call appears over whatever is in front (home, Settings or an app),
pauses the audiobook, keeps the app suspended, and resumes both when the call
ends. The overlay lives in `shell_overlay.c` on `lv_layer_top()`: above the
screen and therefore above the app container, outside the app ABI. An app has
no handle to it and cannot draw over it or refuse it.

### Public API (`os/interfaces/mos_shell.h`)

| entry | behaviour |
|---|---|
| `mos_shell_overlay_show(kind, name, number)` | show / update an overlay; `NONE` = hide |
| `mos_shell_overlay_hide()` | dismiss: ringing = decline, in call = hang up, restores everything |
| `mos_shell_overlay_kind()` / `_visible()` | snapshot, safe from any task |
| `mos_shell_system_event(kind, payload)` | cellular/telephony events and the test trigger |

Kinds: `INCOMING_CALL` (full-screen answer/decline), `CALL` (in-call bar:
duration, mute, speaker, end), `MISSED_CALL` (compact dismissable notice).
The payload for `CALL_*` and `TEST` is `"name|number"`; a bare value starting
with `+` or a digit is taken as the number.

All entries are thread-safe: off the UI task they post to the shell queue and
the `mos_ui` task does the LVGL work (same rule as every other shell call).

### Policy state machine

```
                 CALL_INCOMING / TEST (idle)
   IDLE ─────────────────────────────────────► RINGING
     ▲                                            │  │
     │  CALL_ENDED / hide / BACK                  │  │ CALL_ANSWERED / Answer
     │  (ringing: decline on the modem)           │  ▼
     ├────────────────────────────────────────────┘ ACTIVE
     │                                               │
     ├───────────── CALL_ENDED / End / hide ─────────┘
     │
     └── ring timeout / CALL_MISSED ──► MISSED_CALL notice (input only BACK)
```

On every transition:

| transition | app | audiobook | audio route | device |
|---|---|---|---|---|
| idle → ringing | `mos_runtime_suspend()` | `mos_audio_pause()` (keeps file + position) | unchanged | keep awake, ring + vibrate |
| ringing → active | stays suspended | stays paused | amp source BT → cellular (P06/ES8311) | duration timer |
| ringing → idle | `mos_runtime_resume()` | `mos_audio_resume()` (saved position) | unchanged | ring stops, missed notice if timed out |
| active → idle | `mos_runtime_resume()` | `mos_audio_resume()` | amp source back to BT | timer stops |

`mos_runtime_suspend()` calls the app's optional `mos_app_pause()`; the app keeps
its memory and resumes with `mos_app_resume()` after the call. HOME, BACK and
touch are captured by the overlay while ringing/in call, so the app cannot be
navigated away from underneath the call. The missed-call notice takes only BACK
(dismiss) and leaves the app usable.

No mixing is the default. "Keep the audiobook playing during a call" is out of
scope and would plug in at `audio_focus_begin()` in `shell_overlay.c` (skip the
pause, still show the overlay, still switch the route on answer).

### Hooks the shell expects (weak; the flow runs without them)

Declared in `shell_internal.h`; the overlay logs and continues when a symbol is
missing, so the whole flow is exercisable before W20/W24 land.

| hook | owner | contract |
|---|---|---|
| `int mos_audio_pause(void)` | W20 (exists) | pause the audiobook, keep file + position; 0 only when something was playing |
| `int mos_audio_resume(void)` | W20 (exists) | resume at the remembered position |
| `int mos_audio_amp_source(int)` | W20 (exists) | `MOS_SHELL_AMP_CELLULAR` = 1 during a call, back to `MOS_SHELL_AMP_BT` = 0 after; mirrors `mos_audio_amp_source_t` |
| `int mos_audio_ring_start(void)` / `void mos_audio_ring_stop(void)` | W20 (requested) | ringtone through the normal speaker path |
| `int mos_audio_call_mute(bool)` / `mos_audio_call_speaker(bool)` | W20 (requested) | in-call toggles (mic mute / loudspeaker) |
| `bool mos_telephony_answer/decline/hangup(void)` | W24 (requested) | AT+ATA / AT+ATH; the modem, not the UI, is the source of truth |
| `void mos_hal_vibrate(uint32_t ms)` | W1/W20 (requested) | non-blocking vibration motor pulse |

The first three are declared weak with the exact W20 signatures, so they bind
automatically when the audio component is in the image; no adapter or header
include is needed (the shell still builds before W20 lands). The rest are
proposed hooks for W20/W24: until they exist the overlay logs and the flow
completes locally.

W24's phase-2 plan calls `mos_shell_system_event()` on `RING`/`+CLIP`,
`CALL_ANSWERED` when `+CLCC` goes active, and `CALL_ENDED`/`CALL_MISSED` on
`NO CARRIER`; the shell is the UI owner, the modem remains the call owner.

### Testability without a SIM

1. **Settings → Test incoming call** (the row at the bottom of the System
   group). It fires `MOS_SHELL_EVENT_TEST`: first tap rings, the Answer button
   goes in call, End hangs up. No telephony hook is needed; the policy, the
   overlay, suspend/resume and the audio-focus calls all run and log.
2. **From a serial/worker path**: `mos_shell_system_event(kind, "Name|Number")`.
   Calling it repeatedly with `MOS_SHELL_EVENT_TEST` walks idle → ringing →
   active → idle.
3. **Boot-time test build** (incoming call 8 s after boot, no input needed):

   ```sh
   idf.py -B build/w31test -DIDF_TARGET=esp32s31 \
          -DCMAKE_C_FLAGS="-DMOS_SHELL_CALL_TEST" build
   ```

4. **Host preview** (real overlay sources, stub HAL): render
   `preview/overlay-incoming.png`, `overlay-in-call.png`,
   `overlay-missed.png` with the `/tmp/mos-preview` harness on Linux; it calls
   the `*_now` UI entry points directly, so no device or SIM is involved.

Expected log lines (device):

```
mos_shell.ovl: audio focus: audiobook paused, position kept   # W20 present + playing
mos_shell.ovl: app suspended (foreground app)
mos_shell.ovl: overlay: incoming call from Test Caller
mos_shell.ovl: call state idle -> ringing
mos_shell.ovl: amp source bt -> cellular (P06/ES8311), rc=0
mos_shell.ovl: call state ringing -> active
mos_shell.ovl: audio focus released; audiobook resumed at the saved position (rc=0)
mos_shell.ovl: amp source restored to 0 (bt chip), rc=0
mos_shell.ovl: app resumed
mos_shell.ovl: call state active -> idle (ended)
```

### Known limits

- `mos_runtime_suspend()` only calls `mos_app_pause()`; it does not stop app
  timers or app tasks. A suspended app that keeps invalidating its canvas still
  costs CPU and panel flushes behind an opaque overlay (LVGL does not
  occlusion-cull layer-top children). W2 should pause app timers/tasks in
  suspend for a truly quiet call screen.
- The in-call duration repaints once per second (partial refresh, one small
  label). That is the phone expectation; throttle `call_tick_cb` to 5 s if the
  panel ghosts or battery matters more.
- The overlay has no dialer, contacts or call log; those belong to the
  telephony UI (W24 phase 2).
- Apps have no "you are being interrupted" ABI callback. They already get
  `mos_app_pause()`/`mos_app_resume()` exports from the runtime, which is
  enough for the audio/reader apps; an ABI event would be an additive change
  requiring the maintainer.

## Top-edge shades and notifications (W34)

Two system sheets live in `shell_shade.c`, also on `lv_layer_top()`:

| shade | opened by | contents |
|---|---|---|
| `MOS_SHELL_SHADE_NOTIFICATIONS` | tap the left half of the status bar | the shared "continue reading" card (book, chapter, percent), the notification ring (or "No notifications") |
| `MOS_SHELL_SHADE_CONTROLS` | swipe down anywhere on Home, pull down from the top 90 px elsewhere, or tap the right half of the status bar | brightness and warmth, Wi-Fi on/off, cellular on/off, audio route + volume, Sleep, Settings |

The call overlay is above both (it moves itself to the foreground when it
appears) and `mos_shell_shade_show_now()` refuses to open while a call captures
input, so calls still win. An app has no handle to the layer and cannot draw
over a shade.

### Wi-Fi and Display

Settings → Wi-Fi opens the network picker. The control centre opens the same
page if no credentials exist or authentication failed. It starts a scan
immediately and lists up to eight 2.4 GHz networks, strongest first, with the
security mode and signal strength. Saved rows join directly. An unsaved
WPA2/WPA3 row fills the name and
focuses the password field; open, WEP and enterprise networks are refused with
a line of explanation instead of a form that cannot work. **Search again**
rescans, **Enter manually** opens the empty form, and **Networks** returns to
the list. The keyboard check mark advances from name to password, then submits.
**Saved** lists up to four networks with a current marker, Disconnect and
individual Forget buttons. Enter an existing name manually to update its
password. At capacity the form names the oldest network before replacing it.
Changes are saved only after an IP address arrives.
Done or Back returns to the previous screen. Passwords are masked and the field
clears on submit or leaving the form. The status bar shows Wi-Fi only when the station has an IP
address.

The scan blocks for 1-3 s in the driver, so the page runs it on a worker task
(`mos_shell_worker_start()` in `shell_display.c`) and hands the result to the
UI task with a release/acquire pair; rows draw from the UI's own copy. A scan
started while the page is closed still completes and is shown the next time it
opens. `preview/wifi-list.png` and `preview/wifi-setup.png` are the reference
frames.

`-DMOS_WIFI_AUTOTEST=ON` opens the page 8 s after boot and closes it 12 s
later, so the scan path can be checked on a device without touch input; the
count and every SSID/RSSI/channel are logged (`mos.net: wifi scan:` and
`mos.wifi: list:`).

Settings → Display opens the control centre. Settings → Bluetooth opens the
Headphones page (`shell_bluetooth.c`): it switches the audio chip to Bluetooth
mode, searches, and connects to the device you tap. It does not search by itself
while sound is playing or a headset is connected, and leaving with nothing
connected returns sound to the speaker. Not yet run on the device.
Turn off preserves warmth and the last nonzero brightness across restarts.
Turn on restores it, using 50% if the lamp has never been set. Opening
the sheet leaves brightness untouched.

Tap Bluetooth audio to switch between the speaker and Bluetooth transmit
mode. The sheet follows the chip's connection state while open and shows
the device name when reported. The preview's `wifi` stage exercises the
controls with stub services, and `bluetooth` the Headphones page. Keyboard
pairing is a separate, unbuilt service (`docs/KNOWN-ISSUES.md`).

### Side buttons

| Button | Press | Hold |
|---|---|---|
| Upper | Home; wakes a sleeping screen | 1 second: sleep |
| Lower (power) | light on or off; wakes a sleeping screen with the light on | 3 seconds: power off |

Hold the upper side button or tap Sleep in the control centre to show
a static sleep page. The lamp goes dark without changing its saved level.
A press of it wakes the screen and restores the light. An incoming call
also wakes the screen. Apps, audio and radios continue to run during screen
sleep. Touch and other keys are ignored until wake.

Each volume button press adjusts media gain by ten points. Drag the right
edge meter up or down to fine-tune the current level. The starting touch
preserves the level. Dragging changes gain live, and lifting saves the
final level and restarts the 2.6-second dismissal timer. The input
task continues sampling during e-ink refresh. The cover-glass keys retain
their navigation functions. Run the host preview's `side` stage for tests.

### Gesture state machine

The raw touch filter `mos_shell_shade_touch()` runs inside the pointer indev
read callback before LVGL sees an event:

```
IDLE
  DOWN y < 44                      -> STATUS_TAP   (swallowed; up opens by half)
  DOWN y >= 44 on Home or y < 90                -> TOP_DRAG    (forwarded while it decides)
  DOWN y >= 90 outside Home        -> IDLE        (normal app touch, never touched)
STATUS_TAP  dy > 60, vertical     -> OPEN_WAIT   (swallowed)
TOP_DRAG    dy > 60, vertical     -> OPEN_WAIT   (remaining events swallowed)
OPEN_WAIT   UP                    -> open controls
STATUS_TAP  UP                    -> open shade for that half
open shade:
  DOWN y < sheet height           -> SHEET       (forwarded: buttons work)
  DOWN y >= sheet height          -> OUTSIDE     (swallowed; up closes)
  SHEET  dy < -60                 -> CLOSE_WAIT  (remaining events swallowed)
  OUTSIDE/CLOSE_WAIT  UP          -> hide
```

Inside apps, a drag starting below the top 90 px stays with the app, so scrolling
is untouched. While a shade is visible, `mos_shell_shade_handle_key()` consumes
every hardware key (BACK closes, HOME returns home) and the raw filter either
routes the touch to the sheet or swallows it, so nothing leaks to the app.

### Refresh discipline

Opening and closing each call `mos_display_request_refresh(PARTIAL)`: exactly one
commit, no animation. The sheet is attached to the top and only as tall as its
content, so the panel diff stays local. A 1-bit panel cannot dim a backdrop
without grey, which `docs/DESIGN.md` forbids, so the scrim is a hatched ink edge
under the sheet plus a full-screen click-absorbing root — not a grey wash.

### Public API (`os/interfaces/mos_shell.h`, additive)

| entry | behaviour |
|---|---|
| `mos_shell_shade_show(kind)` | open `NOTIFICATIONS`/`CONTROLS`; `NONE` = hide |
| `mos_shell_shade_hide()` | close; same close path as swipe up / tap outside / BACK |
| `mos_shell_shade_kind()` / `_visible()` | snapshot, any task |
| `mos_shell_notify(title, body, app_id)` | post into the 16-entry ring; app_id is the source label |

All are thread-safe and post to the `mos_ui` task, like the overlay API. The ring
drops the oldest entry when full; the notifications sheet rebuilds in place when
a note arrives while it is open. The ring lives in RAM only (not persisted).

### What the control-centre rows call

| row | call | absent-service behaviour |
|---|---|---|
| Brightness / Warmth | `mos_hal_frontlight(pct, warmth)` + `display.frontlight*` settings | HAL error: rows disabled, logged once |
| Wi-Fi | `mos_net_wifi_status()`, `mos_net_wifi_disconnect()` / `mos_net_wifi_connect_stored()` | "Unavailable", tile not clickable |
| Cellular | `mos_cellular_available()`, `mos_cellular_status()`, `mos_cellular_set_enabled()` | "No modem" / disabled |
| Route | `mos_audio_status()`, `mos_audio_route(LOCAL/BT)` | "Unavailable" |
| Volume | `mos_audio_status()`, `mos_audio_volume(±10)` | "Unavailable" |
| Sleep | Same screen sleep as holding the upper side key | Wake with the upper key |
| Settings | hides the shade, `mos_shell_show_settings()` | always present |

The Wi-Fi form uses the network service directly. Cellular and audio use
weak hooks in `shell_shade.c`. Wi-Fi and cellular toggles schedule one
rebuild 1.8 s later, so the asynchronous "Connected"/"Online" state appears
without polling the panel every second.

### Missing APIs reported (not invented)

- **Low-power standby** still needs a HAL entry and wake policy.
  The manual screen sleep action keeps the processor running.
- **Wi-Fi on/off switch**: the net service has no persisted "Wi-Fi enabled"
  setting, only `mos_net_wifi_disconnect()` / `mos_net_wifi_connect_stored()`.
  A `mos_net_wifi_set_enabled(bool)` (persisted, applied by `mos_net_start()`)
  would make the toggle survive a reboot; today the shell only disconnects.
- **Frontlight state**: no HAL getter, so the shell keeps the last value in
  `display.frontlight` / `display.frontlight_warmth`, reapplies it once at shell
  start (0/unset stays dark) and updates the lamp on explicit adjustments.
- **App ABI notifications**: apps cannot post yet; `mos_shell_notify()` is a C
  API for core services. An `mos_api.notify()` addition is a later ABI change.

### Host preview

The harness is checked in at `preview/harness/` (real shell sources, stub
HAL/services, LVGL 9.5, 1-bit PNG writer). On Linux:

```sh
cd os/components/shell/preview/harness
cmake -S . -B /tmp/mos-preview-w34/build \
      -DMOS_LVGL_DIR=$HOME/mos/os/managed_components/lvgl__lvgl
cmake --build /tmp/mos-preview-w34/build -j 8
/tmp/mos-preview-w34/build/preview /tmp/mos-preview-w34/out all
/tmp/mos-preview-w34/build/preview /tmp/mos-preview-w34/out empty
```

`all` writes `home-A-empty-state.png`, `home-A-grid.png`,
`shade-notifications.png`, `shade-controls.png`; a second process with `empty`
writes `shade-notifications-empty.png` (fresh ring, no reader state). The five
PNGs in `preview/` come from this build; they are not device screenshots.

A third stage, `preview <out> gesture`, runs the raw-touch state machine with a
synthetic event stream: left/right status taps, a top drag, a drag at y=200
(must stay with the app), a swipe up inside the sheet and a tap outside. It
also checks the Home swipe and in-app status drag. The build script runs this stage.

## Emulator launch regression

Build a separate diagnostic image with `-DMOS_APP_SWEEP=ON` and run
`bash tools/emu/run.sh --build-dir int31test --timeout 150 --expect sweep_done`.
The marker indicates completion. Check that the log reports `app sweep 16/16`
for the current pack and a successful close for every launch. This executes
every installed app, so use only a trusted test card. Leave this option off
for normal firmware.

## Device test

1. Flash the `core` build (maintainer), open the serial log at 115200.
2. Expect `mos_shell: lvgl 684x1216 I1, draw buffer ...`, `home v0 (Grid): N apps ...`,
   `shell ready`.
3. Check: status line clock and battery, hairline under it; grid tiles and labels;
   pinned row; tap an app tile (home hides, app draws), HOME returns to home;
   BACK inside an app returns home; tap Settings tile, toggle 24-hour clock,
   Done returns home with the clock still correct.
4. Check the shades over home and over an app: tap the left status bar half
   (`mos_shell.shade: shade notifications (open)`), tap outside, then swipe
   down from either top corner for the control centre. Try a mid-screen pull on Home. While an
   app is open, a drag that starts below 90 px must still scroll the app.
   BACK closes an open shade first. Watch the log for `shade closed` once per
   close and confirm one panel commit each way (the `flush mode=1` line).
5. Check the toggles: brightness and warmth changes the lamp and survives a
   reopen; Wi-Fi disconnect/connect with a stored network; cellular enable;
   audio route/volume when a route service is up. Check Sleep, wake and
   repeated physical volume presses during refresh.
6. Watch for: inverted/ghosted text after fast navigation (raise the periodic
   FULL cadence), touch offset (HAL coordinate transform), and I1 polarity
   (black text must stay black, not inverted).
