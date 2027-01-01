# Unverified bug leads

From a read-only code sweep on 2026-12-19. **Nothing here has been confirmed by running it.**
In the same sweep, several of the most serious claims turned out to be wrong, so re-read the code
before you change it, and add a failing test first where you can. Line numbers may have moved, and
some entries may already be fixed.

App entries refer to files in the `mos-apps` repository.

## P2 — bounded robustness / contract drift

### Display / EPD
- `mos_hal_epd.c:316, 393-395` — expander NACK during power-on aborts with PWRUP
  high; retry cleanup issues a plain standby write, skipping the datasheet SLEEP
  cycle.
- `mos_hal_epd.c:378-389` — TPS read errors indistinguishable from PG-not-good
  until the 200 ms deadline → false power-on failure, rails yanked.
- `shell_display.c:141-144, 122` — dirty rows accumulate across sleep; safe only
  because wake forces FULL — any wake path without it flushes stale-row pixels.
- `shell_display.c:148-153, 201-221` + `shell_shade.c:1526, 1546` — a single forced
  mode slot, last writer wins: an app FULL refresh can be drawn as DU partial, or a
  shade PARTIAL escalated to GC16.
- `shell_display.c:139-146, 170` — `mos_display_set_refresh_mode` while asleep/busy
  leaks the mode onto an arbitrary later frame.
- `shell_display.c:176` — forced partials still arm `FULL_EVERY_N_PARTIALS` (known,
  unfixed).
- `shell_side.c:8, 122, 140-148` — stale `sleep_page` after screen reload without
  `LV_EVENT_DELETE` handler → `mos_screen_asleep()` stuck / wake double-free
  (hypothesis; compare `shell_shade.c:1692`).
- `mos_hal_ioexp.c:116-127` — cached latch: after a rail reset (registers at 0x00)
  `mos_ioexp_update` returns OK without an I2C write → TPS VCOM/PWRUP never
  re-asserted; init's register writes are non-atomic.
- `mos_hal_epd.c` (screen: none) — `mos_hal_epd.c:705-715` & `mos_fb_convert.c:55-63, 79-84`
  `s_native_valid` never invalidated on geometry change (latent; 470 is safe).

### Runtime / ABI
- `mos_abi.c:610-624` — **V** `notify`/`vibrate`/`keep_awake` apply with no
  permission check (contrast `audio_allowed()`).
- `mos_abi.c:639-648` — **V** `setting_get`/`setting_set` have no permission check
  and no key namespacing: apps read/write system keys (`display.frontlight`,
  `ui.clock24`, `reader.*`, `locale.*`) and other apps' keys, and can fill the
  shared NVS partition (feeds P1-11).
- `mos_abi.c:198-211, 1699-1708` — 32-slot file table silently drops handles
  (`track_file`), so `mos_abi_release_app` leaks FILE*/FatFS slots for the session.
- `mos_elf.c:319-371` — `p_flags` ignored (whole image RWX); overlapping `PT_LOAD`s
  applied in order (no section validation needed; hardening gap).
- `mos_runtime.c:405-454` — catalog state machine never returns DONE → IDLE;
  reopening Add App after aborting a scan shows the stale list.
- `shell_api.c:672-679` — `get_text` returns LVGL's internal buffer; an edit from
  the UI task can invalidate it while a worker holds it (hypothesis).

### Storage / transfer
- `shell_transfer.c:157, 176, 181-193` vs `mos_usbdisk.c:218-227` — network
  transfer and USB drive can be started back-to-back; httpd can serve an unmounted
  card.
- `mos_hal_sd.c:110-114, 165-168, 178-181` — no `release_gpio_holds()` rollback on
  alloc failure; `-1` maps to a wrong "no card" reason in `usbdisk_msc.c:398-411`.
- `mos_paths.c` — `mos_rm_rf`/`rm_rf_depth` have no root-containment check; a short
  path deletes the whole card (the `mkdir_p` mount-point special case at `:119-150`
  is narrow and keyed on `errno == EINVAL`).
- `mos_secrets.c:138-178` — a stored 1-byte NUL is indistinguishable from empty
  (benign; document).
- `mos_storage_replace.c` — keep-data recovery caps at 60 files silently; recovery
  names truncate at 64 chars; `.clobbered` rename can overwrite an existing file.
- `fileshare_http.c:312-314` — `HTTPD_SOCK_ERR_TIMEOUT` retried forever pins one of
  3 sockets and a FatFS handle.
- `fileshare_http.c:164, 176, 206` — names >200 dropped silently; `st_size` cast to
  `uint32_t`.
- `usbdisk_msc.c:246-302, 370-396` — SCSI LBA/byte count used without validating
  against the card size.
