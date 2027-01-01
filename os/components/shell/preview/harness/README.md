# Shell preview harness

Host renderer for the shell: the real `shell_theme.c`, `shell_ui.c`,
`shell_home.c`, `shell_icons.c`, `shell_settings.c`, `shell_overlay.c`,
`shell_shade.c` and the bundled 1-bit fonts, against stub
HAL/services/runtime/audio/net/cellular and LVGL 9.5. It renders into a 684x1216
I1 buffer and writes 1-bit PNGs, so layout and typography can be reviewed
without flashing the device.

It is not a device screenshot and not a simulator of the e-ink waveform: it
shows what LVGL puts in the framebuffer, which is what the panel receives.

## Build and run (Linux)

The core build already fetched LVGL; point the harness at it.

```sh
cd os/components/shell/preview/harness
./build.sh
```

`build.sh` runs `tools/mospkg/test_icons.py` first: it converts every
`apps/*/icon.png` with the pack-time converter, stages `<id>/icon.mosic` under
the output directory, and sets `MOS_PREVIEW_APPS_ROOT` for the harness. The home
tiles therefore show the apps' own artwork. Without that variable the tiles fall
back to the glyph font, which is the same degradation the device uses for an app
without `icon.mosic`.

Manual equivalent:

```sh
cmake -S . -B /tmp/mos-preview-w36/build \
      -DMOS_LVGL_DIR=$HOME/mos/os/managed_components/lvgl__lvgl
cmake --build /tmp/mos-preview-w36/build -j 8

mkdir -p /tmp/mos-preview-w36/out
python3 ../../../../../tools/mospkg/test_icons.py \
      --stage /tmp/mos-preview-w36/out/apps \
      --sheet /tmp/mos-preview-w36/out/app-icons.png
MOS_PREVIEW_APPS_ROOT=/tmp/mos-preview-w36/out/apps \
      /tmp/mos-preview-w36/build/preview /tmp/mos-preview-w36/out icons
MOS_PREVIEW_APPS_ROOT=/tmp/mos-preview-w36/out/apps \
      /tmp/mos-preview-w36/build/preview /tmp/mos-preview-w36/out all
MOS_PREVIEW_APPS_ROOT=/tmp/mos-preview-w36/out/apps \
      /tmp/mos-preview-w36/build/preview /tmp/mos-preview-w36/out recent
MOS_PREVIEW_APPS_ROOT=/tmp/mos-preview-w36/out/apps \
      /tmp/mos-preview-w36/build/preview /tmp/mos-preview-w36/out reading
/tmp/mos-preview-w36/build/preview /tmp/mos-preview-w36/out empty
```

`icons` is the loader/cache self-test (header, stride, palette, cache hit,
reset); it exits 10 on failure. `all` renders the populated home, the empty
home, the notifications shade and the control centre. The `empty` process
starts with a fresh notification ring and no reader state, so it produces the
empty notifications shade. A further stage exercises the gesture state machine
without a panel and prints PASS/FAIL lines (exit code 10 on failure):

```sh
/tmp/mos-preview-w36/build/preview /tmp/mos-preview-w36/out gesture
```

The `manager` stage walks Settings app details, the removal confirmation,
Cancel, keep-data removal success and an injected removal failure (exit code
10 on failure). It renders `app-details.png`, `app-remove-confirm.png`,
`app-remove-failed.png` and `app-removed.png`.

The `branding` stage asserts that Home, the empty reading card and Settings name
the built-in reader **mReader** and no longer show the old `Reader` label (exit
code 10 on failure).

The `addapp` stage opens the Home **Add app** tile, checks the local catalog list
and Install/Update rows, exercises async install progress, success, failure and
Done (exit code 10 on failure). It renders `addapp.png` and
`addapp-installed.png`.

The `manager` stage and the full `build.sh` flow also build a second
executable, `intents-selftest`, which links the real `mos_shell.c` and
`mos_intents.c` against tiny host stubs (no LVGL display/FreeRTOS tasks). It
drives the shell's intent pump with a stub Notes/Vault/Flashcards registry and
asserts the notebook-handoff contract: deferred finish during the edit session,
return to the dispatch source on OK/CANCELLED/FAILED and handler close, return
after handler launch failure, missing-source Home fallback, no return for
non-return or old-handler requests, and unchanged native Reader open-book and
Flashcards suspend/restore behavior. Run it directly:

```sh
/tmp/mos-preview-w36/build/intents-selftest   # exit 0 ok, 10 failure
```

