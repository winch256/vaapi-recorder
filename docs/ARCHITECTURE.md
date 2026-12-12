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
│  │ FMOD DSP → lock-free ring ────────┼─ TCP PCM►│ sample-indexed f32le → RAM PCM file  │  │
│  │ FBO capture + PBO readback        ├─────────►│ RGBA frames → ffmpeg stdin           │  │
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

* Geode mods are Windows DLLs; they cannot `fork()`, `exec()`, or call libva directly. Wine's `start /unix` bridges to a native ELF. The mod writes a per-session bootstrap script under the sandbox `/tmp` (`Z:\\tmp` from Wine) so helper/output paths with spaces and shell metacharacters survive the launch; the `start /unix` command line itself stays space-free.
* The helper is bundled under `resources` in the `.geode`. The mod resolves it through `Mod::getResourcesDir()`, applies `chmod 0755` before launch, and falls back to the installer-managed copy if that fails. Because the `helper-path` setting default expands to Geode's pre-extraction unzip directory, an unedited setting is treated as a sentinel for `Mod::getResourcesDir()` instead of being used literally; any custom value is converted and used as-is. Path settings are Linux sandbox paths; `Z:\\` and `C:\\` inputs are converted by `sandbox_path` before they reach the helper.
* The encoder stays native so it can use the sandbox's ffmpeg and `/dev/dri` without Wine/libva interop.
* Everything runs **inside** the same Flatpak sandbox, so no host process or extra permission is involved. The Windows mod never opens Unix paths itself; the ack carries the planned path and `FinalStatus` reports the path actually written to storage.

## Mod session lifecycle

`Recorder` is a single state machine: `Idle -> Starting -> Recording ->
Finalizing -> Idle`, plus `Aborting`. `start()` does only main-thread work
(validate the level, snapshot settings, convert and validate every sandbox path,
create the output folder, attach the audio DSP, allocate the frame ring, create
the FBO/projection delegate) and then hands the session to one owned lifecycle
worker (an Arc task). That worker spawns the helper, connects both loopback
sockets, and completes the v9 handshake; only then does the state become
`Recording` and the started callback fire. `captureFrame()` and the auto-stop
hooks require `Recording`, so frames and stop timers cannot run during
`Starting`.

`stop()` moves `Recording -> Finalizing` and tears down capture immediately;
the lifecycle worker drains the frame/audio queues and waits for `FinalStatus`
before the state returns to `Idle`. `cancel()` moves `Starting` or `Recording`
to `Aborting`, sets the session abort flags (interrupting connect retries if the
helper is still starting), and discards the attempt. `isBusy()` covers every
non-idle state, so a second start is refused until the previous helper, sockets,
workers, and output path are released. The timer and visual settings used by the
per-frame hooks live in the session snapshot, so changes apply to the next
session only.

### Hook state ownership

State that is tied to a level lives in `GJBaseGameLayer` **Fields**: the
level-done flag, post-end timer, music-wait warning, and frame timestamps. A
new `PlayLayer` therefore starts with zeroed timing, while `resetLevel()` resets
the same fields explicitly for a respawn. The `PlayLayer` hooks use
`geode::cast::modify_cast` to reach the base layer's fields.

Cross-hook session state lives in `Recorder`: the deferred REC start, the
death/respawn discard flag, and the `isCapturing()` flag that the shader-layer
hook reads. `captureFrame()` sets the capture flag with a scope guard, so an
early return cannot leave it set. The force-TPS accumulator is also in
`Recorder` because `CCScheduler` is a `CCObject` rather than a `CCNode`, so
Geode cannot attach `Fields` to it.

### Hook ordering

Hook priorities are explicit in `onModify` so capture order does not depend on
registration order. The named `Priority::First`/`Last` values give a
deterministic order when no other mod is installed; optional before/after
relationships against `eclipse.eclipse-menu` keep that order explicit when
EclipseMenu (1.10.2) is loaded. EclipseMenu is a compatibility anchor only, not
a dependency: if it is absent, the before/after call returns `Err` and the named
fallback remains.

