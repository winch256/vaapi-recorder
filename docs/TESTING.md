# Testing Checklist

Run these after each build, and again after changing protocol, capture, or encoder settings. Current coverage includes the protocol v9/session-hardening work, the frame queue, `/dev/shm` buffering, PBO readback, audio-first FMOD/FLAC capture, portable path conversion, bundled-helper packaging, and per-level/recorder state ownership.

For the automated version of the in-game checks using an embedded auto level, see `docs/PLAYTEST.md` and `scripts/playtest/run.sh`.

## 0. Build/test setup (host)

```sh
cd ~/gd-mod-workspace/vaapi-recorder
./container/build-image.sh
./container/build-all.sh
```

Expected:

* `mod/build-win/wing.vaapi-recorder.geode` exists.
* `helper/bin/vaapi-recorder-helper` is a native ELF with bundled C++ runtimes, owned by your user.

## 1. Preflight (host + Bottles sandbox)

```sh
./container/preflight.sh
```

Checks: Podman image, host/sandbox `av1_vaapi`, CQP `-global_quality` encode, Bottles paths, Wine `start /unix`, and helper install state.

## 2. Helper protocol self-test

Launch the helper directly, then run the Python client:

```sh
source container/env.sh
OUT="$OUTPUT_DIR/protocol-test.mp4"
rm -f "$OUT"*

flatpak run --command=sh "$BOTTLE_APP_ID" -c \
  "'$HELPER_BIN' --port 27183 --audio-port 27184 --token 123456789 \
   --width 640 --height 360 --fps 60 --codec 2 --global-quality 20 \
   --async-depth 4 --b-depth 1 --gop 120 \
   --tiles 0x0 --tile-groups 1 --output '$OUT' \
   --ffmpeg /usr/bin/ffmpeg --device /dev/dri/renderD128" \
   >/tmp/opencode/helper-test.log 2>&1 &

python3 scripts/helper-selftest.py --port 27183 --audio-port 27184 --token 123456789 \
  --width 640 --height 360 --fps 60 --codec 2 --global-quality 20 \
  --async-depth 4 --b-depth 1 --gop 120 --tiles 0x0 --tile-groups 1 \
  --frames 120 --audio-rate 48000 --audio-channels 2 --output "$OUT"
```

Expected client output:

```
audio: 48000 Hz / 2 ch on port 27184
acknowledged output: .../protocol-test.mp4
final output: .../protocol-test.mp4
ok: True frames: 120 ffmpeg_exit: 0
```

Expected verification:

```sh
cat "$OUT.status.json"
ffprobe -v error -show_entries \
  stream=codec_name,codec_type,width,height,nb_frames,sample_rate,channels \
  -of default=nw=1 "$OUT"
```

`codec_name=av1`, `codec_type=video`, `640x360`, `nb_frames=120`, `duration=2.0`; also `codec_name=flac`, `codec_type=audio`, `sample_rate=48000`, `channels=2`, `duration=2.0`. The client generates a 440 Hz sine so audio is easy to identify. The client also verifies the ack path, the final status path over TCP, and that the final file exists on storage.

Additional protocol v9 cases, each with a fresh output path and helper process:

* `--audio-lead`: all PCM is sent before the first video frame. It must still succeed with 96,000 samples and no `gap` in the helper log; this proves audio is not paced by frame index.
* `--no-audio`: the helper must not open the PCM socket and the MP4 must have no audio stream.
* `--abort`: no MP4, `.status.json`, or `.ffmpeg.log` may be created, and the helper log must say `recording aborted`.
* Abort before the PCM client connects (e.g. video handshake followed immediately by `index=0xFFFFFFFD`): the helper must exit silently with `recording aborted before PCM client connected` and still leave no artifacts.
* `--reset-after 30 --reset-after 60`: only the final 60 frames/48,000 samples survive, with two `discarding attempt` lines.
* `--drop-without-final` (audio on and video-only): both sockets close without `FINAL`; the helper must publish nothing and leave no MP4/status/log artifact.
* `--kill-after N`: the client disappears mid-stream; no publish, no orphan, no `/dev/shm` leftovers.
* `--hung-client`: the client handshakes and then stops sending; the helper aborts within `--watchdog-seconds` and leaves no artifacts.
* `--final-count-mismatch frames|audio`: the helper rejects the `FINAL`, reports the mismatch, and publishes nothing.
* `--test-fail-restart --reset-after N`: simulates a helper-side encoder restart failure; the helper exits non-zero without `std::terminate` or a partial MP4.

