# VAAPI Recorder — Architecture Audit

**Repository:** `/home/wing/gd-mod-workspace/vaapi-recorder`  
**Version:** v0.9.1, protocol v9  
**Date:** 2026-12-12

---

## Executive Summary

The VAAPI Recorder is a well-architected, production-quality codebase for recording Geometry Dash on Linux/Wine via a Geode mod + native helper architecture. The codebase demonstrates strong engineering practices: clean separation of concerns, robust error handling, comprehensive testing infrastructure, and thoughtful handling of the Wine/sandbox boundary.

**Overall assessment:** **High quality, maintainable, and reliable.** The few issues identified are minor and largely relate to future-proofing, documentation consistency, and a handful of code smells rather than architectural flaws.

---

## 1. Architecture

### 1.1 Process Boundaries (Excellent)
```
┌─ Flatpak sandbox: com.usebottles.bottles ────────────────────────┐
│                                                                    │
│  Wine: GeometryDash.exe           Native Linux process            │
│  ┌─────────────────────────┐    spawn    ┌────────────────────┐   │
│  │ Geode + wing.vaapi-rec  │ ─────────►  │ vaapi-recorder-hlp │   │
│  │                         │   TCP       │                    │   │
│  │ button/keybind → start()│◄──────────► │ bind :27183 video  │   │
│  │   → v9 handshake        │   IPC       │ bind :27184 PCM    │   │
│  │ FMOD DSP → lock-free    │──────────►  │ RGBA → ffmpeg stdin│   │
│  │ FBO capture + PBO       │──────────►  │ FLAC mux → /dev/shm│   │
│  │ death/respawn → discard │──────────►  │ copy MP4 to disk   │   │
│  └─────────────────────────┘             └────────────────────┘   │
│        /dev/dri/renderD128 ← both processes                        │
└────────────────────────────────────────────────────────────────────┘
```

**Strengths:**
- Clean split: Windows DLL cannot fork/exec or call libva; `start /unix` bridges to native ELF
- Per-session bootstrap script under `/tmp` handles paths with spaces/metacharacters
- Helper bundled in `.geode` resources + installer fallback — fresh installs work zero-config
- Both processes inside same Flatpak sandbox — no host process or extra permissions
- Audio-first design: PCM is the clock; video duplicates frames when behind but audio never pads/resamples/drops

### 1.2 Mod Session Lifecycle (Excellent)
Single state machine: `Idle → Starting → Recording → Finalizing → Idle`, plus `Aborting`.
- `start()`: main-thread prep only (validate level, snapshot settings, convert paths, create output folder, attach DSP, allocate frame ring, create FBO/projection delegate), then hands to lifecycle worker
- Lifecycle worker (Arc task): spawns helper, connects both sockets, completes v9 handshake, then transitions to `Recording`
- `stop()`: `Recording → Finalizing`, tears down capture immediately, worker drains queues and waits for `FinalStatus`
- `cancel()`: interrupts connect retries, discards attempt, no artifacts
- `isBusy()` covers all non-idle states — second start refused until previous session fully released

### 1.3 Hook Ordering (Excellent)
Explicit priorities in `onModify` with named `Priority::First`/`Last` fallbacks, plus optional `before/after` EclipseMenu anchors:
- `CCScheduler::update`: **First** (before EclipseMenu FrameStepper) — force-TPS wraps whole scheduler
- `GJBaseGameLayer::update`: **Last** (after EclipseMenu) — sees final `dt` before simulation
- `ShaderLayer::visit`: **Last** (after EclipseMenu) — innermost Y-flip for capture
- `PlayLayer` lifecycle + `PlayerObject::playerDestroyed`: **First** — death marks before respawn, level-done after

