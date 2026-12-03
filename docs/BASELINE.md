# Baseline — Phase 0

Status: **helper-side and verification guardrails measured; in-game mod-side rows
pending.** This file is the Phase 0 baseline of record for `docs/ROADMAP.md`.
Later phases must name the row they improve or the failure they remove.

Measured on the v0.9.1 tree plus the Phase 0 timing instrumentation (commit
recorded at the bottom). Protocol remains v8; no runtime behavior changed by
Phase 0.

## What was added

- `debug-timing` Geode setting, off by default. It is plumbed through
  `RecorderSettings` and the helper launch args.
- Mod-side per-session histograms for capture total, queue reserve, render,
  readback, queue publish, video/audio socket send, and `FINAL` round-trip.
  p50/p95/max are logged once per session.
- Mod-side startup marks for audio tap, helper spawn, video connect, audio
  connect, queue/FBO setup, first frame, and total `Recorder::start()` wall time.
- Helper `--debug-timing`: one line per session with startup, first frame,
  receive loop, encoder stop, audio join, crop normalization, mux, publish, log
  copy, finalize, and total wall time.
- `scripts/run-helper-tests.sh`: runs the existing protocol matrix with fresh
  output paths and asserts success, abort artifacts, invalid-setting rejection,
  and `/dev/shm` cleanup. Phase 1 extends it with the failure cases below.

Timing is disabled by default. The disabled path costs one relaxed atomic load
per recorded stage. Histograms use 256 log buckets (~12.5 % resolution) and are
clamped at 1000 s, which is enough for p50/p95 guardrails.

### Metric meanings

| Metric | Source | Meaning |
|---|---|---|
| `frame` | mod, `captureFrame` | Game-thread cost from queue reserve through publish, including render and readback |
| `reserve` / `publish` | mod, `FrameQueue` | Bounded queue handoff cost; expected to be sub-millisecond |
| `render` | mod, `RenderTexture::capture` | `node->visit()` into the FBO |
| `readback` | mod, `RenderTexture::capture` | Synchronous `glReadPixels` |
| `video send` | mod, video worker | `IpcClient::sendFrame` header + payload write |
| `audio send` | mod, audio worker | `AudioIpcClient::sendPcm` header + payload write |
| `finalize` | mod, video worker | `IpcClient::finish` round trip to helper `FinalStatus` |
| `startup *` | mod, `Recorder::start` | Main-thread stages; `total` and `first frame` are the UX-relevant numbers |
| helper `startup` | helper | Process start → video receive loop |
| helper `first_frame` | helper | Process start → first frame written to ffmpeg |
| helper `receive` | helper | Video receive loop wall time |
| helper `stop_encoder` | helper | Close stdin + `waitpid` for ffmpeg |
| helper `finalize` | helper | Receive end → published file |
| helper `total` | helper | Process wall time |

Helper-only numbers are useful for the encoder path, but they do **not** replace
the in-game rows: the protocol harness sends video as fast as the helper accepts
it, while the game is paced at 60 fps and pays render/readback on the game
thread.

With `debug-timing` on, `frame` includes the small histogram lock/record overhead
for the other stages. The same overhead is present before and after a phase, so
before/after comparisons remain fair; absolute p50 values are slightly
conservative.

## Environment

| Item | Value |
|---|---|
| OS / kernel | Fedora Linux 45, kernel 7.3.6-300.fc45.x86_64 |
| GPU | AMD Radeon RX 7700 XT (Navi 32) |
| Mesa / OpenGL | Mesa 26.2.7, OpenGL 4.6 |
| Bottles | Flatpak 1.18.6, `com.usebottles.bottles` 67.7, bottle `Geometry-Dash` |
| Encoder | FFmpeg 7.1.3 inside the Bottles sandbox, `av1_vaapi` on `/dev/dri/renderD128` |
| Mod/helper | v0.9.1 + Phase 0 instrumentation, protocol v8 |
| Test input | `scripts/helper-selftest.py`, 120 frames, 48 kHz stereo sine |

