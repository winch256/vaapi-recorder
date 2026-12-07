# VAAPI Recorder — Ordered Roadmap

Status: **Phase 3 complete**, based on v0.9.1 / protocol v9.

This is the execution plan for hardening and improving the recorder. It supersedes
the informal "next steps" list in `ARCHITECTURE.md` and `DESIGN.md`; keep those as
design/behavior references.

## Guiding principles

1. **Correctness before performance.** A take that is lost, truncated, or hangs the
   game is worse than a take that is slow.
2. **Measure before rewriting.** Transport, encoder, and capture-pipeline rewrites
   need baseline numbers first.
3. **No unbounded waits.** Every network wait, process wait, and finalization step
   gets a timeout and a defined failure outcome.
4. **Commit explicitly.** A recording is published only after an explicit `FINAL`
   with matching frame/sample counts. Socket EOF is an abort, never a partial file.
5. **One source of truth.** Settings travel in the handshake; the command line is
   bootstrap only. The mod and helper must agree on a protocol version.
6. **Small, testable phases.** Add the regression test in the same phase as the fix.

## Phase summary

| Phase | Focus | Unblocks | Indicative effort |
|---|---|---|---:|
| 0 | Baseline and guardrails | Everything | 0.5-1 day |
| 1 | Helper session lifecycle and commit semantics | Correctness | 2-4 days |
| 2 | Mod session state machine and async start | Correctness/UX | 2-3 days |
| 3 | PBO async readback | Performance | 3-5 days |
| 4 | Startup/transport hardening (gated) | Robustness/portability | 2-4 days |
| 5 | Encoder/mux consolidation (gated) | Simplicity/throughput | 3-6 days |
| 6 | Portable core, tests, observability (continuous) | Confidence | ongoing |

Phases 1-3 are the recommended path. Phases 4-5 are gated on the measurements and
results from Phases 0-3; do not start them just because they are listed.

## Phase 0 — Baseline and guardrails

**Goal:** know the current numbers and failure modes before changing behavior.

### Tasks

- [x] Tag or branch the current v0.9.1 state so every phase can be compared.
      Tagged `v0.9.1-baseline` at `2e4450f`.
- [x] Add temporary/permanent capture timing instrumentation: render, readback,
      queue reserve/publish, socket send, and finalize wall time. Log p50/p95 per
      session behind a debug flag (`debug-timing`).
- [x] Record baseline numbers at 1080p/60 with queue depth 1/3/8 and audio on/off:
      `Frame handoff: sent ... captured ... duplicated ... dropped ...`, ring peak,
      dropped audio, and main-thread stall per frame.
      *Six in-game takes measured 2026-12-03; `frame` p50/p95 is 1.66–1.79 /
      2.30 ms across all rows with `duplicated 0`, `dropped 0`, and audio
      `dropped 0` (see `docs/BASELINE.md`).*
- [x] Record baseline startup latency and the worst-case main-thread block from
      `Recorder::start()`. *Worst observed in-game `startup total` is 104.82 ms
      (queue 1, audio on, cold helper/FFmpeg); `video connect` dominates at
      54.5–60.4 ms.*
- [x] Run the existing verification matrix in `TESTING.md` sections 2-3 and note
      every observed failure or artifact. *9/9 pass in the Bottles sandbox; see
      `docs/BASELINE.md`.*
- [x] Turn known risky behaviors into named tests-to-add (see Phase 1/2 lists):
      EOF without FINAL, hung client, discard-path failure, overlapping start,
      full queue, audio-only lead, abort before audio connects.
      *Named in `docs/BASELINE.md`; `scripts/run-helper-tests.sh` now runs the
      existing matrix and is the extension point for Phase 1 cases.*

### Baseline

The table of record is `docs/BASELINE.md`, including the in-game mod-side rows.
Every later phase must name which number it improves or which failure it removes.

## Phase 1 — Helper session lifecycle and commit semantics

**Goal:** make the helper's outcome deterministic and impossible to leave a partial
file, an orphan, or a `std::terminate`.

### Result (2026-12-03)

Protocol v9 is implemented in `shared/protocol.hpp`, the helper, the mod IPC, and
the self-test client. `FINAL` now carries `FinishRequest { frames, audioSamples }`
and the audio `Final` carries the final sample index. The helper publishes only on
`Completed` + matching counts + a clean ffmpeg exit; EOF, watchdog expiry, signals,
and count mismatches discard the RAM attempt without writing an MP4, status, or
log artifact. Process waits are bounded (`ffmpeg` 5 s discard / 15 s finalize,
mux 60 s, `ffprobe` 30 s) and escalate to `SIGKILL`; `ffprobe` stdout reads are
also deadline-bound.

