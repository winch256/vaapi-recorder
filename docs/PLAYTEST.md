# In-Game Playtest Automation

A deterministic, headless playtest for the recorder: an embedded auto level
plays itself inside a real Geometry Dash session while a test-only in-game
harness drives the recorder and a host-side runner verifies the output.

There is no LLM in the input loop and no screenshot-based pass/fail. The harness
schedules everything by captured frame index, so `force-tps`, time-warp, and
startup delays do not change the result.

## How it works

```text
scripts/playtest/run.sh
  └─ scripts/playtest/run.py
       ├─ writes C:/vaapi-recorder-playtest/job.json
       ├─ launches GD through the configured Bottles bottle
       ├─ waits for report.json or a timeout
       ├─ stops GD/helper and cleans up
       └─ verifies the recording, status, logs, processes, and /dev/shm

Geometry Dash (Wine)
  └─ wing.vaapi-recorder + VAAPI_PLAYTEST harness
       ├─ reads job.json when the game loads
       ├─ loads the embedded auto level
       ├─ starts recording with a snapshot of the job's settings
       ├─ performs scripted actions and ends the session
       └─ writes report.json + PLAYTEST log markers
```

The harness lives inside the game process, so it needs no input injection,
window focus, XWayland access, or screenshots. The host runner only starts and
stops the game and inspects artifacts.

## Build and install

The harness is compiled only when `VAAPI_PLAYTEST=ON` (default `OFF`). Normal
builds exclude `mod/src/playtest.cpp` entirely and contain no `PLAYTEST` marker
strings.

```sh
# Build and install a playtest-capable mod, then run a case.
./scripts/playtest/run.sh --case flat-audio --build --install

# Rebuild normally to restore the bottle to a release install.
./container/build-mod.sh
./scripts/install.sh
```

The runner checks that the built and installed `.geode` files actually contain
the harness marker, so a release install cannot silently run a test.

At runtime the harness does nothing unless `C:/vaapi-recorder-playtest/job.json`
exists. It renames the job to `job.json.used` before starting so it cannot run
twice, and it never mutates saved mod settings.

## Running

```sh
./scripts/playtest/run.sh --list
./scripts/playtest/run.sh --case flat-audio
./scripts/playtest/run.sh --case flat-video
./scripts/playtest/run.sh --matrix
```

| Case | Level | Recording | End condition |
|---|---|---|---|
| `flat-audio` | embedded `auto_flat` | audio on | level complete |
| `flat-video` | embedded `auto_flat` | audio off | level complete |

The runner refuses to start if Geometry Dash is already running. It kills only
processes it started and removes only `/dev/shm` files created by the run.
Unrelated recordings in the output directory are never touched.

Each run writes evidence under `$OUTPUT_DIR/playtest-<stamp>-<case>/`:

* the MP4 and `.status.json` from the helper
* `.ffmpeg.log`
* `geode.log`
* a copy of the effective `job.json`
* the harness `report.json`
* the verifier's `result.json`

## Job file

Host path: `$BOTTLE_PREFIX/drive_c/vaapi-recorder-playtest/job.json`
Wine path: `C:/vaapi-recorder-playtest/job.json`

```json
{
  "id": "flat-audio-001",
  "level": { "embedded": "auto_flat" },
  "record": {
    "audio": true,
    "fps": 60,
    "quality": 20,
    "asyncDepth": 4,
    "bDepth": 1,
    "gop": 120,
    "queueDepth": 3,
    "forceTps": true,
    "tiles": "0x0",
    "endscreenSeconds": 1.0,
    "autoStopOnMusic": false
  },
  "actions": [],
  "end": { "mode": "onLevelComplete" },
  "timeoutSeconds": 120
}
```

### Level

`level` accepts one of:

| Field | Meaning |
|---|---|
| `embedded` | `"auto_flat"` (the built-in test level) |
| `builtinId` | A stock level id, loaded through `LevelTools` |
| `localName` | A local level name from the save file |
| `levelString` | A raw level string in the same format as `embedded` |

Omitted or empty selectors fall back to `auto_flat`.

### Recorder overrides

`record` is a snapshot applied only to this session. Omitted values use the
documented defaults, not the user's saved settings.