- `mos_usbdisk.c:336-347` + `usbdisk_sd.c:21-35` — mount-failure/unmount ordering
  leaves the card mounted while claimed.

### Network / web (latent while Wi-Fi is off)
- `mos_net_cookie.c:76-96, 145-155` — `Domain=co.uk` from `evil.co.uk` suffix-matches
  cookies to `victim.co.uk`; no public-suffix guard.
- `mos_netpolicy.c:143, 159-165` — prefix matching (not `.localhost` suffix),
  `fc`/`fe80` without colon, `0.x.y.z` treated private → SSRFS/HTTP downgrade (host
  tests only; `services/net` itself uses the correct rule).
- `mos_net_wifi.c:116-180, 199-253, 621-640` — `s_wifi_started`, `s_pending_connect`,
  `s_park_pending`, `s_parked`, `s_absent` mutated outside `s_lock` across three
  tasks.
- `shell_web.c:313-321, 338-340` — unbounded page count with only 256 cached page
  cursors → O(pages²) re-layout hang on a 1 MB single-`<pre>` body.
- `mos_web.c:143-145` — 1 MB body buffer from the plain internal heap while the
  shell deliberately puts page storage in PSRAM.
- `mos_net_http.c:417-422` — `rx_bytes` counts the full over-cap chunk.
- `mos_net_cell.c:94-101` — default netif never cleared when both links are down.
- `mos_net_fetch_core.c:407-415` — per-hop timeout clamped up to 1000 ms, so a
  fetch can overshoot its budget.
- `mos_net_creds.c:55-58` — forgetting an absent stored network returns `ERR_IO`.
- `mos_net_wifi.c:418` + `shell_wifi.c:145, 196` — SSIDs logged / shown per-row.

### Audio / cellular
- `mos_audio.c:2004-2027` — `access()` runs while holding `s.lock`, blocking UI
  session polls, decoder and sink behind slow SD I/O.
- `mos_audio.c:635, 656` + `mos_audio_at.c:120` — `s_cmd_mutex` held up to ~5 s
  during a route change while the decoder waits `portMAX_DELAY` (start stalls,
  PCM ring underruns).
- `mos_audio_backend.c:44` — `fail_current()` has no generation check → a stale
  block's failure marks the newly accepted session ERROR.
- `mos_audio.c:208-210` — `emit_locked` calls an app-owned callback from a
  priority-7/5 audio task with no lifetime guard (latent: no caller today).
- `iot_eth.c:115-126` — `iot_eth_t` leaked when `deinit` fails on restart;
  `driver->mediator` stays dangling.
- `iot_eth.c:128-148` — `esp_event_post(..., 0)` failure turns a successful
  start/stop into an error.
- `mos_cell_policy.c:38-40` — tick returns NONE whenever `want` is false, so the
  modem is never torn down when cellular is turned off.

### Services / settings / dictionary / camera
- `mos_services.c:57-92, 160-166, 309-321` — settings store handle and caches are
  unlocked across UI, app and init tasks.
- `mos_settings_store.c:95-107` — no `nvs_roll_back_uncommitted()`: a write reported
  failed can commit later via another set.
- `mos_services.c:282-288, 566` — no shipped caller of `mos_svc_local_time()`, so
  libc TZ never re-applies after `locale.tz_offset_min` changes; status bar and
  Calendar/Notes dates can disagree by a day.
- `shell_icons.c:156-165` — FIFO icon eviction frees/overwrites `s_icons[slot]`
  in place while LVGL widgets still hold `&s_icons[slot].dsc`.
- `camera_image.c:57-89` — a second export to the same path fails with a bare `-1`
  (refuses to rename over existing, deletes temp).
- `camera_image.c:20-49` — `cam_scan` allocates ~1.65 MB per call from the caller's
  heap with no budget.
- `camera_qr.c:58-61` — `quirc_begin` return used unchecked (hypothesis; safe only
  because `quirc_resize` succeeded).

### Data-heavy apps (notes, vault, files, contacts, flashcards)
- **SE-001 is fixed in Contacts** — `apps/contacts/app.c:333-349` guard turns
  "file present but unreadable" into read-only; residual: the probe creates
  `user/contacts` as a side effect, and a transient FAT listing error could let a
  New-contact save overwrite a 1-card book (require positive proof of absence).
- `apps/notes/app.c:599-633` — `OpenDailyNote` creates `YYYY-MM-DD.md` eagerly on
  open, before Save (contract says create only on Save).
- `apps/notes/app.c:509, 292-336` — `LoadFile` passes `g_scan_entries` as `out`
  and `DirExistsDepth` re-parses a parent listing into the same globals (latent
  aliasing; harmless only while the failure path discards `rc`).
