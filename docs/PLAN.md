# VAAPI Recorder for Geometry Dash on Wine — Implementation Plan

Status: **Phase 6 implemented; protocol v7 adds level-exit abort and optional FMOD audio**. Helper, IPC, Wine launch, capture hooks, settings, and UX feedback are coded. The level-menu REC button, restart-and-record/stop shortcut, death/respawn discard, bounded frame queue, RAM buffering, stereo FLAC muxing, odd-dimension normalization, and decoded-frame `clap` crop metadata are implemented. The v0.7.5 revert was corrected in v0.7.6: `clap` cannot change the coded height Nautilus reports, but it does make FFmpeg/VLC hide the two padded rows. AMD VAAPI still pads 1080p to `1920x1082` on this stack; restart GD to confirm the restored build in-game.

## 1. Goal

Build a standalone Geode mod that records Geometry Dash 2.2091 inside a Bottles Wine prefix by:

1. Reusing EclipseMenu's internal recorder capture path (FBO render + `glReadPixels` + frame pacing) as the reference.
2. Replacing `eclipse.ffmpeg-api` with a **native Linux helper** launched from the Windows mod through Wine (`start /unix`).
3. Streaming typed raw RGBA frame and float PCM messages over loopback TCP to that helper.
4. Encoding **AV1 VAAPI** (`av1_vaapi`) via the sandbox's ffmpeg and `/dev/dri/renderD128`, then muxing optional lossless stereo FLAC audio.

H.264 and H.265 worked during prototyping but are intentionally no longer exposed; AV1 only keeps the settings surface small. Audio taps the final FMOD master mix with a pass-through DSP, so it captures the game's music and effects without changing playback.

## 2. Confirmed environment findings

| Item | Verified result |
|---|---|
| Host | Fedora 45, kernel 7.3.6, Podman 6.2.1, Flatpak + Bottles 67.7 |
| GPU | AMD Radeon RX 7700 XT, Navi 32 (RDNA3), `amdgpu`, `/dev/dri/renderD128` |
| Mesa | 26.2.7, `radeonsi_drv_video.so`, `mesa-va-drivers-freeworld` |
| ffmpeg | Host 9.0.2, Bottles 7.1.3; `av1_vaapi` works in both with CQP `-global_quality` |
| Wine native launch | `wine cmd /c start /unix <helper> ...` works from the GD prefix |
| Fully static helper | Receives SIGSYS under Wine `start /unix`; bundling libstdc++/libgcc with dynamic glibc works |
| `-low_power` | No usable AV1 VAAPI entrypoint on this stack; not used |
| `-global_quality 0` | ffmpeg treats as unset (defaults to 25); usable CQP range is 1-51 |
| Bottle | CLI display name `Geometry Dash`, on-disk path `Geometry-Dash`, runner `soda-11.0-10` |
| Build image | `ghcr.io/geode-sdk/geode:windows` wrapped as `gd-recorder-build:local`; upstream bindings auto-pull disabled in `Containerfile` |

`~/gd-mod-workspace` is **not** visible inside Bottles; helper and output paths must live under the bottle prefix.

## 3. Decisions

1. **Helper location:** native ELF inside the Bottles sandbox, launched via Wine `start /unix`. No `flatpak-spawn`, host helper, or extra Flatpak permission.
2. **Codec:** AV1 only. `h264_vaapi`/`hevc_vaapi` are removed from settings and helper validation.
3. **Direct encoder settings:** the settings menu exposes the useful ffmpeg/VAAPI knobs directly instead of presets:
   * CQP Quality / `-global_quality` (1-51, default 20)
   * Async Depth / `-async_depth` (1-64, default 4)
   * B-frame Depth / `-b_depth` (1-4, default 1)
   * Keyframe Interval in seconds, converted to `-g` via Output FPS (0.5-10, default 2)
   * Tile Layout / `-tiles` (`Auto`, `2x1`, `2x2`, `4x2`); auto omits the option
   * Tile groups stay internal at 1; `-low_power` stays excluded because it has no usable entrypoint here.