### 1.4 Capture Path (Excellent)
Adapted from EclipseMenu with PBO async readback:
1. Bounded ring of RGBA buffers (default 3), FBO with RGBA8 texture, 3-buffer PBO ring
2. FMOD pass-through DSP → 16-second lock-free `AudioQueue` ring (no allocation/blocking on audio thread)
3. `CCDirectorDelegate` replaces `updateProjection()` for inverted-Y ortho; combined with `glReadPixels` bottom-up → upright video
4. Per-frame: poll oldest PBO (zero-timeout `glClientWaitSync`); if ready, `glGetBufferSubData` into free ring slot and publish; render into FBO; issue next PBO readback with `glFenceSync` + `glFlush`
5. If queue full → duplicate marker; worker re-sends last frame from dedicated swapped buffer
6. Video/audio workers own separate sockets; PCM streamed with monotonic sample index; helper writes to `/dev/shm`, muxes by sample timing (no `-shortest`)
7. REC button → `PlayLayer::onEnterTransitionDidFinish` consumes and starts; keybind resets level then records
8. Death/respawn: `destroyPlayer`/`loadFromCheckpoint` mark death; `resetLevel` resets timers, requests PCM clear, asks workers to discard (shared generation counter)
9. Stop: flush last PBO (bounded 100ms), video worker drains + sends `FINAL`, audio worker drains DSP tail + sends `Final`, helper validates counts, muxes FLAC in `/dev/shm`, copies MP4 to storage, returns actual path

### 1.5 Threading Model (Excellent)
| Thread | Responsibilities |
|--------|------------------|
| Game/main | Hooks, FBO render, PBO issue/poll/copy, synchronous `glReadPixels` fallback, reserving/publishing ring slots, settings snapshot, capture teardown. **Never touches socket, never waits for helper/workers** |
| FMOD audio | Pass-through DSP, copies interleaved stereo PCM into lock-free `AudioQueue`, never allocates/waits on IPC |
| Lifecycle worker | One `async::TaskHolder` per session. Owns spawn (blocking pool), coroutine connect loops, v9 handshake, video send loop, finalization; waits for audio worker before returning to `Idle` |
| Video worker | Lifecycle worker itself sends frames, handles discard controls/acks, waits for final status |
| Audio worker | `async::TaskHolder` task inside session. Owns PCM socket + scratch buffer. Waits for first-frame gate, drains ring continuously, sends sample-indexed chunks, applies generation resets, drains DSP tail, sends audio `Final` |
| Helper process | Thread 1: video socket → ffmpeg stdin; Thread 2: PCM socket → `/dev/shm` PCM file; ffmpeg video child; short second ffmpeg for mux |

---

## 2. Code Quality

