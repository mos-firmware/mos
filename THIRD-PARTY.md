# Third-party code and assets

| what | where | licence |
|---|---|---|
| CloudZao Metalio-E-INK4-Plus firmware 2.0.90 (display driver, book engine, cellular and other libraries, fonts) | `vendor/` submodule, not copied here | MIT; parts carry their own licences, see that repository |
| eBrowser engine, modified | `os/components/web_engine/` | MIT, `LICENSE` in that folder |
| minimp3 | `services/audio/third_party/minimp3/` | see `LICENSE` in that folder |
| quirc QR reader | `services/camera/third_party/quirc/` | see `LICENSE` in that folder |
| WordNet 3.1 data | `services/dictionary/data/` | WordNet licence in that folder |
| Noto Sans and Noto Serif, converted | `os/components/reader/fonts/noto.bin` | SIL OFL 1.1, `OFL.txt` in that folder |
| Montserrat, from LVGL | `os/components/shell/assets/mos_font_*.c` | see the README in that folder |
| Font Awesome Free, converted | `os/components/shell/assets/mos_icon_30.c` | icons CC BY 4.0, font SIL OFL 1.1 |
| CrossPoint logo | `os/components/shell/assets/firmware_crosspoint.h` | MIT |

LVGL, FreeType and other ESP-IDF components are downloaded by the build and keep their own licences.
