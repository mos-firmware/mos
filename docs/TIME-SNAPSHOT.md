# Public local-date/time snapshot (P1-09)

## User outcome

Apps such as Notes and Calendar can create a timestamp or select "Today" using
the device's coherent local Gregorian date/time instead of guessing UTC.
Existing UTC-only apps keep `api->time_epoch()` unchanged; old tables/missing
capability/NULL callback keep their existing fallback.

## Public ABI (append-only)

- Capability: `MOS_CAP_LOCAL_TIME = 1ull << 17` (after audio session bit 16),
  advertised by the runtime for every app (core host service, no new manifest
  permission).
- Field appended at the very END of `struct mos_api` after `audio_prev`, with
  every prior field/offset preserved:
  `mos_result_t (*local_time_snapshot)(void* host, mos_local_time_snapshot_t* out, uint32_t out_size)`.
- Snapshot: `mos_local_time_snapshot_t`, version
  `MOS_LOCAL_TIME_SNAPSHOT_VERSION` = 1, fully owned scalars:
  - `struct_size`, `version`
  - `valid` (1 usable, 0 unknown/unset/out of range)
  - `offset_min` (fixed minutes east of UTC, clamped `-840..840`)
  - `utc_epoch` (int64 UTC seconds since 1970-01-01; 0 when unset)
  - local Gregorian `year`, `month`, `day`, `hour`, `minute`, `second`
  - `weekday` (0 = Sunday .. 6 = Saturday)

Caller zeroes, sets `struct_size = sizeof(*out)` and `version = 1`, passes
`out_size = sizeof(*out)`. Errors leave the caller output untouched:

- NULL/short `out_size`/`struct_size` or `out_size` mismatch:
  `MOS_ERR_INVALID`
- unsupported version: `MOS_ERR_UNSUPPORTED`
- missing `MOS_CAP_LOCAL_TIME`: `MOS_ERR_DENIED`

## Clock and range policy

- UTC epoch `<= 0` is the existing "clock not set" sentinel.
- Supported local dates are Gregorian years **1970..2099**, using the existing
  pure civil core. The fixed persisted `locale.tz_offset_min` (default 0,
  clamp `-840..840`) is applied; no timezone database or DST rule is invented.
- Unset clock, positive extremes whose local date falls outside 1970..2099, or
  values that would overflow are returned as `MOS_OK` with `valid=0` and all
  local date fields zero. Raw positive `utc_epoch` and clamped `offset_min` are
  still reported. Never invent "today".
- Extreme epochs are bounded before addition/conversion; no signed overflow or
  undefined behavior.

## Coherence and side effects

The native query `mos_svc_time_snapshot()` validates first, samples UTC once
and reads the persisted/defaulted/clamped offset once through a read-only
helper, then calls the shared pure builder. It does not use libc
`localtime`/`mktime` or mutate process `TZ`; native `time_epoch()` semantics
are unchanged.

## Shared implementation and parity

- Single portable civil/snapshot implementation: `sdk/include/mos_time_math.h`
  (freestanding static-inline, only `mos_api.h` types; no libc/TZ/OS deps).
  Native `os/components/services/mos_time_core.c` is thin wrappers over it
  keeping the existing `mos_datetime_t` API/layout via explicit field conversion;
  `mos_time_format_clock` stays native with `snprintf`. Native
  `os/components/services/mos_time_snapshot.c` is a thin builder wrapper.
- Native contract: `os/interfaces/mos_time_snapshot.h`; service implementation
  in `mos_services.c`; runtime wrapper `abi_local_time_snapshot` in
  `os/components/runtime/mos_abi.c`.
- SDK logger `sdk/host/mos_host.c`, shared mock `sdk/host/mock_host.h`, and
  simulator `sim/sim_api.c` include only the portable SDK helper (no private
  OS relative includes) and read `locale.tz_offset_min` with the same
  default/clamp. Runtime host stubs add a controllable snapshot without
  changing existing assertions.
- Consumer sample: `sdk/samples/local_time/local_time.c`; simulator script:
  `sim/scripts/local_time.script`.

## Tests

- Services host tests: `bash os/components/services/host_test/run.sh` (existing
  tests retained; appended `test_time_snapshot` covers fixed offsets,
  day/year/leap boundaries, clamp, unset/out-of-range, extremes, validation).
- Runtime host tests: `bash os/components/runtime/host_test/run.sh`.
- SDK logger consumer:
  `cc -I sdk/include sdk/host/mos_host.c sdk/samples/local_time/local_time.c -o <out> && <out>`.
- Standalone SDK-only compile fixture (from a copied `sdk/` tree, no OS sources):
  `cc -I <sdk>/include -DMOS_LOCAL_TIME_SDK_FIXTURE_MAIN <sdk>/samples/local_time/sdk_only_fixture.c -o <out> && <out>`.
- Simulator consumer: `sim/run.sh local_time` (builds sample, runs
  `sim/scripts/local_time.script`).

The conversion was compared with Python's `datetime` at 55,248 points, including leap days and extreme dates.

SDK-only mock regression: `cc -I <sdk>/include <sdk>/host/tests/local_time_fixture.c -o <out> && <out>`.