The extended matrix passes **16/16** both direct and with `USE_FLATPAK=1`:
the six encoder shapes plus abort, both drop-without-final variants, kill-after,
hung-client, both count-mismatch variants, reset-path failure, invalid-setting
rejection, and the `/dev/shm` leftover check. This removes the Phase 0 baseline
defects (video-only EOF publish, discard-path `std::terminate`, unbounded
post-handshake waits) rather than improving an existing latency row.


### Current defects this removes

- After `audioThread` starts, several discard-handler error paths `return` while the
  thread is still joinable (`helper/src/main.cpp` reset/restart blocks) — a
  `std::thread` destructor calls `std::terminate`.
- A video-only session that loses its socket falls through the read loop without
  setting `failed`, then finalizes and can publish a partial MP4. Audio-enabled
  sessions are saved only because `audioReader` marks failure on EOF.
- Startup waits are bounded (20 s per socket) but post-handshake reads,
  `waitForEncoder`, and the mux `waitpid` are not.
- Temp-file/status cleanup is spread across many `return` paths.

### Tasks

- [x] Introduce a `Session` RAII object in the helper owning: video/audio sockets,
      `audioThread`, `EncoderProcess`, `RamAttempt`, `SharedAudioState`, planned
      output/status paths. One destructor performs deterministic teardown.
- [x] Replace `failed` flags with an `Outcome` enum:
      `Completed`, `AbortedByClient`, `StreamError`, `EncoderError`, `Canceled`.
- [x] **Commit rule:** publish only on `Completed`, which requires an explicit
      `FINAL`, a successful encoder exit, and matching counts. EOF, partial reads,
      watchdog expiry, and signals map to abort/no-publish.
- [x] Protocol v9 (see `PROTOCOL.md` and "Protocol changes" below): `FINAL` carries
      the expected video frame count and audio sample count; audio `FINAL` carries its
      sample index. The helper validates them against what it received/buffered.
- [x] Add a post-connection watchdog:
      - `SO_RCVTIMEO` on video and audio sockets.
      - Liveness timestamp updated by each frame/control/PCM message.
      - Abort after a configurable quiet period; disable/extend it while ffmpeg is
        still finalizing after `FINAL`.
- [x] Bound process waits: `waitpid` with timeout then `SIGKILL`; handle `SIGTERM`
      and `SIGINT` by aborting cleanly and removing `/dev/shm` artifacts.
- [x] Ensure every diagnostic/status write follows the existing "no artifacts for an
      explicit abort" rule; centralize it in the `Session` teardown.
- [x] Extend `scripts/helper-selftest.py` with cases:
      - `--drop-without-final` (video-only and audio-enabled): no MP4/status/log.
      - `--kill-after N`: client disappears mid-stream; no publish, no orphan.
      - `--hung-client`: connect/handshake, then stop reading; helper aborts within
        the watchdog window.
      - `--final-count-mismatch`: helper rejects and publishes nothing.
      - reset-path failure coverage (simulate helper-side restart failure if
        practical; otherwise unit-test the outcome mapping).
- [x] Add `scripts/run-helper-tests.sh` to run the full matrix with fresh output
      paths and assert no leftover `/dev/shm/vaapi-recorder-*` files.

### Acceptance

- No `std::terminate` on any error path; all threads joined on every exit.
- No partial MP4 or `.status.json` for EOF/abort/watchdog cases, with or without
  audio.
- Count mismatch is rejected, never silently accepted.
- A hung client is cleaned up within the configured timeout.
- Full self-test matrix (old + new cases) passes.

## Phase 2 — Mod session state machine and async start

**Goal:** never block the game thread on helper startup, and never allow two
sessions to overlap ambiguously.

### Result (2026-12-03)

`Recorder` now exposes `RecorderState` (`Idle`, `Starting`, `Recording`,
`Finalizing`, `Aborting`) and one owned lifecycle `std::jthread`. The game thread
only validates `PlayLayer`, snapshots settings, starts the audio tap, allocates
the frame ring, and creates the FBO/projection delegate. Spawn, both connect
loops, and the v9 handshake run on the lifecycle worker; capture and auto-stop
gate on `Recording`, so no frame is produced before the helper ack.

