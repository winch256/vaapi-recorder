# VAAPI Recorder for Geometry Dash on Wine — Implementation Plan

Status: **Phase 8 implemented; protocol v8 makes audio authoritative**. Helper, IPC, Wine launch, capture hooks, settings, and UX feedback are coded. PCM now uses a lock-free ring, a dedicated socket with monotonic sample indices, and incremental `/dev/shm` buffering; video is no longer the audio clock. The level-menu REC button, restart-and-record/stop shortcut, death/respawn discard, session abort on level exit, bounded frame queue, RAM buffering, stereo FLAC muxing, odd-dimension normalization, decoded-frame `clap` crop metadata, and the v0.9.0 **Automatic Stop** modes remain implemented. AMD VAAPI still pads 1080p to `1920x1082`; `clap` cannot change the coded height Nautilus reports, but FFmpeg/VLC hide the two padded rows. Restart GD to confirm the v0.9.0 build in-game.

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
7. **Transport:** two loopback TCP sockets: a 72-byte v8 video handshake with output path, a 24-byte audio handshake, 12-byte video frame headers, 20-byte sample-indexed audio headers, generation-tagged discard controls, session-abort controls, final markers on both sockets, and structured final status with the stored path. Video and PCM bytes are buffered in `/dev/shm`, not in the output directory.
8. **Attempt handling:** a death/respawn (or another restart) sends a discard control to the helper. The helper kills ffmpeg, clears the RAM buffer, picks a free path again, restarts ffmpeg, and sends a fresh ack. The TCP session stays open, so the recording continues into the next attempt.
9. **Entry points:** a small top-left `LevelInfoLayer` **REC** button arms a pending start and invokes vanilla play; the keybind resets `PlayLayer` to the beginning and starts recording, or stops/finalizes when a recording is already active. The pending start is consumed by `onEnterTransitionDidFinish()` with a `GJBaseGameLayer::update()` fallback.
10. **Frame queue:** capture reserves a slot from a bounded ring and publishes it without waiting on TCP. If every slot is owned by the worker, a cheap duplicate marker is queued and the worker re-sends its latest frame, preserving fixed-rate video timing without stalling the game thread.
11. **Audio:** a pass-through custom DSP on FMOD's master channel group publishes interleaved stereo `f32le` into a lock-free 16-second ring. A dedicated IPC worker waits for the first captured video frame, clears the ring at the producer's snapshot so helper-startup pre-roll is discarded, then drains continuously and sends chunks with monotonic sample indices on the PCM socket. The helper writes every chunk to `/dev/shm`, validates the sample clock, and muxes FLAC by sample timing after video encoding succeeds. There is no frame-index pacing, silence padding, resampling, or `-shortest`.

## 4. Runtime architecture

```
Geometry Dash (Windows PE, inside Wine/Bottles)
└── wing.vaapi-recorder.geode
    ├── LevelInfoLayer "Record" button → pending start → vanilla onPlay()
    ├── keybind → resetLevelFromStart() → start/discard + record
    ├── FBO + glReadPixels → bounded frame queue (duplicate when full)
    ├── FMOD master DSP → lock-free 16 s stereo PCM ring
    ├── video worker ── TCP port N: RGBA frames, discard/final/abort controls
    ├── audio worker ── TCP port N+1: sample-indexed PCM, reset/final/abort controls
    ├── death/respawn hooks → generation-tagged discard on both sockets
    └── frame pacing / end-screen hooks
        │  CreateProcess(cmd /c start /unix <helper> --audio-port N+1
        │                 --global-quality ... --async-depth ... --b-depth ...
        │                 --gop ... --tiles ...)
        ▼
native ELF helper (same Flatpak sandbox)
    ├── bind port N (video) and N+1 (PCM), verify token, plan free output path
    ├── send Ack{ accepted, planned path } on both sockets, create RAM video/audio/log files
    ├── fork/exec /usr/bin/ffmpeg (video only, single pipe):
    │     -vaapi_device /dev/dri/renderD128
    │     -f rawvideo -pixel_format rgba -video_size WxH -framerate FPS -i pipe:0
    │     -vf format=nv12,hwupload
    │     -c:v av1_vaapi -rc_mode CQP -global_quality Q -g GOP
    │     -async_depth N -b_depth N [-tiles CxR -tile_groups 1] -an
    ├── PCM thread writes contiguous sample-indexed chunks to the RAM audio file
    ├── on discard: kill ffmpeg, clear RAM files, restart, send new video Ack
    └── on stop: drain PCM, wait for ffmpeg, mux FLAC by sample timing, copy MP4 to
        storage, write status JSON, send FinalStatus
```