The checked-in runner defaults to running `helper/bin` directly. Those host runs
use host FFmpeg (9.0.2) and show higher crop/mux times than the sandbox. The
measured rows below use `USE_FLATPAK=1` to match the real launch path.

## Measured helper baseline — 1080p/60

Three runs per configuration, 120 frames, Flatpak sandbox. Values are the median
of the three runs; parentheses show the min–max spread for the stages that
matter most.

| Helper stage | Audio on | Audio off |
|---|---:|---:|
| Startup (process → receive loop) | 42.3 ms (22.4–46.7) | 35.6 ms (25.6–67.2) |
| First frame (process → first ffmpeg write) | 81.1 ms (61.8–87.8) | 75.1 ms (67.1–110.9) |
| Receive loop | 916.9 ms (908.2–932.7) | 878.4 ms (875.1–883.4) |
| Stop encoder (`waitpid`) | 8.2 ms | 8.6 ms |
| Audio tail join | 0.0 ms | 0.0 ms |
| AV1 crop probe / normalize | 19.3 ms | 20.0 ms |
| Audio mux | 21.1 ms | 0.0 ms |
| Publish / copy | 0.1 ms | 0.1 ms |
| Log copy | 0.06 ms | 0.05 ms |
| Finalize (receive end → publish) | 48.1 ms (47.7–54.7) | 28.4 ms (27.3–29.2) |
| Total process wall | 1014.1 ms (985.1–1027.1) | 943.2 ms (929.1–977.9) |

Interpretation:

- At 1080p/60, the helper sustains roughly 7.3–7.7 ms per frame in this
  unpaced harness (~130 fps), so the encoder is not the 60 fps ceiling on this
  GPU for this synthetic input. Real gameplay content will be heavier.
- `Finalize` is dominated by crop probe + audio mux. Audio costs about 20 ms
  finalize wall time and about 21 ms of mux at this length.
- Startup is tens of milliseconds, but this is only the helper side. The mod
  blocks on two `connectLoopback` retry loops (worst case 400 × 25 ms each) and
  that is what the in-game startup row must expose.

### Existing verification matrix (Flatpak)

`USE_FLATPAK=1 ./scripts/run-helper-tests.sh` result: **9 pass, 0 fail**.

| Case | Result | Observed |
|---|---|---|
| 1080p/60 audio | PASS | `ok: true`, 120 frames, AV1 + FLAC 2.0, 2.0 s |
| 1080p/60 video-only | PASS | `ok: true`, 120 frames, no audio stream |
| Audio lead | PASS | 96,000 samples buffered, `stale 0, gap 0` |
| Double reset | PASS | 60 surviving frames, 48,000 samples, two discard lines |
| Extreme low (`q1/async64/b4/gop30`) | PASS | 120 frames |
| Extreme high (`q51/async1/b1/gop600/2x2`) | PASS | 120 frames |
| Explicit abort | PASS | exit 0, `recording aborted`, no MP4/status/log |
| Invalid quality rejected | PASS | `--global-quality 0` exits non-zero at parse |
| No `/dev/shm` leftovers | PASS | no `vaapi-recorder-*` paths after the matrix |

Representative timing from the same matrix:

```text
1080p audio: startup=47.95 first_frame=90.48 receive=927.60 stop_encoder=7.93 crop=21.33 mux=22.10 finalize=51.50 total=1027.12
1080p video: startup=70.00 first_frame=109.67 receive=888.91 stop_encoder=8.16 crop=21.99 mux=0.00 finalize=30.26 total=989.22
640x360 audio-lead: startup=41.36 first_frame=74.97 receive=117.39 stop_encoder=24.39 crop=22.16 mux=21.32 finalize=68.06 total=226.89
```

## In-game mod baseline — pending