Run the whole matrix, including the checks in section 3 that are scripted, with:

```sh
USE_FLATPAK=1 ./scripts/run-helper-tests.sh   # match the Bottles launch path
./scripts/run-helper-tests.sh                 # direct host run
```

Add `--debug-timing` to the helper to log the per-session timing line.
The baseline of record, including the measured in-game rows, is in
`docs/BASELINE.md`.

### RAM buffering check

```sh
ls /dev/shm/vaapi-recorder-* 2>/dev/null || echo 'no RAM temp files left'
```

Expected: no leftover `vaapi-recorder-*` files after the helper exits. While an audio recording is active, `/dev/shm/vaapi-recorder-XXXXXX` (video), `.pcm`, and `.log` should exist; the PCM file grows continuously on the dedicated audio socket, and after video finalization a `.mux.mp4` appears briefly. The helper log must report `PCM buffered: N samples, stale 0, gap 0` for a normal run. No output MP4 should appear in `OUTPUT_DIR` until ffmpeg and the RAM mux both succeed.

### Async IPC wrapper test

The `VAAPI_ASYNC_IPC` socket wrapper can be exercised without Wine or the game:

```sh
./scripts/run-async-ipc-test.sh
```

The script builds `tests/async-ipc` in the container and runs it against
in-process mock video/audio helpers. It verifies the handshake and path ack,
1 MiB frame streaming with partial writes, discard/reset, `FINAL` status,
PCM/reset/final flow, and cancellation before and during connect. Expected
output ends with `async IPC wrapper test: ok`.

The async lifecycle and audio workers are validated in-game. To run the playtest
suite against them instead of the default `std::jthread` path, build and install
with the switch enabled:

```sh
VAAPI_PLAYTEST=1 VAAPI_ASYNC_IPC=1 ./container/build-mod.sh
./scripts/playtest/run.sh --install --case async-start
```

The default release build remains on the `std::jthread` path until the
compile-time switch is flipped.

## 3. Direct-setting and suffix checks

* Repeat the self-test with `--global-quality 1 --async-depth 64 --b-depth 4 --gop 30`.
* Repeat with `--global-quality 51 --async-depth 1 --b-depth 1 --gop 600 --tiles 2x2`.
* Try `--tiles 4x2` and `--tiles 0x0`; both should encode successfully.
* Create a dummy existing output file and re-run: both the ack and final status should print a `_2.mp4` path, the new video should be written there, and the original should remain untouched.
* Confirm no warning like `No quality level set` appears in `<output>.ffmpeg.log` for valid qualities (1-51).
* Confirm invalid values (e.g. `--global-quality 0`) are rejected by the helper with exit code 2 and a CLI error message.

### Resolution regression check

* A 1920x1080 game window must log `Recording at game resolution 1920x1080`. Wine sometimes reports an odd framebuffer height; the mod rounds odd dimensions down instead of up to 1082.
* AMD VAAPI AV1 on this stack codes a requested 1920x1080 frame as 1920x1082. GStreamer/Nautilus report the coded AV1 height, so `1920 x 1082` in GNOME Files is expected and is not changed by MP4 `clap` metadata or by rewriting `render_size` in the AV1 bitstream.
* The helper probes one decoded frame and writes a `clap` atom with `crop_bottom=2`. FFmpeg/VLC honor that crop, so playback shows `1920x1080` without the two padded black rows. Both expectations should hold at once:

  ```sh
  ffprobe -v error -select_streams v:0 -show_entries frame=width,height \
    -of csv=p=0 -read_intervals '%+#1' "$OUT"
  # 1920,1082

  ffmpeg -v error -i "$OUT" -map 0:v:0 -frames:v 1 \
    -pix_fmt rgba -f rawvideo - 2>/dev/null | wc -c
  # 8294400
  ```

### Discard/continue check

```sh
OUT="$OUTPUT_DIR/discard-test.mp4"
rm -f "$OUT"*
# launch the helper as in section 2, then:
python3 scripts/helper-selftest.py --port 27183 --audio-port 27184 --token 123456789 \
  --width 640 --height 360 --fps 60 --codec 2 --global-quality 20 \
  --async-depth 4 --b-depth 1 --gop 120 --tiles 0x0 --tile-groups 1 \
  --frames 120 --audio-rate 48000 --audio-channels 2 \
  --reset-after 30 --reset-after 60 --output "$OUT"
```

