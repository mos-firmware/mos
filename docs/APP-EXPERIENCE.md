# Independent app experiences on the mOS backbone

Direction from the maintainer, 2026-12-15: developers must be able to build apps with
distinct visual identities and behavior while using mOS platform services.
This document records the product contract and a proposed acceptance milestone;
it does not claim the entire milestone is implemented.

## Ownership

| Developer owns | mOS owns |
|---|---|
| App layout, screens, internal navigation and interaction model | Launch, lifecycle, Home, system Back routing and return to the shell |
| Artwork, icons, visual hierarchy and custom controls | Status area, trusted permission prompts and system overlays |
| Typography choices within supported rendering capabilities | Font services, input delivery and optional system keyboard |
| App state, documents and application logic | Scoped storage, permission checks and available device/network services |
| What needs repainting and when to request presentation | Panel access, refresh scheduling and power policy |

The mOS theme describes the shell and optional default widgets. It must not
become a mandatory app template. Common navigation does not imply identical
toolbars, lists, title placement, button shapes or screen composition.

Apps occupy the drawable rectangle reported by `api->width/height`, below the
current shell status line. They may fill that rectangle with their own design.
They must preserve a dependable route Home and cooperate with system overlays,
sleep and unload. Hiding system chrome for an immersive app would require a
separate, explicit shell/SDK contract; it is not promised by today's API.

## Rendering choices

Developers can use standard widgets for convenience, draw their interface on a
canvas, or combine the two. The canvas must be a supported authoring path with
input and lifecycle coverage, rather than a demo-only exception. A developer
should be able to ship an original interface without depending on private LVGL
or ESP-IDF APIs, recompiling mOS, or changing other apps.

Examples of distinct experiences include a notebook with a paper-like writing
surface, an instrument-style calculator with a large numeric display, and a
calendar organized around a spatial month grid. A generic title/list/footer
screen with different labels would not demonstrate this requirement.

## Core integration vs community independence

Core mOS apps additionally participate in the integration vision in
`docs/ARCHITECTURE.md`: readable/writable shared user-area files, public
host services (reading context, now-playing/audio, microphone/WAV capture,
intent/deep-link hooks) and shell quick actions. Integration never means
including another app's files, reading another app's private data or depending
on its running process. Shared contracts are public, append-only and usable by
community apps too.

## What exists and what remains to prove

Observed in source on 2026-12-15:

- `sdk/include/mos_api.h` exposes positioned widgets, limited widget styling,
  images, canvas primitives, text measurement, bitmap blits and touch events.
- `os/components/shell/shell_api.c` implements canvas creation, drawing,
  touch delivery and presentation. `sdk/samples/canvas_demo/canvas_demo.c`
  demonstrates app-owned graphics without direct LVGL dependencies.
- Widget styling currently exposes size/alignment, border, radius and inversion;
  it is not an arbitrary stylesheet or a complete custom typography API.
- The API declares font loading by family/path, but a declaration does not prove
  package-local fonts or arbitrary TTF work on device. Current STATE explicitly
  records SD/TTF fonts as unsupported for native Reader.
- Packages use the shared native firmware process. They do not provide Android-
  or iOS-style process isolation; visual freedom does not change that limitation.

Before promising a complete customization SDK, audit device/simulator parity
for canvas memory limits and allocation failures, clipping, bitmap ownership,
touch coordinates, focus, text entry and overlays. Establish supported asset
formats, font locations, glyph coverage and licensing requirements. Measure
actual refresh and memory behavior on the panel. Do not advertise unrestricted
fonts, rich gestures, secure isolation or unrestricted background execution.

## Acceptance milestone

The core maintainers own the shared contract; each app has its own named owner.
A comparison should show three independently packaged apps with recognizably
different compositions, including a canvas-led app and one mixing custom
graphics with editable text or standard widgets.

For each app, require:

1. A short design brief identifying its visual identity and one user action
   with a testable outcome. Capture simulator screens and exercise that action;
   screenshots alone do not verify behavior.
2. Public-SDK-only build, package and install checks on Linux. No cross-app
   dependencies or firmware changes to install the app.
3. Functional checks for input, save/reopen, Home, Back, relaunch and opening a
   different app. Exercise an allocation/resource failure and missing optional
   capability. Retain test evidence and clearly mark unverified device checks.
4. UI/simulator checks and physical panel review for readable text, usable touch
   targets, no unintended continuous redraw and acceptable refresh behavior.
   Keep 1-bit-first rendering, no animation loops and coalesced presentation.

Record any missing capability as a shared SDK task with named consumers. Append
ABI fields only when necessary; update runtime, simulator, host mocks and docs,
and verify old binaries plus new apps on hosts missing the new optional fields.
Keep default widget behavior compatible. Independent app updates must preserve
user data and a known-good rollback package.
