# App visual identity audit

2026-12-15. Source and committed-preview inspection only; no firmware change,
build or device verification in this review.

## Findings

The framework permits independent app designs, but its convenient widget API
strongly encourages the same appearance.

- `os/components/shell/shell_api.c`: `api_button` gives every button the same
  outlined card and centered caption. `api_list_row_add` fixes rows at 58 px,
  uses the body face, truncates labels and adds a hairline. It exposes no row
  handle for app-specific styling or multi-part row content.
- `sdk/include/mos_api.h`: `mos_style_t` exposes size, alignment, radius,
  border and inversion. It cannot select a font handle, weight, padding or
  letter spacing. Labels and buttons have arbitrary rectangles, so the shell
  does not force their overall page layout.
- `os/components/shell/shell_theme.c`: widget font sizes resolve to
  16/20/24/28/36 px. Requests above 31 resolve to 36, including the Timer's
  larger time display request.
- `shell_api.c`: the font service exposes one text family, Montserrat.
  SD TTF/OTF decoding is explicitly disabled. A font path in the SDK contract
  does not mean arbitrary fonts can currently be loaded on the device.
- Calculator, Timer, Files and MP3 Player use these shared widgets extensively.
  RSS already uses custom canvases for several views. Repeated app choices and
  the narrow SDK both contribute; there is no single forced app screen template.
- The scaffold and `docs/DESIGN.md` establish common defaults and visual rules,
  but provide little guidance for distinct app compositions.

## Existing escape hatch

The canvas API supports pixels, lines, rectangles, text, bitmap blits and touch
phases. Apps can compose their own screens below the shell status bar and mix
custom drawing with native input widgets. Custom touch targets, focus and
navigation then need app-side implementation.

MicroSlate demonstrates this route: its own 1-bit framebuffer and rasterized
NotoSans/Ubuntu fonts are uploaded through a canvas; a hidden native text area
connects it to the shell keyboard. CrossPoint also uses custom canvas layouts,
although it still relies on host text faces. Their committed preview PNGs were
visually inspected; these are host renders, not photographs of the installed UI.

## Recommended direction

Keep common system navigation, status, keyboard and service behavior. Give each
app ownership of its content composition and typography. A new app should start
with a short visual brief and rendered previews, rather than only a feature list.

Use the existing canvas path for distinctive areas now: oversized Timer digits,
an album-focused player, an editorial RSS view, a reading page and a writing
surface. Preserve native inputs where they provide useful editing behavior.

Improve the SDK incrementally with append-only, feature-checked additions:

1. Assignable font handles on widgets, more useful display sizes, and a supported
   app font path (packaged bitmap fonts or a real font loader).
2. Configurable padding, text placement and row composition/height.
3. A reusable SDK drawing helper layer for typography, touch targets, clipping
   and measured layout, so custom apps do not each rebuild this machinery.

Do not change the existing style struct in place: installed ELFs compile against
its current layout. Global theme changes alone cannot give apps separate
identities. Replacing the ELF runtime or exposing LVGL directly is not required.

Next implementation: prototype Timer and MP3 Player as two contrasting designs,
render them through the real LVGL host harness, then build on Linux and review
on the panel before applying the approach to the rest of the apps.