### 2.1 Strengths
- **Modern C++17**: RAII throughout, `std::optional`, `std::variant`/`Result` types, structured bindings
- **Arc runtime** for coroutines: clean async/await, `Notify` for waiter wakeup, `TaskHolder` for owned tasks
- **Lock-free audio ring**: single-producer/single-consumer with atomic head/tail, generation-based clear protocol
- **FrameQueue**: bounded SPSC with duplicate markers, generation counters for discard, dedicated last-frame buffer
- **DurationHistogram**: fixed-bucket log-scale histograms for per-session latency (opt-in, zero overhead when disabled)
- **Protocol definitions**: `#pragma pack(1)` with `static_assert` size checks in `shared/protocol.hpp` — single source of truth
- **Error handling**: `geode::Result` / `arc::Result` for fallible operations, explicit cancellation checks at await points
- **Resource management**: FBO/PBO cleanup in `RenderTexture::end()`, socket close in destructors, `/dev/shm` cleanup on all paths
- **Path conversion**: `toSandboxPath` handles `Z:\`, `C:\`, Unix, Wine prefix derivation, `wine_get_unix_file_name` fallback
- **Bootstrap script**: Wine `start /unix` limitation worked around via generated `/tmp` shell script with proper quoting

### 2.2 Concerns

#### A. `recorder.cpp` is a **God File** (~1740 lines)
The `Recorder` class + `Session` struct + `RenderTexture` + `FrameQueue` + all lifecycle/video/audio workers + timing/logging are all in one file.

**Impact:** Harder to navigate, longer compile times, higher cognitive load for changes.

**Recommendation:** Split into:
- `recorder.hpp/cpp` — public API, state machine, main-thread hooks
- `recorder_session.hpp/cpp` — `Session` struct, lifecycle/video/audio workers
- `render_texture.hpp/cpp` — `RenderTexture`, FBO/PBO management
- `frame_queue.hpp/cpp` — `FrameQueue` (already fairly self-contained)
- `timing_logger.hpp/cpp` — `DurationHistogram`, `logFrameStats`, startup timing

#### B. `main.cpp` mixes mod bootstrap, hooks, and playtest integration (~950 lines)
**Recommendation:** Extract playtest hooks into `playtest_hooks.cpp` (only compiled with `VAAPI_PLAYTEST=ON`).

#### C. Helper `main.cpp` is monolithic (~2060 lines)
Contains: argument parsing, signal handling, logging, handshake validation, socket accept loops, audio reader thread, video receive loop, ffmpeg process management, MP4 box parsing, AV1 crop normalization (`clap` atom), muxing, publishing, watchdog, cleanup.

**Recommendation:** Split into:
- `helper_args.cpp` — CLI parsing/validation
- `helper_protocol.cpp` — handshake, ack, frame/control handling
- `helper_audio.cpp` — audio reader thread, PCM buffering, generation handling
- `helper_video.cpp` — video receive loop, ffmpeg encoder management
- `helper_mp4.cpp` — MP4 box parsing, `clap` normalization, probe decoded size
- `helper_publish.cpp` — finalization, mux, copy to storage, status

#### D. Inconsistent error reporting style
- Mod: `geode::log::error/warn/info/debug` + `notify()` for user-facing
- Helper: `logLine()` → stderr + optional session log file
- Some paths use `reportError()` → `RecordingFailedEvent`, others inline `geode::log::error`

**Recommendation:** Standardize on a `RecorderLogger` facade with structured fields (session ID, stage, etc.) for easier log correlation.

#### E. Magic numbers scattered
- `kForcedTick = 1/240`, `kMaxForcedTicksPerFrame = 32` in `main.cpp`
- `kChunkFrames = 4096` in `runAudioWorkerAsync`, `kChunkFrames = 256` in DSP callback
- `kRingSeconds = 16` in `AudioQueue`
- `kPboCount = 3` in `RenderTexture`

**Recommendation:** Centralize in `constants.hpp` or as `static constexpr` in owning classes.

#### F. `AudioQueue::clear()` uses `m_clearTarget`/`m_clearRequest`/`m_clearApplied` three-atomic handshake
Clever but subtle. The producer snapshots `m_head` into `m_clearTarget`, increments `m_clearRequest`; consumer observes `m_clearRequest != m_clearApplied`, moves `m_tail` to `m_clearTarget`, acknowledges via `m_clearApplied`.

**Concern:** Relaxed/acquire/release ordering is correct but fragile under modification. Consider adding a comment with a state diagram or a light formal verification note.

#### G. `FrameQueue::waitAsync` uses `co_await m_notify.notified()` in a loop
Correct for Arc, but if `m_notify` spuriously wakes, it rechecks under lock — fine. However, the `cancelled()` check is only at the top of `connect()`; once connected, `m_cancel` is nulled. Cancellation during streaming relies on session flags (`abortRequested`, `cancelRequested`) checked by workers.

**Minor gap:** If `cancel()` is called during `Starting` state, the lifecycle worker checks `session->cancelRequested` between connect attempts and after handshake — covered.

#### H. `RenderTexture::createPboRing` uses `glGetString` for debug logging
Calls `glGetString(GL_VERSION)` and `glGetString(GL_RENDERER)` — these can return `NULL` in some contexts. Code guards with `version ? version : "?"` — acceptable.

#### I. `sandbox_path.cpp` uses `GetModuleHandleExW` with `GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS`
Correct for getting the mod DLL's path under Wine. However, `modulePath()` resolves the module containing `modulePath` function itself — clever but slightly obscure. A comment explaining *why* (the mod DLL may be loaded from a different path than the game exe) would help.

---

## 3. Dead Code / Unused Code

### 3.1 Confirmed Dead Code
- **None found.** The codebase is lean; every file/module is exercised by the playtest matrix or production paths.

### 3.2 Conditionally Compiled Code (Playtest)
- `playtest.hpp/cpp`, `playtest_levels.hpp` — only compiled with `-DVAAPI_PLAYTEST=ON`
- `VAAPI_PLAYTEST` guards in `main.cpp`, `recorder.cpp`, `ipc.cpp` (harness callbacks)
- This is intentional and correct — zero overhead in release builds.

### 3.3 Potentially Redundant
- `recording_session.hpp` is a thin wrapper around `buildRecorderSettings`/`startRecordingWithSettings` — could be inlined into `recorder.hpp` or `main.cpp`. Not dead, but adds a layer.

---

## 4. Data and API Layer

### 4.1 Wire Protocol (`shared/protocol.hpp`) — **Excellent**
- Single source of truth for both mod and helper
- `#pragma pack(1)` + `static_assert` sizes — catches layout drift at compile time
- Versioned: `kVersion = 9`, both sides reject mismatch
- Explicit commit rule v9: `FINAL` carries expected frame/audio counts; helper validates before publish
- Audio handshake separate from video; validates token/rate/channels match
- Sample-indexed PCM: audio clock is authoritative; video never paces audio
- Generation counters for discard: both streams carry same generation; helper drops stale safely

