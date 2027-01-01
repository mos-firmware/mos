# mOS design language

_2026-12-14. Direction from the maintainer: familiar like Android/iOS, **not** a clone of either.
Borrow the grammar, not the chrome._

## Scope: system identity and app freedom

The visual language and layout constants below guide the mOS shell and its
default controls. They are optional starting points for app content. Apps may
have their own typography, artwork, geometry, controls and navigation within
the app area. They do not need to resemble Settings or each other.

The common contract is system navigation, legibility, bounded resources and
e-ink refresh behavior. See `docs/APP-EXPERIENCE.md` for the ownership boundary,
existing SDK support and the acceptance milestone for distinct app designs, and
`docs/ARCHITECTURE.md` for how core apps integrate without sharing one
template. Distinct looks plus shared context (book, note, recording, calendar
day, file) is the core-app goal.

## Familiar grammar (keep)

- A **home screen of apps**: a 4-column grid of icons with labels, several pages, page dots.
- A **pinned row** at the bottom (3–4 apps that never move).
- A **status line**: time, battery, network — small, quiet, always in the same place.
- **Press an icon, the app opens. HOME returns. Back goes one level.** Settings is an app.
- **Empty states are text-first** with one obvious action.
- **One-hand reach**: primary actions in the lower half.

## mOS identity (our own)

Apps draw inside the area below the shell's status line (`api->width/height`).
Do not copy a standalone firmware's top battery readout or reserve another
status band. Start app titles/content near the top of this area and keep
touch targets aligned when reclaiming that space. Reader margin preferences
are content typography, separate from the shell's status area.

- **Ink, not glass.** 1-bit first; white paper, black ink, no grey gradients, no shadows,
  no translucency, no colour. Gray exists only for photos and antialiased reading text.
- **Type-led.** Labels and numbers carry the interface; icons are thin 1-bit glyphs, not
  filled pictures. Generous sizes and real spacing beats decoration.
- **Hairlines and inversion.** Separation with 1 px rules; selection and emphasis by
  inverting (black field, white text), not by colour or elevation.
- **Restrained geometry.** Small radii (2–6 px), square-ish tiles, no squircles, no
  pill-shaped dock, no "glass" bar. Corners are a detail, not the identity.
- **Quiet by default.** No animation loops, no badges unless asked, no per-second redraws.
  A refresh is a deliberate event.
- **A mark, not a costume.** A small mOS wordmark or glyph on home/standby is enough
  identity. Do not import iOS's status layout, SF-like label sizing, or icon artwork, and
  do not import Material's shadows, ripples or FABs.

## Layout constants (start here, tune on device)

| element | value |
|---|---|
| margins | 28–40 px (from `UiSx`/panel width) |
| grid | 4 columns, icon 76–84 px, label ~28 px, row pitch ≥ icon + label + 20 |
| pinned row | optional outlined strip or bare icons, never a translucent bar |
| status line | 40–44 px tall, time left, battery/network right, hairline under |
| page dots | 10–12 px, above the pinned row |
| radii | tiles 6 px, cards 10 px, never > 12 |
| type | body 30–36 px on 684 wide; captions 24–26; numerals can be large |

## Process

1. Do not lock a comp before the shell renders. W3 produces **three home variants in the
   simulator** (PNG frames), all within these rules:
   - A: pure grid + status line (most familiar, least chrome).
   - B: grid + one "continue reading" card at the top (device-specific value).
   - C: grid + a recent-apps row above the pinned row (phone-like switcher hint).
2. the maintainer picks one (or asks for a mix); then we refine spacing on the panel.
3. The old iOS comps in `docs/design/iphone/` are **explored direction, not the spec**.

## Anti-goals

- Recreating an iPhone/Android screen pixel-for-pixel.
- Copying Apple/Google icon artwork, fonts or exact status-bar composition.
- Adding visual complexity the e-ink refresh cannot justify.
