# Baseline — Phase 0 record

Status: **Phase 0 baseline established; later phase measurements appended.** This file is the
Phase 0 baseline of record for `docs/ROADMAP.md`, with controlled Phase 3 PBO
before/after results and the Phase 3b decision appended later. Later phases
must name the row they improve or the failure they remove.

The initial baseline was measured on the v0.9.1 tree plus the Phase 0 timing
instrumentation (commit recorded at the bottom). Phase 0 itself changed no
runtime behavior; the PBO numbers were recorded after Phase 3 landed. The
in-game rows were collected from Geode logs (2026-12-03 baseline, 2026-12-04/06
Phase 3); the helper rows use the Flatpak sandbox.

## What was added

- `debug-timing` Geode setting, off by default. It is plumbed through
  `RecorderSettings` and the helper launch args.
- Mod-side per-session histograms for capture total, queue reserve, render,
  readback, queue publish, video/audio socket send, and `FINAL` round-trip.
  p50/p95/max are logged once per session; capture total also logs p99. Game
  update deltas log p50/p95/p99/max for frame-pacing comparisons. With Force
  TPS enabled, these are simulation deltas, not display cadence.
- Mod-side startup marks for audio tap, helper spawn, video connect, audio
  connect, queue/FBO setup, first frame, and total `Recorder::start()` wall time.
- Helper `--debug-timing`: one line per session with startup, first frame,
  receive loop, encoder stop, audio join, crop normalization, mux, publish, log
  copy, finalize, and total wall time.
- `scripts/run-helper-tests.sh`: runs the existing protocol matrix with fresh
  output paths and asserts success, abort artifacts, invalid-setting rejection,
  and `/dev/shm` cleanup. Phase 1 extended it with the failure cases below.

Timing is disabled by default. The disabled path costs one relaxed atomic load
per recorded stage. Histograms use 256 log buckets (~12.5 % resolution) and are
clamped at 1000 s, which is enough for p50/p95 guardrails.

### Metric meanings

| Metric | Source | Meaning |
|---|---|---|
| `frame` | mod, `captureFrame` | Game-thread cost from queue reserve through publish, including render and readback |
| `game update delta` | mod, `GJBaseGameLayer::update` | Engine-supplied update interval during the recording; a frame-pacing proxy when Force TPS is off, not a display-present/FPS measurement |
| `reserve` / `publish` | mod, `FrameQueue` | Bounded queue handoff cost; expected to be sub-millisecond |
| `render` | mod, `RenderTexture::capture` | `node->visit()` into the FBO |
| `readback` | mod, `RenderTexture::capture` | Synchronous `glReadPixels`; with PBO, only the asynchronous issue+fence cost |
| `pbo copy` | mod, `RenderTexture::copyPbo` | `glGetBufferSubData` out of a completed PBO into the frame-queue slot (PBO path only) |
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
| Mod/helper | v0.9.1 + Phase 0 instrumentation (protocol v8 at baseline) |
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

## In-game mod baseline — 1080p/60

Measured 2026-12-03 in a real game session with **Log Timing Stats** enabled.
Six ~60 s takes used the same level (`partyallnight_145072336`) and camera path;
the helper and FFmpeg were already warm except where noted. These are the Phase 0
numbers Phase 3 (PBO) had to beat and Phase 2 (async start) had to bound. Do not
infer them from the helper table.

### Per-frame cost at 1080p/60

`frame` is the game-thread capture cost from queue reserve through publish;
`render` and `readback` split it. `n` is the histogram sample count for the whole
recording, including frames from discarded attempts; `sent` below counts only
the surviving attempt.

| Queue depth | Audio | `frame` p50 / p95 / max | `reserve` p50/p95 | `render` p50/p95 | `readback` p50/p95 | `publish` p50/p95 | `video send` p50/p95 | `audio send` p50/p95 |
|---:|---|---|---|---|---|---|---|---|
| 1 | on | 1.791 / 2.303 / 5.631 | 0.001/0.001 | 0.095/0.175 | 1.663/2.047 | 0.005/0.008 | 1.151/2.047 | 0.087/0.223 |
| 1 | off | 1.791 / 2.303 / 5.631 | 0.001/0.001 | 0.087/0.175 | 1.663/2.047 | 0.004/0.005 | 1.151/1.919 | 0.000/0.000 |
| 3 | on | 1.791 / 2.303 / 5.119 | 0.001/0.001 | 0.103/0.191 | 1.663/2.047 | 0.004/0.005 | 1.279/2.047 | 0.087/0.223 |
| 3 | off | 1.791 / 2.303 / 4.607 | 0.001/0.001 | 0.111/0.207 | 1.663/2.047 | 0.004/0.005 | 1.279/2.047 | 0.000/0.000 |
| 8 | on | 1.791 / 2.303 / 6.143 | 0.001/0.001 | 0.103/0.223 | 1.663/2.047 | 0.004/0.005 | 1.151/1.919 | 0.087/0.223 |
| 8 | off | 1.663 / 2.303 / 3.839 | 0.001/0.001 | 0.095/0.207 | 1.535/2.047 | 0.004/0.005 | 1.151/1.919 | 0.000/0.000 |