| Field | Default | Notes |
|---|---|---|
| `audio` | `true` | FLAC audio track on/off |
| `fps` | `60` | Clamped to 1-120 |
| `quality` | `20` | AV1 CQP, clamped to 1-51 |
| `asyncDepth` | `4` | Clamped to 1-64 |
| `bDepth` | `1` | Clamped to 1-4 |
| `gop` | `120` | Clamped to 1-10000 |
| `queueDepth` | `3` | Clamped to 1-8 |
| `forceTps` | `false` | Force a stable tick rate while recording |
| `tiles` | `Auto` | Tile layout passed to the helper |
| `endscreenSeconds` | `1.0` | Clamped to 0-30 |
| `autoStopOnMusic` | `false` | Stop when the music channel ends |
| `hidePreview` | `false` | Hide the in-game preview |
| `debugTiming` | `false` | Enable helper timing logs |
| `output` | helper default | Explicit output path |
| `outputDirectory` | helper default | Output directory |
| `helperPath` | mod setting | Override the helper binary |
| `ffmpegPath` | mod setting | Override ffmpeg |
| `device` | mod setting | Override the VAAPI device |
| `ipcPort` | mod setting | Clamped to 1024-65535 |

### Actions

Actions run in ascending `atFrame` order, using the harness's captured-frame
counter.

```json
"actions": [
  { "atFrame": 0, "action": "wait" },
  { "atFrame": 300, "action": "discard" },
  { "atFrame": 600, "action": "stop" }
]
```

| Action | Effect |
|---|---|
| `start` / `wait` / `complete` | No-op markers; useful for readable schedules |
| `stop` | Stop and finalize normally |
| `discard` | Discard buffered frames without a real death |
| `restart` | Reset the level while recording |
| `quit` | Leave the level through `PlayLayer::onQuit` |

### End condition

| `end.mode` | Fields | Effect |
|---|---|---|
| `onLevelComplete` | | Stop after the level-complete transition |
| `stopAfterFrames` | `frames` | Stop at a captured-frame count |
| `stopAfterSeconds` | `seconds` | Stop at `seconds * fps` captured frames |
| `onDeath` | | Stop after the player dies |
| `quit` | | Leave the level |
| `abort` | | Cancel the session without finalizing a recording |

`timeoutSeconds` is a wall-clock safety backstop for a stalled game. It is not
part of input scheduling; a timeout produces a failed report.

## Report file

The harness writes `report.json` next to the job. The runner copies it into the
result directory before cleanup.

```json
{
  "jobId": "flat-audio-001",
  "ok": true,
  "startedAt": "2026-12-04T22:14:06Z",
  "finishedAt": "2026-12-04T22:14:16Z",
  "level": { "name": "VAAPI Auto", "levelId": 7770001, "source": "embedded" },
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
  "outputPath": "/path/to/flat-audio.mp4",
  "discards": 0,
  "completedLevel": true,
  "error": ""
}
```

`outputPath` comes from the helper's final acknowledgement and is authoritative,
including any `_2`/`_3` suffix.

Stable log markers:

```text
PLAYTEST ready job=<id>
PLAYTEST level_loaded name=<name> id=<id>
PLAYTEST recording_started path=<path>
PLAYTEST action=<name> frame=<n>
PLAYTEST stopping reason=<reason>
PLAYTEST result ok=<bool> outcome=<outcome> output=<path>
```

## Verification

For every case the runner checks:

* `report.json` exists, parses, has the expected `ok`, `outcome`, level source,
  audio, and FPS.
* All `PLAYTEST` markers are present, the `Recording started` settings match the
  job, and there is no `Recorder error` / `Recorder failed` line.
* The job file was consumed.
* The output path exists, lies inside the run's result directory, and `ffprobe`
  can open it.
* Video is AV1 with even dimensions matching the report; audio is FLAC when
  enabled and absent when disabled.
* Duration is within the case's range.
* `ffmpeg -v error -i <out> -f null -` decodes the entire file.
* A frame near the middle is not black.
* Audio is not silent when enabled.
* `.status.json` reports `ok`, `ffmpeg_exit: 0`, and a frame count consistent
  with the duration.
* No helper process or new `/dev/shm` entry survives the run.

## Embedded level

`mod/src/playtest_levels.hpp` contains `auto_flat`: a flat, obstacle-free
corridor whose furthest object sits at `x=2000`. The classic end-of-level wall
arrives after roughly 6.4 seconds at 1x speed. A stack of `3600` End Triggers is
also present as a fallback for platformer-mode builds.

The level is created from a `GJGameLevel` and loaded with
`PlayLayer::scene(level, false)`, so no save file or `CCLocalLevels.dat` edit is
involved.

## Adding a case

Drop a JSON file into `scripts/playtest/cases/`. The runner treats the filename
stem as the case name. Add a `_verify` block for runner expectations:

```json
{
  "_verify": {
    "outcome": "completed",
    "levelSource": "embedded",
    "requireCompletedLevel": true,
    "requireStatus": true,
    "minDurationSeconds": 3.0,
    "maxDurationSeconds": 30.0
  }
}
```

`--matrix` runs every case and writes a summary JSON under `$OUTPUT_DIR`.

## Limits

This covers recorder lifecycle and output integrity. Subjective video quality,
perceived A/V sync, UI polish, other GPUs/drivers, and other Wine/Bottles
versions still require manual checks.