* `CCScheduler::update` runs first (`Priority::First`, before EclipseMenu).
  The EclipseMenu anchor is load-bearing here: its FrameStepper hooks the
  scheduler at `FIRST_HOOK_PRIORITY` (`-0x500000`), far earlier than the named
  `Priority::First` (`-3000`), and the before relationship moves this hook ahead
  of it. Force-TPS must wrap the whole scheduler pass: a `scheduleSelector`
  callback runs after all update targets and cannot replace `dt` for them. The
  hook is active only while `isRecording() && forceTps()`, and the accumulator
  resets whenever either condition is false or a level resets.
* `GJBaseGameLayer::update` runs last before the vanilla simulation body
  (`Priority::Last`, after EclipseMenu). Capture therefore sees the final `dt`
  that reaches the simulation, including speedhack/TPS-bypass scaling, while
  still happening before the current tick is simulated and before render. A
  scheduled selector would run after the current update target and shift
  capture one simulation tick later, so this stays a hook.
* `ShaderLayer::visit` runs last (`Priority::Last`, after EclipseMenu) so the
  capture-only Y-flip is the innermost transform around the original draw.
  Other mods' scale/transform fixes still compose, and the original scale is
  restored even if it was not 1.
* `PlayLayer` lifecycle hooks and `PlayerObject::playerDestroyed` run first
  (`Priority::First`, before EclipseMenu). Death/checkpoint marks happen before
  another mod can trigger a respawn, and level-done/timing resets or recording
  stops happen after other completion/reset/quit handlers return.

Ordering can make concurrent hooks deterministic, not compatible: running a
second internal recorder that also rewrites scheduler `dt` at the same time is
still unsupported.

## Capture path (adapted from EclipseMenu)

1. `start()` allocates a bounded ring of `Frame Queue Depth` RGBA buffers (default 3), an FBO with an RGBA8 texture, and (when `use-pbo` is on) a 3-buffer pixel-pack-buffer ring. It returns as soon as that main-thread preparation is done; the helper launch and socket handshake run on the lifecycle worker. Frames are not captured until the session reaches `Recording`.
2. If **Record Game Audio** is enabled, `AudioCapture` attaches a pass-through custom DSP to FMOD's master channel group. It copies audio unchanged to the speakers and publishes the final stereo mix into a 16-second lock-free `AudioQueue` ring without allocating or blocking on the audio thread. The audio worker stays gated until the first real video frame is published; at that point the ring is cleared at the producer's current head, so startup pre-roll is discarded and sample 0 matches video frame 0.
3. A `CCDirectorDelegate` replaces `updateProjection()` so the FBO render uses an inverted-Y orthographic projection; combined with `glReadPixels`' bottom-up rows, the video ends up upright.
4. On each output frame tick (`GJBaseGameLayer::update`):
   * poll the oldest in-flight PBO with a zero-timeout `glClientWaitSync`; if it
     completed, copy it into a free ring slot with `glGetBufferSubData` and
     publish that slot (otherwise queue a duplicate marker),
   * render `PlayLayer` into the FBO (a queue slot is reserved only when a
     completed PBO is copied),
   * `glReadPixels(..., GL_RGBA, GL_UNSIGNED_BYTE, nullptr)` with the next PBO
     bound, insert `glFenceSync`, and `glFlush` so the GPU can work on it while
     the game continues,
   * the frame is collected on a later tick, so the game thread never waits for
     `glReadPixels`.
   The **Async PBO Readback** setting (`use-pbo`, default on) selects this path.
   With it off, or if pack-buffer setup fails, step 4 uses the synchronous
   `glReadPixels(..., slot)` path unchanged.