`frame` is ~1.7 ms p50 and ~2.3 ms p95 at every queue depth: `readback` accounts
for almost all of it (`1.5–1.7 / 2.0`), while render, reserve, publish, and the
socket sends stay in the tens of microseconds to ~1.3 ms. Queue depth 1 produces
no more duplicates or dropped frames than depth 8 on this level; the game thread
is already fast enough to keep the worker fed.

### Session counters and startup

Counters are per recording. `captured` resets on discard; `duplicated`,
`dropped`, and the audio `produced`/`consumed` counters do not. Most takes had
one or more death/respawn discards (the log shows `Discarded attempt; continuing`
without restarting the helper), so audio `produced`/`consumed` are larger than
the surviving-attempt audio `sent`.

| Queue depth | Audio | video captured / sent / duplicated / dropped | audio produced / consumed / peak / dropped | startup total | audio | spawn | video connect | audio connect | setup | first frame | finalize |
|---:|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | on | 3952 / 3952 / 0 / 0 | 4469248 / 4469248 / 46080 / 0 | 104.82 | 1.33 | 22.74 | 58.53 | 6.81 | 16.72 | 1032.58 | 458.75 |
| 1 | off | 3952 / 3952 / 0 / 0 | 0 / 0 / 0 / 0 | 83.31 | 0.00 | 13.55 | 57.00 | -1.00 | 12.75 | 1032.92 | 245.76 |
| 3 | on | 3952 / 3952 / 0 / 0 | 4822016 / 4822016 / 45056 / 0 | 89.41 | 1.18 | 15.24 | 56.79 | 3.21 | 14.16 | 1032.77 | 458.75 |
| 3 | off | 3952 / 3952 / 0 / 0 | 0 / 0 / 0 / 0 | 80.41 | 0.00 | 12.75 | 54.47 | -1.00 | 13.18 | 1035.22 | 229.38 |
| 8 | on | 3952 / 3952 / 0 / 0 | 3478016 / 3478016 / 45568 / 0 | 96.79 | 1.11 | 14.28 | 55.09 | 2.47 | 24.94 | 1035.34 | 458.75 |
| 8 | off | 3952 / 3952 / 0 / 0 | 0 / 0 / 0 / 0 | 88.11 | 0.00 | 13.78 | 55.20 | -1.00 | 19.12 | 1032.13 | 229.38 |

All values are milliseconds. `audio connect -1.00` means audio was disabled, not
missing. Audio `produced`/`consumed` are per-channel sample counts; e.g. 4469248
at 44.1 kHz is ~101 s across all attempts, while the surviving attempt sent
2905600 samples (~66 s) matching its 3952 video frames at 60 fps.

`first frame` is ~1.03 s in the six matrix takes because recording was armed
before the level was producing frames; it includes that wait and is not a
main-thread block. The deliberate cold-start take below reached first frame in
100.58 ms.

### Worst-case main-thread block

Worst-case `Recorder::start()` block is **104.82 ms** (`startup total`, queue 1 /
audio on) — the first recording of the session, so the helper and FFmpeg were
cold. The six matrix takes range 80.41–104.82 ms, and `video connect`
(54.47–58.53 ms) dominates every row. Audio adds ~20 ms to startup
(`audio connect` 2.47–6.81 ms plus the `audio` tap stage).

A separate deliberate cold-start take in a second game session (queue 3 / audio
on, started 5 s after launch) measured 95.86 ms total (audio 1.12, spawn 10.74,
video connect 60.43, audio connect 7.25, setup 17.43), 100.58 ms to first frame,
and 262.14 ms finalize. It is consistent with the matrix and not worse; the
queue-1 first take remains the observed maximum. For Phase 2, treat ~105 ms as
the current worst-case block and ~55–60 ms of `video connect` as the part the
async-start change must remove from the main thread.

### Manual checks

The `docs/TESTING.md` sections 4-5 checklist was run during these takes with no
failures reported. The logs corroborate the discard/respawn behavior: five of the
six takes contain `Discarded attempt; continuing` after a death and then finish
with `ok=true`, and no session aborted or left an error notification. Queue depth
1 produced `duplicated 0` and `dropped 0`, so the predicted backpressure was not
reached at 1080p/60 on this level; the full-queue behavior still needs the named
unit test.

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
| `final-count-mismatch` | 1 | selftest, protocol v9 | Mismatched frame/sample counts are rejected, never published | `FINAL` carried no counts in v8 (fixed by v9/Phase 1) |
| `existing-output-suffix` | 1 | `run-helper-tests.sh` | Existing output gets `_2.mp4`; original untouched | Covered manually in `TESTING.md` section 3 |
| `artifacts-absent` | 1 | shared assertion helper | Every abort/EOF/watchdog path leaves no MP4/status/log and no `/dev/shm` leftovers | Abort paths are correct today; failure paths are not centralised |

## Phase 3 PBO after — 1080p/60