### 4.2 Settings API (Geode SettingV3) — **Good**
- 24 settings covering all encoder/capture/auto-stop/path options
- Sensible defaults, ranges, slider controls where appropriate
- Settings snapshot at session start — mid-session changes don't affect active recording
- Legacy `auto-stop-mode` string setting kept as fallback for upgrades

### 4.3 Session Overrides (`SessionOverrides`) — **Good**
- Playtest harness and normal paths share `buildRecorderSettings`
- Optional fields fall back to saved mod settings
- Used by REC button deferral, keybind, and playtest

### 4.4 IPC Layer (`AsyncIpc`/`AsyncAudioIpc`) — **Excellent**
- Coroutine wrappers around Arc's `TcpStream`
- Partial write/read handled internally by `TcpStream`
- Cancellation via `std::atomic<bool>*` checked at await points
- Connect retry loop (400 × 25ms = 10s) with cancellation checks
- `TCP_NODELAY` set
- `SO_RCVTIMEO` set after handshake (watchdog integration)

### 4.5 Helper CLI — **Good**
- All settings passed via CLI args (no config file)
- `--log PATH` for session sidecar (playtest uses; normal installs empty)
- `--watchdog-seconds` for quiet-period abort
- `--test-fail-restart` for fault injection in tests

---

## 5. Maintainability