The `nowplaying` stage drives the real control-centre transport buttons
against the seeded audio session: unavailable service, playing, starting,
paused, error, idle, busy, an overlong UTF-8 title, saturated 30 s seeks, stop,
failing native calls, no-repaint polls, close/reopen timer lifetime and
call-overlay begin/end overlap with user pause. It exits 10 on failure and
renders the `nowplaying-*.png` frames below. The shell is portrait-only
(684x1216); 800x524 is not a shell surface.

Outputs:

| file | state |
|---|---|
| `home-A-empty-state.png` | home grid, 0 packages: Install apps + Settings |
| `home-A-grid.png` | home grid, real app artwork + Settings, pinned row |
| `app-icons.png` | contact sheet: every `apps/*/icon.png` converted to 80x80 |
| `app-details.png` | app details with identity, version, size and Remove |
| `app-remove-confirm.png` | explicit removal confirmation |
| `app-remove-failed.png` | failed removal; app kept and error shown |
| `app-removed.png` | Settings list after successful removal |
| `addapp.png` | Add app picker with local catalog packages |
| `addapp-installed.png` | Add app picker after a successful install |
| `shade-notifications.png` | reading card + one notification |
| `shade-notifications-empty.png` | no book, "No notifications" |
| `shade-controls.png` | control centre (no audio snapshot seeded) |
| `nowplaying-playing.png` | seeded playing snapshot with usable transport |
| `nowplaying-paused.png` | seeded paused snapshot |
| `nowplaying-starting.png` | seeded STARTING snapshot, only Stop available |
| `nowplaying-error.png` | seeded ERROR snapshot with service error text |
| `nowplaying-idle.png` | seeded IDLE snapshot, transport disabled |
| `nowplaying-busy.png` | seeded busy interruption, only Stop available |
| `nowplaying-unavailable.png` | session capability unavailable |

Copy the PNGs into `preview/` when they change.

## Files

- `host_main.c` — scene order and PNG names.
- `host_stubs.c` — HAL/services/runtime and the service states the control
  centre reads (Wi-Fi connected, cellular online, speaker at 60%); the sample
  app list mirrors `apps/`, and `MOS_PREVIEW_APPS_ROOT` supplies its icons.
  Also the fake service-owned audio session used by `nowplaying`.
- `host_stubs.h` — the host-only session/refresh test hooks the stages call.
- `now_playing_tests.inc` — the `nowplaying` stage assertions (included by
  `host_main.c`).
- `intents_shell_test.c` — the `intents-selftest` main and host stubs for the
  real `mos_shell.c`/`mos_intents.c` notebook-handoff tests (see below).
- `stub_include/freertos/` — minimal FreeRTOS queue/semaphore types for that
  single-threaded selftest; the device build is unaffected.
- `sim_display.c`, `sim_png.c` — I1 LVGL display and an uncompressed PNG writer
  (no zlib dependency).
- `lv_conf.h`, `stub_include/esp_log.h`, `stub_include/esp_heap_caps.h` — host
  configuration and device-only headers.
- `CMakeLists.txt` — compiles the working-tree shell sources; no copying.

## Notes

- `canvas-input` compiles the actual device `shell_api.c` and feeds LVGL pointer
  input to it. It checks hit testing, app-owned gestures, key focus, touch phases
  and local coordinates. It reproduced the previously inert canvases, whereas
  the separate SDK simulator had already marked its canvases clickable.
- `reader-capture` cannot instantiate the native mReader engine or a real word
  selection in this host preview (no book fixture/font raster), so it delegates
  to `reader-input`. The Save quote intent payload contract is covered by
  `intents-selftest` and the emulator reader autotest.
- `reader-input` also compiles the real CrossPoint/CrossInk apps and fonts with
  read-only book fixtures. It tests native pointer routing through menus, book
  rows, page turns, Back, settings, library paging and reading stats. Run:

  ```sh
  /tmp/mos-canvas-input-build/preview /tmp/mos-reader-input reader-input
  ```

- The preview links strong stubs for the weak net/cellular/audio hooks, so the
  PNG shows what the device shows when those services are present. Build the
  harness with the stubs removed to see the "Unavailable" degradation.
- The call overlay previews from W31 are produced by the same sources; this
  harness keeps `shell_overlay.c` in the build so the shade/sheet z-order can
  be checked by calling `mos_shell_overlay_show_now()` after a shade.