Expected client output includes `discarded 30 frames; continuing generation 1 at ...` then `discarded 60 frames; continuing generation 2 at ...`, with final `frames: 60` — only the surviving attempt. Confirm the final `.status.json` reports `ok: true`, the helper log contains two `discarding attempt` lines and `PCM buffered: 48000 samples, stale 0, gap 0`, the final MP4 has one video and one audio stream both one second long, no partial file from a discarded attempt remains in the output directory, and no stale `/dev/shm/vaapi-recorder-*` file remains. Omit the second `--reset-after` for a single discard, and repeat with `--no-audio` to check video-only discard.

## 4. Wine launch / IPC smoke test

With GD running in the bottle, start a recording and check:

* A `vaapi-recorder-helper` native process exists. The Geode log shows the generated
  `/tmp/vaapi-recorder-launch-<token>.sh` bootstrap path; that script removes
  itself before `exec`ing the helper, so no launch script is left behind.
* Geode log shows `Recording started ... AV1 CQP ..., async_depth ..., b_depth ..., gop ..., tiles ..., audio 48000 Hz/2 ch` (or `audio disabled`) and `Audio tap attached: ... s lock-free ring` when audio is enabled.
* The level info screen shows a small **REC** button in the top-left corner, below the back button, without covering level stats or play controls.
* Stopping produces an in-game "Recording saved: <filename>" notice with the path from `FinalStatus` (not just the earlier ack).
* `status.json` says `"ok": true`, the MP4 probes as AV1 plus FLAC, and playback contains both picture and game audio.
* Changing **CQP Quality**, **Async Depth**, **B-frame Depth**, **Keyframe Interval**, **Tile Layout**, or **Record Game Audio** in the Geode settings menu changes the next recording's helper log. Changing **Automatic Stop** or **Extra Seconds After Level End** changes when the Geode log reports the automatic stop.
* No orphan helper remains after GD exits.

## 5. In-game capture

### First-run and path checks

* Fresh bottle: install with `scripts/install.sh`, do not edit any path setting,
  and record. Confirm the bundled helper is used, `install-defaults.json` was
  written under `geode/config/wing.vaapi-recorder/`, and the MP4 appears in the
  installer-created output folder.
* Delete `install-defaults.json` and record again. Confirm the mod falls back to
  the bundled helper and `{mod_save_dir}/renders` without editing settings.
* Set the helper path to a file and the output path to a folder, each containing
  spaces and `&`. Confirm the exact paths reach the helper and recording still
  works.
* Enter the same helper as a `C:\...` path and again as a `Z:\...` path. Both
  convert to the same sandbox file and record normally.
* Set the helper path to a missing file: the start is refused immediately with a
  "Helper not found ..." notification instead of a socket timeout. An
  unsupported UNC path or a relative path reports a conversion error the same
  way.
* Point the output directory at an existing regular file: starting a take
  reports that the output directory is not a directory.
* Point the output directory at a location that cannot be created: starting a
  take reports the directory creation error instead of failing later during
  finalization.

### Async start/cancel/overlap checks

Enable **Debug Timing** for the first two checks. The new `Start request` row is the
game-thread block; `startup total` is now request-to-recording and includes the
background helper launch.

* Start a recording and confirm the game stays responsive while "Starting
  recording..." is shown, then "Recording started." appears. The Geode log must
  show `Start request: N ms on the main thread` with `N` well under 50 ms, both
  for the first (cold helper) take and a warm take.
* Press the stop keybind immediately after starting, before "Recording started."
  appears. Confirm "Recording cancelled; footage discarded.", no MP4/status/log
  artifact, no `vaapi-recorder-helper` process, and that Idle is reached without
  waiting for a helper timeout. Repeat while the log shows the helper has spawned
  but before the handshake completes.
* Stop a take and immediately start another. Confirm the start is refused with
  "Recording is still finalizing the previous take." (or queued, if the UI
  changes) and that only one helper/port pair is ever active. After the saved-file
  notice, start again and confirm the new take works and gets `_2.mp4`.