`startRecording()` returns immediately with "Starting recording..." and the
started callback shows the success notice. Start failures surface through the
existing error notification. `isBusy()` rejects a second start in every non-idle
state, including `Finalizing`, so the fixed port pair and output path are never
reused while a session is unwinding.

`stop()`, `cancel()`, and start failure converge on one main-thread teardown.
`Finalizing`, `Aborting`, or a failed `Starting` returns to `Idle` only after the
frame queue, DSP, FBO, projection delegate, sockets, and owned workers are done. `cancel()` during
`Starting` marks the session cancelled, interrupts both connect retry loops,
aborts the handshake if it won the race, and publishes no take. The destructor
signals abort, stops the queue, requests lifecycle stop, and joins.

Per-frame `getSettingValue` calls are gone: `fps`, `endscreen-seconds`,
`auto-stop-mode`, `force-tps`, and `hide-preview` are copied into
`RecorderSettings` when the session is created. Helper launch now writes a
per-session `Z:\tmp` bootstrap script with single-quoted arguments and runs
`/bin/sh` through the existing `start /unix`; paths with spaces and shell
metacharacters pass through intact (verified with a fake helper in the Bottles
Wine sandbox).

Against the Phase 0 rows, this removes the `video connect` (54.47-58.53 ms),
`spawn` (12.75-22.74 ms), and `audio connect` (2.47-6.81 ms) stages from the game
thread. What remains is the baseline `audio` (1.33 ms) plus `setup` (16.72 ms)
work and the lifecycle handoff, about 18 ms on the worst `startup total` row
(104.82 ms, queue 1 / audio on). The new `Start request` timing line records the
actual main-thread block. The mod builds cleanly; the in-game timing and
start/cancel/overlap matrix still needs a GD session before the acceptance rows
below can be signed off.

### Current defects this removes

- `Recorder::start()` calls `spawnHelper` plus two blocking `connectLoopback`
  retry loops (400 x 25 ms each) on the game thread; worst case ~20 s of freeze.
- `stop()` clears `m_recording` while workers are still finalizing, so a new start
  can overlap the previous helper and output path.
- Detached threads plus `g_*` globals make lifecycle and testability fragile.
- `GJBaseGameLayer::update` calls `getSettingValue` for `fps` and
  `endscreen-seconds` every frame while recording.

### Tasks

- [x] Add an explicit `RecorderState`:
      `Idle -> Starting -> Recording -> Finalizing -> Idle`, plus `Aborting`.
- [x] Replace detached workers with owned `std::jthread` handles (or a
      `Recorder::Session` object with `join()`); join on stop/abort/destructor.
- [x] Split `start()` into:
      - main-thread preparation: validate `PlayLayer`, snapshot settings, start
        `AudioCapture`, create FBO/projection delegate;
      - background preparation: spawn helper, connect video/audio, handshake, ack.
      Capture is gated on `Recording`, so no frames are produced before the helper
      is ready.
- [x] `startRecording()` becomes non-blocking: it requests a start, shows
      "Starting recording..." and transitions on the worker result. Notify on
      failure with the helper's message.
- [x] Prevent overlap: expose `isBusy()`; reject or queue exactly one pending start
      while `Finalizing`; never reuse a session's port/output before it is idle.
- [x] Replace per-frame `getSettingValue` calls with a cached
      `SessionConfig` snapshot; keep auto-stop fields in the same snapshot.
- [x] Minimal spawn hardening now (full transport work in Phase 4): quote arguments
      or write a bootstrap file so paths with spaces and shell metacharacters work;
      keep `start /unix` until Phase 4 validates a replacement.
- [x] Make `cancel()` and `stop()` race-free against the start worker; define what
      happens if the user aborts while `Starting`.

### Acceptance

- [x] `start()` returns in well under 50 ms; no network wait on the main thread.
  Verified 2026-12-06 by `scripts/playtest/run.sh --case phase2-async-start`
  (`debugTiming` on, dedicated `Geometry Dash Auto Testing` bottle): Geode log
  recorded `Start request: 8.59 ms on the main thread` (limit `< 50 ms`).
