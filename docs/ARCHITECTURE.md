# Runtime Architecture (v7)

## Process boundaries

```
┌──────────────────────── Flatpak sandbox: com.usebottles.bottles ──────────────────────────┐
│                                                                                           │
│  Wine process: GeometryDash.exe                 Native Linux process                      │
│  ┌───────────────────────────────────┐          ┌──────────────────────────────────────┐  │
│  │ Geode + wing.vaapi-recorder       │          │ vaapi-recorder-helper (native ELF)   │  │
│  │                                   │  spawn   │                                      │  │
│  │ button/keybind → start()          ├─────────►│ bind 127.0.0.1:27183                 │  │
│  │   → v7 handshake + output path    │   TCP    │ plan free output path                │  │
│  │   ← Ack with planned path         │◄─────────┤ create RAM video/audio/log files     │  │
│  │ FMOD master DSP → PCM ring        ├─────────►│ f32le chunks → RAM PCM file          │  │
│  │ FBO capture + glReadPixels        ├─────────►│ RGBA frames → ffmpeg stdin           │  │
│  │ death/respawn → discard control   ├─────────►│ kill ffmpeg, clear RAM files         │  │
│  │   ← fresh Ack (new planned path)  │◄─────────┤ restart ffmpeg, keep session open    │  │
│  │ stop → final marker               ├─────────►│ wait for ffmpeg, mux FLAC in RAM     │  │
│  │ ← FinalStatus / error notice      │◄─────────┤ copy MP4 to disk, send status        │  │
│  └───────────────────────────────────┘          │ -c:v av1_vaapi -rc_mode CQP          │  │
│                                                 │ -global_quality Q -g GOP             │  │
│                                                 │ -async_depth N -b_depth N [-tiles]   │  │
│                                                 │ -c:a flac (lossless)                 │  │
│                                                 └──────────────────────────────────────┘  │
│  /dev/dri/renderD128 (amdgpu, RDNA3)  ← both processes can access it                      │
└───────────────────────────────────────────────────────────────────────────────────────────┘
```

## Why this split

* Geode mods are Windows DLLs; they cannot `fork()`, `exec()`, or call libva directly. Wine's `start /unix` bridges to a native ELF.
* The encoder stays native so it can use the sandbox's ffmpeg and `/dev/dri` without Wine/libva interop.
* Everything runs **inside** the same Flatpak sandbox, so no host process or extra permission is involved. The Windows mod never opens Unix paths itself; the ack carries the planned path and `FinalStatus` reports the path actually written to storage.

## Capture path (adapted from EclipseMenu)

1. `start()` allocates a bounded ring of `Frame Queue Depth` RGBA buffers (default 3) plus an FBO with an RGBA8 texture.
2. If **Record Game Audio** is enabled, `AudioCapture` attaches a pass-through custom DSP to FMOD's master channel group. It copies audio unchanged to the speakers and writes the final stereo mix into a two-second `AudioQueue` ring without blocking the audio thread.
3. A `CCDirectorDelegate` replaces `updateProjection()` so the FBO render uses an inverted-Y orthographic projection; combined with `glReadPixels`' bottom-up rows, the video ends up upright.
4. On each output frame tick (`GJBaseGameLayer::update`):
   * reserve a free ring slot (never wait for the IPC worker),
   * render `PlayLayer` into the FBO,
   * `glReadPixels(..., GL_RGBA, GL_UNSIGNED_BYTE, slot)`,
   * publish the slot.
5. If every slot is still owned by the worker, the producer queues a tiny duplicate marker instead of capturing; the worker re-sends its latest frame from a dedicated swapped buffer with the next index. That buffer lets the worker release the ring slot immediately, so depth 1 still captures new frames whenever the worker catches up. Discards invalidate queued frames and the remembered frame with a generation counter.
6. The worker writes typed video and audio messages; no ffmpeg code runs in the game process. Audio for frame `i` is exactly `(i + 1) * sampleRate / fps` cumulative samples, with silence padding on underrun. Geode logs a final `Frame handoff: sent ...` line with frame and audio counters.
7. `LevelInfoLayer`'s small top-left **REC** button sets a pending flag then calls vanilla `onPlay()`. `PlayLayer::onEnterTransitionDidFinish()` consumes it and calls `startRecording()`, with a `GJBaseGameLayer::update()` fallback in case the scene hook runs before `PlayLayer::get()` is set. The keybind instead resets `PlayLayer` to the start then records; pressing it again stops and finalizes the session.
8. `destroyPlayer()`/`loadFromCheckpoint()` mark a death; the following `resetLevel()` resets capture timers, clears the PCM ring, and asks the worker to discard the failed attempt. The worker sends the discard control, reads a fresh ack, drops any stale frame/audio, and resumes with frame index 0.
9. On stop, the worker drains published frames, sends the explicit final-frame marker, and waits for `FinalStatus`. The helper finishes video encoding, closes the PCM buffer, muxes FLAC in `/dev/shm`, copies the MP4 to storage, then returns the actual final path for the in-game notice.