These rows require a real game session with the `debug-timing` setting enabled.
They are the Phase 0 numbers Phase 3 (PBO) must beat and Phase 2 (async start)
must bound. Do not infer them from the helper table.

### Per-frame cost at 1080p/60

Fill one row per take. Use a 60-second take with the same level and camera path
when comparing rows. `frame` is the game-thread capture cost; `render` and
`readback` split it.

| Queue depth | Audio | `frame` p50 / p95 / max | `reserve` p50/p95 | `render` p50/p95 | `readback` p50/p95 | `publish` p50/p95 | `video send` p50/p95 | `audio send` p50/p95 |
|---:|---|---|---|---|---|---|---|---|
| 1 | on | pending | pending | pending | pending | pending | pending | pending |
| 1 | off | pending | pending | pending | pending | pending | pending | pending |
| 3 | on | pending | pending | pending | pending | pending | pending | pending |
| 3 | off | pending | pending | pending | pending | pending | pending | pending |
| 8 | on | pending | pending | pending | pending | pending | pending | pending |
| 8 | off | pending | pending | pending | pending | pending | pending | pending |

### Session counters and startup

Copy the `Frame handoff:` and `Timing startup:` lines from the Geode log. State
whether counters are per-attempt or per-session; `captured` resets on discard,
but `duplicated`, `dropped`, and audio counters do not.

| Queue depth | Audio | captured / sent / duplicated / dropped | audio produced / consumed / peak / dropped | startup total | audio | spawn | video connect | audio connect | setup | first frame | finalize |
|---:|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | on | pending | pending | pending | pending | pending | pending | pending | pending | pending | pending |
| 1 | off | pending | pending | pending | pending | pending | pending | pending | pending | pending | pending |
| 3 | on | pending | pending | pending | pending | pending | pending | pending | pending | pending | pending |
| 3 | off | pending | pending | pending | pending | pending | pending | pending | pending | pending | pending |
| 8 | on | pending | pending | pending | pending | pending | pending | pending | pending | pending | pending |
| 8 | off | pending | pending | pending | pending | pending | pending | pending | pending | pending | pending |

### How to collect the pending rows

1. Build and install: `./container/build-all.sh && ./scripts/install.sh`.
2. In Geode settings, enable **Log Timing Stats**.
3. For each queue depth / audio combination: set **Frame Queue Depth**, set
   **Record Game Audio**, launch the same level, and record 60 seconds.
4. From the Geode log, copy the two lines:
   - `Timing p50/p95 ms: frame ... reserve ... render ... readback ... publish ... video send ... audio send ...`
   - `Timing startup: total ... (audio ..., spawn ..., video connect ..., audio connect ..., setup ...); first frame ...; finalize ...`
5. Copy the final `Frame handoff: sent ...` line for frames/audio counters.
6. Run the manual checks in `docs/TESTING.md` sections 4-5 and note failures
   next to the row.

Worst-case main-thread block is the largest `startup total` observed across
takes. To exercise it deliberately, start a recording immediately after game
launch while the helper and FFmpeg are still cold.

## Known failure modes and named tests to add

These are the Phase 0 guardrails. Existing behavior is from code inspection and
the matrix above; the tests land with the Phase 1/2 fixes.

