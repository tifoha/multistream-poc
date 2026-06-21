# multistream_poc

Standalone proof-of-concept for [PixelPilot_rk](https://github.com/OpenIPC/PixelPilot_rk)'s
planned multi-stream switching feature (see its `docs/multi-stream-switching-plan.md`).
Isolated on purpose: no GSMenu, OSD, DVR, IDR/liveness tracking, or YAML config —
just two independent GStreamer-RX-to-MPP-decode pipelines sharing one DRM video
plane, switched instantly on keypress.

`src/drm.c`/`src/drm.h` are copied verbatim from PixelPilot_rk (proven-correct
KMS code, intentionally not reimplemented here — the only things actually being
tested are concurrent MPP decode and the shared-plane FB_ID handoff).

## What this validates

1. Two MPP decode contexts running concurrently on the RK3588 decode block
   without starving each other.
2. One DRM video plane, fed by whichever stream is "active," flipped via a
   keypress — no GStreamer/MPP reinit, no plane changes, just a different
   `FB_ID` on the next atomic commit.
3. The "only the active stream signals the display thread" pattern from
   Phase 1 of the multi-stream plan.

## Build

```
cmake -B build
cmake --build build -j$(nproc)
```

## Run

Terminal 1 — synthetic test sources (smpte bars on :5600, bouncing ball on :5601):
```
./start_test_sources.sh
```

Terminal 2 — the POC itself:
```
./build/multistream_poc            # ports 5600/5601, h265 (default)
./build/multistream_poc 5600 5601 h264   # explicit ports + codec
```

Keys (raw mode, no Enter needed): `s` / space = switch to next stream,
`1`/`2` = select directly, `q` = quit.

## Known simplifications vs. the real plan

- Hardcoded to 2 streams (the real plan targets N, with Phase 5 finding the
  real ceiling — this POC is for validating the mechanism, not measuring
  scale).
- No resolution-change handling beyond what `init_buffer` already does on
  first frame.
- No graceful reconnect/liveness — if a GStreamer source dies, that stream's
  `decode_loop` just blocks; fine for a POC, not for production.
