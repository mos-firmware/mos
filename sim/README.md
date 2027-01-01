# Mos simulator (desktop preview)

Headless LVGL 9.5 running the Metalio's display in **1-bit, 684×1216, I1** —
the same color depth, DPI and font sizes as the device. Frames are written as PNG;
input comes from a small script. No window, SDL or X server.

Purpose: review UI (shell, apps, samples) without flashing, and exercise the whole
app ABI on the host (`sim_api.c` implements `struct mos_api` over LVGL).

## Quick start

```sh
sim/run.sh                 # home screen + all samples -> sim/build/frames/*.png
sim/run.sh home            # home.png only
sim/run.sh hello           # one sample
sim/run.sh --rebuild       # wipe the build dir (LVGL rebuild ~2 min, 32 cores)
```

To preview an app in any folder: `sim/preview_app.sh <app folder> [script]`.

Requirements: `cmake`, a C compiler, LVGL 9.5 sources. The firmware tree's
`os/managed_components/lvgl__lvgl` is used automatically; otherwise set
`MOS_LVGL=/path/to/lvgl` (checkout of tag `v9.5.0`). Nothing is downloaded.

Output defaults: `sim/build/frames/` (PNGs), `sim/build/data/` (app storage),
`sim/build/apps/` (host `.so` per sample). Override with `MOS_SIM_FRAMES`,
`MOS_SIM_DATA`, `--frames`.

## Layout

| file | role |
|---|---|
| `sim_main.c` | CLI, `dlopen` of the app `.so`, script interpreter |
| `sim_display.c` | LVGL display in I1 with a full-screen buffer, PNG snapshots |
| `sim_png.c` | PNG writer (1-bit grayscale, stored deflate — no libpng/zlib) |
| `sim_draw.c` | 1-bit primitives (pixel/line/rect/round-rect/circle/glyph text/blit) |
| `sim_api.c` | `struct mos_api` over LVGL: widgets, text, canvas, storage, secrets, fonts, dialogs, tasks |
| `sim_home.c` | mock home screen + status bar (design/iphone/NOTES.md geometry) |
| `lv_conf.h` | LVGL config: `LV_COLOR_DEPTH 1`, CLIB stdlib, Montserrat 14–48 |
| `scripts/*.script` | input scripts (tap/text/key/wait/shot) |

## Running apps

The simulator loads a host shared object, not the RISC-V ELF:

```sh
cc -shared -fPIC -O1 -I sdk/include sdk/samples/hello/hello.c -o /tmp/hello.so
sim/build/mos_sim --app /tmp/hello.so --script sim/scripts/hello.script \
    --out /tmp/frames --prefix hello --app-id hello --data /tmp/mos-data
```

`--app-id` names the app's data folder under `--data`; it persists between runs, so
`editor_demo` reloads its saved note on the next launch.

Options: `--home`, `--app FILE.so`, `--script FILE`, `--out DIR`, `--prefix NAME`,
`--app-id ID`, `--data DIR`, `--size WxH`, `--shot NAME` (frame after app init),
`--selftest` (geometry + PNG writer sanity check, writes `selftest.png`).
Set `MOS_SIM_VERBOSE=1` to print every host call the app makes.

## Input scripts

```
# comments start with '#'
shot hello-00
tap 340 160          # screen coordinates, status bar included
text "typed into the focused text area"
key enter
key char:x
wait 200
```

`tap` drives a real LVGL pointer indev (hit-testing, press/release, click), so button
and list callbacks fire exactly as on the device. `key`/`text` route to the focused
widget: text areas edit their content (and fire `MOS_EVENT_CHANGED`); other widgets
receive `MOS_EVENT_KEY`.

Canvas widgets receive `MOS_EVENT_TOUCH` with a `mos_touch_event_t*` whose `phase`
(`DOWN`/`MOVE`/`UP`) and `time_ms` are the ABI 2.1 fields, so a script tap shows the
same three samples the panel would deliver. List rows deliver `MOS_EVENT_CLICK` with
`data = const int32_t*` (row index).

