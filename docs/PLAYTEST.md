# In-Game Playtest Automation Plan

Status: **Stage 4 implemented** (shader golden-frame check and REC UI bounds,
overlap, and notification assertions).
The in-game harness, host runner/verifier, compile-time gating, lifecycle cases,
and the Stage 3 settings matrix are in place. The v0.9.1 / protocol v9 tree now
records REC-button geometry and notification text/icon in its report, and the
host verifier can assert those fields when the UI path is exercised. The shader
fixture and its golden-frame comparison pass in the configured bottle.

This document defines a narrow, deterministic way to let an AI agent (or CI)
exercise the recorder in a real Geometry Dash session without a human at the
keyboard. It complements `docs/TESTING.md`; it does not replace the manual
visual/audio/feel checks.

The short version:

* Use a **local auto level** that plays itself to completion.
* Add a **test-only in-game harness** that loads the level, starts recording,
  runs built-in actions (death/restart/quit), and writes a machine-readable
  report.
* Run it with a **host-side verifier** that checks the MP4, `.status.json`,
  Geode log, helper log, `/dev/shm`, and process cleanup.
* Do **not** put an LLM in the 60 Hz input loop or rely on screenshots for
  functional pass/fail.

## Goals

* Make the common recorder regressions runnable after every build with one
  command.
* Keep the test path deterministic: no real-time bot, no vision model, no
  focus-dependent synthetic input.
* Reuse the existing helper self-test pattern and the existing mod logs/status
  files.
* Cover start/stop, discard, abort, auto-stop, settings, output integrity, and
  cleanup.
* Keep all test-only code out of normal installs.

## Non-goals

* Automating subjective video quality or perceived A/V sync.
* Replacing manual exploration of UI, notifications, preview orientation, or
  unusual hardware/window-manager combinations.
* Building a general Geometry Dash bot or replay system.
* Testing on other GPUs, Wine versions, or Bottles versions.

## Background

`scripts/run-helper-tests.sh` already automates the native helper protocol and
encoder matrix. The missing layer is the in-game mod lifecycle:

* `LevelInfoLayer` REC button → `PlayLayer` start.
* `Ctrl+Shift+R` reset-and-record / stop.
* `playerDestroyed` / `loadFromCheckpoint` → `resetLevel` discard.
* `PlayLayer::onQuit` abort.
* `levelComplete` + auto-stop modes.
* Settings that only exist in the mod (queue depth, force-TPS, audio tap).

An auto level removes the hardest part of in-game automation: it needs no
jumps, no replay file, and no input bot. The built-in death/respawn and restart
paths supply the discard/reset cases.

## Architecture

```
AI agent / developer
  └─ scripts/playtest/run.sh
       ├─ sources container/env.sh
       ├─ scripts/playtest/run.py --case <name>
       │    ├─ optionally builds/installs
       │    ├─ writes C:/vaapi-recorder-playtest/job.json
       │    ├─ launches GD through the configured Bottles bottle
       │    ├─ waits for report.json / timeout
       │    ├─ kills GD and cleans up
       │    └─ verifies MP4, status, logs, processes, /dev/shm
       └─ result.json + human-readable summary

Geometry Dash (Wine)
  └─ wing.vaapi-recorder + test-only harness
       ├─ reads job.json after load
       ├─ loads the requested local/built-in level
       ├─ starts recording with job-provided settings
       ├─ performs built-in actions on a game-time schedule
       ├─ stops / discards / quits / lets the level finish
       └─ writes report.json + PLAYTEST log markers
```

The harness lives in the game process, so it does not need OS input injection,
window focus, XWayland access, or screenshots. The host runner only starts and
kills the game and inspects files/processes.

## In-game harness

Files:

* `mod/src/playtest.hpp`
* `mod/src/playtest.cpp`
* `mod/src/playtest_levels.hpp` (embedded `auto_flat` level string)
* `mod/src/recording_session.hpp` (shared settings snapshot/start path)

Build/runtime gating:

