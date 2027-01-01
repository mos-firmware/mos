# P3-12 native Reader -> installed Flashcards emulator acceptance

Opt-in, test-only emulator journey for the actual native mReader / installed
Flashcards 0.3 capture path. No product logic changes; release builds never
compile the harness (`MOS_READER_FLASHCARDS_AUTOTEST` defaults to `OFF`).

## Build (on Linux, never flash)

Build a fresh minimal-profile image with the diagnostic option:

```sh
. ~/esp-idf/export.sh
cd os
idf.py -B build/p312diag -DIDF_TARGET=esp32s31 -DMOS_MINIMAL=ON \
  -DMOS_READER_FLASHCARDS_AUTOTEST=ON -DMOS_READER_AUTOTEST=OFF \
  -DMOS_APP_SWEEP=OFF build
cd ..
```

Prepare the real app package on Linux (ELF/package checks are separate from
this harness):

```sh
bash sdk/build_app.sh -a apps/flashcards -W
python3 tools/mospkg/mospkg.py pack apps/flashcards
```

## Run

```sh
sh tools/emu/reader_flashcards/run.sh \
  --build-dir p312diag --mospkg apps/flashcards/flashcards.mospkg
```

The runner validates that the package is real Flashcards id `flashcards`
version `0.3.0`, declares `create-flashcard-draft` and `user-read`, and has a
matching ELF size/sha256. It packs it as
`metalio/e-ink/apps/flashcards.mospkg` on a fresh FAT16 `sd.img` in a new
isolated `MOS_EMU_BOARD_DIR`; the normal boot installer unpacks it and writes
`.enabled`. Logs and the SD tree are left in the printed work directory.

Success marker:

`operation=reader_flashcards stage=emu_journey result=PASS`

## What the journey drives

- Real boot-installed Flashcards 0.3 app (not compiled into the OS, not a
  simulated handler): registry version/intent declaration and actual ELF launch.
- Actual native Reader word selection (`dog` from a TXT fixture), popup Make
  flashcard button, real shell intent routing/queued draft delivery.
- Editable prefilled front/back/deck, multiline back, deck chips, Save ->
  same book/page hash, same selection/popup and reading-context quote; card
  persisted to FAT `cards.jsonl`; standalone app relaunch -> Review shows the
  captured front/back, grade persists; app Home returns to launcher.
- Cancel from the editor, ordinary handler Back, explicit Home and Settings
  during capture (stale request/selection/return cleanup), busy incoming-call
  overlay while queued, failed handler launch, missing handler, old manifest
  without intent declaration, duplicate notice/Cancel, write-blocking storage
  failure + retry, corrupt-deck refusal, blank deck defaulting to `default`,
  and denied handler finish/recovery (test-only manifest withdrawal).
- Boundary drafts through the real runtime + app: 319-byte back accepted and
  persisted verbatim, 320-byte back rejected with explicit "too long" error
  (no save, no truncation), and an unterminated 513-byte definition rejected at
  runtime submit before routing.

## Limits

- This is an emulator diagnostic, not device acceptance: physical touch,
  long-press feel, e-ink timing and power-loss behavior remain device checks.
- `MOS_INTENT_OUTCOME_DENIED` at dispatch is unreachable for this route today
  because `create-flashcard-draft` has `handler_need = PERM_NONE`; the journey
  instead exercises handler-side denial of `intent_finish` (manifest withdrawn
  while capture is open) and recovery by Back.
- Do not run concurrently with other emulator runs that use the same fixed
  resources; the runner passes `--control-port none`, and `tools/emu/run.sh`
  itself is not concurrent-safe for shared output paths.
- Never flash a diagnostic build.