5. If every slot is still owned by the worker, the producer queues a tiny duplicate marker instead of capturing; the worker re-sends its latest frame from a dedicated swapped buffer with the next index. That buffer lets the worker release the ring slot immediately, so depth 1 still captures new frames whenever the worker catches up. A PBO frame that is not ready by the next tick also becomes a duplicate marker. Discards invalidate queued frames, the remembered frame, and any in-flight PBOs with a generation counter.
6. The video and audio workers own separate sockets; no ffmpeg code runs in the game process. PCM is streamed continuously with a monotonic sample index instead of being paced by video frame index, so stalls cannot cause silence padding or dropped samples after capture begins. The helper writes each contiguous chunk to `/dev/shm` and muxes by sample timing without `-shortest`. Geode logs a final `Frame handoff: sent ...` line with frame and audio counters.
7. `LevelInfoLayer`'s small top-left **REC** button sets a pending flag then calls vanilla `onPlay()`. `PlayLayer::onEnterTransitionDidFinish()` consumes it and calls `startRecording()`, with a `GJBaseGameLayer::update()` fallback in case the scene hook runs before `PlayLayer::get()` is set. The keybind instead resets `PlayLayer` to the start then records; pressing it again stops and finalizes the session.
8. `destroyPlayer()`/`loadFromCheckpoint()` mark a death; the following `resetLevel()` resets capture timers, requests a PCM ring clear, and asks both workers to discard the failed attempt. A shared generation is sent in the video reset payload and in the audio reset marker; the helper drops stale samples, clears its RAM buffers, restarts ffmpeg, and resumes frame/sample index 0.
9. On stop, the recorder flushes the last in-flight PBO (bounded 100 ms) while the session is still `Recording`, then the video worker drains published frames and sends the final-frame marker while the audio worker drains the DSP tail and sends the audio final marker. The helper waits for both, finishes video encoding, muxes FLAC in `/dev/shm`, copies the MP4 to storage, then returns the actual final path for the in-game notice.
10. When `levelComplete()` fires, `endscreen-seconds` acts as a minimum delay. With **Wait for Music End** enabled (default), `GJBaseGameLayer::update()` polls `FMODAudioEngine::m_backgroundMusicChannel->isPlaying()` and only stops once that channel group is no longer playing. With it disabled, recording stops as soon as the delay expires. If the engine or channel group is unavailable, the mod logs one warning and falls back to the fixed delay. There is no timeout: an endless music channel keeps recording until the keybind stops it.

## Frame timing

When `force-tps` is enabled, `CCScheduler::update` consumes real elapsed time in fixed `1/240` s substeps. Simply replacing `dt` with `1/240` would advance game time four times too slowly at 60 fps while FMOD audio stayed in real time; substepping raises simulation precision without slowing the preview or making the PCM ring overflow. `m_gameState.m_timeWarp` plus an accumulator gate then emits frames at the configured output FPS. High TPS and the PBO copy still cost CPU; TCP backpressure no longer blocks the game thread because the frame queue absorbs bursts and falls back to duplicate frames when full. With PBO the synchronous readback stall is replaced by a ~0.7 ms `glGetBufferSubData` copy on the next tick.

Frame emission uses simulation time, not wall time: `m_totalTime` accumulates the `dt` the layer receives (so speedhack scaling is already included) and the accumulator emits one frame per `1/fps * m_timeWarp`. PCM, in contrast, is captured from FMOD in real time. With the effective game speed at 1 — normal play, or force-TPS on its own, which substeps real time rather than scaling it — the two clocks agree. When a speedhack multiplies `dt`, the video still tracks simulation time while the audio stays real-time, so their durations diverge by the speed factor, and the music-end wait also grows in simulation time. This is a known limitation of the current clock model, not a hook-ordering issue.

## Threading

