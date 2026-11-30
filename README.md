# VAAPI Recorder project

Standalone Geometry Dash recording mod for Linux/Wine/Bottles with a native AV1 VAAPI hardware-encoding helper.

**Status:** Protocol v8 makes audio authoritative: a pass-through FMOD DSP taps the final game mix into a lock-free ring and a dedicated IPC worker streams PCM on its own loopback socket (video port + 1), so a slow video pipe can no longer drop, pad, or resample sound. The helper writes every sample to `/dev/shm` with a monotonic sample index and muxes AV1 with lossless 32-bit FLAC by sample timing, without `-shortest`. v0.9.0 keeps the level-menu **REC** button, restart-and-record/stop shortcut, death/respawn discard, session abort on level exit, bounded frame queue, force-TPS real-time pacing, odd-dimension rounding, and decoded-frame `clap` crop metadata, and adds an **Automatic Stop** setting. The default **Delay + music end** mode waits for both the end-screen delay and Geometry Dash's background music channel to stop; **Fixed delay** preserves the old stop-after-N-seconds behavior. This AMD VAAPI stack codes 1080p as `1920x1082`; Nautilus still reports that coded size, but FFmpeg/VLC honor the crop and display `1920x1080`. AV1 CQP encoding, unique-file naming, RAM buffering, final-status reporting, and the v8 audio/reset/abort protocol are verified through Wine. Restart GD to load the updated `.geode`.

## Quick start

```sh
cd ~/gd-mod-workspace/vaapi-recorder

# One-time: build the local container image, then both artifacts
./container/build-all.sh

# Verify the host, sandbox, GPU, and Wine launch path
./container/preflight.sh

# Install into the Geometry-Dash bottle
./scripts/install.sh

# Launch GD (or use the Bottles GUI)
./scripts/launch-gd.sh
```

Use the small **REC** button at the top-left of a level's info screen to start playing and recording in one click. In a level, **Ctrl+Shift+R** resets to the beginning and starts recording; pressing it again stops and finalizes the video. Deaths and respawns discard footage from the failed attempt while the recording continues. The mod reports the final saved filename (including any `_2` suffix) in-game and shows helper/ffmpeg failures as error notifications.

## Layout

| Path | Purpose |
|---|---|
| `docs/PLAN.md` | Implementation plan, decisions, protocol, and phase status |
| `docs/ARCHITECTURE.md` | Runtime process/data-flow design and failure handling |
| `docs/TESTING.md` | Verification checklist for each phase |
| `container/` | Podman scripts and local build image |
| `mod/` | Geode mod project (Win64, GD 2.2091, Geode 6.0.0) |
| `helper/` | Native Linux encoder helper project (bundled C++ runtimes) |
| `scripts/` | Install, launch, and protocol self-test helpers |

## Key facts

* Builds with `ghcr.io/geode-sdk/geode:windows` through Podman; no local compiler needed.
* Helper is launched by the Windows mod via Wine `start /unix`. It bundles libstdc++/libgcc but uses the sandbox glibc — a fully static binary gets SIGSYS in this setup.
* Encoding runs inside the Bottles sandbox using its ffmpeg and `/dev/dri/renderD128`.
* **AV1 only** (`av1_vaapi`); H.264/H.265 are no longer exposed.
* The settings menu exposes the actual encoder knobs: CQP quality (`-global_quality`), async depth, B-frame depth, keyframe interval, and an optional tile layout. There are no quality/speed presets.
* CQP uses `-global_quality` in the valid range 1-51; ffmpeg treats 0 as “unset” and silently defaults to 25.
* By default the output resolution matches the game's framebuffer, so videos are never cropped or letterboxed by the mod.
* Known limitation: AMD VAAPI AV1 on this system pads a requested `1920x1080` frame to a coded `1920x1082`. GNOME Files/Nautilus reads the coded AV1 size and shows `1920x1082`; MP4 crop metadata cannot change that. The helper does write a clean-aperture `clap` atom so FFmpeg/VLC crop the two padded rows during playback. Avoiding the padded coded size entirely would require re-encoding with a non-VAAPI AV1 encoder, which this VAAPI-only helper intentionally does not do.
* **Automatic Stop** defaults to **Delay + music end**: after the end-screen delay, recording continues until GD's background music channel stops. **Fixed delay** restores the old stop-after-N-seconds behavior. The music wait has no timeout, so a looping song keeps recording until the keybind stops it.
* The level-complete fanfare is a sound effect, not background music. Music-end mode covers it while the level song is still playing, but if the song has already finished it stops at the end-screen delay.
* Repeated recordings of the same level get `_2`, `_3`, … suffixes — existing files are never overwritten.
* A death/respawn sends a discard control to the helper: the partial file is deleted and ffmpeg restarts on the same TCP session, so only the latest attempt is saved.
* Exiting a level while recording sends an abort control: the whole session is discarded and no MP4 or status file is written.
* Capture uses a small frame queue (default 3). If the encoder falls behind and the queue fills, the recorder sends duplicate frames to keep video timing rather than freezing gameplay.
* **Force High TPS** uses fixed 240 Hz substeps that consume real elapsed time, so the preview and audio stay at normal speed instead of the preview slowing down.
* **Record Game Audio** is on by default. It captures the final FMOD master mix as stereo float PCM and muxes it into lossless 32-bit FLAC; disable it for video-only recordings.
* Audio is the clock: PCM has its own socket and monotonic sample index. Video frames are duplicated by the bounded frame queue when encoding falls behind, but PCM is never paced by frame index, padded with silence, or resampled. The mod drops only the helper-startup pre-roll before the first captured frame, so sample 0 lines up with video frame 0.
* Video IPC uses `ipc-port` (27183 by default); PCM uses the adjacent port (27184). Only one port setting needs adjustment.
* The helper encodes video and buffers audio in `/dev/shm`, then copies the finalized MP4 to storage only after ffmpeg succeeds; discarded or failed attempts leave no partial video.
* FLAC stays inside the existing `.mp4` output; ffmpeg and VLC support it, but some older players expect AAC in MP4.
* Shader layers are flipped only inside the capture FBO, so the on-screen preview stays upright and the game remains fully playable while recording.
* `hide-preview` remains off by default; enable it only if you prefer a clean screen without the game view during recording.