The helper is spawned per recording session and exits after finalizing the file. An idle timeout cleans up orphans.

## 5. Wire protocol (v8)

All integers little-endian. Video and PCM use separate sockets so video backpressure cannot starve audio.

1. Client connects to `127.0.0.1:<port>` for video (retry up to 10 s).
2. Client sends a 72-byte `Handshake`: magic, version=8, token, width, height, fps, codec=2, quality, asyncDepth, bDepth, gop, tileColumns, tileRows, tileGroups, flags, audioSampleRate, audioChannels. `audioSampleRate = 0` disables audio and the PCM socket.
3. Client sends `uint32 pathLength` + UTF-8 requested output path. Helper replies with a fixed `Ack`: `uint8 accepted`, `uint8[3] reserved`, `uint32 pathLength`, `char[1024] path` (possibly renamed).
4. If audio is enabled, the client connects to `<port + 1>` and sends a 24-byte `AudioHandshake`: magic, version=8, token, sampleRate, channels. Helper validates it against the video handshake and sends its own `Ack`.
5. Video messages have a 12-byte header (`uint32 size`, `uint32 index`, `uint32 type=0`) and carry exactly `width * height * 4` bytes of bottom-up RGBA. Control messages are zero-size with special indices, except reset which carries a 4-byte generation.
6. Audio messages have a 20-byte header (`uint32 size`, `uint32 type`, `uint32 generation`, `uint64 sampleIndex`) and carry contiguous interleaved `f32le` PCM. `sampleIndex` is the authoritative sample clock; the helper writes each chunk once and logs gaps rather than padding silence.
7. Discard attempt: video reset (`index=0xFFFFFFFE`, 4-byte generation) plus audio reset (`type=1`, same generation). Helper kills ffmpeg, clears both RAM files, restarts ffmpeg, and replies with a fresh video `Ack`. Frame and sample counters restart at zero.
8. Abort: video abort (`index=0xFFFFFFFD`) plus audio abort (`type=3`). Helper exits without publishing an MP4, status JSON, or ffmpeg log.
9. Stop: video final (`index=0xFFFFFFFF`) plus audio final (`type=2`). Helper drains PCM, finalizes video, muxes FLAC by sample timing without `-shortest`, and replies with fixed `FinalStatus`: magic `WAST`, `ok`, frames, `ffmpegExit`, reason length/text, and the actually stored path.
10. Helper also writes `<final output>.status.json` and `<final output>.ffmpeg.log` for the surviving attempt.

`helper-selftest.py` mirrors this protocol, including `--audio-lead`, `--reset-after`, and `--abort`, and is the fastest regression test.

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
| 6 | FMOD master DSP audio capture and FLAC mux | Done; superseded by v8 audio-first transport |
| 7 | Session abort on level exit, no video/status published | Done; protocol/abort self-test passes; in-game exit check pending |
| 6a | Force-TPS real-time substeps and PCM overflow fix | Done; fixes preview slowdown and skipped/faster recorded audio |
| 6b | Lossless FLAC audio instead of AAC | Done; MP4 mux verified in Bottles with `codec_name=flac` |
| 8 | Audio-first v8: lock-free ring, dedicated PCM socket, sample clock, generation resets | Done; normal/audio-lead/reset/video-only/abort self-tests pass; in-game audio confirmation pending |

## 9. Known behavior / risks

* `glReadPixels` still costs time each capture, but the bounded frame queue keeps TCP backpressure off the game thread. Force High TPS now uses fixed 240 Hz substeps instead of shrinking `dt`, so the preview and FMOD audio stay at real-time speed. If extra simulation work is too costly, lower **Frame Queue Depth**, disable **Force High TPS While Recording**, or enable **Hide Game Preview While Capturing**.
* Shader layers are flipped only inside the capture FBO (`g_capturing` guard), never on the normal on-screen render, so the preview stays upright while recording. `hide-preview` is an optional full preview mask, off by default.
* Geometry Dash time warp can still make wall-clock duration differ from gameplay time, but forced TPS no longer slows the game. Audio now owns the clock: PCM is streamed continuously with a monotonic sample index, and video stalls only duplicate frames or leave a shorter video stream. There is no silence padding, frame-index pacing, resampling, or `-shortest` truncation.
* VP9 VAAPI does not work on this GPU stack; it is not offered.
* Helper paths and output paths must remain space-free because Wine `start /unix` receives them as separate arguments.