* Spam the keybind and the **REC** button during Starting, Recording, and
  Finalizing. Confirm there is never a second helper process, a second session
  log line, or an output file from an overlapping session.
* Change **Output FPS**, **Extra Seconds After Level End**, **Force High TPS**, or
  **Hide Preview** between two takes. The mod settings UI is not reachable while
  a take is running, so confirm instead that the next take uses the new values.
  Mid-take immutability is guaranteed by the session snapshot and needs no
  separate in-game check.
* Set the output directory (and optionally the helper path) to a directory
  containing spaces and `&`. Record and confirm the helper receives the exact
  path, the file is written there, and no shell error appears in the helper log.
* Quit GD while Starting and again while Recording. Confirm the helper exits and
  no `/dev/shm/vaapi-recorder-*`, MP4, or status artifact from the aborted take
  remains.

### PBO readback check

* With **Async PBO Readback** on (default), start a take and confirm the Geode log's `Recording requested`/`Recording started` lines end with `readback PBO async`, followed later by a `PBO readback: polls ..., ready ..., not-ready ..., issues ..., copies ..., copy failures 0, no free buffer ...` line. The final `Timing` line gains a `pbo copy` p50/p95.
* Confirm video is upright and matches the preview, including a shader level. The FBO render, projection delegate, and `ShaderLayer` flip are unchanged, so any visual regression is a blocker.
* Enable **Log Timing Stats** and compare `readback` and `pbo copy`: `readback` should be tens of microseconds (async issue), the data movement should appear in `pbo copy`, and `frame` p50 should be lower than the synchronous path at the same settings.

For performance evidence, enable **Log Timing Stats**, leave **Force TPS**
off, and record the same demanding level several times with two builds. Keep
resolution, FPS, audio, queue depth, and game settings fixed. Save the Geode log
after each take and compare `frame` p50/p95/p99, `render` p50/p95,
`readback`/`pbo copy` p50/p95, and frame handoff duplicate/drop counts. Also inspect
the resulting video for orientation and shader/visual regressions.
* Disable **Async PBO Readback**, record again, and confirm the log says `readback synchronous`, `pbo copy` is `0.000/0.000`, and the video still finalizes with `duplicated 0`, `dropped 0`, and clean audio.
* Set **Frame Queue Depth** to 1 with PBO on and record at 1080p/60. Gameplay must stay responsive, video `dropped` must stay 0 for the live attempt, and audio `dropped` must stay 0 even if video `duplicated` rises.
* Press stop while the log is still in `Recording`; confirm the last captured frame is not lost (`sent` covers `captured`) and the flush does not hang the game (the bounded wait is 100 ms).
* Automated coverage: `./scripts/playtest/run.sh --case pbo-readback`, `--case pbo-disabled`, and `--case pbo-queue1-audio`.

### State ownership checks

* Complete a level, return to the level info screen, and record a different
  level. The new take must start with a fresh post-end timer and no auto-stop
  state carried over from the first level.
* Die and respawn while recording: the same attempt is discarded as before, and
  the post-respawn take uses fresh frame timestamps.
* Start a take with **Hide Preview** on and a shader level. The preview must
  stay hidden normally, the FBO capture must still render, and the saved video
  must be upright (the capture flag is cleared on every `captureFrame` exit).
* Automated coverage: `death-discard`, `multi-discard`, `manual-restart`,
  `start-stop-soak`, and the REC-button cases.

### Recording behavior