- [x] The UI reflects `Starting` and `Finalizing`, and errors surface before capture.
  Covered by the existing start/stop path and notifications
  (`notify("Starting recording...")` on start, "Stopping recording; finalizing AV1
  video..." on stop in `mod/src/main.cpp`) and by the `bad-helper-path` playtest
  case (start error surfaces as a recorder error; no recording artifacts).
  Manual in-game playtesting confirmed the keybind-driven Starting and
  Finalizing notices and their transitions.
- [x] Starting while finalizing is refused or queued, never silently overlapping.
  Verified 2026-12-06 by `phase2-async-start` (`probeStartWhileFinalizing: true`):
  while the recorder was busy finalizing, a second `startRecordingWithSettings()`
  attempt was rejected with `recorder is busy` (`overlapProbeRejected=true`), the
  original take completed normally, and the run left no leftover helper/shm.
- [x] Settings changes are picked up on the next session only.
  Verified 2026-12-06 by changing FPS, end-screen delay, force-TPS, and
  hide-preview between takes and confirming the next take used the new values.
  The mod settings UI is not reachable during a take; mid-take immutability is
  guaranteed by the `RecorderSettings` snapshot copied in `start()`.
- [x] No leaked threads/sockets; destructor joins cleanly.
  Verified indirectly by playtest runs (`phase2-async-start`, `flat-audio`):
  `no leftover helper process` and `no new /dev/shm leftovers` checks passed, and
  the helper/session completed cleanly. This is runtime evidence, not a TSAN/thread
  ownership proof.

All Phase 2 acceptance rows are satisfied. The automated probe lives in
`scripts/playtest/cases/phase2-async-start.json` (harness support is gated behind
`VAAPI_PLAYTEST`); the remaining UI and between-take settings rows were confirmed
by manual in-game testing on 2026-12-06.

## Phase 3 — PBO async readback

**Goal:** remove the synchronous `glReadPixels` stall from the game thread. This is
the single biggest performance win and was already identified as the next capture
optimization.

### Tasks

- [x] Add a small PBO ring (2-3 buffers) around the existing FBO render.
- [x] Per frame: render into the FBO, issue `glReadPixels` into the next pack buffer,
      insert a fence (`glFenceSync`), and immediately return to the game.
- [x] Before issuing, poll the oldest fence with **zero timeout**
      (`glClientWaitSync(..., 0)`). If ready, map the PBO, copy into the frame-queue
      slot, and recycle it. If not ready, reserve a duplicate marker as today.
- [x] Start with fence polling + copy on the main thread (small, safe under Wine).
      Only move the map/copy to a worker with a shared GL context if profiling shows
      the copy is still significant.
- [x] Keep the existing FBO double-render for this phase; keep the projection and
      `ShaderLayer` behavior unchanged so visuals do not regress.
- [x] Add a hidden/opt-out setting (e.g. `use-pbo`) defaulting to on after the
      in-game matrix passes.
- [x] Record the Phase 0 metrics before/after: main-thread capture cost, duplicated
      frames, dropped frames, and captured fps.
- [ ] **Optional 3b:** if PBO still leaves the game thread too expensive, render the
      scene once into the FBO, present that FBO to the screen, read back bottom-up,
      and rely on `FrameFlags::FlipVertical` + ffmpeg `vflip`. This removes the
      custom projection delegate and the `ShaderLayer` flip. Gate it behind its own
      measurement and visual regression check.

### Results

- 3-buffer PBO ring (`use-pbo`, default on); `glReadPixels` into the pack buffer,
  `glFenceSync`, `glFlush`, then zero-timeout `glClientWaitSync` on a later tick.
- Completed frames are copied with `glGetBufferSubData` (measurably faster than
  map+`memcpy` on this Mesa/Wine stack) before the next readback is issued.
- Unready frames become duplicate markers; stale attempts are dropped by
  generation. Normal stop flushes pending readbacks before the worker drains,
  cancel/failure paths skip the flush.
- Setup failure logs a warning and falls back to synchronous `glReadPixels`; the
  setting can be turned off for a clean synchronous path.
- Controlled 1080p/60 playtest (PBO off → on): `frame` p50 1.407 → 0.831 ms,
  `readback` 1.407 → 0.035 ms, `pbo copy` 0.703 ms, `duplicated 0`,
  `dropped 0`, `sent == captured`. Queue depth 1 + audio: 1 duplicate,
  0 dropped, audio `dropped 0`. Full table in `BASELINE.md`.
- Automated matrix passes: all 29 cases, including `pbo-readback`,
  `pbo-disabled`, `pbo-queue1-audio`, `auto-shader` (golden-frame orientation),
  and the queue-depth sweep. `queue-depth-1` now allows a bounded duplicate
  because the PBO path can publish one at startup.
- **Phase 3b decision (2026-12-06): deferred; current evidence does not justify
  implementation.** Five 1080p/60 DEGAUSS recordings with Force TPS off measured
  `render` p50 0.159–0.175 ms (p95 0.447–0.479 ms), while `pbo copy` was
  0.703 ms p50 / 1.151 ms p95. `frame` was 0.895–0.959 ms p50, 1.663–1.791 ms
  p95, and 2.559–2.815 ms p99. All five finished with zero dropped frames and
  one duplicate. Game update delta p95 was 7.679–11.263 ms and p99 12.287 ms;
  maxima were 18.431–22.527 ms. These measurements point to the PBO copy, not
  the extra render, as the larger capture cost. The update-delta maxima merit
  watching, but do not attribute those spikes to recording without a matched
  no-recording or displayed-frame-time comparison. Three runs included discarded
  attempts, so their session histograms aggregate those attempts too. Revisit 3b
  only if a controlled comparison shows a meaningful gameplay/frame-pacing gain.

### Acceptance

- Game-thread capture cost drops materially against the Phase 0 baseline at
  1080p/60, with no visual regression (including shader levels).
- Queue depth 1 remains responsive; `duplicated` rises under backpressure but audio
  still has `dropped 0` in normal play.
- PBO path can be disabled and falls back cleanly to the synchronous path.
- No GL errors or Wine-specific crashes across the in-game checklist.

## Phase 4 — Startup/transport hardening (gated)

**Goal:** remove the fixed-port/port-race and command-line fragility, and make
helper readiness explicit. Start this only after Phases 1-2 are stable.

### Tasks

- [ ] Pick and validate one startup model under Wine:
      - **Preferred:** mod listens on two ephemeral loopback ports (`127.0.0.1:0`),
        passes the ports/token as bootstrap, helper connects back; or
      - helper binds ephemeral ports and publishes them plus the token in a small
        rendezvous file under `/dev/shm` that the mod polls.
      Whichever is chosen, eliminate the fixed `ipc-port` + adjacent-port contract
      and the helper's bind race.
- [ ] Make the handshake the only source of encoder/output settings; keep argv to
      bootstrap fields only. Remove duplicated validation where practical.
- [ ] Remove `cmd.exe` string concatenation as the long-term launch mechanism;
      require no spaces or shell metacharacters in any argument. If `start /unix`
      remains, pass a bootstrap file/JSON path instead of many unquoted values.
- [ ] Use scatter-gather sends (`WSASend`/`sendmsg`) for header+payload, size the
      socket buffers deliberately, and add send timeouts so a wedged helper cannot
      block a worker forever.
- [ ] Move the helper install out of `drive_c` into the Flatpak data directory
      (e.g. `$HOME/.var/app/com.usebottles.bottles/data/vaapi-recorder/`), update
      `container/env.sh`, `scripts/install.sh`, and the default `helper-path`.
- [ ] Add helper `--probe` mode: validate ffmpeg, `av1_vaapi`, `/dev/dri`, `/dev/shm`
      and print structured JSON. Run it at mod load or before the first take.
- [ ] Enforce a protocol version match with a clear in-game error and an install
      hint.

### Acceptance

- No fixed ports, no adjacent-port assumption, no bind race in normal operation.
- Paths with spaces and shell metacharacters work, or are rejected with a clear
  error before spawning.
- Helper readiness is explicit; the mod no longer relies on long blind retry loops.
- A stale helper/mod pair fails loudly instead of misbehaving.
- Capability probe catches missing ffmpeg/VAAPI before the user records.

## Phase 5 — Encoder/mux consolidation (gated)

**Goal:** remove the two-pass file copy and the most fragile MP4 surgery, but only
if Phase 0-3 measurements or maintenance pain justify it.

### Tasks

- [ ] Replace the encode-then-mux pair with a single ffmpeg process:
      video on `pipe:0`, PCM on `pipe:3` (or a FIFO), fed by independent writer
      threads, with `-thread_queue_size` and explicit backpressure.
- [ ] Verify A/V sync and frame counts against the current two-pass output; keep the
      RAM-only guarantee and `+faststart`.
- [ ] Isolate `normalizeAv1Crop` into a small `mp4` module with unit tests covering
      the box layout it accepts and rejects. Do not extend the hand-rolled parser
      without tests.
- [ ] **Spike only:** evaluate replacing the ffmpeg CLI + binary MP4 rewrite with
      libavformat/libavcodec (direct VAAPI hwcontext, PTS, crop metadata, one mux
      pass). Adopt only if the spike clearly reduces failure modes or CPU cost.
- [ ] Keep the encoder backend behind a small interface so a future software or
      alternate-codec path does not leak into capture/session code.

### Acceptance

- One encoder child during a take; no intermediate `.mux.mp4` copy.
- Same or better CPU/finalize time and identical sync/quality versus the baseline.
- Crop normalization has tests for accepted and rejected layouts.
- Failure modes (encoder exit, audio pipe break, crop failure) still obey Phase 1
  commit/abort semantics.

## Phase 6 — Portable core, tests, observability (continuous)

**Goal:** make the logic testable without Wine or a GPU and make each session
diagnosable after the fact. Do this incrementally alongside Phases 1-5; do not make
it a big-bang refactor.

### Tasks

- [ ] Extract pure logic into a portable `core/` library: `FrameQueue`,
      `AudioQueue`, protocol framing, capture pacing, MP4 box writer.
- [ ] Add a native CMake test target (doctest or equivalent) for the core; run it
      on Linux CI without a GPU or Wine.
- [ ] Add a synthetic-frame + **null encoder** / dry-run mode so the full protocol
      can run in CI.
- [ ] Emit a machine-readable session report next to the output or in the log:
      protocol version, dimensions/fps/settings, captured/sent/duplicated/dropped
      frames, audio produced/consumed/dropped/gap, encode/finalize wall time,
      ffmpeg version, outcome. Surface a one-line summary in-game.
- [ ] Keep `DESIGN.md`, `ARCHITECTURE.md`, `PROTOCOL.md`, `TESTING.md`, and this
      roadmap in sync as each phase lands.

### Acceptance

- Core tests run in CI without GPU, Wine, or `/dev/dri`.
- A failed session can be diagnosed from its report/log without reproducing it.
- Documentation matches the shipped protocol and behavior.

## Protocol changes (v9, implemented)

Implemented in Phase 1. Keep this as the v9 delta/contract summary:

- `kVersion = 9`.
- `FINAL` on the video socket carries expected video frame count (and remains the
  only trigger that may publish). Either a `FinishRequest` payload on the existing
  `kFinalFrameIndex` message or a new message type is acceptable; update
  `PROTOCOL.md`, `shared/protocol.hpp`, and the Python harness together, keeping the
  `static_assert` sizes in agreement.
- Audio `FINAL` carries the final sample index instead of the current default `0`
  (`AudioIpcClient::finish`/`sendControl`).
- Helper validates both counts against its received frames and `writtenSamples`;
  mismatch is `StreamError`, not a publish.
- Mod and helper reject mismatched `kVersion` with a clear error; `--probe` and the
  in-game notification should say which side is stale.

## Verification strategy

- **Helper matrix:** `scripts/run-helper-tests.sh` wraps
  `scripts/helper-selftest.py` for: normal, `--no-audio`, `--audio-lead`,
  `--abort`, abort before audio connect, one/two resets, `--drop-without-final`,
  `--kill-after`, `--hung-client`, `--final-count-mismatch`, existing-file suffix,
  and extreme encoder settings.
- **Artifact assertions:** no MP4/status/log for aborts; no
  `/dev/shm/vaapi-recorder-*` leftovers; status `ok` and frame counts for
  successful runs.
- **In-game matrix:** keep `TESTING.md` sections 4-5 as the manual gate for each
  phase; add the PBO and async-start checks to it.
- **Metrics gate:** Phase 3 and Phase 5 must show before/after numbers from Phase 0,
  not just "feels better".

## Deferred / do not start without evidence

- libavformat/libavcodec migration (spike in Phase 5 only).
- Shared-memory video transport (only if profiling shows socket copies dominate).
- x11grab/PipeWire capture pivot (fallback only if in-mod capture stays too costly
  after Phase 3).
- Single-render/present (Phase 3b deferred; reopen only with evidence of
  meaningful gameplay benefit).
- VFR/PTS-based capture and audio-clock drift compensation (revisit if sync errors
  are measured).
- Proper >2-channel downmix (document current stereo behavior; implement only if
  users record with a multichannel FMOD layout).

## Risks and mitigations

| Risk | Mitigation |
|---|---|
| PBO/fences unreliable under Wine | Ship zero-timeout polling first; hidden `use-pbo` opt-out; keep synchronous fallback |
| Protocol v9 breaks an installed helper | Version check with actionable notification; install script updates both |
| Async start races with stop/abort | Explicit state machine + tests for start/abort/stop interleavings |
| Single-ffmpeg deadlock | Separate writer threads, `-thread_queue_size`, bounded queues, timeouts |
| Connection inversion fails under Wine | Validate model in Phase 4 before building on it; keep current spawn as fallback |
| Refactor churn | One phase per change set; regression tests land with the code |