## Frame timing

When `force-tps` is enabled, `CCScheduler::update` consumes real elapsed time in fixed `1/240` s substeps. Simply replacing `dt` with `1/240` would advance game time four times too slowly at 60 fps while FMOD audio stayed in real time; substepping raises simulation precision without slowing the preview or making the PCM ring overflow. `m_gameState.m_timeWarp` plus an accumulator gate then emits frames at the configured output FPS. High TPS and `glReadPixels` still cost CPU; TCP backpressure no longer blocks the game thread because the frame queue absorbs bursts and falls back to duplicate frames when full.

## Threading

* **Game/main thread:** hooks, FBO render, `glReadPixels`, reserving/publishing ring slots. Never touches a socket and never waits on the worker.
* **FMOD audio thread:** calls the pass-through DSP, copies interleaved stereo PCM into the session's bounded `AudioQueue`, and never allocates or waits on IPC.
* **IPC worker:** one detached thread owns a per-session Winsock2 socket, frame queue, and audio scratch buffer. It sends real or duplicate video frames plus their matching PCM chunks, handles discard controls/acks, then waits for final status. A shared-pointer session keeps the old buffers alive until that worker finishes, so a quick stop/start cannot reuse them. Errors and completion are marshalled to the main thread via `geode::queueInMainThread`.
* **Helper process:** single-threaded receive loop; ffmpeg video encoding runs as a child reading one pipe, then a short second ffmpeg process muxes the RAM video and PCM in RAM.

## Direct encoding settings

The settings menu passes these values to the helper in the v7 handshake and on the command line:

| Setting | ffmpeg/VAAPI option | Default | Range/values |
|---|---|---:|---|
| CQP Quality | `-global_quality` | 20 | 1-51; lower is higher quality |
| Async Depth | `-async_depth` | 4 | 1-64 |
| B-frame Depth | `-b_depth` | 1 | 1-4 |
| Keyframe Interval | `-g` | 120 frames (2 s at 60 fps) | 0.5-10 seconds, converted by Output FPS |
| Tile Layout | `-tiles` + internal `-tile_groups 1` | Auto | Auto, 2x1, 2x2, 4x2 |
| Record Game Audio | v7 handshake rate/channels, `-c:a flac -sample_fmt s32` | On | stereo PCM from FMOD master mix |

Rate control stays fixed at CQP. `0` is not exposed for `-global_quality` because ffmpeg treats it as unset. `-low_power` is deliberately excluded: Mesa reports no usable AV1 entrypoint for it on RDNA3 here. Other AV1 VAAPI options are intentionally not in the UI because they are low-level, ineffective in CQP, or need a different rate-control design.

## Failure handling

| Failure | Behavior |
|---|---|
| Helper cannot bind/port busy | Status JSON written; mod shows an error notification. |
| Handshake rejected | Helper sends rejected ack; mod reports error. |
| Socket error mid-recording | Mod stops capture and reports an error; RAM video is discarded, so no partial MP4 is stored (diagnostic `.status.json`/`.ffmpeg.log` may remain). |
| Discard control fails | Helper sends a rejected ack or closes; mod stops capture and shows an error. |
| ffmpeg exits non-zero | Helper sends reason + ffmpeg exit code; mod shows an error popup with the log path. |
| Audio mux fails | Video encode result is discarded; helper reports the mux error and no partial MP4 is stored. |
| GD crashes/quits | Hooks stop the session; helper's idle timeout cleans up orphans. |
| File already exists | Helper plans `<name>_2.mp4`, `_3.mp4`, … in the ack and copies the finalized video+audio MP4 there, returning the actual path in `FinalStatus`. |

## Extension points

* **Performance:** the bounded frame queue and `/dev/shm` video/audio buffering are in place; PBO-backed async readback is the next frame-capture optimization.
* **Audio:** v7 captures the final FMOD mix with a pass-through DSP and muxes 32-bit FLAC in the helper; source-track separation is out of scope.
* **Session abort:** leaving a level sends `kAbortFrameIndex`; the helper kills ffmpeg, deletes the `/dev/shm` buffers and exits without publishing a video or status file. This is distinct from the respawn discard, which restarts ffmpeg inside the same session.
* **Other codecs:** would require reintroducing codec selection and protocol validation; intentionally out of scope for this prototype.