Measured 2026-12-06 with the automated playtest level (`auto_flat`, force TPS
on) and the final Phase 3 build. This harness is deterministic and lets
`use-pbo` isolate the readback path, so the **PBO on/off rows below are the
before/after comparison**. The Phase 0 rows above remain the real-level
reference; do not mix the two harnesses. Three runs per queue-3 video-only
configuration; values are the median p50/p95 in milliseconds.

| Configuration | `frame` p50/p95 | `render` p50/p95 | `readback` p50/p95 | `pbo copy` p50/p95 | duplicated | dropped | audio dropped | captured / sent |
|---|---|---|---|---|---|---|---|---:|---:|
| PBO **off** (sync), queue 3, audio off | 1.407 / 2.303 | 0.017 / 0.079 | 1.407 / 2.303 | — | 0 | 0 | — | 444 / 444 |
| PBO **on**, queue 3, audio off | 0.831 / 2.559 | 0.025 / 0.119 | 0.035 / 0.159 | 0.703 / 2.303 | 0 | 0 | — | 444 / 444 |
| PBO **on**, queue 1, audio on | 0.895 / 2.815 | 0.035 / 0.143 | 0.047 / 0.191 | 0.767 / 2.303 | 1 | 0 | 0 | 443 / 443 |

Interpretation:

- The synchronous stall is gone: `readback` drops from ~1.4 ms to ~0.04 ms
  because it now only binds the pack buffer, issues `glReadPixels`, inserts the
  fence, and flushes. The actual data movement appears as `pbo copy` on the next
  tick.
- `glGetBufferSubData` beat map+`memcpy` in this environment (copy p50 ~0.7 ms
  instead of ~1.0 ms) and keeps the copy out of a mapped pointer that Mesa
  validates on every access.
- `frame` p50 falls ~41 % (1.407 → 0.831 ms). `frame` p95 is noisy and tracks
  occasional system/video-send spikes rather than the capture path; the p50 is
  the steady main-thread cost that matters.
- The ring is 3 buffers; a completed frame is copied at the start of the next
  output tick before the new readback is issued. A frame that is not ready in
  time becomes a duplicate marker, so the game thread never waits on the GPU.
- Queue depth 1 under PBO produced 1 duplicate and 0 dropped frames, and the
  audio producer/consumer counts matched with `dropped 0`.
- Against the Phase 0 real-level baseline (`frame` 1.791/2.303, `readback`
  1.663/2.047) the PBO p50 is roughly half, but content and harness differ.
  Compare the PBO on/off rows for the controlled effect.

## Phase 3b decision — DEGAUSS, Force TPS off

Five real-level recordings measured 2026-12-06 at 1920x1080/60 with PBO on,
queue depth 3, audio on (44.1 kHz), and CQP 20. These runs exercise the actual
scene, but there was no matched recording-off control. Values below are ranges
across the five per-session summaries; the histogram reports bucket upper bounds
(about 12.5% resolution).

| Metric | Five-run range |
|---|---:|
| `frame` p50 / p95 / p99 | 0.895–0.959 / 1.663–1.791 / 2.559–2.815 ms |
| `render` p50 / p95 | 0.159–0.175 / 0.447–0.479 ms |
| `pbo copy` p50 / p95 | 0.703 / 1.151 ms |
| Game update delta p50 / p95 / p99 | 5.631 / 7.679–11.263 / 12.287 ms |
| Game update delta max | 18.431–22.527 ms |
| Dropped / duplicated frames | 0 / 1 in every successful take |

**Decision: defer Phase 3b.** The extra FBO render measured about 0.16 ms at
the median, while the PBO copy measured about 0.70 ms. The capture path had no
drops, and the update-delta p99 was 12.287 ms. This evidence does not show the
extra render is a material bottleneck, so the expected gain from single-render /
present plus `vflip` is too small to justify the visual and pipeline changes now.
The 18–22.5 ms update-delta maxima are occasional spikes, but without a matched
recording-off or displayed-frame-time measurement they cannot be attributed to
recording. Three of the five takes included discarded attempts; their timing
histograms aggregate across those attempts. Reopen Phase 3b if controlled
frame-time comparisons show a meaningful gameplay improvement.

## What later phases must cite

- **Phase 2 (async start):** in-game `startup total` (80.4–104.8 ms, worst
  104.82 ms) and `video connect` (54.5–60.4 ms); acceptance is `start()` well
  under 50 ms, so most of `video connect` must leave the main thread. Phase 2
  adds a `Start request` row for the remaining main-thread block; compare it
  against `startup total` from this table rather than against the new async
  request-to-recording total.
- **Phase 3 (PBO):** complete. In the controlled playtest the PBO path cuts
  `frame` p50 from 1.407 to 0.831 ms and removes the synchronous `readback`
  stall (1.407 → 0.035 ms), with `duplicated 0` and `dropped 0` at queue depth 3.
  Queue depth 1 with audio stayed responsive: one duplicate, 0 dropped, and
  audio `dropped 0`. See **Phase 3 PBO after** above. The Phase 0 row to beat was
  `frame` 1.791/2.303 ms and `readback` 1.663/2.047 ms at 1080p/60, queue
  depth 3, audio on.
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