* Open a level's info screen and click **REC**; confirm it plays the level and `Recording started` appears in the Geode log without pressing the shortcut.
* In a level, press `Ctrl+Shift+R`; confirm the player restarts at the beginning and recording starts. Press it again and confirm a "Stopping recording; finalizing AV1 video..." notice followed by the saved-file notice.
* Die and respawn during a recording. Confirm the helper log shows a discard, the IPC worker continues without a new helper process, no partial MP4 appears in the output directory, and the final video contains only the attempt after the last respawn.
* Leave a level while recording (pause → exit). Confirm the "footage discarded" notice, the helper log shows `recording aborted`, and no new MP4 or `.status.json` appears in the output directory.
* Finish the level (or quit) to stop; verify output duration and frame rate. With **Force High TPS** on, the preview should run at normal speed (not a quarter-speed slow motion) and the final video/audio duration should match the attempt. Time warp can still intentionally change wall-clock duration.
* With **Automatic Stop** set to **Delay + music end**, complete a level whose song is still playing on the results screen. Confirm the Geode log shows `Auto-stop waiting for background music to stop at ...` and later `Auto-stop at ...: background music stopped`; the recording must continue past `endscreen-seconds` until the song stops. Pressing the stop keybind or exiting the level while waiting must still finalize or discard normally.
* Repeat with a level whose song has already finished (or no song). Confirm recording stops at `endscreen-seconds`. The level-complete fanfare is a sound effect, not the music channel, so this mode does not wait for it in that case.
* Switch **Automatic Stop** to **Fixed delay** and confirm the old behavior: recording stops after `endscreen-seconds` even while music is still playing.
* Play music/effects while recording; confirm the final MP4 has audible stereo audio in sync after a reset. There must be no constant offset from helper startup: the first sound in the file belongs to the first captured frame, not to the menu/startup delay. Disable **Record Game Audio** and confirm the next file has no audio stream.
* Repeat with **Force High TPS** enabled. The on-screen preview must move at normal speed, the Geode final `Frame handoff` line must show `dropped 0` for audio under a normal load, and the final audio must not skip or run ahead of the video. Toggle the setting off and compare duration/sync.
* Verify aspect ratio at the game's native frame size.
* Record the same level twice and confirm `<level>_<id>_2.mp4` is created.
* If ffmpeg fails, confirm an in-game error notification includes a reason and the `.ffmpeg.log` path.
* Play a level with shader effects while recording; confirm the on-screen preview stays upright and playable, while the final video is also upright.
* Default `hide-preview` stays off; enable it only to hide the game preview entirely during capture, not to fix orientation.

### Frame queue check

* With the default queue depth of 3, play normally and confirm the Geode log ends with `Frame handoff: sent ...` including `audio: 48000 Hz/2 ch, sent N samples, produced ..., consumed ..., ring peak ..., dropped 0`.
* To force backpressure, set `Frame Queue Depth` to 1 and record at 1080p/60. Gameplay should remain responsive; video `duplicated` should be greater than zero when the worker falls behind, but the audio `sent` count should still track `produced` and the final audio must not skip.
* Confirm audio `dropped 0` during normal play. The audio worker drains continuously, so a slow video pipe must not cause silence padding or lost samples.
* After a death/respawn, confirm video `dropped` increases only for stale frames, the audio generation resets, and the final video/audio still contains only the surviving attempt.

## 6. Regression / compatibility

* EclipseMenu remains installed and unaffected; this mod has no dependency on it.
* Mod loads with GD 2.2091 and Geode 6.x in the configured bottle.
* Settings changes take effect on the next recording without restarting GD.
* `h264_vaapi`/`hevc_vaapi` are no longer selectable; only AV1 appears in settings and helper validation.
* Quality/speed presets no longer appear; the direct encoder settings do.
* Force-TPS on/off cases (`force-tps-on`, `force-tps-off`) still pass. Compare
  frame count and duration against the previous release before accepting a
  hook-priority change.
* With EclipseMenu installed, enable Speedhack (for example 2x) and TPS Bypass,
  then record and stop normally. The video must track simulation time (its
  gameplay segment should match a no-speedhack run), finish cleanly, and leave
  no stuck accumulator. Audio is captured in real time, so at Speedhack ≠ 1 the
  audio track will be shorter than the video (about half at 2x) and the
  `Delay + music end` tail is longer in simulation time; treat that as the known
  clock-model limitation, not a hook-ordering failure. FPS Bypass at the monitor
  refresh rate (for example 180) is a constant and does not change
  simulation-time capture. Do not run EclipseMenu's internal recorder at the
  same time: both recorders rewrite scheduler `dt`, and ordering can only make
  that deterministic, not compatible.
* Check the documented order in `docs/ARCHITECTURE.md`: scheduler first,
  `GJBaseGameLayer::update` last, `ShaderLayer::visit` last, and PlayLayer/
  PlayerObject lifecycle hooks first. The EclipseMenu before/after anchors are
  optional; the named `Priority::First`/`Last` fallbacks must remain.
* The Geode log must not contain `Failed to set ... hook priority` from this
  mod. That warning means a hook-name string in `onModify` no longer matches
  Geode's generated `[GEODE_MODIFY_NAME]`; the priority silently stayed at
  `Normal`.
