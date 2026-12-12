# VAAPI Recorder project

Standalone Geometry Dash recording mod for Linux/Wine/Bottles with a native AV1 VAAPI hardware-encoding helper.

**Status:** v0.9.1, protocol v9. The helper hardening (commit semantics/watchdog), async session start, PBO async readback, and Phases 1–6 (portable paths/packaging through coroutine-based IPC and small code/metadata polish) are complete. Audio-first AV1+FLAC recording works through Wine; deterministic in-game playtests cover the main matrix, with manual visual/audio feel checks still useful.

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

Use the small **REC** button at the top-left of a level's info screen to start playing and recording in one click. In a level, **Ctrl+Shift+R** resets to the beginning and starts recording; pressing it again stops and finalizes the video.

On a fresh install, recording works without editing any path settings. The `.geode` bundles the native helper, and the installer saves the detected helper/output paths as first-run fallbacks in `geode/config/wing.vaapi-recorder/install-defaults.json`. Path settings are Linux paths inside the Bottles sandbox; the mod also accepts `Z:\...` or `C:\...` paths and converts them for the helper.

## Current behavior

* **Capture/encoding:** Records the game's real framebuffer through an FBO, with a 3-buffer PBO ring that issues `glReadPixels` asynchronously and copies the completed frame on the next tick (synchronous `glReadPixels` remains an opt-out fallback). The frames are encoded as AV1 with VAAPI (`av1_vaapi`) through a native helper launched by Wine `start /unix`, and the finalized MP4 is copied from `/dev/shm` to storage only after ffmpeg succeeds.
* **Audio:** Optional FMOD master-mix capture is on by default. PCM is tapped by a pass-through DSP into a lock-free ring, streamed on a dedicated socket with monotonic sample indices, and muxed as lossless 32-bit FLAC. Audio is the clock; video may duplicate frames when encoding falls behind, but PCM is not padded, resampled, or frame-paced.
* **Start/stop:** Level-menu **REC** arms recording, restart-and-record/stop keybind controls in-level recording, deaths/respawns discard the failed attempt and continue, exiting a level aborts the whole session, and output files never overwrite existing recordings (`_2`, `_3`, ...). Starting is asynchronous: the game thread only prepares capture and shows "Starting recording..." while a lifecycle worker launches the helper and completes the handshake. Starting again while a take is starting, recording, or finalizing is refused rather than overlapping.
* **Automatic stop:** By default the recorder waits for `endscreen-seconds`, then for GD's background music channel to stop. Disable **Wait for Music End** to stop as soon as the delay expires. The music wait has no timeout; the keybind is the manual escape hatch. Per-frame timing/visual settings are snapshotted at session start, so changes apply to the next recording.
* **Settings:** AV1 CQP (`-global_quality`, 1-51), async depth, B-frame depth, keyframe interval, optional tile layout, frame queue depth, async PBO readback, force-TPS, hide-preview, record-audio, and opt-in timing logs. Output resolution always matches the game framebuffer.

## Known limitations

* **AMD VAAPI AV1 coded size:** This stack pads 1080p to a coded `1920x1082`. Nautilus may report `1920x1082`; the helper writes a `clap` atom so FFmpeg/VLC display `1920x1080`.
* **Music-end mode tracks music, not effects:** The level-complete fanfare is an effect. If the level song is still playing, music-end mode captures the tail naturally; if the song already ended, auto-stop falls back to the end-screen delay.
* **FLAC in MP4:** ffmpeg/VLC handle it, but some older players may not.
* **Force TPS cost:** It uses fixed 240 Hz real-time substeps, so speed stays correct, but the PBO copy plus extra simulation can still reduce performance. Disable it, disable **Async PBO Readback**, or lower frame queue depth if needed.
* **Paths:** Path settings are Linux paths inside the Bottles sandbox. `Z:\...` and `C:\...` paths are converted automatically, and helper/output paths may contain spaces and shell metacharacters; the mod passes them through a generated `Z:\tmp` bootstrap script rather than the `start /unix` command line. Very long paths are still limited by the sandbox filesystem.
* **Windows/Wine only:** The mod is a Geode Windows DLL; the helper is a native Linux ELF inside the Bottles sandbox.

## Layout

| Path | Purpose |
|---|---|
| `docs/DESIGN.md` | Design notes: goals, key decisions, status, risks |
| `docs/ARCHITECTURE.md` | Runtime process/data-flow design and failure handling |
| `docs/PROTOCOL.md` | Wire protocol layout, session flow, validation, and versioning |
| `docs/TESTING.md` | Verification checklist |
| `docs/PLAYTEST.md` | Deterministic in-game playtest automation using an embedded auto level |
| `docs/IMPROVEMENT-PLAN.md` | Prioritized plan for docs-driven code, packaging, and compatibility improvements |
| `container/` | Podman scripts and local build image |
| `mod/` | Geode mod project (Win64, GD 2.2091, Geode 6.x) |
| `helper/` | Native Linux encoder helper project |
| `scripts/` | Install/launch helpers, protocol self-test, and in-game playtest runner |
| `shared/` | Shared wire protocol definitions |

## Build/install details

* Builds with `ghcr.io/geode-sdk/geode:windows` through Podman; no local compiler needed.
* Dependencies come from CPM; the Geode build image sets `CPM_SOURCE_CACHE=/cpm-cache`, and the persistent `mod/build-win/` directory keeps configured dependencies between builds.
* The helper is bundled in the `.geode` (staged from `helper/bin/` by `build-mod.sh`); `scripts/install.sh` also keeps an installer-managed copy as a fallback. It is launched by the Windows mod via Wine `start /unix`. It bundles libstdc++/libgcc but uses sandbox glibc — a fully static binary gets SIGSYS in this setup.
* Encoding runs inside the Bottles sandbox using its ffmpeg and `/dev/dri/renderD128`.
* Video IPC uses `ipc-port` (27183 by default); PCM uses the adjacent port (27184).
* `container/env.sh` centralizes bottle paths; update it if your bottle path differs.
