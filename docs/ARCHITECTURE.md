# Runtime Architecture (v9)

Wire format, message layouts, and session flow: see `PROTOCOL.md`. This document
covers the runtime process/data-flow design.

## Process boundaries

```
┌──────────────────────── Flatpak sandbox: com.usebottles.bottles ──────────────────────────┐
│                                                                                           │
│  Wine process: GeometryDash.exe                 Native Linux process                      │
│  ┌───────────────────────────────────┐          ┌──────────────────────────────────────┐  │
│  │ Geode + wing.vaapi-recorder       │          │ vaapi-recorder-helper (native ELF)   │  │
│  │                                   │  spawn   │                                      │  │
│  │ button/keybind → start()          ├─────────►│ bind 127.0.0.1:27183 (video)         │  │
│  │   → v9 handshake + output path    │   TCP    │ bind 127.0.0.1:27184 (PCM)           │  │
│  │   ← Ack with planned path         │◄─────────┤ plan free output path                │  │
│  │ FMOD DSP → lock-free ring ────────┼─ TCP PCM►│ sample-indexed f32le → RAM PCM file   │  │
│  │ FBO capture + glReadPixels        ├─────────►│ RGBA frames → ffmpeg stdin           │  │
│  │ death/respawn → discard control   ├─────────►│ kill ffmpeg, clear RAM files         │  │
│  │   ← fresh Ack (new planned path)  │◄─────────┤ restart ffmpeg, keep session open    │  │
│  │ stop → final markers (both sockets)────────►│ drain PCM, wait ffmpeg, mux FLAC      │  │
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
2. If **Record Game Audio** is enabled, `AudioCapture` attaches a pass-through custom DSP to FMOD's master channel group. It copies audio unchanged to the speakers and publishes the final stereo mix into a 16-second lock-free `AudioQueue` ring without allocating or blocking on the audio thread. The audio worker stays gated until the first real video frame is published; at that point the ring is cleared at the producer's current head, so startup pre-roll is discarded and sample 0 matches video frame 0.
3. A `CCDirectorDelegate` replaces `updateProjection()` so the FBO render uses an inverted-Y orthographic projection; combined with `glReadPixels`' bottom-up rows, the video ends up upright.
4. On each output frame tick (`GJBaseGameLayer::update`):
   * reserve a free ring slot (never wait for the IPC worker),
   * render `PlayLayer` into the FBO,
   * `glReadPixels(..., GL_RGBA, GL_UNSIGNED_BYTE, slot)`,
   * publish the slot.
5. If every slot is still owned by the worker, the producer queues a tiny duplicate marker instead of capturing; the worker re-sends its latest frame from a dedicated swapped buffer with the next index. That buffer lets the worker release the ring slot immediately, so depth 1 still captures new frames whenever the worker catches up. Discards invalidate queued frames and the remembered frame with a generation counter.
6. The video and audio workers own separate sockets; no ffmpeg code runs in the game process. PCM is streamed continuously with a monotonic sample index instead of being paced by video frame index, so stalls cannot cause silence padding or dropped samples after capture begins. The helper writes each contiguous chunk to `/dev/shm` and muxes by sample timing without `-shortest`. Geode logs a final `Frame handoff: sent ...` line with frame and audio counters.
7. `LevelInfoLayer`'s small top-left **REC** button sets a pending flag then calls vanilla `onPlay()`. `PlayLayer::onEnterTransitionDidFinish()` consumes it and calls `startRecording()`, with a `GJBaseGameLayer::update()` fallback in case the scene hook runs before `PlayLayer::get()` is set. The keybind instead resets `PlayLayer` to the start then records; pressing it again stops and finalizes the session.
8. `destroyPlayer()`/`loadFromCheckpoint()` mark a death; the following `resetLevel()` resets capture timers, requests a PCM ring clear, and asks both workers to discard the failed attempt. A shared generation is sent in the video reset payload and in the audio reset marker; the helper drops stale samples, clears its RAM buffers, restarts ffmpeg, and resumes frame/sample index 0.
9. On stop, the video worker drains published frames and sends the final-frame marker while the audio worker drains the DSP tail and sends the audio final marker. The helper waits for both, finishes video encoding, muxes FLAC in `/dev/shm`, copies the MP4 to storage, then returns the actual final path for the in-game notice.
10. When `levelComplete()` fires, `endscreen-seconds` acts as a minimum delay. In the default **Delay + music end** mode, `GJBaseGameLayer::update()` polls `FMODAudioEngine::m_backgroundMusicChannel->isPlaying()` and only stops once that channel group is no longer playing. **Fixed delay** stops as soon as the delay expires. If the engine or channel group is unavailable, the mod logs one warning and falls back to the fixed delay. There is no timeout: an endless music channel keeps recording until the keybind stops it.

## Frame timing

When `force-tps` is enabled, `CCScheduler::update` consumes real elapsed time in fixed `1/240` s substeps. Simply replacing `dt` with `1/240` would advance game time four times too slowly at 60 fps while FMOD audio stayed in real time; substepping raises simulation precision without slowing the preview or making the PCM ring overflow. `m_gameState.m_timeWarp` plus an accumulator gate then emits frames at the configured output FPS. High TPS and `glReadPixels` still cost CPU; TCP backpressure no longer blocks the game thread because the frame queue absorbs bursts and falls back to duplicate frames when full.

## Threading

* **Game/main thread:** hooks, FBO render, `glReadPixels`, reserving/publishing ring slots. Never touches a socket and never waits on the worker.
* **FMOD audio thread:** calls the pass-through DSP, copies interleaved stereo PCM into the session's lock-free `AudioQueue`, and never allocates or waits on IPC.
* **Video worker:** one detached thread owns the Winsock2 video socket and frame queue. It sends real or duplicate video frames, handles discard controls/acks, then waits for final status.
* **Audio worker:** a second detached thread owns the dedicated PCM socket and scratch buffer. It waits for the first-frame gate, then drains the ring continuously, sends sample-indexed chunks, applies generation resets, and finally drains the DSP tail and sends the audio final marker with the final sample count. A shared-pointer session keeps buffers alive until both workers finish.
* **Helper process:** one thread reads the video socket, another reads the PCM socket; ffmpeg video encoding runs as a child reading one pipe, then a short second ffmpeg process muxes the RAM video and PCM in RAM.

## Direct encoding settings

The settings menu passes these values to the helper in the v9 handshake and on the command line:

| Setting | ffmpeg/VAAPI option | Default | Range/values |
|---|---|---:|---|
| CQP Quality | `-global_quality` | 20 | 1-51; lower is higher quality |
| Async Depth | `-async_depth` | 4 | 1-64 |
| B-frame Depth | `-b_depth` | 1 | 1-4 |
| Keyframe Interval | `-g` | 120 frames (2 s at 60 fps) | 0.5-10 seconds, converted by Output FPS |
| Tile Layout | `-tiles` + internal `-tile_groups 1` | Auto | Auto, 2x1, 2x2, 4x2 |
| Record Game Audio | v9 handshake rate/channels + audio socket, `-c:a flac -sample_fmt s32` | On | stereo PCM from FMOD master mix |

Rate control stays fixed at CQP. `0` is not exposed for `-global_quality` because ffmpeg treats it as unset. `-low_power` is deliberately excluded: Mesa reports no usable AV1 entrypoint for it on RDNA3 here. Other AV1 VAAPI options are intentionally not in the UI because they are low-level, ineffective in CQP, or need a different rate-control design.

## Failure handling

| Failure | Behavior |
|---|---|
| Helper cannot bind/port busy | Status JSON written; mod shows an error notification. |
| Handshake rejected | Helper sends rejected ack; mod reports error. |
| Socket error mid-recording | Mod stops capture and reports an error; the helper discards the RAM video and leaves no MP4, status, or log artifact. |
| Client goes quiet / watchdog expiry | Helper aborts within the quiet-period timeout; no MP4, status, or log artifact. |
| `FINAL` count mismatch | Helper rejects the commit, reports over the live socket, and leaves no artifact. |
| Audio socket error | Audio worker requests a full abort; both streams are discarded and no MP4 is published. |
| Abort before PCM handshake | Helper watches the video socket while waiting for audio and exits silently, leaving no MP4, status, or log artifacts. |
| Discard control fails | Helper sends a rejected ack or closes; mod stops capture and shows an error. |
| ffmpeg exits non-zero | Helper sends reason + ffmpeg exit code and writes diagnostic `.status.json`/`.ffmpeg.log`; mod shows an error popup with the log path. |
| Audio mux fails | Video encode result is discarded; helper reports the mux error and no partial MP4 is stored (diagnostic files may remain). |
| GD crashes/quits | Hooks stop the session; helper's idle timeout cleans up orphans. |
| File already exists | Helper plans `<name>_2.mp4`, `_3.mp4`, … in the ack and copies the finalized video+audio MP4 there, returning the actual path in `FinalStatus`. |

## Extension points

* **Performance:** the bounded frame queue and `/dev/shm` video/audio buffering are in place; PBO-backed async readback is the next frame-capture optimization.
* **Audio:** v9 makes PCM authoritative: a pass-through DSP feeds a lock-free ring, a dedicated socket carries monotonic sample-indexed chunks, and the helper muxes 32-bit FLAC by sample timing. Source-track separation is out of scope.
* **Session abort:** leaving a level sends `kAbortFrameIndex`; the helper kills ffmpeg, deletes the `/dev/shm` buffers and exits without publishing a video or status file. This is distinct from the respawn discard, which restarts ffmpeg inside the same session.
* **Other codecs:** would require reintroducing codec selection and protocol validation; intentionally out of scope for this prototype.
