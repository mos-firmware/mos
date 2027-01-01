# `services/cellular` — NT26 4G modem (W24, phase 1: data)

Cellular data on the domestic 470 ("the Plus of the Plus"). Phase 1 brings the
modem up, registers, gets an IP and lets the net service route traffic over it.
Voice/telephony is phase 2 and depends on W20 audio; nothing here dials.

The module does **not** speak AT on the wire. It speaks a framed UART-ethernet
protocol at 2 Mbaud with MRDY/SRDY flow control; AT commands travel as one frame
type inside it. The framing, handshake and state machine are the vendor's
(`main/boards/common/board/uart_eth_modem.*`), ported rather than reinvented.

## Files

| file | role |
|---|---|
| `include/mos_cellular.h` | public C contract: init/start/stop/enable, status, link callback, AT passthrough |
| `mos_cellular.cc` | service: NVS settings (`network/hardware`, `network/cell_enabled`), one worker task, modem lifecycle, cached status, link events |
| `mos_cell_modem.{h,cc}` | ported framed driver: UHCI RX, TX task, handshake, MRDY/SRDY state machine, AT tunnel, iot_eth netif |
| `mos_cell_frame.h` | the 4-byte wire header, extracted from the driver so it can be unit-tested |
| `mos_cell_policy.{h,c}` | pure lifecycle/retry/link-transition policy (host-tested, no ESP-IDF) |
| `mos_cell_uhci.{h,cc}` | vendored UHCI DMA controller (`78/uart-uhci` 0.2.2, Apache-2.0), class renamed |
| `iot_eth/` | vendored `espressif/iot_eth` 0.1.0 (Apache-2.0): driver → esp_netif glue, so no component-manager download |
| `host_test/` | frame-header + lifecycle/retry-policy host tests (`run.sh`, no ESP-IDF) |

Device wiring (470, from the vendor board config): UART2, TX GPIO58, RX GPIO59,
MRDY GPIO60 (host busy), SRDY GPIO3 (module busy). The module is the slave; the
host drives MRDY.

## Threads and ownership

```
app_main ─ mos_net_init ─ mos_cellular_init ─ mos_net_start
                                   │
                     one worker "mos_cell_svc" (6144 B)
                       probe AT → start modem → poll CSQ/COPS
                                   │
   MosCellModem ─ mos_cell_main (event queue, MRDY/SRDY state machine)
                ─ mos_cell_init (AT init sequence, iot_eth, netif)
                ─ mos_cell_tx   (every frame: AT, handshake, ethernet)
```

Only the worker touches the modem object; readers copy a mutex-protected
snapshot. The modem's tasks take no service lock, so teardown can join them.
`mos_cellular_at()` takes the "in use" semaphore that teardown also takes, so a
diagnostic AT command cannot race a delete.

## Data path and interface selection