4. **Resolution:** match `CCEGLView::getFrameSize()` by default; manual width/height remain available when disabled.
5. **Files:** never overwrite; helper plans `_2`, `_3`, … in the handshake ack and reports the actually stored path in `FinalStatus`.
6. **UX:** in-game start/finalization notices, final filename, and error popups. The helper/ffmpeg result is returned over the socket, so the Windows mod never needs to read Unix paths directly.
7. **Transport:** loopback TCP, 72-byte v7 handshake (including audio rate/channels), 12-byte typed frame headers, attempt-discard control, session-abort control, explicit stop marker, structured final status with the stored path. Video and PCM bytes are buffered in `/dev/shm`, not in the output directory.
8. **Attempt handling:** a death/respawn (or another restart) sends a discard control to the helper. The helper kills ffmpeg, clears the RAM buffer, picks a free path again, restarts ffmpeg, and sends a fresh ack. The TCP session stays open, so the recording continues into the next attempt.
9. **Entry points:** a small top-left `LevelInfoLayer` **REC** button arms a pending start and invokes vanilla play; the keybind resets `PlayLayer` to the beginning and starts recording, or stops/finalizes when a recording is already active. The pending start is consumed by `onEnterTransitionDidFinish()` with a `GJBaseGameLayer::update()` fallback.
10. **Frame queue:** capture reserves a slot from a bounded ring and publishes it without waiting on TCP. If every slot is owned by the worker, a cheap duplicate marker is queued and the worker re-sends its latest frame, preserving fixed-rate video timing without stalling the game thread.
11. **Audio:** a pass-through custom DSP on FMOD's master channel group writes interleaved stereo `f32le` into a bounded ring. The IPC worker sends exactly the cumulative samples belonging to each video frame, padding underruns with silence. The helper buffers PCM in `/dev/shm`, then muxes FLAC only after video encoding succeeds.

## 4. Runtime architecture

```
Geometry Dash (Windows PE, inside Wine/Bottles)
└── wing.vaapi-recorder.geode
    ├── LevelInfoLayer "Record" button → pending start → vanilla onPlay()
    ├── keybind → resetLevelFromStart() → start/discard + record
    ├── FBO + glReadPixels → bounded frame queue (duplicate when full)
    ├── FMOD master DSP → bounded stereo PCM ring
    ├── death/respawn hooks → discard control (session stays open)
    ├── frame pacing / end-screen hooks
    └── IPC client (Winsock2)
        │  CreateProcess(cmd /c start /unix <helper> --global-quality ... --async-depth ...
        │                 --b-depth ... --gop ... --tiles ...)
        ▼
native ELF helper (same Flatpak sandbox)
    ├── bind 127.0.0.1:N, verify token, plan free output path, create RAM video/audio files
    ├── send Ack{ accepted, planned path }
    ├── fork/exec /usr/bin/ffmpeg (video only, single pipe):
    │     -vaapi_device /dev/dri/renderD128
    │     -f rawvideo -pixel_format rgba -video_size WxH -framerate FPS -i pipe:0
    │     -vf format=nv12,hwupload
    │     -c:v av1_vaapi -rc_mode CQP -global_quality Q -g GOP
    │     -async_depth N -b_depth N [-tiles CxR -tile_groups 1] -an
    ├── on discard control: kill ffmpeg, clear RAM files, restart, send new Ack
    └── on stop marker/EOF: wait for ffmpeg, mux FLAC from RAM PCM, copy MP4 to storage,
        write status JSON, send FinalStatus
```

The helper is spawned per recording session and exits after finalizing the file. An idle timeout cleans up orphans.

## 5. Wire protocol (v7)

All integers little-endian.

1. Client connects to `127.0.0.1:<port>` (retry up to 2 s).
2. Client sends a 72-byte `Handshake`: magic, version=6, token, width, height, fps, codec=2, quality, asyncDepth, bDepth, gop, tileColumns, tileRows, tileGroups, flags, audioSampleRate, audioChannels. `audioSampleRate = 0` disables audio.
3. Client sends `uint32 pathLength` + UTF-8 requested output path.
4. Helper replies with a fixed `Ack`: `uint8 accepted`, `uint8[3] reserved`, `uint32 pathLength`, `char[1024] path` (the possibly renamed final output).
5. Each message has a 12-byte header: `uint32 size`, `uint32 index`, `uint32 type` (`0` video, `1` audio). A video message carries exactly `width * height * 4` bytes of bottom-up RGBA. An audio message carries interleaved `f32le` stereo PCM for that frame index.
6. Audio is sent before each video frame; helper stores it in a RAM PCM file. Underruns are padded with silence by the mod, and the helper validates chunk size/index.
7. Discard attempt: zero-size video message with `index=0xFFFFFFFE`. Helper kills ffmpeg, deletes the partial RAM video/audio/log, restarts ffmpeg, and replies with a fresh `Ack` carrying the new output path. Frame counting restarts at zero for this attempt.
8. Stop: zero-size video message with `index=0xFFFFFFFF`. Helper finalizes video, muxes FLAC from the PCM file, and replies with fixed `FinalStatus`: magic `WAST`, `ok`, frames, `ffmpegExit`, reason length/text, and the actually stored path.
9. Helper also writes `<final output>.status.json` and `<final output>.ffmpeg.log` for the surviving attempt.