- `apps/notes/app.c:680-761` — `SaveCurrent` no staleness re-read (Contacts does);
  a PC edit or second handoff while open is silently overwritten.
- `apps/notes/app.c:1177-1181` — `CaptureInsert` near the 8000-byte cap: `set_text`
  truncates at the widget cap, `SaveCurrent`'s length check passes, a half-written
  blockquote is persisted.
- `apps/flashcards/fc_store.c:515-541` — `fc_save` renames temp over the live deck
  with no read-back verify (Contacts and Notes reopen + memcmp; flashcards doesn't).
- `apps/flashcards/fc_store.c:335-360, 527-533` — `fc_format_card_line` silently
  drops the closing brace/newline when the buffer fills → malformed line glued to
  the next card's JSON; both cards vanish on next load while save reports success.
- `apps/files/app.c:1802-1836` — rename existence check is listing-based, not
  atomic; destination appearing between check and `file_rename` replaces it.
- `apps/contacts/app.c:333-349` — see above.

### Games / utility apps
- `apps/games/app.c:3381-3405` — `ClockStart` spawns a new clock task without
  joining/confirming the old one exited → two tasks drawing one canvas.
- `apps/games/app.c:3329, 1869, 2104` — `g_deferred` not cleared on pause/resume/
  restart; a stale tap after resume is treated as "advance level / next wave".
- `apps/games/app.c:3424` — `OnCanvasTouch`: a dropped `DOWN` when the 8-deep
  deferred queue is full desyncs `g_snake_press_used` → a later tap is swallowed.
- `apps/timer/app.c:118-122` — `Lock()` ignores mutex failure; frame proceeds
  unsynchronized.
- `apps/timer/app.c:551, 575` — tapping a preset/custom while running silently
  stops the timer and zeroes elapsed time.
- `apps/timer/app.c:984-1006` — pause/resume can spawn a second concurrent ticker
  (no generation bump / join).
- `apps/timer/app.c TickerFn` — relies only on `time_epoch()`; an SNTP jump or
  manual clock change inflates the stopwatch / completes countdowns instantly.

### Web / content apps
- `apps/mp3player/mp3_lib.c:114-126` — buffer-cut listing not flagged `truncated`
  (only >64 entries is) → wrong "N tracks" and a partial album queue.
- `apps/wikipedia/app.c:986` — ignored `wc_put_article` failure while UI prints
  "Live copy; saved for offline reading."
- `apps/wikipedia/wiki_cache.c:249-263` — eviction deletes the old cache file before
  writing the new one; on failure both are gone.
- `apps/rss/app.c:863-877` + `rss_net.c:93` — `trunc`/`cut` computed then ignored;
  silently truncated article cached and drawn.
- `apps/readlater/app.c:877-896, 1046` — inbox > `RL_MAX_ITEMS` (64): truncation
  notice only on the archive tab, Unread tab silently omits articles.
- `apps/rss/app.c:788-789` — `g_line_count` from host `text_wrap` unchecked →
  OOB index in `g_line_off[]` if > `RSS_LINES_MAX`.
- `apps/rss/rss_xml.c:375-407` — substring attribute matching accepts a value-less
  attribute and swallows the next attribute (wrong article URL / `rel`).
- `apps/rss/rss_store.c:672-676` — `ArticlePath` uses a key from hand-editable
  `items.txt`/`queue.txt` without hex validation (`../` path escape).
- `apps/readlater/rl_state.c:54-68` — `OffsetOfLine` `int32_t` accumulation can
  overflow on a corrupted `state/positions.txt`.
- `apps/voicenotes/app.c:1543-1556` — delete removes sidecar before WAV; if WAV
  unlink fails the note survives with metadata gone.
- `apps/rss/app.c:499, 1840-1868` — seen/kept/pos caps silently drop oldest records
  → a DONE item can reappear in a later edition's queue.

### Packaging / toolchain
- `sdk/build_app.sh:217-223` — awk section compare breaks on CRLF `abi_symbols.txt`; `mospkg.py:314` tolerates CRLF; the two gates
  disagree and the allow-list silently empties.
- `tools/emu/run.sh:186` — merge_image considers only `mos_core.bin`'s mtime, so
  changed starter pack/partition table/FLASH_ARGS reuses a stale merged image.
- `tools/emu/run.sh:57, 339-346` — `--no-expect` clears EXPECT and the script still
  prints "result : ok" without ever confirming `shell ready`.
- `sim/run.sh:77-88, 110-113` — only compiles `sdk/samples/<name>` with host `cc
  -shared -fPIC` (no `-nostdlib`, no ABI symbol gate); cannot exercise `apps/<id>`.
- `toolbox/check_app.py:156-160` — `git -C ROOT ls-files <absolute Windows path>`
  matches nothing → the "tracked artifact" gate silently checks nothing.
- `tools/mospkg/mospkg.py:121-123` — manifest permissions never checked against the
  ELF's imported symbols (an app importing `secret_*` with `permissions: []` packs
  and install-checks clean, then is DENIED on device).