### 5.1 Strengths
- **Comprehensive documentation**: 6 detailed Markdown files covering architecture, design, protocol, testing, playtest automation
- **Deterministic playtest suite**: 29 cases covering start/stop, death/discard, abort, quit, auto-stop, settings, suffixing, UI, error paths, cleanup
- **Protocol self-test**: `scripts/helper-selftest.py` + `scripts/run-helper-tests.sh` matrix (success, abort, reset, drop, kill, hung, mismatch, invalid args, fault injection)
- **Async IPC unit test**: `tests/async-ipc/main.cpp` exercises coroutines against in-process mock helpers
- **Golden-frame regression**: `auto-shader` case compares downsampled RGB frame to committed PPM
- **Build isolation**: Podman container with Geode SDK image; persistent `mod/build-win/` for CPM cache
- **Path portability**: `container/env.sh` centralizes bottle paths; mod converts `Z:\`/`C:\` → sandbox paths
- **No external dependencies beyond**: Geode SDK, FMOD, ffmpeg, VAAPI, Arc/qsox (bundled via CPM)

### 5.2 Concerns

#### A. Arc/qsox dependency via CPM
- `Geode/utils/async.hpp` wraps Arc runtime; `qsox` for Windows sockets
- CPM lockfile in `mod/build-async-ipc-test/cpm-package-lock.cmake` and `mod/build-win/`
- **Risk:** If Arc/qsox repos move or break, builds fail. Consider vendoring or pinning to specific commits in documentation.

#### B. No CI/CD configuration visible
- All testing is local via scripts. No GitHub Actions, GitLab CI, etc.
- **Recommendation:** Add CI for: helper protocol matrix, async IPC test, mod build verification (at least compile-check in container).

#### C. `mod.json` version hardcoded as `"v0.9.1"`
- Protocol version in `shared/protocol.hpp` (`kVersion = 9`)
- Helper doesn't expose version in CLI `--help`
- **Recommendation:** Single version source (e.g., `version.hpp` included by both mod.json generation and protocol.hpp).

#### D. Playtest harness baked into mod DLL (behind `VAAPI_PLAYTEST`)
- Increases release binary size slightly (dead code eliminated by linker, but symbols may remain)
- **Alternative:** Separate playtest DLL or inject via Geode's test framework. Current approach is pragmatic.

#### E. `scripts/playtest/run.py` is large (~1300 lines)
- Orchestrator + verifier + ffprobe checks + golden frame comparison + process management
- **Recommendation:** Split into `runner.py`, `verifier.py`, `ffprobe_utils.py`, `process_utils.py`.

---

## 6. Reliability

### 6.1 Strengths
- **No partial artifacts**: Helper only publishes MP4 on explicit `FINAL` with matching counts; EOF, watchdog, signal, count mismatch → abort, no MP4/status/log
- **RAM buffering**: `/dev/shm` for video/PCM/mux; copy to storage only after ffmpeg succeeds (`O_EXCL` create)
- **Suffix collision avoidance**: `uniquePath()` appends `_2`, `_3`…; mod shows actual final path from `FinalStatus`
- **Bounded waits**: 100ms PBO flush on stop, 5s audio drain deadline, 30s watchdog default, 15s/60s ffmpeg/ffprobe timeouts with `SIGKILL` escalation
- **Signal handling**: Helper installs `SIGTERM`/`SIGINT`/`SIGHUP` handlers without `SA_RESTART`; blocked reads wake promptly
- **Cancellation propagation**: `cancel()` sets session flags; lifecycle worker checks between connect retries; video/audio workers check per-chunk
- **Discard vs abort distinction**: Death/respawn = `kResetFrameIndex` (restart ffmpeg, keep session); level exit = `kAbortFrameIndex` (kill ffmpeg, delete RAM, exit)
- **Helper watches video socket during audio connect**: If mod aborts before PCM handshake, helper exits silently, no artifacts
- **First-frame audio alignment**: Audio worker gates until first video frame published, then clears ring at producer head → sample 0 matches frame 0

### 6.2 Concerns

#### A. Watchdog only active after handshake (video) / audio connect (audio)
- 20s connect timeout is hardcoded in both mod (`kAttempts=400 × 25ms`) and helper (`waitForClient 20s`)
- If helper starts but mod crashes before connect, helper exits after 20s — acceptable
- If mod connects video but not audio, helper waits 20s for audio while watching video for abort — covered

#### B. `SO_RCVTIMEO` set to `watchdogSeconds + 1` on both sockets
- Mod sets `TCP_NODELAY` but no `SO_SNDTIMEO`
- If helper's ffmpeg blocks on stdin (backpressure), mod's `sendAll` could block indefinitely on video socket
- **Mitigation:** FrameQueue absorbs backpressure via duplicate frames; but a truly wedged TCP send could stall the video worker coroutine
- **Recommendation:** Set `SO_SNDTIMEO` on both sockets; handle send timeout as stream error.

#### C. `AudioQueue` capacity = `sampleRate * 16` seconds
- At 48kHz stereo: ~48k × 16 × 2 × 4 = ~6 MB — fine
- At 192kHz 8ch: ~192k × 16 × 8 × 4 = ~98 MB — possible but unlikely (GD uses 48kHz stereo)
- **Recommendation:** Cap capacity at a reasonable max (e.g., 32 MB) to guard against malformed FMOD format.

#### D. `DurationHistogram` uses `std::mutex` for recording
- Only enabled when `debugTiming=true`; production path pays only `atomic<bool>` load
- Acceptable, but if enabled at high FPS (120), lock contention on every frame for every histogram (8 histograms × 120 = 960 locks/frame)
- **Mitigation:** Use per-histogram mutex (already separate instances) — fine.

#### E. Helper `normalizeAv1Crop` uses `mmap` + `memmove` to insert `clap` atom
- Grows file by 40 bytes; updates `stco`/`co64` offsets
- Assumes 32-bit box sizes (`header == 8`); rejects 64-bit (`header == 16`) boxes
- **Risk:** If ffmpeg ever writes 64-bit boxes for large files (>4GB), crop normalization fails silently (returns `true` without cropping)
- **Recommendation:** Support 64-bit boxes or at least log a warning when encountered.

#### F. `probeDecodedSize` uses `ffprobe -read_intervals '%+#1'` (first frame only)
- If first frame is corrupted/dropped, probe may fail or report wrong size
- **Mitigation:** Helper logs warning and continues without crop — video plays at coded size (1082p) with black bars

#### G. No health check / liveness endpoint for helper
- Mod cannot query helper status except via socket protocol
- If helper wedges (e.g., ffmpeg deadlock), watchdog catches it after `watchdogSeconds` of no data
- Acceptable for this use case.

---

## 7. Unnecessary Complexity

### 7.1 Justified Complexity
| Area | Why It's Needed |
|------|-----------------|
| Dual TCP sockets (video + PCM) | Audio cannot be paced by video; ffmpeg backpressure must not stall PCM |
| Generation counters for discard | Both streams must atomically discard in-flight stale data after death/respawn |
| PBO async readback (3-buffer ring) | Synchronous `glReadPixels` stalls game thread; async copy on next tick |
| Bootstrap script for Wine launch | `start /unix` cannot pass paths with spaces/metacharacters on command line |
| `clap` atom insertion | AMD VAAPI AV1 pads 1080p→1082p; MP4 must declare clean aperture for correct playback |
| Force-TPS substepping (240 Hz) | Replacing `dt` with 1/240 slows game 4×; substepping preserves real-time speed |
| Sample-indexed PCM (not frame-paced) | Audio clock authoritative; video duplicates, audio never pads/drops/resamples |

### 7.2 Potential Over-Engineering

#### A. `AudioQueue` three-atomic clear protocol
- Producer snapshots `m_head` → `m_clearTarget`, increments `m_clearRequest`
- Consumer sees `m_clearRequest != m_clearApplied`, moves `m_tail` to `m_clearTarget`, sets `m_clearApplied`
- **Simpler alternative:** Single `std::atomic<uint64_t> m_clearGeneration`; producer increments, consumer reads generation and if changed, moves `m_tail` to current `m_head`. Current design allows producer to continue writing after clear request without blocking — but the 16-second ring makes this marginal.

#### B. `FrameQueue::kDuplicate = SIZE_MAX` sentinel
- Works but `std::optional<size_t>` would be more expressive
- **Trade-off:** `SIZE_MAX` avoids optional overhead in hot path; acceptable.

#### C. `DurationHistogram` 256 buckets with log-scale sub-buckets
- 8 sub-buckets per power of two → ~12.5% resolution
- For p50/p95 guardrails, simpler linear buckets (e.g., 0-1ms, 1-2ms, … 100ms+) would suffice
- **Not worth changing** — current implementation is correct and opt-in.

#### D. Helper's MP4 box parser (`readBoxes`, `findBox`, `normalizeAv1Crop`)
- Full box tree walk to find `av01` sample entry, then insert `clap` atom
- **Alternative:** Use `ffmpeg -movflags +faststart -c:v copy -c:a copy -tag:v av01 -write_clap 1` — but ffmpeg's `clap` support for AV1 is inconsistent; manual insertion is more reliable.

---

## 8. Security

### 8.1 Threat Model
- Mod runs inside Wine inside Flatpak sandbox (Bottles)
- Helper runs as native Linux process inside same sandbox
- No network exposure beyond loopback (`127.0.0.1:27183/27184`)
- User controls: helper path, ffmpeg path, output directory, VAAPI device, IPC port

### 8.2 Findings

#### A. Path traversal in `toSandboxPath` — **Mitigated**
- Rejects relative paths, UNC paths, empty paths
- Normalizes slashes, strips `\\?\` prefix
- `requireSandboxFile`/`requireSandboxDirectory` use `asp::fs::metadata` on DOS-converted path (`Z:\...`) — stays inside sandbox

#### B. Shell injection in bootstrap script — **Mitigated**
- `shellQuote()` uses single quotes + `'\''` escape for embedded quotes
- Script written to `/tmp/vaapi-recorder-launch-<token>.sh` (token is random per-session)
- `start /unix /bin/sh /tmp/...` — command line itself is space-free

#### C. Helper CLI argument injection — **Mitigated**
- Helper parses args with `atoi`/`strtoull` — no shell expansion
- `--output` path length validated (< 1024)
- `--ffmpeg`/`--device` passed directly to `execvp` — user could specify malicious ffmpeg, but that requires write access to settings (already trusted context)

#### D. `/dev/shm` filenames — **Mitigated**
- `mkstemp("/dev/shm/vaapi-recorder-XXXXXX")` — unpredictable, file-descriptor-backed
- Cleaned up on all paths (success, abort, error, signal)

#### E. `install-defaults.json` written by installer — **Low risk**
- Written by `scripts/install.sh` (user-run, trusted)
- Mod reads it only as fallback; primary path is bundled resource

---

## 9. Performance

### 9.1 Strengths
- **PBO async readback**: ~0.7 ms `glGetBufferSubData` copy vs ~1.0 ms map+memcpy; tens of μs `glReadPixels` issue
- **FrameQueue depth 1 works**: Dedicated last-frame buffer frees ring slot immediately; worker re-sends last frame
- **Bounded queue**: Duplicate markers instead of blocking game thread
- **Audio-first**: Video stalls never cause audio silence padding or dropped samples
- **`/dev/shm` buffering**: No disk I/O during recording; final copy is sequential
- **Force-TPS substepping**: Real-time correct; preview at normal speed

### 9.2 Known Costs (Documented)
- Force-TPS + PBO copy + extra simulation can reduce performance
- AMD 1080p AV1 codes as 1920×1082 (padded); `clap` fixes playback but Nautilus shows coded size
- Speedhack ≠ 1: video tracks simulation time, audio real-time → duration diverges by speed factor
- Music-end wait has no timeout; endless music channel → manual keybind escape hatch

---

## 10. Recommendations Summary

### High Priority (Architectural Improvements)
1. **Split `recorder.cpp`** into 4-5 focused files (session, render, frame queue, timing)
2. **Split `helper/src/main.cpp`** into 5-6 modules (args, protocol, audio, video, mp4, publish)
3. **Add `SO_SNDTIMEO`** on IPC sockets to prevent indefinite send block
4. **Support 64-bit MP4 boxes** in `normalizeAv1Crop` or warn when encountered

### Medium Priority (Maintainability)
5. **Extract playtest hooks** from `main.cpp` into `playtest_hooks.cpp`
6. **Centralize constants** (tick rates, chunk sizes, ring seconds, PBO count)
7. **Add CI/CD** for helper protocol matrix, async IPC test, mod compile-check
8. **Split `scripts/playtest/run.py`** into runner/verifier/utils
9. **Standardize logging** with structured `RecorderLogger` facade
10. **Single version source** for mod.json, protocol, helper CLI

### Low Priority (Polish)
11. **Document Arc/qsox pinning** in build docs
12. **Cap `AudioQueue` capacity** at reasonable max (e.g., 32 MB)
13. **Add comment/state diagram** for `AudioQueue` clear protocol
14. **Consider `std::optional<size_t>`** for `FrameQueue` duplicate sentinel (expressiveness vs hot-path overhead)
15. **Add `--version` to helper CLI** outputting protocol version

---

## 11. Test Coverage Assessment

| Area | Coverage | Notes |
|------|----------|-------|
| Protocol v9 handshake/flow | **Excellent** | `helper-selftest.py` + `run-helper-tests.sh` matrix (15+ cases) |
| Discard/reset/abort | **Excellent** | Multiple resets, abort before PCM, kill mid-stream, hung client |
| Count mismatch (FINAL validation) | **Excellent** | Frame count mismatch, audio sample mismatch |
| Fault injection | **Good** | `--test-fail-restart` simulates ffmpeg restart failure |
| Async IPC coroutines | **Good** | `tests/async-ipc/main.cpp` — connect, send, reset, final, cancel |
| In-game capture/encode | **Excellent** | 29 playtest cases covering full matrix |
| UI/REC button | **Good** | Geometry, overlap, notifications verified |
| Path conversion | **Good** | Z:/C:/Unix, spaces, metacharacters, missing files |
| PBO readback | **Good** | On/off, queue depth 1, audio combo |
| Force-TPS | **Good** | On/off cross-run comparison |
| Golden-frame regression | **Good** | `auto-shader` case with PPM reference |
| Cleanup/orphans | **Good** | No `/dev/shm` leftovers, no helper orphans |

**Gap:** No multi-GPU / multi-driver testing (AMD only documented); no Wine/Bottles version matrix in CI.

---

## 12. Conclusion

The VAAPI Recorder codebase is **exceptionally well-engineered** for its niche. It solves a genuinely hard problem (native hardware encoding from a Windows game under Wine) with a clean architecture, robust failure handling, and comprehensive test automation. The identified issues are almost entirely about **code organization** (file splitting) and **future-proofing** (64-bit MP4, CI, send timeouts) rather than correctness or design flaws.

**Recommendation:** Prioritize the file splits (recorder.cpp, helper main.cpp) to improve maintainability before the codebase grows further. The rest can be addressed incrementally.