The modem brings up an `esp_netif` (ethernet, DHCP client, NAT to 192.168.10.x
as configured by the vendor's init sequence). The **net** component decides
which netif is the default route:

| `net/mode` | Wi-Fi | cellular | default route |
|---|---|---|---|
| `auto` (default) | joined if credentials exist | started | Wi-Fi while connected, cellular otherwise |
| `wifi` | joined | `CFUN=0` (data + registration off) | Wi-Fi |
| `cellular` | disconnected (credentials kept) | started | cellular |

Switching also re-applies that interface's DHCP DNS servers and clears the
lwIP DNS cache; the vendor avoids the problem by swapping board objects and
rebooting. Mos applies the change live, but a restart is still the clean way to
apply it (cached clients, open sockets). `mos_net_set_mode(MOS_NET_MODE_CELLULAR)`
is refused when the persisted probe says the unit is Wi-Fi only.

## Settings (NVS)

| namespace/key | values | meaning |
|---|---|---|
| `network/hardware` | `-1` / `0` / `1` | undetected (default), Wi-Fi only, cellular + Wi-Fi — vendor-compatible, survives wiping Mos settings |
| `network/cell_enabled` | `0` / `1` | user switch; off sends `AT+CFUN=0` and stops data/registration |
| `net/mode` | `0` / `1` / `2` | auto / wifi / cellular (net component) |

## First-boot detection

At boot the worker probes once (AT at 2 Mbaud, then 3 Mbaud fallback, ~3 s worst
case) **only when `network/hardware` is unset**. It waits until 3 s after service
init first, because the module cold-boots on the P14 rail the moment the board
powers up (the vendor probe does the same). A responsive module is stored as
`1`, silence as `0`; a resource/driver error leaves it unknown and is retried on
the next manual start. After the first boot, a Wi-Fi-only unit never touches
UART2 again. The probe runs on the worker, so the shell is not delayed.

## Power

There is no modem power-enable line: the module shares the P14 rail with the
Bluetooth chip and the speaker amplifier, so it is powered whenever the board is
on. What we can do in software is `AT+CFUN=0` (vendor behaviour) — radio,
registration and data off, rail still powered. That is the "cellular off" state
(`network/cell_enabled=0`, `mos_cell_state_t` = `off`).

Cost estimate (no measurement possible without the device; vendor uses the same
sleep configuration):
* registered, idle DRX, `AT+ECSCLKEX=1,3,30` (modem sleep): ~2–5 mA
* registered + periodic data: ~20–80 mA average, 0.5 A peaks during TX
* `CFUN=0`: ~1 mA or less on the modem, UART idle
* UART2 @ 2 Mbaud + MRDY/SRDY when the link is idle: negligible

To measure: put a USB power meter (or the BQ27220 gauge, `mos_hal_battery_percent`)
on the device in four states — airplane (CFUN=0), registered idle, HTTPS every
30 s, and no modem (hardware probe says absent).

## Vendor code reused

| vendor path | what was kept |
|---|---|
| `main/boards/common/board/uart_eth_modem.{h,cc}` | framing, handshake magic, MRDY/SRDY state machine, UHCI RX pool, TX queue, init sequence (`ECNETCFG nat`, `CFUN=1`, `CPIN?`, `CEREG=2`, `CLIP=1`, `ECNETDEVCTL=2,1,1`, `ECSCLKEX`), AT tunnel, `iot_eth` netif |
| `components/78__uart-uhci` | the whole UHCI DMA controller |
| `components/espressif__iot_eth` | driver → `esp_netif` glue |
| `main/boards/common/board/dual_network_board.cc` | `network/hardware` detection semantics, `CFUN=0` off path, "switch needs a restart" |
| `main/boards/common/board/nt26_board.cc` | lifecycle ideas: user switch, event mapping, no-SIM keeps AT alive |

Adapted for IDF 6.1 / Mos: IDF task creation instead of `FirmwareCreateTask`,
no board/UI/LVGL dependency, MAC fallback for a chip without EMAC, service
settings in NVS instead of the vendor `Settings`, SRDY pull-up for units with no
modem, and a link callback instead of the board singleton.

## Build and test

```sh
cd os && . ~/esp-idf/export.sh
idf.py -B build/w24 -DIDF_TARGET=esp32s31 build

# frame-header + lifecycle/retry policy tests (any PC)
bash services/cellular/host_test/run.sh
```

Lifecycle hardening (P2-16): the net service's start/stop request is kept
separate from the user switch (`net_requested` + `enabled`), so turning the
control-centre cellular switch off then on restarts the modem when the mode
allows it. Transient init/registration-timeout failures retry with 1/2/4/8/15 min
backoff (tearing the modem down before restart); no-SIM, denied registration,
absent hardware and Wi-Fi-only units never enter a retry loop. The worker's
500 ms IP poll now reconciles loss and recovery through the same link callback
as modem events, and signal/registration refresh runs while the AT channel is
initialized, not only while data is up.

Build result (2026-12-14, IDF 6.1, esp32s31): clean, zero warnings, from a
scratch build dir. App image 1,741,888 bytes (+90 KB over the pre-W24 core at
1,649,552); `libcellular.a` 29.8 KB flash, 1.2 KB DIRAM (`bss` 12 B — buffers are
heap). The +90 KB also covers the lwIP DHCP client, `esp_netif` ethernet setup
and the iot_eth glue that the image did not previously link.
Runtime internal RAM while running ≈ 26 KB (RX pool 4×1.6 KB, reassembly 1.6 KB,
task stacks 16 KB, queues/object ~1.5 KB); idle before start ≈ 6 KB (worker stack).

## Expected logs and manual steps

### A. No SIM (or a Wi-Fi-only unit) — testable without a SIM

Boot with the SIM tray empty, `net/mode=auto`:

```
mos.cell: init: hardware=-1 enabled=1
mos.cell: state off -> detecting
mos.cell: hardware present: NT26 modem answers on UART2 (persisted)   # or absent, Wi-Fi only
mos.cell: state detecting -> starting
mos.cell.modem: Starting cellular modem
mos.cell.modem: Detecting modem...
mos.cell.modem: Checking network configuration...
mos.cell.modem: Checking SIM card...
mos.cell.modem: SIM not ready, keep AT channel alive (no network)
mos.cell: state starting -> sim-missing reason=sim
```

With no modem (`network/hardware=0` cached, or the probe finds nothing):

```
mos.cell: init: hardware=0 enabled=1
mos.cell: state off -> unavailable
mos.net: mode=auto
mos.net: wifi: ... (normal Wi-Fi path; cellular is never started)
```

Steps: flash, open COM5 at 115200, look for the lines above. `mos.net: route ->`
must never say `cellular`. The shell must boot normally; the Wi-Fi-only path is
unchanged.

### B. With a SIM — registration + IP + one HTTPS request

1. Insert an activated voice/data SIM in the **external** slot.
2. Boot `net/mode=auto` with no stored Wi-Fi, or set `net/mode=cellular`.
3. Expect, in order:

```
mos.cell: init: hardware=1 enabled=1
mos.cell: hardware present: NT26 modem answers on UART2 (persisted)
mos.cell: state detecting -> starting
mos.cell.modem: Starting cellular modem
mos.cell.modem: Checking SIM card...
mos.cell.modem: Querying modem info...
mos.cell.modem: Waiting for network registration...
mos.cell: state starting -> registering
mos.cell.modem: Starting network device...
mos.cell.modem: Starting handshake...
mos.cell.modem: Handshake successful
mos.cell.modem: Modem initialization complete!
mos.cell: state registering -> online
mos.cell: data up, ip 10.123.45.67
mos.net: route -> cellular (10.123.45.67)
mos.cell: operator "<network name>"
```

4. HTTPS proof (no shell network screen yet): build with the optional selftest,
   which waits for the cellular route and GETs `https://example.com/` once:

```sh
idf.py -B build/w24selftest -DIDF_TARGET=esp32s31 \
       -DCMAKE_C_FLAGS="-DMOS_CELL_SELFTEST" build
```

   Expect `mos: cell selftest: rc=0 http=200 latency=...ms`. This also proves
   DNS, TLS, the CA bundle and the default route, not just the modem link. The
   selftest is off in release images.

5. Signal: `mos.cell: operator "..."` and the CSQ refresh every 30 s; read the
   full snapshot with `mos_cellular_status()` / `mos_net_active_link()`.

## Risks and open items

* **Framing timing.** 2 Mbaud with ~1.2 ms per 300-byte frame and a 100 µs ACK
  window is the vendor's proven configuration, but it is sensitive to MRDY/SRDY
  latency. The port keeps the vendor's timings unchanged; any change here needs
  a scope on SRDY. If frames are dropped, the first knobs are `kAckTimeoutMs`
  (100 ms) and the UHCI idle timeout (500 ms).
* **No reset line we can pulse.** The vendor resets the modem only via the
  shared P12 line, which is also the touch reset and must stay high at runtime
  (P0.3, named in the task brief, is the vibration motor). A weak
  `mos_hal_cellular_reset()` hook is called at start when the HAL provides one;
  today it is unused. Reset therefore relies on `AT+ECRST` in the init sequence.
* **Power.** No hardware off. `CFUN=0` is the only lever; the modem keeps
  drawing its sleep current. If a future board revision adds a dedicated enable
  line, wire it through the same HAL hook.
* **Antenna/SIM wiring.** No SIM → `sim-missing`, no retry until a restart or a
  re-enable (the vendor behaves the same). A missing or detached antenna shows
  as registration timeout (60 s) → `error`, retried with 1/2/4/8/15 min backoff.
  Both are logged, not fatal to the shell.
* **Two default routes.** lwIP has one default netif and one global DNS server
  list; the net component re-applies DNS on every switch and clears the cache,
  but an in-flight request started on the old interface will fail rather than
  migrate. Documented; apps should retry.
* **Vendor `iot_eth` 0.1.0** is pinned. IDF 6.x is fine; it must not be built
  with `CONFIG_ESP_NETIF_L2_TAP` (the vendored glue has an upstream bug there).
* **IMEI/ICCID/phone numbers** are never logged. The AT passthrough is for
  diagnostics and phase 2 only.

## Phase 2 (telephony) — plan, not built

1. **Service**: new `mos_telephony` component on top of `mos_cellular_at()`
   (the framed AT tunnel already works for `ATD`, `ATA`, `ATH`, `AT+CLCC`,
   `AT+CLIP=1`). Keep the call state machine off the UI thread.
2. **Audio route**: the NT26's voice path is I2S through the ES8311, while the
   BT audio chip owns the normal speaker path; expander **P06** selects which one
   feeds the amplifier (`MOS_IO_AUDIO_SEL`, 0 = BT chip, 1 = cellular). Entering
   a call must set P06=1 and open the ES8311 I2S path (W20 owns the audio HAL),
   then restore P06=0 on hangup. The 397 board uses a PA switch instead — keep
   the route per board, not per call.
3. **Call state**: `+CLCC` polling (1.5 s) is the vendor's source of truth;
   `RING`/`+CLIP` URCs open the incoming screen; `NO CARRIER` ends the call.
   Volume via `AT+CLVL=3,<0..100>` (speaker-only path).
4. **Contacts and log**: JSON on SD under `metalio/e-ink/system/telephony/`
   (`contacts.json`, `call_log.json`) with atomic writes, as the vendor does;
   no NVS for lists.
5. **UI**: dialer, incoming, in-call, contacts, call log in the shell; all text
   in 1-bit, no animation. Requires W20 audio for the speaker path.