* **Game/main thread:** hooks, FBO render, PBO issue/poll/copy, synchronous `glReadPixels` fallback, reserving/publishing ring slots, settings snapshot, and capture teardown. Never touches a socket and never waits for helper startup or the workers (the stop-time PBO flush is bounded to 100 ms).
* **FMOD audio thread:** calls the pass-through DSP, copies interleaved stereo PCM into the session's lock-free `AudioQueue`, and never allocates or waits on IPC.
* **Lifecycle worker:** one `async::TaskHolder` task per session. It owns spawn (on
  Arc's blocking thread pool), both coroutine connect loops, the v9 handshake,
  the video send loop, and finalization; it waits for the session's audio worker
  before returning to `Idle`.
* **Video worker:** the lifecycle worker itself sends real or duplicate video frames on the video socket, handles discard controls/acks, then waits for the final status.
* **Audio worker:** an `async::TaskHolder` task inside the session. It owns the dedicated PCM socket and scratch buffer. It waits for the first-frame gate, then drains the ring continuously, sends sample-indexed chunks, applies generation resets, and finally drains the DSP tail and sends the audio final marker with the final sample count. The `shared_ptr<Session>` keeps buffers alive until both workers finish; destruction cancels the Arc tasks, stops the queue, and closes the sockets. The FMOD DSP tap itself remains lock-free and never touches the async runtime.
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
| Start requested while busy | `start()` returns false with a state-specific message; the active session's port/output are never reused. |
| Spawn/bootstrap failure | Lifecycle worker reports the error, tears down main-thread capture on the next frame, returns `Starting` to `Idle`, and never starts capture. |
| Connect/handshake failure | Same as spawn failure: error notification before any frame is captured, no helper session left behind. |
| Cancel while `Starting` | Session abort flags interrupt both connect retries; if the handshake already won the race the socket is aborted; no MP4, status, or log artifact is produced. |
| Helper cannot bind/port busy | Status JSON written; mod shows an error notification. |
| Handshake rejected | Helper sends rejected ack; mod reports error. |
| Socket error mid-recording | Mod stops capture and reports an error; the helper discards the RAM video and leaves no MP4, status, or log artifact. |
| Client goes quiet / watchdog expiry | Helper aborts within the quiet-period timeout; no MP4, status, or log artifact. |
| `FINAL` count mismatch | Helper rejects the commit, reports over the live socket, and leaves no artifact. |
| Audio socket error | Audio worker requests a full abort; both streams are discarded and no MP4 is published. |
| Abort before PCM handshake | Helper watches the video socket while waiting for audio and exits silently, leaving no MP4, status, or log artifacts. |
| Discard control fails | Helper sends a rejected ack or closes; mod stops capture and shows an error. |
| PBO setup fails | One warning; capture falls back to synchronous `glReadPixels` for the session. The `use-pbo` setting is the manual opt-out. |
| ffmpeg exits non-zero | Helper sends reason + ffmpeg exit code and writes diagnostic `.status.json`/`.ffmpeg.log`; mod shows an error popup with the log path. |
| Audio mux fails | Video encode result is discarded; helper reports the mux error and no partial MP4 is stored (diagnostic files may remain). |
| GD crashes/quits | Hooks stop the session; helper's idle timeout cleans up orphans. |
| File already exists | Helper plans `<name>_2.mp4`, `_3.mp4`, … in the ack and copies the finalized video+audio MP4 there, returning the actual path in `FinalStatus`. |

## Extension points

* **Performance:** the bounded frame queue, `/dev/shm` video/audio buffering, and 3-buffer PBO readback are in place. The single-render path (present + `vflip`) is deferred: five 1080p/60 DEGAUSS runs with Force TPS off measured render at 0.159–0.175 ms p50 versus a 0.703 ms p50 PBO copy, with no dropped frames. Reopen it only if a controlled comparison shows a meaningful gameplay benefit.
* **Audio:** v9 makes PCM authoritative: a pass-through DSP feeds a lock-free ring, a dedicated socket carries monotonic sample-indexed chunks, and the helper muxes 32-bit FLAC by sample timing. Source-track separation is out of scope.
* **Session abort:** leaving a level sends `kAbortFrameIndex`; the helper kills ffmpeg, deletes the `/dev/shm` buffers and exits without publishing a video or status file. This is distinct from the respawn discard, which restarts ffmpeg inside the same session.
* **Other codecs:** would require reintroducing codec selection and protocol validation; intentionally out of scope for this prototype.