* Compile behind a CMake option, e.g. `VAAPI_PLAYTEST` (default off for release
  builds), **and**
* Require an explicit job file under `C:/vaapi-recorder-playtest/job.json`.
* Never auto-start when the job file is absent.
* Prefer a dedicated test bottle so automatic completions do not alter the
  user's save, stats, or uploaded-level state.

### Startup flow

1. `$on_game(Loaded)` (or a short delayed scheduler callback) checks for the job
   file.
2. If present, parse it, write a `PLAYTEST ready` log marker, and remove/rename
   the job file so it cannot run twice.
3. Load the level:
   * Built-in levels: `LevelTools::getLevel(id, false)` then
     `PlayLayer::scene(level, false)`.
   * Local levels: find the level through the local level manager by name/id.
   * Embedded level string: create a `GJGameLevel`, set the level string, and
     use the same `PlayLayer::scene` path.
4. Wait for `PlayLayer::get()` / `onEnterTransitionDidFinish`.
5. Build a `RecorderSettings` snapshot from the job and call the recorder start
   path. Do **not** mutate the user's saved mod settings.
6. Run the scripted actions.
7. On completion, write `report.json` and a `PLAYTEST result` log marker.

`startRecording()` currently lives in an anonymous namespace and reads
`Mod::get()` settings directly. Refactor the settings snapshot into a reusable
function that accepts an optional job override, then have both the normal
keybind/REC path and the harness use it. This is also groundwork for the Phase 2
`SessionConfig` work in `docs/ROADMAP.md`.

### Actions and scheduling

Schedule by **game time or frame index**, not wall-clock time, so `force-tps`,
time-warp, and startup delays do not change the result.

Supported actions:

| Action | Purpose |
|---|---|
| `start` | Start recording with the job's settings |
| `stop` | Stop and finalize normally |
| `discard` | Request a discard without a real death (test hook only) |
| `restart` | Built-in `PlayLayer::resetLevel` while recording; not a death, so it does not discard |
| `die` | Force a real death via `PlayerObject::playerDestroyed` (test hook) |
| `respawn` | Resume normal play after a `die` (test hook) |
| `quit` | Built-in `PlayLayer::onQuit` / leave-level path |
| `wait` | Wait for a game-time duration or captured-frame count |
| `complete` | Wait for `levelComplete` and auto-stop |

