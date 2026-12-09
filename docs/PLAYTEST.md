# In-Game Playtest Automation

Status: **implemented**. The in-game harness, host runner/verifier, case suite,
golden-frame check, and REC-button UI assertions are in place. The full matrix
(29 cases plus the force-TPS cross-checks) passes in the dedicated `Geometry Dash
Auto Testing` bottle and writes evidence under `$OUTPUT_DIR`.

The suite complements `docs/TESTING.md`; it does not replace manual
visual/audio/feel checks (see [What remains manual](#what-remains-manual)).

It covers start/stop, restart, death/respawn discard, abort, quit, auto-stop,
settings, output integrity, suffixing, UI structure, error paths, and cleanup in
a real Geometry Dash session without a human at the keyboard.

The test path is deterministic:

* Embedded **auto levels** play themselves to completion.
* A test-only **in-game harness** loads the level, starts recording, runs
  scripted actions (death/restart/quit), and writes a machine-readable report.
* A **host-side verifier** checks the MP4, `.status.json`, Geode log, helper log,
  `/dev/shm`, and process cleanup.
* No LLM or vision model is in the input loop; screenshots are not part of
  pass/fail.

## Architecture

```
developer / CI
  └─ scripts/playtest/run.sh
       ├─ sources container/env.sh
       ├─ scripts/playtest/run.py --case <name> | --matrix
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
       ├─ loads the requested embedded/local/built-in level
       ├─ starts recording with job-provided settings
       ├─ performs built-in actions on a game-time schedule
       ├─ stops / discards / quits / lets the level finish
       └─ writes report.json + PLAYTEST log markers
```

The harness lives in the game process, so it needs no OS input injection, window
focus, XWayland access, or screenshots. The host runner only starts and kills the
game and inspects files/processes.

## In-game harness

Files:

* `mod/src/playtest.hpp`
* `mod/src/playtest.cpp`
* `mod/src/playtest_levels.hpp` (embedded `auto_flat`, `auto_death`,
  `auto_shader`)
* `mod/src/recording_session.hpp` (settings snapshot shared with the normal
  start path)

Build/runtime gating:

* Compile behind the CMake option `VAAPI_PLAYTEST` (default `OFF` for release
  builds).
* Require an explicit job file under `C:/vaapi-recorder-playtest/job.json`.
* Never auto-start when the job file is absent.
* Run in a dedicated test bottle so automatic completions do not alter the
  user's save, stats, or uploaded-level state.

### Startup flow

1. `$on_game(Loaded)` checks for the job file.
2. If present, parse it, write a `PLAYTEST ready` log marker, and rename it to
   `job.json.used` so it cannot run twice.
3. Load the level:
   * Built-in levels: `LevelTools::getLevel(id, false)` then
     `PlayLayer::scene(level, false)`.
   * Local levels: find the level through the local level manager by name/id.
   * Embedded level string: create a `GJGameLevel`, set the level string, and use
     the same `PlayLayer::scene` path.
4. Wait for `PlayLayer::get()` / `onEnterTransitionDidFinish`.
5. Build a `RecorderSettings` snapshot from the job and call the shared recorder
   start path. The user's saved mod settings are not mutated.
6. Run the scripted actions.
7. On completion, write `report.json` and a `PLAYTEST result` log marker.

### Actions and scheduling

Actions are scheduled by **game time or frame index**, not wall-clock time, so
`force-tps`, time-warp, and startup delays do not change the result.

| Action | Purpose |
|---|---|
| `stop` | Stop and finalize normally |
| `discard` | Request a discard without a real death (test hook only) |
| `restart` | Built-in `PlayLayer::resetLevel` while recording; not a death, so it does not discard |
| `die` | Force a real death via `PlayerObject::playerDestroyed` (test hook) |
| `quit` | Built-in `PlayLayer::onQuit` / leave-level path |
| `start` | Log-only marker; recording already starts automatically when the level is ready |
| `respawn` | Log-only marker; respawn is automatic after a `die` |
| `wait` / `complete` | Log-only markers; use `atFrame` and `end.mode` for actual scheduling |

End modes: `stopAfterFrames`, `stopAfterSeconds`, `onLevelComplete`, `onDeath`
(with `deaths` and trailing `delayFrames`), `quit`, `abort`, and `recorderStop`
(leave the stop to the recorder's own auto-stop path). The death path detects
real deaths through `PlayerObject::playerDestroyed`, because
`PlayLayer::destroyPlayer` also fires for non-fatal collisions. `restart`
intentionally leaves the death flag clear so the reset is captured rather than
discarded.

`onLevelComplete` stops the take from the harness. `recorderStop` instead leaves
finalization to the production auto-stop logic, so fixed-delay and music-end
behavior are exercised end to end.

### Soak

A top-level `soak` block turns a case into repeated start/stop cycles:

```json
"soak": { "cycles": 10, "frames": 30 }
```

Each cycle records `frames` captured frames, stops with reason `soakCycle`,
resets the level, waits for the recorder to go idle, and starts a new take.
Outputs get the helper's normal `_2`, `_3`, … suffix and are listed in
`report.outputs`; the last file is also `report.outputPath`.

### Music-end hook

`end.musicStopAfterSeconds` is a test hook for `recorderStop`: after level
completion it stops the background music channel that many seconds later, so the
real music-end auto-stop branch runs without waiting for a full song.

### Overlap probe

`probeStartWhileFinalizing: true` asks the harness to call the recorder start path
again while the take is finalizing. The result is recorded as
`overlapProbeDone`, `overlapProbeRejected`, and `overlapProbeError` in
`report.json`; `async-start` asserts the probe was rejected.

### REC-button route

`launch: "recordButton"` opens `LevelInfoLayer`, waits for the injected REC
control, and activates it instead of using a synthetic `start` action. The report
records whether the button was seen, its geometry, the screen size, and the
bounds of other visible level-info controls so the verifier can check overlap.

## Job file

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
  "level": { "embedded": "auto_flat" },
  "record": {
    "audio": true,
    "fps": 60,
    "queueDepth": 3,
    "forceTps": true,
    "quality": 20,
    "asyncDepth": 4,
    "bDepth": 1,
    "gop": 120,
    "tiles": "0x0",
    "endscreenSeconds": 1.0,
    "autoStopOnMusic": false
  },
  "actions": [
    { "atFrame": 0, "action": "start" },
    { "atFrame": 600, "action": "stop" }
  ],
  "end": { "mode": "stopAfterFrames", "frames": 600 },
  "timeoutSeconds": 120
}
```

Job fields:

| Field | Meaning |
|---|---|
| `id` | Unique run id |
| `level.builtinId` / `level.localName` / `level.levelString` | Level selector |
| `level.embedded` | `auto_flat`, `auto_death`, or `auto_shader` |
| `launch` | `recordButton` to exercise the level-info REC control |
| `record` | Recorder overrides; omitted values use the documented defaults |
| `record.usePbo` | `true` (default) for the PBO async readback path, `false` for synchronous `glReadPixels` |
| `record.debugTiming` | Enable per-session timing lines |
| `record.output` / `record.outputDirectory` | Override the output file/directory; accepts Unix, `Z:\`, or `C:\` paths |
| `record.helperPath` / `record.ffmpegPath` / `record.device` | Override runtime paths; accepts Unix, `Z:\`, or `C:\` paths |
| `record.ipcPort` | Override the helper IPC port |
| `record.hidePreview` | Hide the game preview during capture |
| `actions` | Timed in-game actions |
| `end.mode` | `stopAfterFrames`, `stopAfterSeconds`, `onLevelComplete`, `onDeath`, `quit`, `abort`, `recorderStop` |
| `end.frames` / `end.seconds` | Stop threshold for the fixed modes |
| `end.musicStopAfterSeconds` | `recorderStop` only: stop background music this long after level completion |
| `end.deaths` | Number of real deaths to wait for in `onDeath` mode |
| `end.delayFrames` | Frames to keep recording after the last respawn in `onDeath` mode |
| `soak.cycles` / `soak.frames` | Repeat the case N times, stopping each take after `frames` frames |
| `probeStartWhileFinalizing` | Probe a second start while finalizing |
| `timeoutSeconds` | Harness-side safety timeout |

Cases also carry a host-side `_verify` block, described under
[Verification](#verification).

## Report file

The harness writes `report.json` to:

```text
C:/vaapi-recorder-playtest/report.json
```

It contains at least:

```json
{
  "jobId": "flat-record-button-001",
  "ok": true,
  "startedAt": "2026-12-06T12:00:00Z",
  "finishedAt": "2026-12-06T12:00:12Z",
  "level": {
    "name": "VAAPI Auto",
    "levelId": 7770001,
    "source": "embedded"
  },
  "settings": {
    "width": 1920,
    "height": 1080,
    "fps": 60,
    "audio": true,
    "queueDepth": 3,
    "forceTps": true,
    "quality": 20,
    "asyncDepth": 4,
    "bDepth": 1,
    "gop": 120,
    "tiles": "0x0"
  },
  "outcome": "completed",
  "reason": "onLevelComplete",
  "outputPath": "$BOTTLE_PREFIX/drive_c/vaapi-recorder-renders/VAAPI_Auto_7770001.mp4",
  "outputs": [],
  "helperLog": "$BOTTLE_PREFIX/drive_c/vaapi-recorder-renders/VAAPI_Auto_7770001.mp4.helper.log",
  "discards": 0,
  "completedLevel": true,
  "error": "",
  "ui": {
    "recordButtonSeen": true,
    "buttonX": 8,
    "buttonY": 8,
    "buttonWidth": 40,
    "buttonHeight": 40,
    "screenWidth": 1920,
    "screenHeight": 1080,
    "levelInfoControls": []
  },
  "notifications": [
    { "text": "Recording started.", "icon": "success" },
    { "text": "Recording saved:", "icon": "success" }
  ],
  "overlapProbeDone": false,
  "overlapProbeRejected": false,
  "overlapProbeError": ""
}
```

`outputs` is populated for soak runs (one entry per take); non-soak runs leave it
empty and use `outputPath`.

`outcome` is one of `completed`, `stopped`, `quit`, `aborted`, `error`, `failed`,
or `timeout`; `reason` names the end mode or stop path that fired. `helperLog`
points at the helper session sidecar described below.

Stable Geode log markers:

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
PLAYTEST overlap_probe started=<bool> error=<text>
PLAYTEST stopping reason=<reason>
PLAYTEST soak_cycle_done cycle=<n> path=<path>
PLAYTEST result ok=<bool> outcome=<outcome> output=<path>
```

## Embedded levels

These are embedded strings, not uploaded online levels, so no save file or
`CCLocalLevels.dat` edit is needed.

| Variant | Design | Used for |
|---|---|---|
| `auto_flat` | Flat corridor, no obstacles, classic end wall, about 6.4 s at 1× | Basic success, audio on/off, FPS/settings, suffix, soak, fixed/music auto-stop |
| `auto_death` | `auto_flat` with one unavoidable ground spike near the start, then the normal respawn | Death/respawn discard, multiple discards |
| `auto_shader` | `auto_flat` with a full-strength grayscale shader trigger | Shader-layer orientation and golden-frame regression |

`auto_death` inserts the spike `1,8,2,300,3,15;` after the first object, so it
respawns repeatedly until the harness stops. `auto_shader` inserts the grayscale
trigger (object `2919`, strength key `176`) into the corridor, so a captured
frame exercises the `ShaderLayer` orientation hook.

Notes:

* Use **Fixed delay** for deterministic smoke tests unless the case specifically
  tests music-end auto-stop.
* Keep level names and paths space-free.
* `auto_flat` is a smoke test, not a performance benchmark. Use a real level for
  performance-sensitive comparisons.
* For `auto_death`, stopping shortly after the first respawn is enough to verify
  discard/finalize. Use `restart` or a first-attempt-only hazard if a clean final
  attempt is needed.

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
./scripts/playtest/run.sh --case auto-shader
./scripts/playtest/run.sh --matrix
```

`run.sh` defaults to the dedicated `Geometry Dash Auto Testing` bottle
(`Geometry-Dash-Auto-Testing`). Override it with `PLAYTEST_BOTTLE_NAME` /
`PLAYTEST_BOTTLE_PATH` (or `BOTTLE_NAME` / `BOTTLE_PATH`) when the test bottle has
a different name. `--build` and `--install` use the same selected bottle. Running
against the normal `Geometry-Dash` bottle is allowed but logs a warning.

Each run writes evidence under `$OUTPUT_DIR/playtest-<stamp>-<case>/`: the
recording, `.status.json`, `.ffmpeg.log`, `geode.log`, a copy of the effective
`job.json`, the harness `report.json`, and the verifier's `result.json`. Matrix
runs also write `playtest-matrix-<stamp>.json` under `$OUTPUT_DIR`.

The runner:

1. Optionally runs `./container/build-all.sh` and `./scripts/install.sh` with
   `VAAPI_PLAYTEST=ON`.
2. Creates a unique result directory.
3. Writes the job file into the bottle.
4. Launches the configured bottle:

   ```sh
   flatpak run com.usebottles.bottles -b "$BOTTLE_NAME" -e "C:/Geometry Dash/GeometryDash.exe"
   ```

5. Waits for `report.json` or a timeout; streams the Geode log into the result
   directory.
6. On timeout, kills only the game process it started and any helper left behind.
7. Runs assertions and writes `result.json` plus a short summary.
8. Returns non-zero on failure.

It refuses to start if Geometry Dash is already running, kills only processes it
started, and removes only `/dev/shm` files created by the run. It does not delete
unrelated recordings.

`VAAPI_PLAYTEST` defaults to `OFF`. A normal build excludes `src/playtest.cpp`;
the binary does not contain the harness markers. Use `--build --install` before a
playtest run, then rebuild normally to return the bottle to a release install.

## Case matrix

| Case | Level / launch | End / action | Primary assertions |
|---|---|---|---|
| `flat-audio` | `auto_flat` | completes | AV1+FLAC, non-silent, duration/frames |
| `flat-video` | `auto_flat` | completes, audio off | AV1 only, no audio stream |
| `flat-30fps` | `auto_flat` | completes, 30 FPS | frame count/duration |
| `flat-120fps` | `auto_flat` | completes, 120 FPS | frame count/duration |
| `auto-shader` | `auto_shader` | completes, audio off | golden-frame RGB error, orientation |
| `flat-record-button` | `auto_flat`, `recordButton` | completes | REC geometry, notifications/icons, no control overlap |
| `async-start` | `auto_flat` | stop after 90 frames | `Start request` < 50 ms, overlap probe rejected |
| `force-tps-on` | `auto_flat` | completes, force-TPS | duration/counters + cross-run match |
| `force-tps-off` | `auto_flat` | completes, no force-TPS | duration/counters + cross-run match |
| `queue-depth-1` | `auto_flat` | completes, queue depth 1 | no crash, handoff dropped 0, duplicates bounded (PBO startup) |
| `queue-depth-8` | `auto_flat` | completes, queue depth 8 | same |
| `pbo-readback` | `auto_flat` | completes, PBO on | `readback PBO async`, no setup failure, handoff clean |
| `pbo-disabled` | `auto_flat` | completes, PBO off | `readback synchronous`, no setup failure, handoff clean |
| `pbo-queue1-audio` | `auto_flat` | completes, PBO on, queue depth 1, audio on | audio/video counters, `dropped 0`, bounded duplicates |
| `stop-after-frames` | `auto_flat` | stop after 150 frames | reason, final status frames |
| `stop-after-seconds` | `auto_flat` | stop after 1.5 s | reason, final status frames |
| `complete-fixed` | `auto_flat` | `recorderStop`, fixed delay 0.5 s | production auto-stop, actual handoff-frame delay |
| `complete-music` | `auto_flat` | `recorderStop`, music stop 1 s | waiting line, music stop, reason |
| `death-discard` | `auto_death` | stop 30 frames after respawn | one discard, dropped-frame proof, final MP4 |
| `multi-discard` | `auto_death` | stop after three respawns | three discards, one surviving attempt |
| `manual-restart` | `auto_flat` | restart at frame 120 | recording continues, no discard |
| `quit-abort` | `auto_flat` | quit while recording | no artifacts, outcome `quit` |
| `abort-mid-recording` | `auto_flat` | `abort` end mode | no artifacts, helper abort log |
| `existing-suffix` | `auto_flat` | pre-existing output | `_2.mp4`, original untouched |
| `start-stop-soak` | `auto_flat` | 10 cycles × 30 frames | `_2`…`_10` suffix, no leaks/orphans |
| `bad-helper-path` | `auto_flat` | missing helper path | start refused with "Helper not found", no crash, no MP4 |
| `busy-port` | `auto_flat` | occupied IPC port | error, no crash |
| `bad-device` | `auto_flat` | invalid VAAPI node | error/failed, status + ffmpeg log, no partial MP4 |
| `kill-mid-recording` | `auto_flat` | kill game process | helper stream error, no artifacts/orphans |

`kill-mid-recording` targets the actual game process rather than the
Bottles/Flatpak wrapper, because killing the wrapper tears down the whole sandbox
(including the helper) and hides the helper's own cleanup path.

To add a case:

1. Copy an existing JSON in `scripts/playtest/cases/`.
2. Set `level`, `record`, `actions`/`end`, `timeoutSeconds`, and `_verify`.
3. Run `./scripts/playtest/run.sh --case <name>`.
4. Add it to the matrix table above.

## Verification

Each case carries a `_verify` block. Supported fields:

`outcome` (string or list), `ok`, `audio`, `fps`, `levelSource`, `artifacts`
(`present`/`absent`/`error`), `report` (`present`/`absent`), `errorContains`,
`requireCompletedLevel`, `requireStatus`, `requireRecordingStart`,
`requireFrameHandoff`, `requireHelperLog`, `requireHelperFinished`,
`requireHelperAbort`, `requireRecordButton`, `notificationTexts`,
`notificationIcons`, `discards`, `minDiscards`, `discardDropsFrames`, `reason`,
`minDurationSeconds`, `maxDurationSeconds`, `soakCycles`, `forceTps`, `queueDepth`,
`frameHandoff`, `fixedDelaySeconds`, `fixedDelayFromHandoff`,
`expectedStatusFrames`, `statusFrameTolerance`, `maxStartRequestMs`,
`requireOverlapProbe`, `goldenFrame`, `logMarkers`, `forbidLogMarkers`,
`logMarkerCounts`, `omitLogMarkers`, `helperLogMarkers`,
`forbidHelperLogMarkers`, `helperDiscardLogs`, `forbidHelperDiscardLog`,
`existingOutput`, `emptyOutputPath`, and `requireFfmpegLog`.

Matrix runs also compare the `force-tps-on` and `force-tps-off` runs' final frame
counts and durations.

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
  surviving attempt's frames (and fewer frames than were discarded).
* **Abort/quit:** no MP4, `.status.json`, or `.ffmpeg.log`; the helper log records
  the abort/cancel and `report.outcome` is `quit`/`aborted`.
* **Auto-stop fixed delay:** the actual stop timing is within tolerance of
  `level end + endscreen-seconds`, measured from the frame-handoff count.
* **Auto-stop music-end:** the log shows the waiting line, the deterministic
  music stop, and the stop after the music channel ends.
* **Start latency:** `Start request: N ms` is below `maxStartRequestMs`.
* **Overlap probe:** `report.overlapProbeDone` is true and
  `report.overlapProbeRejected` is true.
* **Settings:** the `Recording started` line and helper status/ffmpeg log reflect
  the requested values.
* **Error paths:** a missing helper is rejected before launch with a
  "Helper not found" error. Bad port/device runs report an `error` (or accepted
  `failed`) outcome with no crash, no final MP4, and error status only where the
  helper reached the encoder.
* **Kill/crash:** the killed game leaves no report or final artifacts; the helper
  notices the closed socket, logs `outcome=stream error`, and exits without an
  orphan.
* **Start/stop soak:** N consecutive recordings produce `_2`, `_3`, ... without
  port conflicts, leaks, or overlap.
* **Golden frame:** a downsampled RGB frame is compared with the committed PPM
  reference; the mean per-channel absolute error must stay within the configured
  tolerance.

## Helper session log

The helper accepts `--log PATH` and writes a `<output>.helper.log` sidecar, so the
verifier can check helper-side lines even though the Wine launch path hides
stdout/stderr:

* `PCM buffered: N samples, stale 0, gap 0`
* `discarding attempt after`
* `recording aborted`
* `finished frames=<n> ffmpeg_exit=<n> outcome=<...>`
* helper timing lines with `--debug-timing`

The mod passes `settings.output + ".helper.log"` to the helper only when a session
log is requested; normal installs leave `RecorderSettings.sessionLog` empty and
the helper writes no sidecar. The harness records the path in `report.json` as
`helperLog`.

## What remains manual

* Subjective visual quality and compression artifacts.
* Perceived A/V sync and audio "feel".
* Exploratory play: alt-tab, focus loss, window-manager interactions, unusual
  resolutions.
* REC button and notification visual polish.
* First-run/installer UX.
* Third-party mod interactions, including scheduler/speedhack ordering with
  EclipseMenu or another internal recorder. The automated matrix runs without
  third-party mods installed; use the compatibility checks in `docs/TESTING.md`.
  A one-time EclipseMenu 1.10.2 pass across all eight force-TPS/speedhack/TPS
  combinations was completed; the Speedhack audio/video clock divergence is the
  known limitation documented in `docs/ARCHITECTURE.md`.
* Other GPUs, drivers, Wine/Bottles versions, and network conditions.

Golden-frame comparison downsamples a configured video frame to RGB and checks its
mean per-channel absolute error against a committed PPM reference. It can catch
orientation, crop, shader-flip, and obvious black-frame regressions, but not
subjective quality. `auto-shader.json` uses a frame after the grayscale trigger and
a tolerance for AV1 encode variation.

## Operational notes

* **Bottle isolation:** use the dedicated test bottle; the runner defaults to it
  and warns when pointed at the normal bottle. Explicit `PLAYTEST_BOTTLE_*` or
  `BOTTLE_*` variables override the default.
* **Paths with spaces:** playtest and output paths may contain spaces; the mod
  shell-quotes them in the generated `/tmp` launch script, so the space-free
  `start /unix` command line is unaffected.
* **Release builds:** `VAAPI_PLAYTEST` stays `OFF` for normal installs. After
  playtest runs, rebuild and reinstall without the flag.
* **Noisy performance:** the auto levels are functional smoke tests. Use real
  levels and repeated runs for performance comparisons.
* **Log parsing:** keep checks anchored to stable `PLAYTEST` markers and
  `report.json`; treat log checks as secondary assertions.