- `tools/mospkg/mospkg.py:633-639` — asset pack `archive.write(full, rel)` follows a
  symlinked asset file and ships content from outside the app dir.
- `tools/mospkg/mospkg.py:598-611` vs `749-752` — pack tolerates an undecodable
  `icon.png` (warns) while install-check fails it; gates disagree.
- `toolbox/check_app.py:102` vs `tools/mospkg/mospkg.py:139` — entry-name validation
  rules differ between the two gates.

---

## P3 — latent / maintenance (one line each)

- `reader_engine.cpp:424-432` — progress reports 0% then jumps while the EPUB
  structure is pending.
- `shell_reader.c:907-917` — duplicate library paths when a swapped-in last element
  duplicates an already-processed index.
- `reader_engine.cpp:66-80` — vendor `std::exception` swallowed as "generic open
  failure" with `Error()==kNone`.
- `reader_engine.cpp:502-531` — two >511-char book paths sharing a prefix dedup as
  one.
- `shell_reader.c:58-76, 1150` — `select_typeface()` mutates the live typeface
  before closing the open session (latent contract break).
- `shell_reader.c:1170, 1246` — restore of a selection ending mid-UTF-8 can
  publish a dangling lead byte.
- `shell_follow.c:88-95` — `int` overflow on `"chapter": 99999999999999999999`.
- `shell_follow.c:145-158` — braces inside audio filenames break chapter mapping.
- `web_html_parser.c:128-133` — numeric entity value overflow order (benign).
- `mos_audio.c:1985` — `audio_seek_ms(UINT32_MAX)` wraps `seek_req_ms` to 0 (silent
  drop, returns OK).
- `mos_audio.c:1971` — seek right after play (STARTING) returns EINVAL.
- `shell_overlay.c:282, 291` + `mos_audio.c:2485, 2554` — ring start/stop flush PCM
  (≤500 ms) on the UI task.
- `shell_settings.c:152` — ignored `settings_set_int` result; UI shows unpersisted
  toggle.
- `shell_settings.c:659, 668, 789-791` — `s_layout_value` dangles after `rebuild()`
  (unreachable today).
- `shell_settings.c:744-750` — failed `mos_app_info` leaves a stray separator row.
- `shell_settings.c:830, 633-657` — 4 Hz firmware poll runs even when Settings is
  hidden; `previous`/`last_draw` not reset per view.
- `mos_settings_store.c:78-93` — stored value longer than the caller's buffer reads
  as missing → defaults re-applied.
- `mos_services.c:499-517, 574-599` — non-atomic SNTP-init flags across tasks.
- `mos_abi.c` — `sleep_ms` overflow is P1-24; `abi_exit` weak hook path fine.
- `dictionary_format.h:13-25` vs `mos_dictionary.h:24-29` — duplicated caps without
  `_Static_assert`.
- `calendar/app.c:529-555` vs `1916` — `g_today` not recomputed on resume across
  midnight.
- `calculator`/`converter` `dec.c:88-101` — leading zeros consume the 15-digit
  mantissa budget (`000…123` parses as 0).
- `timer/app.c TickerFn` — ticker keeps polling after reset; pause never clears
  `keep_awake`.
- `rss_net.c:72-76, 99-107` — 2xx empty body reported as "ok".
- `wikipedia/app.c:835-839` — partial search result cached over a complete one.
- `wiki_cache.c:152-157, 325` — `file` field in `index.txt` used unvalidated.
- `wiki_cache.c:374-428` — `wc_put_search` ignores write failure.
- `wikipedia/app.c:336-344` + `wiki_page.c:299-316` — article > 512 pages silently
  truncated.
- `mp3player/app.c:948-976, 1226` — basename-only match picks the same-named track
  in another album.
- `mp3player/mp3_util.c:586-648` — `FindKey` scans raw bytes (file named `size`
  misreads the entry).
- `mp3player/mp3_lib.c:83, 158-162` — `mp3_starts_with` no path-boundary check
  (`user/music2` misclassified).
- `readlater/app.c:403-404, 428-429` — `(void)rl_pos_remove` leaves stale offsets.
- `fileshare_path.c:86-124` — truncated JSON escape loop emits invalid JSON.
- `mos_paths.c` root containment noted in P2.

---
