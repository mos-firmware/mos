# Typography assets

These are LVGL 9 font files copied out of LVGL 9.5.0 (`src/font/`) and the vendor
tree, renamed so they can never collide with the Kconfig-selected fonts
(`CONFIG_LV_FONT_MONTSERRAT_*`). They are compiled as part of the shell
component, so the shell looks the same no matter how LVGL is configured.

| file | origin | used for |
|---|---|---|
| `mos_font_16.c` | LVGL `lv_font_montserrat_16.c` | smallest fallback (`font_load(size<=17)`) |
| `mos_font_20.c` | LVGL `lv_font_montserrat_20.c` | fallback (`font_load(size<=21)`) |
| `mos_font_24.c` | LVGL `lv_font_montserrat_24.c` | captions, values, status text |
| `mos_font_28.c` | LVGL `lv_font_montserrat_28.c` | body text, app labels, list rows |
| `mos_font_36.c` | LVGL `lv_font_montserrat_36.c` | page titles, dialog titles, numerals |
| `mos_icon_30.c` | vendor `main/ui/common/drawing/font/font_awesome_30_1.c` | app tiles, status line, chevrons |

The Montserrat files are LVGL's own (MIT). `mos_icon_30.c` was generated from
Font Awesome Free (icons CC BY 4.0, font SIL OFL 1.1) by the vendor project and
is used unmodified apart from the symbol rename (`font_awesome_30_1` →
`mos_icon_30`, guard `FONT_AWESOME_30_1` → `MOS_ICON_30`).

Renaming notes:

- `lv_font_montserrat_XX` → `mos_font_XX`, guard `LV_FONT_MONTSERRAT_XX` →
  `MOS_FONT_XX`, and the relative `#include "../../lvgl.h"` replaced with the
  component include.
- To replace these with Kconfig-only fonts later, set
  `CONFIG_LV_FONT_MONTSERRAT_16/20/24/28/36=y` and delete the copies; the
  shell's `mos_font_*()` accessors are the only place that names them.

## What apps see (`font_count` / `font_name` / `font_available`)

Enumerated text family: **Montserrat** (sizes 16, 20, 24, 28, 36 through
`font_load("Montserrat", size)`). `sans`, `System`, `default` and `NULL` all
resolve to the system face; `Mos Icons` is loadable but not enumerated.

Not bundled: any serif/reading family (`Bitter`, `Literata`, `Lexend Deca`) —
there is no TTF and no FreeType/TTF loader in the core yet, so
`font_available("Bitter")` answers false and CrossInk shows `(missing, system)`.
`font_available("fonts/<file>.ttf")` resolves the path against the SD root and
reports the file honestly (false until `MOS_SHELL_HAVE_TTF_LOADER` in
`shell_api.c` can be flipped with a loader).

Glyph coverage used by the UI (see `mos_icon_30.c`): U+F001, F002, F004, F005,
F007, F013, F015, F017, F019, F030, F03E, F044, F075, F084, F0AC, F0E0, F105,
F185, F1EB, F1F8, F23x battery, F293, F376, F377, U+E04B book, U+E1EC AI chip.