| Test name | Phase | Harness | Expected after fix | Current v0.9.1 risk |
|---|---|---|---|---|
| `drop-without-final-video` | 1 | selftest | Close video after N frames without `FINAL`; no MP4/status/log | EOF at the read loop does not set `failed`; a video-only session can publish a partial MP4 |
| `drop-without-final-audio` | 1 | selftest | Same with audio enabled; no artifacts | Saved today only because the audio EOF marks failure; pin it |
| `kill-after-n` | 1 | selftest | Abrupt client death/RST mid-stream; no publish, no orphan | Same EOF gap as above; no watchdog |
| `hung-client` | 1 | selftest | Handshake + frames, then stop reading; helper aborts within the watchdog window | Blocking sockets, no post-handshake timeout |
| `discard-path-failure` | 1 | helper fault injection or outcome unit test | Reset/restart failure exits cleanly; threads joined; no artifacts | Several reset error returns leave a joinable `audioThread`, risking `std::terminate` |
| `overlapping-start` | 2 | mod state test / extracted core | Start during `Finalizing` is refused or queued; no port/output reuse | `stop()` clears `m_recording` before workers finish |
| `full-queue` | 2/6 | `FrameQueue` unit test | Depth-1 producer yields duplicate markers, bounded memory, no audio drops | Behavior exists but is untested |
| `audio-only-lead` | 1 | selftest | PCM + `FINAL` with zero video frames has a defined outcome (clean reject or defined audio-only result) | Existing `--audio-lead` still sends video |
| `abort-before-audio-connect` | 1 | selftest | Abort after video handshake, before PCM connect: silent exit, no artifacts | Only covered manually in `TESTING.md` |
| `final-count-mismatch` | 1 | selftest, protocol v9 | Mismatched frame/sample counts are rejected, never published | `FINAL` carries no counts in v8 |
| `existing-output-suffix` | 1 | `run-helper-tests.sh` | Existing output gets `_2.mp4`; original untouched | Covered manually in `TESTING.md` section 3 |
| `artifacts-absent` | 1 | shared assertion helper | Every abort/EOF/watchdog path leaves no MP4/status/log and no `/dev/shm` leftovers | Abort paths are correct today; failure paths are not centralised |

## What later phases must cite

- **Phase 2 (async start):** `startup total` / `video connect` / `audio connect`
  from the pending in-game table; acceptance is `start()` well under 50 ms.
- **Phase 3 (PBO):** `frame`, `render`, and `readback` p50/p95 at
  1080p/60 for queue depth 3, audio on; also `duplicated`, `dropped`, and audio
  `dropped 0`.
- **Phase 1 (lifecycle):** removes the partial-publish and `std::terminate`
  failures above; the helper finalize numbers (48.1 ms audio / 28.4 ms video at
  1080p/60) are the "no regression" reference.
- **Phase 5 (encoder/mux):** helper `receive`, `stop_encoder`, `crop`, `mux`,
  and `total` from the measured table; acceptance is same or better finalize
  time and identical sync/quality.

## Reproduction

```sh
cd ~/gd-mod-workspace/vaapi-recorder
./container/build-all.sh
./scripts/install.sh

# Helper matrix in the production sandbox:
USE_FLATPAK=1 ./scripts/run-helper-tests.sh

# Direct host run (fast, host FFmpeg):
./scripts/run-helper-tests.sh

# Manual one-off with timing:
source container/env.sh
OUT="$OUTPUT_DIR/timing-test.mp4"
"$HELPER_BIN" --port 27183 --audio-port 27184 --token 123456789 \
  --width 1920 --height 1080 --fps 60 --codec 2 --global-quality 20 \
  --async-depth 4 --b-depth 1 --gop 120 --tiles 0x0 --tile-groups 1 \
  --output "$OUT" --ffmpeg /usr/bin/ffmpeg --device /dev/dri/renderD128 \
  --debug-timing >/tmp/opencode/helper-timing.log 2>&1 &
python3 scripts/helper-selftest.py --port 27183 --audio-port 27184 \
  --token 123456789 --width 1920 --height 1080 --fps 60 --codec 2 \
  --global-quality 20 --async-depth 4 --b-depth 1 --gop 120 \
  --tiles 0x0 --tile-groups 1 --frames 120 \
  --audio-rate 48000 --audio-channels 2 --output "$OUT"
```

## Baseline commit

Tagged pristine state: `v0.9.1-baseline` (`2e4450f`). The instrumentation and
this file are the first changes after that tag; Phase 1 must branch from the
commit that contains them.