End modes: `stopAfterFrames`, `stopAfterSeconds`, `onLevelComplete`, `onDeath`
(with `deaths` and trailing `delayFrames`), `quit`, `abort`, and `recorderStop`
(leave the stop to the recorder's own auto-stop path). The death path detects
real deaths through `PlayerObject::playerDestroyed`, because
`PlayLayer::destroyPlayer` also fires for non-fatal collisions. `restart`
intentionally leaves the death flag clear so the reset is captured rather than
discarded.

A top-level `soak` block turns a case into repeated start/stop cycles:

```json
"soak": { "cycles": 10, "frames": 30 }
```

Each cycle records `frames` captured frames, stops with reason `soakCycle`,
resets the level, waits for the recorder to go idle, and starts a new take.
Outputs get the helper's normal `_2`, `_3`, … suffix and are listed in
`report.outputs`; the last file is also `report.outputPath`.

`end.musicStopAfterSeconds` is a test hook for `recorderStop`: after level
completion it stops the background music channel that many seconds later, so
the real music-end auto-stop branch runs without waiting for a full song.

A job can also use the existing keybind handler instead of a synthetic action if
the goal is to test the real `Ctrl+Shift+R` path. The functional callback and the
keybinding registration can be tested separately.

### Job file

Host path:

```text
$BOTTLE_PREFIX/drive_c/vaapi-recorder-playtest/job.json
```

Wine path:

```text
C:/vaapi-recorder-playtest/job.json
```

Example:

```json
{
  "id": "flat-audio-001",
  "level": {
    "builtinId": 1
  },
  "record": {
    "audio": true,
    "fps": 60,
    "queueDepth": 3,
    "forceTps": true,
    "quality": 20,
    "asyncDepth": 4,
    "bDepth": 1,
    "gop": 120,
    "tiles": "0x0"
  },
  "actions": [
    { "atFrame": 0, "action": "start" },
    { "atFrame": 600, "action": "stop" }
  ],
  "end": {
    "mode": "stopAfterFrames",
    "frames": 600
  }
}
```

Suggested job fields:

| Field | Meaning |
|---|---|
| `id` | Unique run id |
| `level.builtinId` / `level.localName` / `level.levelString` | Level selector |
| `record` | Recorder overrides; omitted values come from a documented default snapshot |
| `actions` | Timed in-game actions |
| `end.mode` | `stopAfterFrames`, `stopAfterSeconds`, `onLevelComplete`, `onDeath`, `quit`, `abort`, `recorderStop` |
| `end.frames` / `end.seconds` | Stop threshold for the fixed-delay modes |
| `end.musicStopAfterSeconds` | `recorderStop` only: stop background music this long after level completion |
| `end.deaths` | Number of real deaths to wait for in `onDeath` mode |
| `end.delayFrames` | Frames to keep recording after the last respawn in `onDeath` mode |
| `soak.cycles` / `soak.frames` | Repeat the case N times, stopping each take after `frames` frames |
| `timeoutSeconds` | Harness-side safety timeout |

### Report file

Write `report.json` next to the job (or in a result directory) with at least:

```json
{
  "jobId": "flat-audio-001",
  "ok": true,
  "startedAt": "2026-12-04T12:00:00Z",
  "finishedAt": "2026-12-04T12:00:12Z",
  "level": {
    "name": "VAAPI Auto",
    "levelId": 1234567,
    "source": "local"
  },
  "settings": {
    "width": 1920,
    "height": 1080,
    "fps": 60,
    "audio": true,
    "queueDepth": 3,
    "forceTps": true
  },
  "outcome": "completed",
  "reason": "stopAfterFrames",
  "outputPath": "/home/wing/.var/app/com.usebottles.bottles/data/bottles/bottles/Geometry-Dash/drive_c/vaapi-recorder-renders/VAAPI_Auto_1234567.mp4",
  "helperLog": "/home/wing/.var/app/com.usebottles.bottles/data/bottles/bottles/Geometry-Dash/drive_c/vaapi-recorder-renders/VAAPI_Auto_1234567.mp4.helper.log",
  "outputs": [
    "/home/wing/.var/app/com.usebottles.bottles/data/bottles/bottles/Geometry-Dash/drive_c/vaapi-recorder-renders/VAAPI_Auto_1234567.mp4"
  ],
  "discards": 1,
  "completedLevel": false,
  "error": ""
}
```

`outcome` is one of `completed`, `stopped`, `quit`, `aborted`, `error`,
`failed`, or `timeout`; `reason` names the end mode or stop path that fired.
`helperLog` points at the helper session sidecar described below.

The existing Geode log remains the source of detailed counters. Add stable
markers so the runner can wait without sleeping:

```text
PLAYTEST ready job=<id>
PLAYTEST level_loaded name=<name> id=<id>
PLAYTEST recording_started path=<path> cycle=<n>
PLAYTEST action=<name> frame=<n>
PLAYTEST death frame=<n>
PLAYTEST respawn frame=<n> stopFrame=<n> discards=<n>
PLAYTEST level_complete frame=<n> stopFrame=<n>
PLAYTEST music_stop_scheduled frame=<n>
PLAYTEST music_stopped frame=<n>
PLAYTEST stopping reason=<reason>
PLAYTEST soak_cycle_done cycle=<n> path=<path>
PLAYTEST result ok=<bool> outcome=<outcome> output=<path>
```

## Auto level design

Create these as **embedded level strings**, not uploaded online levels, so no
save file or `CCLocalLevels.dat` edit is needed. Use a dedicated test bottle so
stats and saves are disposable.

| Variant | Design | Used for |
|---|---|---|
| `auto_flat` | Flat corridor, no obstacles, end portal, 10–15 s, silent or short song | Basic success, audio on/off, FPS/settings, suffix, soak, fixed/music auto-stop |
| `auto_death` | `auto_flat` with one unavoidable spike near the start, then the normal respawn | Death/respawn discard, multiple discards |
| `auto_heavy` | Auto-completable but visually heavy (many objects/particles) | Queue depth, duplicated frames, backpressure |
| `auto_shader` | Auto corridor with a grayscale shader trigger | Shader-layer orientation and golden-frame regression |

`auto_death` is currently generated from the `auto_flat` string by inserting the
spike object `1,8,2,300,3,15;` after the first object, so it respawns repeatedly
until the harness stops. `auto_music` is not needed yet: the music-end case uses
`auto_flat` plus the deterministic `end.musicStopAfterSeconds` hook, which
exercises the same recorder branch. `auto_shader` inserts the 2.2 grayscale
trigger (object 2919, strength key 176) into the corridor so a captured frame
exercises the `ShaderLayer` orientation hook. `auto_heavy` remains future work;
the queue-depth cases currently use `auto_flat`.

Notes:

* Use **Fixed delay** for deterministic smoke tests unless the case is
  specifically testing music-end auto-stop.
* Keep the level space-free in paths and filenames.
* For `auto_death`, stopping shortly after the first respawn is enough to verify
  discard/finalize. If a clean final attempt is desired, use the built-in restart
  after the discard or a first-attempt-only hazard.
* A simple auto level is a **smoke test**, not a performance benchmark. Use
  `auto_heavy` or a real replay for performance-sensitive comparisons.

## Host runner

Files:

* `scripts/playtest/run.sh` — sources `container/env.sh`, calls Python.
* `scripts/playtest/run.py` — orchestrator/verifier (Python stdlib).
* `scripts/playtest/cases/*.json` — case definitions.
* `mod/src/playtest_levels.hpp` — embedded level strings (no host copy needed).

Commands:

```sh
# First run (or after touching the harness): build with the option and install.
./scripts/playtest/run.sh --case flat-audio --build --install

# Subsequent runs use the installed playtest build.
./scripts/playtest/run.sh --case flat-audio
./scripts/playtest/run.sh --case flat-video
./scripts/playtest/run.sh --matrix
./scripts/playtest/run.sh --case auto-shader
```

`run.sh` defaults to the dedicated `Geometry Dash Auto Testing` bottle
(`Geometry-Dash-Auto-Testing`). Override it with `PLAYTEST_BOTTLE_NAME` /
`PLAYTEST_BOTTLE_PATH` (or `BOTTLE_NAME` / `BOTTLE_PATH`) when the test bottle
has a different name. `--build` and `--install` use the same selected bottle.
Running against the normal `Geometry-Dash` bottle is allowed but logs a warning.

Each run writes evidence under `$OUTPUT_DIR/playtest-<stamp>-<case>/`:
the recording, `.status.json`, `.ffmpeg.log`, `geode.log`, a copy of the
effective `job.json`, the harness `report.json`, and the verifier's
`result.json`. The runner refuses to start if Geometry Dash is already running,
kills only processes it started, and removes only `/dev/shm` files created by
the run.

Stage 1 cases:

* `flat-audio` — embedded `auto_flat`, audio on, completes on level end.
* `flat-video` — same level, audio off.

Stage 2 cases:

* `death-discard` — `auto_death`, stop `delayFrames` after the first respawn;
  exactly one discard and one surviving attempt. The verifier also parses the
  helper's `discarding attempt after N frames` line and requires the final MP4
  to contain fewer frames than were discarded.
* `multi-discard` — `auto_death`, stop after three respawns; three discards,
  each proven to drop more frames than the surviving take.
* `manual-restart` — `auto_flat`, `restart` at frame 120; recording continues
  and no discard is logged.
* `quit-abort` — `auto_flat`, `quit` at frame 120; no recording artifacts.
* `abort-mid-recording` — `auto_flat`, `end.mode: abort`; no recording
  artifacts, abort recorded in the helper log.
* `existing-suffix` — `auto_flat` with a pre-existing output; writes `_2.mp4`
  and leaves the original untouched.

Stage 3 cases:

* `flat-30fps` / `flat-120fps` — same level and settings at 30/120 FPS; duration
  and frame counts stay consistent.
* `force-tps-on` / `force-tps-off` — forced-TPS on/off; simulation timings and
  captured frame counts stay consistent. The matrix also compares the two
  runs' final frame counts and durations directly.
* `queue-depth-1` / `queue-depth-8` — minimum and maximum frame queue depth; no
  crash, with `Frame handoff` counters asserting captured frames are sent and
  dropped/duplicated counters stay at zero.
* `stop-after-frames` / `stop-after-seconds` — successful early stop through the
  frame-count and game-time end modes; final status frame count must match the
  requested target.
* `complete-fixed` — finalize through the recorder's own fixed end-of-level
  delay path (`end.mode: recorderStop`, `autoStopOnMusic: false`), not a harness
  stop. The verifier compares the actual final frame count against the
  `PLAYTEST level_complete` frame.
* `complete-music` — finalize through the real music-end auto-stop branch
  (`musicStopAfterSeconds`).
* `start-stop-soak` — 10 start/stop cycles, each 30 frames; `_2`…`_10` suffix
  sequence, no port conflicts, leaks, or orphan helpers.
* `bad-helper-path` — invalid helper path; `outcome: error`, no artifacts.
* `busy-port` — IPC port already bound; `outcome: error`, error status file, no
  final MP4.
* `bad-device` — invalid VAAPI node; `outcome: error`/`failed`, status and
  ffmpeg log present, no partial MP4.
* `kill-mid-recording` — kill the game process after recording starts; the
  helper sees the closed socket, logs `outcome=stream error`, writes no
  artifacts, and exits without an orphan.

The crash test targets the actual game process rather than the Bottles/Flatpak
wrapper, because killing a wrapper tears down the whole sandbox (including the
helper) and hides the helper's own cleanup path.

`VAAPI_PLAYTEST` defaults to `OFF`. A normal build excludes
`src/playtest.cpp`; the binary does not contain the harness markers. Use
`--build --install` before a playtest run, then rebuild normally to return the
bottle to a release install.

Runner responsibilities:

1. Optionally run `./container/build-all.sh` and `./scripts/install.sh`.
2. Create a unique result directory under `OUTPUT_DIR/playtest-<stamp>/`.
3. Write the job file into the bottle.
4. Launch:

   ```sh
   flatpak run com.usebottles.bottles -b "$BOTTLE_NAME" -e "C:/Geometry Dash/GeometryDash.exe"
   ```

5. Wait for `report.json` or a timeout; stream the Geode log tail into the
   result directory.
6. On timeout, kill the game and any `vaapi-recorder-helper` left behind.
7. Run assertions and write `result.json` plus a short summary.
8. Return non-zero on failure.

The runner must be safe if GD is already running: refuse, or use a dedicated
test bottle/instance. It must not delete unrelated recordings.

### Verification checks

Each case carries a `_verify` block that tells the runner what to expect. It
supports `outcome` (string or list), `audio`, `fps`, `artifacts`
(`present`/`absent`/`error`), `report` (`present`/`absent`), `errorContains`,
`requireCompletedLevel`, `requireStatus`, `requireRecordingStart`,
`requireFrameHandoff`, `requireHelperLog`, `requireHelperFinished`,
`requireHelperAbort`, `discards`, `minDiscards`, `discardDropsFrames`,
`reason`, `minDurationSeconds`, `maxDurationSeconds`, `soakCycles`, `forceTps`,
`queueDepth`, `frameHandoff`, `fixedDelaySeconds`, `fixedDelayFromHandoff`,
`expectedStatusFrames`, `statusFrameTolerance`, `logMarkers`,
`forbidLogMarkers`, `logMarkerCounts`, `omitLogMarkers`, `helperLogMarkers`,
`forbidHelperLogMarkers`, `helperDiscardLogs`, `forbidHelperDiscardLog`,
`existingOutput`, `emptyOutputPath`, and `requireFfmpegLog`. Matrix runs also
compare the `force-tps-on` and `force-tps-off` runs' final frame counts and
durations.

Common checks for every case:

* Expected `report.json` outcome and `ok` value.
* Geode log contains the expected `PLAYTEST` and recorder markers.
* No unexpected `Recorder error` or `Recorder failed` lines.
* `ffprobe` can open the output; video stream is `av1`.
* Audio stream is `flac` when enabled and absent when disabled.
* Width/height match the game framebuffer and even-dimension rounding rules.
* Duration and frame count are within tolerance of the expected run.
* `ffmpeg -v error -i <out> -f null -` decodes the whole file without errors.
* A decoded frame is not entirely black/blank.
* Audio is not silent when the level has sound.
* `.status.json` has `"ok": true` and expected frame count, or is absent for
  abort cases.
* No `/dev/shm/vaapi-recorder-*` leftovers.
* No orphan helper process.
* Original output file is unchanged when testing the `_2.mp4` suffix.

Case-specific checks:

* **Discard:** the helper log contains a `discarding attempt after` line per
  discard, `report.discards` matches, and the final video contains only the
  surviving attempt's frames.
* **Abort/quit:** no MP4, `.status.json`, or `.ffmpeg.log`; the helper log
  records the abort/cancel and `report.outcome` is `quit`/`aborted`.
* **Auto-stop fixed delay:** stop timestamp is within tolerance of
  `level end + endscreen-seconds`.
* **Auto-stop music-end:** log shows the waiting line, the deterministic music
  stop, and the stop after the music channel ends.
* **Settings:** the `Recording started` line and helper status/ffmpeg log reflect
  the requested values.
* **Error paths:** bad helper/port/device runs report an `error` (or accepted
  `failed`) outcome with no crash, no final MP4, and error status only where the
  helper reached the encoder.
* **Kill/crash:** the killed game leaves no report or final artifacts; the
  helper notices the closed socket, logs `outcome=stream error`, and exits
  without an orphan.
* **Start/stop soak:** N consecutive recordings produce `_2`, `_3`, ... without
  port conflicts, leaks, or overlap.

### Helper session log

The helper accepts `--log PATH` and writes a `<output>.helper.log` sidecar, so
the verifier can check helper-side lines even though the Wine launch path hides
stdout/stderr:

* `PCM buffered: N samples, stale 0, gap 0`
* `discarding attempt after`
* `recording aborted`
* `finished frames=<n> ffmpeg_exit=<n> outcome=<...>`
* helper timing lines with `--debug-timing`

The mod passes `settings.output + ".helper.log"` to the helper only when a
session log is requested; normal installs leave `RecorderSettings.sessionLog`
empty and the helper writes no sidecar. The harness records the path in
`report.json` as `helperLog`.

## Initial test matrix

| Case | Level | Action/end | Primary assertions |
|---|---|---|---|
| `flat-audio` | `auto_flat` | complete, audio on | success, AV1+FLAC, duration/frames, non-silent |
| `flat-video` | `auto_flat` | complete, audio off | success, AV1 only |
| `flat-30fps` | `auto_flat` | complete, 30 FPS | frame count/duration |
| `flat-120fps` | `auto_flat` | complete, 120 FPS | frame count/duration |
| `force-tps-on` | `auto_flat` | complete, force-TPS | duration/counters + cross-run match |
| `force-tps-off` | `auto_flat` | complete, no force-TPS | duration/counters + cross-run match |
| `queue-depth-1` | `auto_flat` | complete, queue depth 1 | no crash, handoff counters |
| `queue-depth-8` | `auto_flat` | complete, queue depth 8 | same |
| `stop-after-frames` | `auto_flat` | stop after 150 frames | reason, final frame count |
| `stop-after-seconds` | `auto_flat` | stop after 1.5 s | reason, final frame count |
| `death-discard` | `auto_death` | stop after respawn | discard line, dropped-frame proof, final MP4 |
| `multi-discard` | `auto_death` | stop after several respawns | multiple discard lines, one surviving attempt |
| `manual-restart` | `auto_flat` | restart mid-recording | recording continues, no discard |
| `quit-abort` | `auto_flat` | quit while recording | no artifacts |
| `abort-mid-recording` | `auto_flat` | abort end mode | no artifacts, helper abort log |
| `complete-fixed` | `auto_flat` | complete, recorder fixed delay | actual stop timing |
| `complete-music` | `auto_flat` | complete, music-end | waiting line, music stop, stop after music |
| `existing-suffix` | `auto_flat` | run twice | `_2.mp4`, original hash unchanged |
| `bad-helper-path` | `auto_flat` | invalid helper path | error, no crash, no MP4 |
| `busy-port` | `auto_flat` | occupy IPC port | error, no crash |
| `bad-device` | `auto_flat` | invalid VAAPI node | error, log path, no partial |
| `kill-mid-recording` | `auto_flat` | kill game process | helper finalizes with stream error, no artifacts/orphans |
| `start-stop-soak` | `auto_flat` | 10 start/stop cycles | suffix sequence, no leaks/orphans |

## What remains manual

* Subjective visual quality and compression artifacts.
* Perceived A/V sync and audio "feel".
* Exploratory play: alt-tab, focus loss, window-manager interactions, unusual
  resolutions.
* REC button and notification visual polish.
* First-run/installer UX.
* Other GPUs, drivers, Wine/Bottles versions, and network conditions.

Golden-frame comparison downsamples a configured video frame to RGB and checks
its mean per-channel absolute error against a committed PPM reference. It can
catch orientation, crop, shader-flip, and obvious black-frame regressions, but
not subjective quality. `auto-shader.json` uses a frame after the grayscale
trigger and a tolerance for AV1 encode variation.

## Rollout

### Stage 1 — Minimal success path (implemented)

* Create `auto_flat`.
* Add the job reader, level loader, recorder start override, and `report.json`.
* Add `scripts/playtest/run.py` with launch/wait/ffprobe/log checks.
* Gate everything behind `VAAPI_PLAYTEST` and the job file.

### Stage 2 — Lifecycle (implemented)

* Add `auto_death`, built-in restart/death actions, and quit/abort.
* Add the discard, abort, suffix, and cleanup assertions.
* Add the helper session log.

### Stage 3 — Settings, timing, and soak (implemented)

* Added the FPS/queue-depth/force-TPS/auto-stop matrix.
* Added fixed-delay and music-end timing assertions.
* Added the repeated start/stop soak (`soak` block, `report.outputs`, suffix
  sequence).
* Added error-path cases: bad helper path, busy port, bad device, and
  game-process kill.
* Added the deterministic music-stop hook so the music-end branch does not wait
  for a full song.

### Stage 4 — Visual and UI structure

* [x] Add `auto_shader` and configurable golden-frame comparison.
* [x] Capture the grayscale reference at 2.5 seconds and pass the case against
  it in the configured bottle (42 checks; RGB mean absolute error 0.05 against
  an 18.0 limit on the validating run).
* [x] Add report fields for REC button existence/geometry and notification
  text/icon, plus optional host assertions (`requireRecordButton`,
  `notificationTexts`, `notificationIcons`).
* [x] Add a `launch: "recordButton"` route that opens `LevelInfoLayer`, probes
  the injected REC control, and activates that control after initialization.
  `flat-record-button` asserts that it was observed, stays inside the screen,
  occupies the top-left utility area, and emits the expected start/save
  notifications. The playtest report includes the bounds of visible menu items
  in other level-info menus, and the host verifier checks that none intersect
  the REC button.
* [x] Keep screenshots/vision optional and post-hoc, not in the pass/fail loop.

### Stage 5 — Hardening (implemented)

* `complete-fixed` now uses `end.mode: recorderStop` with
  `autoStopOnMusic: false`, so the production fixed-delay auto-stop finalizes
  the take instead of the harness. The log distinguishes fixed-delay and
  music-end auto-stops.
* Death cases parse the helper's discarded-frame count and require the final
  MP4 to be shorter than the discarded attempt.
* Queue-depth cases assert `Frame handoff` capture/send/drop/duplicate counters.
* Matrix runs compare the force-TPS on/off frame counts and durations.
* Successful `stopAfterFrames` and `stopAfterSeconds` cases cover the remaining
  end modes.
* Removed the unused `expect` job field and the no-op `--keep-artifacts` flag.
* `run.sh` defaults to the dedicated test bottle.

## Risks and mitigations

| Risk | Mitigation |
|---|---|
| Test harness runs in a normal install | Compile-time gate + explicit job file + dedicated test bottle |
| Auto-playing alters saves/stats | Test bottle; local levels; never upload |
| Auto-stop waits forever on music | Use Fixed delay for smoke tests; use short music for music-end cases |
| Log parsing is brittle | Stable `PLAYTEST` markers and `report.json`; keep log checks as secondary assertions |
| Helper output is hidden | Add `<output>.helper.log` sidecar |
| Runner kills an unrelated GD session | Refuse if GD is already running, or require a dedicated test bottle |
| Performance results are noisy | Use loose thresholds, repeat runs, and separate `auto_heavy` perf cases |
| Wine paths with spaces | Keep playtest and output paths space-free; assert rejection otherwise |

## Resolved decisions

* **Level source:** embedded `auto_flat` level string created with
  `GJGameLevel` + `PlayLayer::scene`; no user save or `CCLocalLevels.dat` edit.
  It uses the classic end-of-level wall after the last object, so no platformer
  end trigger is required.
* **Build gating:** compile-time only (`VAAPI_PLAYTEST`, default `OFF`) plus the
  explicit job file. The normal build does not include `playtest.cpp`.
* **Input path:** the harness calls the shared recorder start/stop functions;
  the real REC/keybind paths are unchanged and share the same settings snapshot.
* **Build/install ownership:** the runner supports optional `--build --install`;
  otherwise it requires an installed playtest build and verifies the marker.
* **Bottle isolation:** `run.sh` defaults to the dedicated
  `Geometry Dash Auto Testing` / `Geometry-Dash-Auto-Testing` bottle; explicit
  `PLAYTEST_BOTTLE_*` or `BOTTLE_*` variables override it. The runner warns
  when pointed at the normal bottle and refuses to start when Geometry Dash is
  already running.
* **Death detection:** hook `PlayerObject::playerDestroyed`, not
  `PlayLayer::destroyPlayer`, which also fires for non-fatal collisions.
* **Helper logging:** opt-in `--log PATH` sidecar threaded through
  `RecorderSettings.sessionLog`; empty for normal installs.
* **Artifact modes:** `_verify.artifacts` selects `present` (MP4+status+ffmpeg
  log required) or `absent` (none allowed, helper log still checked). `error`
  allows a helper error status/log but no final MP4.
* **Soak:** a top-level `soak` block drives N takes in one game session; each
  take stops by captured frame count, then the level resets and the next take
  waits for the recorder to be idle. The helper's existing `uniquePath` suffix
  supplies `_2`, `_3`, … outputs.
* **Music-end hook:** `end.musicStopAfterSeconds` stops the background music
  channel after level completion; this exercises the real music-end auto-stop
  without a custom `auto_music` level.
* **Error outcomes:** start/connect failures report `error`; encoder failures
  after a successful start report `failed`; the bad-device case accepts either
  because the failure can surface on connect or on the first frame handoff.
* **Crash target:** kill tests SIGKILL the actual game process, not the
  Bottles/Flatpak wrapper. Killing the wrapper removes the whole sandbox and
  prevents the helper from exercising its socket-EOF cleanup path.