## ABI 2.1 coverage

All appended fields are implemented, so `MOS_HAS_FIELD` is true for each:

| field | simulator behaviour |
|---|---|
| `display_refresh(mode)` | records the mode, prints it, repaints one full frame |
| `dir_create(path)` | creates the folder inside the app data dir (parents included) |
| `shared_read_at(...)` | reads from `<data>/shared` at an offset |
| `secret_set/get/remove` | `<data>/secrets/<app-id>.ini`, outside the app folder |
| `font_count/name/available` | one family: `Montserrat` (case-insensitive) |
| `http_request_ex(...)` | `MOS_ERR_UNSUPPORTED`, `*status_out = 0` |

The appended audio-session (P1-03a), audio queue (P1-03c), local-time (P1-09)
and microphone capture (P1-04) fields are also implemented deterministically in
`sim_api.c`: `audio_play_session`/`audio_session_info`/`audio_restore_music`
mirror the service session (observed STARTING then PLAYING, `.bad` -> ERROR,
Voice accepts canonical `.wav` names and maps others to a bounded ERROR text);
`audio_queue_set/start/info` own bounded per-source queues (count/index,
`MOS_CAP_AUDIO_QUEUE`, remembered Music, VOICE unsupported), `audio_next`/
`audio_prev` perform bounded transitions, and since the simulator has no
decoder timing, `audio_seek_ms(host, UINT32_MAX)` is the deterministic EOF
convention: it advances to the next owned entry (observed STARTING) or ends the
last entry as `IDLE`/`ENDED` (`MOS_AUDIO_LOOP` restarts at 0). `local_time_snapshot`
is a fixed-offset snapshot; and `audio_mic_start/info/pause/stop` keep the
capture state machine, a 40 ms elapsed clock per snapshot, a deterministic level
and scripted failure path names (`nosd`/`full` -> IO, `denied` -> DENIED,
`busy` -> BUSY, `.err` -> ERROR). The simulator writes no real WAV and has no
microphone/I2S timing; `samples/microphone` + `sim/scripts/microphone.script`
cover the flow; `samples/audio_session` + `sim/scripts/audio_session.script`
cover the queue set/start/next/prev/EOF/remembered-Music/ERROR/clear flow.

## What it does not model

- **Network** — `MOS_CAP_NET` is off, `http_request` returns `MOS_ERR_UNSUPPORTED`.
- **Refresh policy** — every frame is a full 1-bit image; partial/fast refresh,
  ghosting and waveform selection only exist on real hardware.
- **On-screen keyboard** — `show_keyboard` is recorded, not drawn (the shell owns it).
- **Device compiler** — the app is built with the host compiler, so rv32 type
  differences (`int32_t` is `long`), alignment and libc-free constraints are not
  caught here. Always run `sdk/build_app.sh` before installing.
- **CJK text** — Montserrat only; the device uses its own font pack.
- **Threads** — `task_spawn` uses pthreads; LVGL is not thread-safe, so an app that
  touches widgets from a task will crash here as it would on the device.
- **Gestures** — the canvas sees press/move/release, but the script only exposes
  `tap` (no drag/pinch yet).

## Implementation note: 1-bit art on a host compositor

App-visible buffers are real 1-bit I1 (`sim_bits`: MSB first, 1 = white), so drawing
code in the samples is the same code that runs on the device. LVGL 9.5's I1 *image*
blend is not usable on this branch, so each canvas/image/icon is presented to LVGL as
an **A8 ink mask** (255 = ink, 0 = transparent) recoloured to black, regenerated from
the 1-bit buffer on `canvas_commit`. On white backgrounds the result is pixel-identical
to direct I1 compositing; it does mean the simulator does not exercise LVGL's I1 image
blending path (fills, lines and text on the display buffer do use it).


## Adding a sample to `run.sh`

`run.sh` treats every directory in `sdk/samples/` as a sample: it compiles `*.c`
into `sim/build/apps/<name>.so` and runs `sim/scripts/<name>.script` if present.
Nothing else to register.
