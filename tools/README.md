# mOS tools

| directory | purpose |
|---|---|
| `firmware/` | mOS flash/backup/monitor scripts |
| `device.py` | turn file transfer on and off and copy files, over the USB cable ([guide](../docs/TRANSFER.md)) |
| `emu/` | esp-emu harness: boot a built `os/` image and capture screenshots |
| `mospkg/` | app package tool: `new`, `pack`, `inspect`, `install-check`, `icons` |
| `send-to-mos/` | PC/phone uploader for the Read later inbox |
| `dict/` | WordNet `.mosdict` generator for the Dictionary app |

The vendor CloudZao tools (asset generators, vendored ELF ABI 1 SDK, e-book
converter, font tools, release scripts) now live under `vendor/tools/` and are
described by `vendor/tools/README.md`.

Quick reference:

```sh
python tools/mospkg/mospkg.py new my-app -d ~/work
python tools/mospkg/mospkg.py pack ~/work/my-app
python tools/mospkg/mospkg.py install-check ~/work/my-app/my-app.mospkg
tools/emu/run.sh --build-dir <name> --rebuild
```