`helper-selftest.py` mirrors this protocol and is the fastest regression test.

## 6. Build environment

```sh
./container/build-image.sh          # podman build -t gd-recorder-build:local container/
./container/build-mod.sh            # mod/build-win/wing.vaapi-recorder.geode
./container/build-helper.sh         # helper/bin/vaapi-recorder-helper
./container/build-all.sh            # both
./container/preflight.sh            # host/sandbox/GPU/Wine checks
```

`container/env.sh` centralizes bottle paths; `Containerfile` removes the upstream bindings auto-pull promise to pin the GD 2.2091 bindings shipped in the image.

## 7. Install / test loop

1. `./scripts/install.sh` copies the `.geode` and helper into the bottle.
2. Launch GD from Bottles (`./scripts/launch-gd.sh` or the GUI).
3. On a level's info screen, click **Record**; or enter a level and press **Ctrl+Shift+R**, which resets to the start and records.
4. Die and respawn: confirm the partial attempt is discarded and recording continues. Press the shortcut again to restart from the beginning, or finish the level to stop.
5. Watch the in-game notice for the final filename; inspect the MP4, `.status.json`, and newest Geode log.
6. For headless protocol testing, launch the helper directly or through Wine and run `scripts/helper-selftest.py` (optionally with `--reset-after N`).

## 8. Phase status

| Phase | Scope | Status |
|---|---|---|
| 0 | Setup, docs, container, scripts, config | Done |
| 1 | Helper TCP server, protocol, ffmpeg spawn | Done; RGBA → AV1 verified |
| 2 | Mod IPC + Wine launch | Done; exact `start /unix` path verified |
| 3 | FBO capture, projection, hooks, frame pacing | Done; real in-game videos verified |
| 4 | UX polish, direct AV1 settings, CQP, final path/errors | Done; needs restart for final in-game confirmation |
| 4b | Level-menu Record button, restart shortcut, death/respawn discard (protocol v4) | Done; needs restart for final in-game confirmation |
| 5 | Bounded frame queue / duplicate-frame handoff | Done; in-game performance confirmation pending |
| 5b | `/dev/shm` RAM buffering | Done; helper protocol and storage-copy tests pass |
| 6 | FMOD master DSP audio capture, v6 typed frames, FLAC mux | Done; helper audio/discard tests pass; in-game A/V sync confirmation pending |
| 7 | Session abort on level exit, no video/status published | Done; protocol/abort self-test passes; in-game exit check pending |
| 6a | Force-TPS real-time substeps and PCM overflow fix | Done; fixes preview slowdown and skipped/faster recorded audio; in-game confirmation pending |
| 6b | Lossless FLAC audio instead of AAC | Done; MP4 mux verified in Bottles with `codec_name=flac` |

## 9. Known behavior / risks

* `glReadPixels` still costs time each capture, but the bounded frame queue keeps TCP backpressure off the game thread. Force High TPS now uses fixed 240 Hz substeps instead of shrinking `dt`, so the preview and FMOD audio stay at real-time speed. If extra simulation work is too costly, lower **Frame Queue Depth**, disable **Force High TPS While Recording**, or enable **Hide Game Preview While Capturing**.
* Shader layers are flipped only inside the capture FBO (`g_capturing` guard), never on the normal on-screen render, so the preview stays upright while recording. `hide-preview` is an optional full preview mask, off by default.
* Geometry Dash time warp can still make wall-clock duration differ from gameplay time, but forced TPS no longer slows the game. Audio is paced by video frame index, so short PCM underruns are padded with silence and overflow drops the oldest samples instead of letting audio lag behind the picture.
* VP9 VAAPI does not work on this GPU stack; it is not offered.
* Helper paths and output paths must remain space-free because Wine `start /unix` receives them as separate arguments.
