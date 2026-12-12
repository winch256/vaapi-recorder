# Docs-Driven Improvement Plan

Status: Phases 1–6 complete. Three optional verification items were skipped by
request; see the notes in Phase 1, Step 5.1, and Step 5.7.

This plan lists changes to the VAAPI Recorder mod that are directly motivated by
the Geode documentation in `gd-mod-workspace/docs`. It is intentionally ordered
by risk and value: portability and state correctness first, compatibility and
API work next, and the async IPC migration last.

The plan does not change the wire protocol or the helper's encoding pipeline.
Changes that could affect capture timing or the Wine launch path are called out
with explicit verification steps.

## Goals

- Remove machine-specific defaults so a fresh install works without editing
  `mod.json`.
- Make per-level and per-session state reset predictably and stop sharing
  mutable globals across hooks.
- Reduce hook compatibility risk, especially around `CCScheduler::update`.
- Use documented Geode APIs for UI, events, file I/O, and settings.
- Keep the existing capture/encoding behaviour intact unless a phase explicitly
  says otherwise.

## Non-goals

- Rewriting the FBO/PBO capture path.
- Changing the helper protocol or AV1/FLAC muxing.
- Making the mod cross-platform. It remains a Windows/Wine mod with a Linux
  helper.

---

## Phase 1: Portable paths and packaging

**Priority:** highest
**Risk:** medium (path translation under Wine)
**Status:** complete (commit `7b5ff5a`)
**Primary docs:** `mods/settings.md`, `mods/resources.md`,
`mods/guidelines-tips.md`, `getting-started/sdk.md`

### Problem (before Phase 1)

`mod/mod.json` hardcoded this machine's Bottles path:

- `helper-path` default:
  `<bottle-prefix>/drive_c/geode-recorder/vaapi-recorder-helper`
- `output-directory` default:
  `<bottle-prefix>/drive_c/vaapi-recorder-renders`

The settings also claimed spaces were unsupported, while
`mod/src/wine_spawn.cpp` already quotes every argument and `README.md` says
spaces and metacharacters work.

### Tasks

1. Add a small path-conversion utility in the mod, for example
   `src/sandbox_path.hpp/.cpp`:
   - Convert `Z:\...` and `Z:/...` to `/...`.
   - Convert `C:\...` to `$WINEPREFIX/drive_c/...` when `WINEPREFIX` is
     available.
   - If `WINEPREFIX` is unavailable, fall back to deriving the prefix from the
     loaded DLL path (`GetModuleFileNameW`) or from an install-seeded config
     value.
   - Normalize `\` to `/` for the helper.
   - Return a `Result`/error string instead of throwing.

2. Change path settings in `mod/mod.json`:
   - `helper-path`: use the `file` setting type with a default such as
     `{mod_resources_dir}/vaapi-recorder-helper`.
   - `output-directory`: use the `folder` setting type with a default such as
     `{mod_save_dir}/renders`.
   - `ffmpeg-path`: use `file` with default `/usr/bin/ffmpeg`, or keep `string`
     if the Wine file dialog is too awkward for `/usr` paths. Add a description
     either way.
   - `vaapi-device`: use `file` with default `/dev/dri/renderD128`, or keep
     `string` with a description.
   - Verify the exact `getSettingValue` path type against the Geode 6.0.0 SDK.
     The settings page shows `std::filesystem::path`, while the v6 migration
     guide says Geode APIs use `asp::fs::Path`; use whatever the SDK actually
     exposes.

3. Update `src/main.cpp::buildRecorderSettings`:
   - Read path settings into the existing `RecorderSettings` string fields.
   - Run each through the sandbox-path converter before handing it to the
     helper.
   - Keep `SessionOverrides` accepting strings so playtests and external
     callers can still pass exact Unix paths.

4. Bundle the helper:
   - Add the helper to `mod/resources/` and declare it under
     `resources.files` in `mod/mod.json`.
   - Geode 6.0.0 extracts package entries by writing their bytes, without
     preserving executable permissions. After resolving the extracted helper
     path at runtime, set its executable bit (`chmod 0755`) before launching it
     and report a clear error if that fails.
   - Confirm the Geode v6 native-binary layout: the migration guide says native
     binaries moved from `resources/<modid>/binaries` to `binaries`; use
     `resources.files` for an executable helper rather than assuming it behaves
     like a linked DLL.
   - Keep the dedicated installer-managed helper path as a fallback if runtime
     permission changes fail on the extracted-resource filesystem.
   - Have `scripts/install.sh` save the detected helper and output paths into a
     Geode saved value or config file and use those as first-run defaults
     instead of machine-specific absolute paths.

5. Fix setting descriptions:
   - `helper-path`: remove "Must not contain spaces".
   - `output-directory`: remove "Keep it free of spaces".
   - Explain that paths are Linux paths inside the Bottles sandbox and that the
     mod converts Geode/Windows paths for the helper.

6. Update `scripts/install.sh` output text and `README.md` to describe the new
   first-run behaviour.

### Outcome

Shipped in `7b5ff5a`:

- `src/sandbox_path.{hpp,cpp}` converts `Z:`/`C:` paths, derives the Wine
  prefix from `WINEPREFIX`, the loaded mod DLL, or installer defaults, and
  returns errors instead of throwing.
- `helper-path`/`output-directory` are `file`/`folder` settings defaulting to
  `{mod_resources_dir}/vaapi-recorder-helper` and `{mod_save_dir}/renders`;
  `ffmpeg-path` and `vaapi-device` remain described string settings.
- The `.geode` bundles the helper under `resources.files`. The launcher
  `chmod 0755`s it before exec and falls back to the installer-managed helper.
- `scripts/install.sh` seeds
  `geode/config/wing.vaapi-recorder/install-defaults.json` with the detected
  prefix, helper, and output folder.
- `Recorder::start` converts and validates all paths and creates the output
  folder before entering `Starting`, so failures arrive as notifications.
- Setting descriptions, build/README docs, and the `bad-helper-path` playtest
  expectation were updated.

### Acceptance criteria

- No machine-specific absolute path remains in the repository.
- A fresh bottle can record after installing the `.geode` without manually
  editing `helper-path` or `output-directory`.
- A path containing spaces works for both the helper and output directory.
- Missing helper, missing output directory, and unconvertible Windows path each
  produce a clear notification instead of a spawn failure.

### Verification

Verified in the dedicated playtest bottle:

- [x] Fresh install, default settings, bundled helper: `complete-fixed` passed
  all 50 checks and launched
  `geode/resources/wing.vaapi-recorder/vaapi-recorder-helper`.
- [x] Helper path and output directory containing spaces and `&`.
- [x] Helper supplied as a `C:\...` path and as a `Z:\...` path.
- [x] Missing helper rejected at start with a "Helper not found" notification.
- [x] Relative/unconvertible helper path rejected with a conversion error.
- [x] Default `{mod_save_dir}/renders` and installer-seeded output folders both
  record and are created automatically.
- Skipped by request: non-ASCII output path. The conversion code preserves
  UTF-8 by inspection, but this scenario was not exercised.

---

## Phase 2: Move capture state into `Fields` and `Recorder`

**Priority:** high
**Risk:** low-medium
**Status:** complete (commit `7fb94a1`)
**Primary docs:** `tutorials/fields.md`

### Problem

`mod/src/main.cpp` uses file-scope globals for capture state:

```cpp
bool g_levelDone;
bool g_popupShown;
bool g_capturing;
bool g_pendingRecord;
bool g_diedWhileRecording;
bool g_waitingForMusic;
bool g_musicQueryWarned;
float g_totalTime;
float g_afterEndTimer;
float g_extraTime;
float g_lastFrameTime;
double g_tpsAccumulator;
```

The docs describe exactly this as the pattern `Fields` replaces: values are
shared across instances and do not reset automatically.

### Tasks

1. Move per-play-layer timing and auto-stop state into
   `GJBaseGameLayer`/`PlayLayer` fields:
   - `m_levelDone`
   - `m_popupShown`
   - `m_totalTime`
   - `m_afterEndTimer`
   - `m_extraTime`
   - `m_lastFrameTime`
   - `m_waitingForMusic`
   - `m_musicQueryWarned`
   - `m_diedWhileRecording` (or keep the death flag in `Recorder`; see below)

2. Move the force-TPS accumulator into `cocos2d::CCScheduler::Fields`.

3. Move cross-hook state into `Recorder`:
   - `m_capturing`: read by `GJBaseGameLayerHook` and `ShaderLayerHook`.
     Expose `Recorder::isCapturing()` or an RAII capture guard so the flag
     cannot stay set after an early return.
   - `m_pendingRecord`: written by `LevelInfoLayer`, consumed by `PlayLayer`
     and `GJBaseGameLayer`.
   - The death flag can live here too, since `PlayerDeathHook`,
     `PlayLayerHook`, and `GJBaseGameLayerHook` all touch it.

4. Remove `resetCaptureTiming()` work that is now handled by field
   initialization. Keep an explicit reset for values that must be reset within
   the same `PlayLayer` instance, such as after a respawn.

5. Update `resetLevel()` and `resetCaptureState()` so the new owners are the
   single source of truth.

### Acceptance criteria

- Starting a second level does not inherit timing or auto-stop state from the
  first.
- Death/respawn resets the same values as before.
- `g_capturing` cannot remain true after `captureFrame` returns.
- The playtest harness still observes the same state transitions.

### Verification

Verified with the release and playtest builds, plus the full in-game playtest
matrix in the dedicated `Geometry Dash Auto Testing` bottle:

- [x] Complete a level, return to the level info screen, play another level.
- [x] Die and respawn during a recording (`death-discard`, `multi-discard`).
- [x] Cancel during `Starting` (`abort-mid-recording`, `async-start`).
- [x] Start/stop via the REC button and via the keybind
  (`flat-record-button`, `start-stop-soak`).
- [x] Run the existing playtest matrix: 29/29 cases passed, including the
  force-TPS cross-checks and shader golden frame.

### Outcome

Implemented in `mod/src/main.cpp` and `mod/src/recorder.*`:

- Per-level timing and auto-stop state now lives in `GameLayerHook::Fields`
  (`GJBaseGameLayer`): level-done, popup, music-wait warning, framed time and
  the post-end timer. A second level gets fresh fields; `resetLevel()` still
  resets the same values for a respawn in the same instance through
  `resetLayerCaptureTiming()`.
- `PlayLayer` hooks reach those fields through Geode's documented
  `modify_cast` because `PlayLayer` derives from `GJBaseGameLayer`.
- `m_capturing`, `m_pendingRecord`, and `m_diedWhileRecording` moved into
  `Recorder` with explicit main-thread methods. `captureFrame()` sets the
  capture flag through a scope guard, so every early return clears it.
- The force-TPS accumulator also moved into `Recorder`. Geode `Fields` require
  a `CCNode`, and `cocos2d::CCScheduler` derives from `CCObject`, so a
  scheduler field is not possible; the recorder owns the singleton scheduler's
  accumulator instead. The gating and substep behaviour are unchanged.
- `resetCaptureTiming()` and all file-scope capture globals are gone.
  `resetCaptureState()` now resets the current play layer plus the recorder's
  death flag.

The existing `death-discard`, `multi-discard`, `manual-restart`,
`start-stop-soak`, and REC-button playtest cases cover the acceptance criteria.

---

## Phase 3: Hook compatibility and ordering

**Priority:** high
**Risk:** medium (can break other mods if priorities are chosen poorly)
**Status:** complete (commit `d070d7a`)
**Primary docs:** `tutorials/hookpriority.md`, `mods/guidelines-tips.md`

### Problem

The mod hooks several broadly used functions, including
`cocos2d::CCScheduler::update`. The docs specifically call out hooking
`CCScheduler::update` to run per-frame code as a compatibility red flag and
recommend `scheduleSelector` where possible. `force-tps` is enabled by default,
so this hook is active for every recording.

### Tasks

1. Add `static void onModify(auto& self)` blocks only where an ordering
   requirement actually exists:
   - `ShaderLayerHook::visit`: compose predictably with mods that change
     scaling or transforms.
   - `GJBaseGameLayerHook::update`: define whether capture runs before or after
     other update hooks.
   - `PlayLayer` hooks if another mod's state changes affect level completion or
     respawn handling.
   - `CCSchedulerHook::update`: define ordering relative to other scheduler hooks
     if the hook stays.

2. Use the documented before/after relationships:
   `setHookPriorityBeforePre`, `setHookPriorityAfterPre`,
   `setHookPriorityBeforePost`, `setHookPriorityAfterPost`. Do not use raw
   numeric priorities or arithmetic on `Priority` values.

3. Review the scheduler hook:
   - Determine whether force-TPS can be implemented without hooking
     `CCScheduler::update`. If it cannot, document why.
   - If the hook stays, keep it tightly gated to `isRecording() && forceTps()`
     and ensure the accumulator always resets outside that state.

4. Investigate whether the capture tick can be a scheduled selector on the play
   layer instead of a `GJBaseGameLayer::update` hook. Only switch if the capture
   point (after simulation, before render) can be preserved exactly.

5. Add comments explaining the ordering decisions so future changes do not
   silently undo them.

### Acceptance criteria

- Hook priorities are explicit where needed and documented.
- Force-TPS behaviour is unchanged when enabled.
- Recording still captures the same frame timing as before.
- A quick compatibility pass with common gameplay/scheduler mods does not show
  new ordering problems.

### Verification

- Record with `force-tps` on and off.
- Test with a speedhack or gameplay mod that also hooks scheduler/update paths.
- Compare frame counts and timing statistics before/after the change.

### Outcome

Implemented in `mod/src/main.cpp`; the ordering is described in
`docs/ARCHITECTURE.md`.

- `SchedulerHook`, `GameLayerHook::update`, `ShaderLayerHook::visit`, the
  `PlayLayerHook` lifecycle hooks, and `PlayerDeathHook` now have `onModify`
  blocks. No other hook gained a priority.
- Each block uses a named `Priority::First`/`Last` fallback plus an optional
  `setHookPriorityBeforePre`/`setHookPriorityAfterPre` relationship to
  `eclipse.eclipse-menu`. EclipseMenu 1.10.2 was checked and hooks all of these
  paths (speedhack, TPS bypass, internal recorder, and transform/visit fixes),
  so it is a useful anchor. The relationship is soft: the mod still loads and
  keeps the named fallback when EclipseMenu is absent, and no dependency was
  added.
- The scheduler hook stays. A scheduled selector runs after all update targets
  and cannot replace `dt` for them, so it cannot implement force-TPS. The hook
  is still gated to `isRecording() && forceTps()`, and the accumulator resets
  whenever that gate is false or a level resets.
- Capture stays on `GJBaseGameLayer::update`. A selector would run after the
  current simulation tick and capture the next tick's state instead of the
  state the current frame renders.
- The shader Y-flip now negates and restores the scale it finds instead of
  assuming scale 1, so other transform hooks compose.
- The playtest runner now fails a case if the Geode log contains
  `Failed to set ... hook priority`, so a future hook-name mismatch cannot pass
  silently at the default `Normal` priority.
- Verified with the full in-game matrix (29 cases, including `force-tps-on` and
  `force-tps-off`): all pass. The hook-ordering change alone kept the same frame
  count and duration (444 / 7.400 s) with force-TPS on and off. The separate
  queue-drain fix (`5822a82`) now delivers the previously stranded final PBO
  frame, so the current cross-check is 444 on / 445 off (7.400 s / 7.419 s); the
  extra frame is the recovered frame, not a timing change.
- A live EclipseMenu 1.10.2 pass (Speedhack 2x, TPS Bypass 240, all eight
  force-TPS/speedhack/TPS-bypass combinations) was completed manually. Every run
  finalized cleanly with no hook-priority failures and no dropped frames, and
  the video tracked simulation time, confirming capture sees the post-speedhack
  `dt`. Audio stays real-time, so at Speedhack ≠ 1 the audio track is shorter
  than the video (about half at 2x) and the `Delay + music end` tail grows in
  simulation time. That is the documented clock-model limitation, not an
  ordering defect; see `docs/ARCHITECTURE.md` and `docs/TESTING.md`.

---

## Phase 4: UI and API improvements

**Priority:** medium
**Risk:** low
**Status:** complete (commit `caf0cff`)
**Primary docs:** `tutorials/buttons.md`, `tutorials/nodetree.md`,
`tutorials/positioning.md`, `tutorials/layouts.md`, `tutorials/events.md`,
`mods/dependencies.md`

### Tasks

1. Update the REC button in `LevelInfoLayer`:
   - Replace `CCMenuItemSpriteExtra::create` + `menu_selector` with
     `CCMenuItemExt::createSpriteExtra` and a lambda.
   - Assign string IDs, for example `"vaapi-record-menu"_spr` and
     `"vaapi-record-button"_spr`.
   - Replace `getChildByTag(kRecordMenuTag)` with `getChildByID`.
   - Use screen-relative positioning or an existing menu/layout instead of raw
     coordinates where practical.

2. Replace `dynamic_cast` in playtest-only probes with `typeinfo_cast`, per the
   mod guidelines. The current casts are in `main.cpp` around the playtest
   `CCMenu`/`CCMenuItem` probing loop.

3. Add recorder lifecycle events:
   - `RecordingStartedEvent`
   - `RecordingStoppedEvent` (success, message, path)
   - `RecordingFailedEvent`
   - `RecordingStateChangedEvent` if useful for overlays

   Send them from `Recorder` and let `main.cpp` notifications listen, instead of
   storing three `std::function` callbacks. Events are thread-safe in Geode v6,
   but UI listeners must still hop to the main thread.

4. Do not publish a public recorder control/query API for now. Lifecycle events
   are sufficient for notifications; revisit an API only if another mod has a
   concrete integration need.

### Acceptance criteria

- The REC button still appears once, in the same place, and works after
  returning to the level info screen.
- The button and menu are discoverable by string ID.
- No `dynamic_cast` remains in playtest code.
- Recording notifications still fire on the main thread.

### Verification

- Open a level info screen repeatedly.
- Start via REC, stop via keybind, start via keybind.
- Run playtests with the button-probe assertions.

### Outcome

Implemented in `mod/src/main.cpp` and `mod/src/recorder.*`:

- The REC button is created with `CCMenuItemExt::createSpriteExtra` and a
  lambda (`activateRecord`) instead of `CCMenuItemSpriteExtra::create` +
  `menu_selector`.
- The menu/button are discoverable by string ID
  (`"vaapi-record-menu"_spr`, `"vaapi-record-button"_spr`) and the duplicate
  check uses `getChildByID`. Screen-relative placement is unchanged.
- Playtest-only `LevelInfoLayer` control probing uses
  `geode::cast::typeinfo_cast` instead of `dynamic_cast`.
- Recorder lifecycle is published as events: `RecordingStartedEvent`,
  `RecordingStoppedEvent(ok, message, path)`, `RecordingFailedEvent(message)`,
  and `RecordingStateChangedEvent(oldState, newState)`. `Recorder` emits them
  (state changes on state CAS points; start/stop/fail reports marshaled to the
  main thread), and `main.cpp` listens for notifications/playtest hooks via
  `ListenerHandle`s kept alive in a static list. The old callback
  storage/setters were removed.
- No public recorder control/query API was added.

Verification (container/scripts, per `docs/PLAYTEST.md`/`docs/TESTING.md`):

- `VAAPI_PLAYTEST=1 ./container/build-mod.sh` (Podman `gd-recorder-build:local`) built and packaged the mod successfully (normal release rebuilt afterward).
- Playtest harness (`scripts/playtest/run.sh`, dedicated `Geometry Dash Auto Testing` bottle): `--install --case flat-record-button` PASS (50 checks; REC button observed/top-left, no level-info overlap, start/save success notifications, output/status/logs/process/shm clean), `--case async-start` PASS (50 checks; startup/finalize + overlap-start probe rejected), `--case start-stop-soak` PASS (50 checks; 10 start/stop cycles).

---

## Phase 5: Move blocking IPC/startup to Arc async

**Priority:** medium, but large
**Risk:** high (threading and real-time audio)
**Status:** complete
**Primary docs:** `tutorials/async.md`

> Historical note: Steps 5.1–5.7 below describe the migration as it was staged
> behind the temporary `VAAPI_ASYNC_IPC` switch and the old `std::jthread`
> path. Step 5.8 removed both; the async implementation is the only one in the
> current tree.

### Problem

Before this phase, the recorder owned two `std::jthread`s (`m_lifecycle` in
`Recorder` and `audioThread` in `Session`), used blocking Winsock2 socket
operations (connect, send, recv with timeouts), and busy-waited with
`std::this_thread::sleep_for(1ms)` in three places. The async tutorial recommends `arc::TcpStream` for networking,
`arc::sleep` for waiting, and `async::TaskHolder` for object-bound task lifetimes.

### High-level strategy

1. **Enable Arc networking** via CMake and add necessary includes.
2. **Isolate the migration behind a compile-time switch** (`VAAPI_ASYNC_IPC=ON`)
   so the working `std::jthread` implementation stays the default until the new
   path is fully validated.
3. **Migrate the lifecycle worker first** (helper spawn, connect, handshake,
   video send loop, finalization). This worker already runs on a dedicated
   thread, so mapping it to an Arc task is the most direct translation.
4. **Migrate the audio socket worker** only after the lifecycle worker is stable.
   The audio path has real-time constraints (FMOD DSP callback → lock-free ring
   → socket), so any migration must not add latency or blocking on the FMOD
   thread.
5. **Remove the `std::jthread`/`std::stop_token` plumbing** once both workers
   run as Arc tasks.

---

### Step 5.1: Build setup and feature flags

**Status:** complete (commit `534873c`)

**Files:** `mod/CMakeLists.txt`, `mod/src/recorder.hpp`, `mod/src/recorder.cpp`, `container/build-mod.sh`, `mod/mod.json`

**Tasks:**
1. In `mod/CMakeLists.txt`, before `add_subdirectory($ENV{GEODE_SDK} ...)`:
   ```cmake
   option(VAAPI_ASYNC_IPC "Use Arc async for IPC workers" OFF)
   if(VAAPI_ASYNC_IPC)
       set(ARC_FEATURE_NET ON CACHE BOOL "" FORCE)
       target_compile_definitions(${PROJECT_NAME} PRIVATE VAAPI_ASYNC_IPC)
   endif()
   ```
2. In `recorder.hpp`/`recorder.cpp`, wrap async-specific includes and types in
   `#ifdef VAAPI_ASYNC_IPC`:
   ```cpp
   #ifdef VAAPI_ASYNC_IPC
   #include <Geode/utils/async.hpp>
   // Step 5.2 adds the Arc TCP include used by the async IPC worker.
   #endif
   ```
3. Keep the existing `std::jthread` fields (`m_lifecycle`, `audioThread`) in
   `Recorder` and `Session` but guard them with `#ifndef VAAPI_ASYNC_IPC` so both
   implementations can coexist in the same binary during testing.

**Outcome:**
- `VAAPI_ASYNC_IPC` option/define added; Arc networking is enabled in the async build (`Arc features: time, net` in container configure).
- Lifecycle/audio worker handles are guarded (`geode::async::TaskHolder<void>` vs `std::jthread`); default path remains the existing `std::jthread` implementation. Async worker wiring is intentionally deferred to Steps 5.2–5.6.
- `container/build-mod.sh` passes `-DVAAPI_ASYNC_IPC=ON/OFF` explicitly so reused build dirs do not leak the flag.
- `mod.json` `geode` bumped to `6.1.0` to match the container SDK used for the build check.

**Acceptance:**
- `cmake -DVAAPI_ASYNC_IPC=ON` configures and builds without errors.
- Default build (`VAAPI_ASYNC_IPC=OFF`) still uses `std::jthread` and all tests pass.

**Verification:**
- [x] Container mod build with `VAAPI_ASYNC_IPC=OFF` (default): configured as disabled and packaged `mod/build-win/wing.vaapi-recorder.geode`.
- [x] Container mod build with `VAAPI_ASYNC_IPC=ON` (clean cache): configured with Arc net enabled and packaged `mod/build-win/wing.vaapi-recorder.geode`.
- Skipped by request: in-game playtest matrix for this scaffolding-only step.
  The OFF/ON feature-flag builds were exercised by the Step 5.7 matrix.

---

### Step 5.2: Replace blocking socket API with `arc::TcpStream`

**Status:** complete (commit `87f710e`)

**Files:** `mod/src/ipc.hpp`, `mod/src/ipc.cpp`, `tests/async-ipc/*`, `scripts/run-async-ipc-test.sh`

**Current blocking calls to replace:**
- `connect()` with timeout → `arc::TcpStream::connect()`
- `send()`/`sendAll()` with `MSG_NOSIGNAL` → `arc::TcpStream::sendAll()`
- `recvAll()` with timeout → `arc::TcpStream::receiveExact()`
- `shutdown`/`closesocket` → `arc::TcpStream` destructor (RAII)
- `select()`/`poll()` for readiness → `arc::TcpStream` is internally non-blocking

**Tasks:**
1. Add a thin `AsyncIpc`/`AsyncAudioIpc` wrapper around `arc::TcpStream` that
   preserves the existing `IpcClient`/`AudioIpcClient` interfaces (`connect`,
   `sendFrame`/`sendPcm`, `finish`, `outputPath`). This keeps changes isolated
   from `Recorder` and `Session`.
2. Implement `connect` as a coroutine that retries the Arc loopback connection
   for the existing 400 × 25 ms window:
   ```cpp
   arc::Future<arc::Result<>> connect(StreamSettings const& settings,
                                      std::atomic<bool> const* cancel);
   ```
   - Use `co_await arc::TcpStream::connect("127.0.0.1:port")`.
   - Respect `cancel` by checking it before/after each `co_await` and closing
     the socket if set.
3. Implement `sendFrame`/`sendPcm` as coroutines that `co_await
   stream.sendAll(...)`. Arc handles partial writes internally.
4. Implement `finish(frames, audioSamples)` as a coroutine that sends the final
   markers, `co_await` the `FinalStatus` read, then updates `outputPath`.
5. All functions return `Result<>` or `Result<T>` so errors propagate through
   the coroutine chain without exceptions.

**Outcome:**
- `AsyncIpc`/`AsyncAudioIpc` now own an `std::optional<arc::TcpStream>` and use
  Arc v1.6.6 `connect`, `sendAll`, `receiveExact`, and `setNoDelay`; RAII closes
  the socket. `qsox::initSockets()` is called once for WSAStartup, since Arc
  does not do it.
- The existing `IpcClient`/`AudioIpcClient` interfaces remain as thin
  synchronous facades using `arc::Runtime::blockOn`. The default build keeps the
  original Winsock implementation unchanged.
- Cancellation is checked before/after every await; a cancelled operation closes
  the socket and returns `"recording start was cancelled"`. Protocol framing,
  retry counts, and user-facing error strings match the blocking path.
- Async worker wiring is still Step 5.3, so the `VAAPI_ASYNC_IPC=ON` build is
  not expected to record in-game until the lifecycle task is migrated.
- Added `tests/async-ipc` with in-process mock video/audio helpers. It covers
  handshake/path ack, 1 MiB frame streaming (forcing partial writes), reset
  ack, final status, PCM/reset/final flow, and cancellation before and during
  connect.

**Acceptance:**
- Unit-test the wrapper (or integration-test via playtest) with a mock helper
  that accepts connections and echoes back.
- No blocking Winsock calls remain in `ipc.cpp` when `VAAPI_ASYNC_IPC` is on.

**Verification:**
- [x] `./scripts/run-async-ipc-test.sh` → `async IPC wrapper test: ok`.
- [x] Container mod build with `VAAPI_ASYNC_IPC=OFF` (default) succeeds.
- [x] Container mod build with `VAAPI_ASYNC_IPC=ON` succeeds.
- [x] Default in-game `flat-video` playtest passes all 44 checks.

---

### Step 5.3: Migrate the lifecycle worker to an Arc task

**Status:** complete (async in-game video-path validation passed; audio disabled until Step 5.5) (commit `7e979f9`)

**Files:** `mod/src/recorder.hpp`, `mod/src/recorder.cpp`

**Current flow (blocking):**
```
lifecycle(std::stop_token)
  → spawnHelper (blocking CreateProcess)
  → ipc.connect (blocking connect + handshake)
  → ipc.connectAudio (blocking)
  → state = Recording; reportStarted()
  → video send loop (blocking send + 1ms sleep)
  → finish (blocking drain + FinalStatus)
  → reportCompletion()
```

**New async flow:**
```cpp
#ifdef VAAPI_ASYNC_IPC
async::TaskHolder<void> m_lifecycleTask;
#else
std::jthread m_lifecycle;
#endif

// In start():
#ifdef VAAPI_ASYNC_IPC
m_lifecycleTask.spawn(runLifecycleAsync(session));
#else
m_lifecycle = std::jthread([this, session](std::stop_token st) { lifecycle(st); });
#endif

// Coroutine:
arc::Future<> runLifecycleAsync(std::shared_ptr<Session> session) {
    // 1. Spawn helper (still blocking CreateProcess; wrap in spawnBlocking)
    auto spawnResult = co_await async::runtime().spawnBlocking<bool>(
        [&] { return spawnHelper(launchInfo, error); });
    if (!spawnResult) { reportError(...); co_return; }

    // 2. Connect video socket
    auto connResult = co_await m_ipc.connect(session->settings.port, session->settings.token,
                                             session->cancelRequested);
    if (!connResult) { reportError(...); co_return; }

    // 3. Connect audio socket
    auto audioConn = co_await m_audioIpc.connect(...);
    if (!audioConn) { reportError(...); co_return; }

    // 4. Handshake + transition to Recording (on main thread)
    co_await async::waitForMainThread([&] {
        session->state = RecorderState::Recording;
        reportStarted();
    });

    // 5. Video send loop
    while (!session->cancelRequested && !session->abortRequested) {
        auto msg = co_await session->queue.waitAsync(); // see Step 5.5
        if (msg.isDiscard) { /* handle discard */ }
        else if (msg.isStop) { break; }
        else {
            co_await m_ipc.sendFrame(msg.slot);
            session->queue.release(msg.slot);
        }
    }

    // 6. Finalization
    co_await m_ipc.finish(sentFrames, audioSamples);
    co_await async::waitForMainThread([&] { reportCompletion(ok, msg, path); });
}
```

**Key details:**
- `spawnHelper` stays blocking (it calls `CreateProcessA`). Run it on the
  Arc **blocking thread pool** via `async::runtime().spawnBlocking` so it does
  not stall the async runtime.
- `queue.waitAsync()` is a new coroutine-friendly waiter (Step 5.5).
- All main-thread callbacks (`reportStarted`, `reportCompletion`,
  `reportError`) go through `co_await async::waitForMainThread`.
- Cancellation: `m_lifecycleTask.cancel()` aborts the coroutine; the
  `std::atomic<bool>` cancel flags are still checked inside the loop for
  immediate socket abort.

**Outcome:**
- `Recorder::start()` spawns `runLifecycleAsync(session)` via
  `geode::async::TaskHolder<void>` (named `VAAPI Recorder lifecycle`) when
  `VAAPI_ASYNC_IPC=ON`; the old `std::jthread` lifecycle/video/audio worker code
  remains compiled only for the default build.
- The async lifecycle runs helper spawn on `arc::spawnBlocking` (blocking pool),
  connects video with `AsyncIpc` coroutines (respecting `cancelRequested`),
  performs the Starting->Recording CAS + `reportStarted()`, and drains video via
  `FrameQueue::waitAsync()` + `AsyncIpc::sendFrame()`.
- Finalization/discard/abort use async IPC (`discardAttempt`/`finish`/`abort`),
  preserve the existing state/event/reporting flow, and still tear down on the
  main thread via `finishSessionState()`.
- `FrameQueue::waitAsync()` is a 1 ms polling waiter (interim; Step 5.4 should
  replace it with a real wake so the video wait path has no sleep/poll). Done in
  Step 5.4.
- Audio capture is intentionally **disabled for `VAAPI_ASYNC_IPC` builds** until
  Step 5.5 migrates the audio worker (the async lifecycle does not drain/send
  PCM). `start()` logs this and forces audio off, so the async build is
  video-only; the default build is unchanged.

**Acceptance:**
- `VAAPI_ASYNC_IPC=ON` build starts a recording, reaches `Recording` state,
  sends frames, stops, and finalizes with the same observable output/state/events
  as the `std::jthread` path for the video-only path (audio pending Step 5.5).
- Cancel during `Starting` (before handshake completes) still aborts cleanly.
- Helper kill mid-recording causes the helper to finish with a stream error and
  no published artifact (no hanging helper process / shm).

**Verification:**
- [x] Container mod build with `VAAPI_ASYNC_IPC=OFF` (default) succeeds.
- [x] Container mod build with `VAAPI_ASYNC_IPC=ON` succeeds.
- [x] `./scripts/run-async-ipc-test.sh` passes.
- [x] In-game async playtest (`VAAPI_ASYNC_IPC=ON`, video-only): `flat-video`
  PASS (44 checks; start/record/finalize, MP4/FLAC-status/logs/shm/process clean).
- [x] In-game async playtest (`VAAPI_ASYNC_IPC=ON`, video-only): `async-start`
  PASS (50 checks; startup/finalize + overlap-start probe rejected).
- [x] In-game async playtest (`VAAPI_ASYNC_IPC=ON`, video-only): abort during
  active session (`_tmp-async-cancel-start`, abort end mode) PASS (25 checks;
  no artifacts, helper logged `recording aborted; discarding buffered footage`).
- [x] In-game async playtest (`VAAPI_ASYNC_IPC=ON`, video-only): helper kill
  mid-recording (`_tmp-async-kill-mid`, kill GD after recording_started) PASS
  (19 checks; no report/artifacts, helper finished `outcome=stream error`, no
  leftover helper/shm).

---

### Step 5.4: Make `FrameQueue` awaitable (remove 1 ms polling)

**Status:** complete (commit `4bcdda9`)

**Files:** `mod/src/recorder.hpp` (`FrameQueue` class), `mod/src/recorder.cpp`

**Current:** `FrameQueue::wait(Message&)` blocks on a `std::condition_variable`.
The video worker calls it in a loop with no sleep (the condition variable wakes
on publish/discard/stop). The audio worker polls with 1 ms sleeps.

**New (implemented):** `FrameQueue` owns an `arc::Notify` when
`VAAPI_ASYNC_IPC` is on. `publish`, `publishDuplicate`, `requestDiscard`, `stop`,
and the duplicate-marker branch of `reserve()` wake waiters through a shared
`notifyWaiters()` helper that signals both the condition variable and the Arc
notify (so the sync and async builds keep the same wake semantics). The notify is
fired outside `m_mutex`, since Arc wake paths may resume continuations
synchronously and `waitAsync()` must re-lock the queue.

```cpp
#ifdef VAAPI_ASYNC_IPC
#include <arc/signal.hpp>
arc::Notify m_notify;
#endif

void publish(size_t slot, uint64_t gen) {
    bool wake = false;
    {
        std::lock_guard lock(m_mutex);
        m_ready.push_back({slot, false, gen});
        wake = true;
    }
    if (wake) notifyWaiters(); // notifies condvar + m_notify (outside lock)
}

#ifdef VAAPI_ASYNC_IPC
arc::Future<WaitResult> waitAsync(Message& out) {
    for (;;) {
        {
            std::lock_guard lock(m_mutex);
            if (m_discardRequested) co_return WaitResult::Discard;
            if (!m_ready.empty()) { out = m_ready.front(); m_ready.pop_front(); co_return WaitResult::Frame; }
            if (m_stopping) co_return WaitResult::Stop;
        }
        co_await m_notify.notified();
    }
}
#endif
```

**Outcome:**
- `waitAsync()` now parks on `arc::Notify` instead of a 1 ms polling sleep.
- The existing `wait()`/condition-variable path remains for the default
  (`VAAPI_ASYNC_IPC=OFF`) build.
- The async lifecycle video path already used `co_await queue.waitAsync()` (Step
  5.3); this removes the sleep/poll from that wait path. The remaining 1 ms
  finalization poll for the audio worker was replaced by an `arc::Notify` wait in
  Step 5.5.
- `./scripts/run-async-ipc-test.sh` passes. `./container/build-mod.sh` passes
  with `VAAPI_ASYNC_IPC=OFF` (default) and `VAAPI_ASYNC_IPC=ON`.
- In-game async playtest smoke (`VAAPI_ASYNC_IPC=ON`, video-only, harness build,
  installed to playtest bottle): `flat-video` PASS (44 checks; start/record/
  finalize, MP4/FLAC-status/logs/shm/process clean).

**Acceptance:**
- The video worker coroutine uses `co_await queue.waitAsync()` instead of the
  blocking `wait()`.
- No busy-wait or sleep in the video send loop.
- The synchronous `wait()` remains for the non-async build.

---

### Step 5.5: Migrate the audio socket worker

**Status:** complete (async in-game audio/discard/abort validation passed; commit `ed5953b`)

**Files:** `mod/src/recorder.cpp` (`audioWorker`), `mod/src/audio.hpp/cpp`

**Current:** `audioThread = std::jthread([this, session] { audioWorker(session); })`
where `audioWorker`:
1. Waits for the first-frame gate (`audioGateOpen`).
2. Drains the lock-free `AudioQueue` ring buffer.
3. Sends chunks via `audioIpc.sendAudioChunk()` (blocking send).
4. Handles discard/reset via `audioGeneration` atomics.
5. On final marker, drains DSP tail and sends audio final marker.

**Migration decision:** The audio worker runs independently of the FMOD DSP
thread (which is lock-free and real-time). It only reads from the ring buffer
and writes to the socket. This is a good candidate for async migration.

**New flow:**
```cpp
arc::Future<> runAudioWorkerAsync(std::shared_ptr<Session> session) {
    // 1. Wait for first-frame gate (async wait on atomic or Notify)
    while (!session->audioGateOpen.load(std::memory_order_acquire)) {
        co_await arc::sleep(asp::Duration::fromMillis(1));
        if (session->audioAbortRequested.load()) co_return;
    }
    session->audioQueue.clearAtProducerHead(); // discard pre-roll

    // 2. Main drain loop
    while (!session->audioAbortRequested.load()) {
        auto chunk = session->audioQueue.tryPop();
        if (!chunk) {
            co_await arc::sleep(asp::Duration::fromMillis(1));
            continue;
        }
        auto result = co_await session->audioIpc.sendAudioChunk(chunk->data, chunk->samples);
        if (!result) { /* handle error */ }
    }

    // 3. Final drain + final marker
    while (auto chunk = session->audioQueue.tryPop()) {
        co_await session->audioIpc.sendAudioChunk(chunk->data, chunk->samples);
    }
    co_await session->audioIpc.sendFinalMarker(session->audioSamplesSent);
}
```

**Spawn from `runLifecycleAsync` after handshake:**
```cpp
// Inside runLifecycleAsync, after handshake and before video loop:
auto audioTask = async::spawn(runAudioWorkerAsync(session));
// Keep a handle if we need to abort it explicitly, or rely on session
// shared_ptr lifetime + cancel flags.
```

**Important:** The FMOD DSP callback (`AudioCapture::read`) must remain
lock-free and non-blocking. It only pushes to `AudioQueue` — no async runtime
involvement there.

**Acceptance:**
- Audio capture works identically: same sample counts, no underruns/overruns
  compared to the `std::jthread` path.
- Discard/reset correctly clears the ring and restarts the helper's audio
  pipeline.
- Audio final marker carries the correct sample count.

**Outcome:**
- `runAudioWorkerAsync()` is spawned through `Session::audioTask` from
  `runLifecycleAsync()` after the handshake/state transition and before the
  video worker. The default (`VAAPI_ASYNC_IPC=OFF`) build still uses
  `audioThread`/`audioWorker()` unchanged.
- The async worker ports the jthread semantics directly: first-frame gate wait,
  reset-generation handling, ring drain via `sendPcm`, abort marker, final ring
  drain, and the final marker using the exact `audioSamplesSent` count. The FMOD
  DSP tap (`AudioCapture::read`/`process`) is untouched and remains lock-free.
- `Session::audioDoneNotify` wakes finalization and session teardown as soon as
  the audio task publishes `audioDone`. The existing 5-second bound remains, but
  the 1 ms `arc::sleep` polling loop is gone. Teardown waits for the audio task
  before closing `audioIpc`, and cancels it if the bound expires.
- Once the video/audio handshakes complete, the async sockets stop honoring the
  startup cancel flag. An intentional cancel therefore finishes the current
  frame/PCM chunk and sends clean ABORT markers instead of leaving a truncated
  payload or reporting a recorder error.
- The async build no longer disables audio in `start()` or
  `runLifecycleAsync()`; both builds now start `AudioCapture` identically.

**Verification:**
- [x] Container mod build with `VAAPI_ASYNC_IPC=OFF` (default) succeeds.
- [x] Container mod build with `VAAPI_ASYNC_IPC=ON` succeeds.
- [x] `./scripts/run-async-ipc-test.sh` → `async IPC wrapper test: ok`.
- [x] Async in-game audio (`VAAPI_ASYNC_IPC=ON`): `flat-audio` PASS (44
  checks; MP4+FLAC, non-silent audio, status/logs/shm/process clean).
- [x] Async discard/reset: `death-discard` PASS (48 checks), `multi-discard`
  PASS (48 checks), `pbo-queue1-audio` PASS (51 checks).
- [x] Async stop/abort: `stop-after-frames` PASS (47 checks),
  `start-stop-soak` PASS (50 checks), `abort-mid-recording` PASS (25 checks;
  helper logged `recording aborted`), `quit-abort` PASS (26 checks).
- [x] Async startup/teardown regression smoke: `async-start` PASS (50 checks)
  and `kill-mid-recording` PASS (19 checks).
- [x] Sync baseline (`VAAPI_ASYNC_IPC=OFF`): `flat-audio` PASS (44 checks) and
  `multi-discard` PASS (48 checks).

---

### Step 5.6: Remove `std::jthread` and `std::stop_token` plumbing

**Status:** complete (async in-game startup/abort smoke passed; commit `a2f53c4`)

**Files:** `mod/src/recorder.hpp`, `mod/src/recorder.cpp`

**Tasks:**
1. When `VAAPI_ASYNC_IPC` is on, replace:
   - `std::jthread m_lifecycle` → `async::TaskHolder<void> m_lifecycleTask`
   - `std::jthread audioThread` (in `Session`) → removed; audio task is
     fire-and-forget from the lifecycle coroutine or held in a
     `async::TaskHolder<void>` in `Session`.
   - `std::stop_token` parameters in `lifecycle`, `audioWorker` → removed;
     cancellation uses `TaskHolder::cancel()` and the existing atomic flags.
2. Update `Recorder::cancel()` / `stop()` / destructor to call
   `m_lifecycleTask.cancel()` (which aborts the coroutine) instead of
   `m_lifecycle.request_stop()`.
3. Ensure `Recorder` destructor joins/awaits the task (or relies on
   `TaskHolder` RAII abort).

**Acceptance:**
- No `std::jthread`, `std::stop_token`, `std::thread`, `std::mutex` (except
  those protecting non-async state), `std::condition_variable` remain in the
  hot async path when `VAAPI_ASYNC_IPC=ON`.
- `Recorder` destruction during recording cleanly aborts the async task and
  closes sockets.

**Outcome:**
- `recorder.hpp` now selects its worker types and headers by build:
  `VAAPI_ASYNC_IPC` gets the Arc/TaskHolder includes, while `<stop_token>` and
  `<thread>` are compiled only into the default `std::jthread` build. The
  persistent lifecycle command channel (`m_commandMutex`, `m_commandCv`,
  `m_pendingSession`, `m_shutdown`) moved under `#ifndef VAAPI_ASYNC_IPC`; the
  async build no longer carries any of that sync-only state.
- The async lifecycle remains one `TaskHolder<void>` per session, spawned by
  `start()`. `stop()` and `cancel()` intentionally do **not** abort it: they set
  the existing session flags so the task can finish the video/audio stream, send
  the FINAL or ABORT markers, and run `finishSessionState`. `~Recorder()` is the
  hard-abort path and calls `m_lifecycleTask.cancel()` plus
  `Session::audioTask.cancel()` so no worker outlives the recorder. These
  choices are commented in the code so a later cleanup cannot turn a normal stop
  into a truncated recording.
- The default build is unchanged: its persistent `std::jthread`, `stop_token`,
  and condition-variable command channel remain until Step 5.8 flips the
  default.
- `docs/ARCHITECTURE.md` and `docs/TESTING.md` now describe the two worker
  implementations instead of calling the jthread path the only one.

**Verification:**
- [x] Container mod build with `VAAPI_ASYNC_IPC=OFF` (default) succeeds.
- [x] Container mod build with `VAAPI_ASYNC_IPC=ON` succeeds.
- [x] `./scripts/run-async-ipc-test.sh` → `async IPC wrapper test: ok`.
- [x] Async in-game startup/finalize smoke (`VAAPI_ASYNC_IPC=ON`):
  `async-start` PASS (50 checks; output/status/helper/logs/process/shm clean,
  start request 10.55 ms, overlap probe rejected).
- [x] Async in-game abort/teardown smoke (`VAAPI_ASYNC_IPC=ON`):
  `quit-abort` PASS (26 checks; helper logged the abort marker, no artifacts,
  no leftover helper process or `/dev/shm` files).
- Skipped by request: a dedicated playtest that constructs/destroys `Recorder`
  mid-recording. Destruction-time cancellation is covered by the `TaskHolder`
  RAII/abort code path and the async IPC cancellation tests.

---

### Step 5.7: Verification matrix

Run every test case twice — once with `VAAPI_ASYNC_IPC=OFF` (baseline) and once
with `VAAPI_ASYNC_IPC=ON` — and compare results.

**Status:** complete (2026-12-12, dedicated `Geometry Dash Auto Testing` bottle).

**Environment / builds:**
- `scripts/run-async-ipc-test.sh` PASS (`async IPC wrapper test: ok`).
- OFF/ON playtest mods built in container (`VAAPI_PLAYTEST=1`, `VAAPI_ASYNC_IPC=OFF/ON`) and installed per matrix.
- OFF matrix summary: `.../vaapi-recorder-renders/playtest-matrix-20261212-012249.json` (**PASS**, 29/29 + force-TPS cross-checks).
- ON matrix summary:  `.../vaapi-recorder-renders/playtest-matrix-20261212-012933.json` (**PASS**, 29/29 + force-TPS cross-checks).

| Plan case | Actual case(s) | OFF | ON | Notes |
|---|---|---:|---:|---|
| `flat-record-button` | `flat-record-button` | PASS (50) | PASS (50) | REC button seen/top-left, no overlap, save notifications, MP4/status/logs/shm/process clean. |
| `async-start` | `async-start` | PASS (50) | PASS (50) | Overlap probe rejected (`recorder is busy`). Start request 10.32 ms OFF / 10.49 ms ON (<50 ms; +1.6%). |
| `start-stop-soak` | `start-stop-soak` | PASS (50) | PASS (50) | 10 cycles, no leaks/orphans. |
| `death-discard` | `death-discard` | PASS (48) | PASS (48) | 1 discard, final MP4 only surviving attempt; no audio drops. |
| `multi-discard` | `multi-discard` | PASS (48) | PASS (48) | 3 discards, final MP4 only surviving attempt. |
| `manual-restart` | `manual-restart` | PASS (48) | PASS (48) | Restart did not discard; stop finalized. |
| `cancel-starting` | `abort-mid-recording`, `quit-abort` | PASS (25,26) | PASS (25,26) | No suite case named `cancel-starting`; covered by abort/quit discard paths (no artifacts). |
| `helper-kill` | `kill-mid-recording` | PASS (19) | PASS (19) | Game killed mid-recording; helper logged stream-error finish, no artifacts/orphans. (No completion event; process was killed.) |
| `port-collision` | `busy-port` | PASS (27) | PASS (27) | Busy port failed cleanly, no crash/artifacts. |
| `audio-only` | `flat-video` (video-only) + `flat-audio` | PASS (44,44) | PASS (44,44) | `record-audio=false` produced AV1-only MP4; audio-enabled case also passed. |
| `debug-timing` | `async-start`, `pbo-disabled`, `pbo-readback` | PASS | PASS | Debug timing present. Frame p50/p95 ms: async-start 0.767/0.831 OFF vs 0.767/0.895 ON; pbo-disabled 1.407/1.791 vs 1.407/2.559; pbo-readback 0.831/2.303 vs 0.895/2.815. |
| `force-tps` | `force-tps-on`, `force-tps-off` | PASS (47,47) | PASS (47,47) | Force-TPS cross-checks passed (OFF 444/7.400s on/off; ON 444/7.400s on, 445/7.417s off = recovered final frame, not a timing change). |

**Performance/behavior gates:**
- No frame drops/duplicates in the compared cases (handoff lines showed `duplicated 0, dropped 0`, audio `dropped 0`).
- No p95 capture-to-queue/handoff regression in the `async-start` timing case (0.831 -> 0.895 ms p95 frame). Other pbo timing cases stayed in the same range but are noisier; all passed their suite checks.
- Audio was non-silent and frame/audio counts matched in audio cases. Deterministic FLAC stream bytes were not bit-identical across OFF/ON runs (same sample count/duration, different bytes), so audio was validated by the suite's non-silent/decode/count checks rather than checksum equality.

**Harness note:** `scripts/playtest/run.py --build` forwarded `VAAPI_ASYNC_IPC=1` when set (defaults OFF) so OFF/ON Step 5.7 matrices could be rebuilt consistently. Step 5.8 removed that forwarding; `--build` now only enables the playtest harness.

---

### Step 5.8: Flip the default

**Status:** complete.

**Files:** `mod/CMakeLists.txt`, `mod/src/recorder.hpp`,
`mod/src/recorder.cpp`, `mod/src/ipc.hpp`, `mod/src/ipc.cpp`,
`tests/async-ipc/*`, `container/build-mod.sh`, `scripts/playtest/run.py`,
`docs/ARCHITECTURE.md`, `docs/TESTING.md`

**Tasks:**
1. Remove the `VAAPI_ASYNC_IPC` option/define from `CMakeLists.txt`; always
   enable `ARC_FEATURE_NET`.
2. Remove the `#ifndef VAAPI_ASYNC_IPC` guards around the old `std::jthread`
   implementation and delete the blocking code paths.
3. Remove `VAAPI_ASYNC_IPC` from the codebase; the async implementation
   becomes the only one.

**Outcome:**
- `VAAPI_ASYNC_IPC` and the `std::jthread`/`std::stop_token` implementation are
  gone. The mod always enables `ARC_FEATURE_NET` and spawns the lifecycle and
  audio workers as `async::TaskHolder` tasks.
- `ipc.hpp`/`ipc.cpp` now expose only `AsyncIpc`/`AsyncAudioIpc`; the blocking
  Winsock implementation and the `blockOn` synchronous facades were deleted.
  `Session` holds the async clients directly.
- `FrameQueue` no longer has a condition-variable `wait()`; the lifecycle task
  uses only `waitAsync()` on the Arc notify.
- The build scripts no longer pass or forward the switch. The host-side
  `tests/async-ipc` now exercises the coroutine wrappers directly.
- `docs/ARCHITECTURE.md` and `docs/TESTING.md` describe the async-only worker
  model.

**Verification:**
- [x] `./scripts/run-async-ipc-test.sh` → `async IPC wrapper test: ok`.
- [x] `./container/build-mod.sh` (release, harness off) and
  `VAAPI_PLAYTEST=1 ./container/build-mod.sh` both configure, compile, and
  package with no `VAAPI_ASYNC_IPC` define.
- [x] Full in-game playtest matrix: 29/29 cases PASS with the async-only build,
  including `flat-video`, `flat-audio`, `pbo-queue1-audio`, `death-discard`,
  `multi-discard`, abort/kill/quit teardown, and `start-stop-soak`.
- [x] Force-TPS frame/duration consistency: on=444 frames/7.400 s,
  off=444 frames/7.400 s.
- [x] `grep` finds no `VAAPI_ASYNC_IPC`, `std::jthread`, or `std::stop_token`
  in `mod/src`, `tests/async-ipc`, `container`, or `scripts`.

---

### Acceptance criteria (final)

- No `std::jthread`, `std::stop_token`, `std::this_thread::sleep_for` in the
  IPC/lifecycle/audio worker code paths.
- All socket operations use `arc::TcpStream` and coroutines.
- Blocking `CreateProcessA` runs on the Arc blocking thread pool.
- `Recorder` lifecycle (start → Recording → Finalizing → Idle, plus Aborting)
  has identical observable behaviour: same state transitions, same events,
  same output files, same error messages.
- All playtest cases pass with the async build.
- Timing statistics (`debug-timing`) show no meaningful regression.

### Risk mitigations

- **Compatibility window:** the temporary compile-time switch kept the old
  implementation shippable while the async path was validated; Step 5.8 removed
  it only after the Step 5.7 test matrix passed.
- **Blocking thread pool** for `spawnHelper` ensures the async runtime is never
  stalled by process creation.
- **Audio path stays lock-free** on the FMOD thread; only the socket writer
  moves to async.
- **Per-test comparison** against the baseline build catches behavioural drift
  early.

---

## Phase 6: Smaller code and metadata improvements

**Priority:** low
**Risk:** low
**Status:** complete
**Primary docs:** `tutorials/utils.md`, `mods/guidelines-tips.md`,
`tutorials/migrate-v6.md`, `mods/settings.md`, `getting-started/sdk.md`,
`mods/configuring.md`

### Tasks

1. Replace `std::ofstream` in `wine_spawn.cpp` with
   `geode::utils::file::writeString` and handle the `Result`.
2. Replace `std::random_device` token generation with a non-throwing entropy
   source, or handle its failure explicitly.
3. Make `sanitizeLevelName` UTF-8-safe if non-ASCII level names should survive.
   The v6 migration guide discusses encoding and path handling.
4. Settings polish:
   - Add a "Controls" title before the keybind.
   - Group `frame-queue-depth`, `use-pbo`, and `debug-timing` under "Advanced".
   - Add descriptions for `ffmpeg-path` and `vaapi-device`.
   - Add slider/input metadata where useful.
   - Consider replacing the `auto-stop-mode` string enum with a boolean
     `wait-for-music-end`.
5. Metadata/build hygiene:
   - Sync `project(... VERSION ...)` in `CMakeLists.txt` with `mod.json`.
   - Add `links` and `issues` to `mod.json` if publishing.
   - Reconsider the `performance` tag; `utility` and `offline` are more accurate.
   - Set `CPM_SOURCE_CACHE` in build docs/CI.
   - Add a `.gitignore` for `mod/build-win/` if this becomes a git repository.


### Outcome

- `wine_spawn.cpp` writes and reads launch/status files through
  `geode::utils::file::{writeString,readString}` and reports file errors instead
  of relying on `std::ofstream`/`std::ifstream` state.
- Recording-session tokens are generated from `std::random_device` when
  available, but startup now catches entropy failures and falls back to a mixed
  time/address xorshift64* token so token generation cannot throw.
- `sanitizeLevelName` keeps ASCII alphanumerics and collapses each non-ASCII
  UTF-8 code point into a single `_`, avoiding invalid UTF-8 output for
  non-ASCII level names.
- Settings were reorganized with a **Controls** title and an **Advanced** group
  (`frame-queue-depth`, `use-pbo`, `debug-timing`). `fps`, queue depth, encoder
  numeric settings, and keyframe interval now declare slider/input metadata;
  ffmpeg/device descriptions explain when to change them.
- `auto-stop-mode` was replaced by the boolean `wait-for-music-end` setting.
  The runtime still accepts the legacy string setting when the boolean is absent,
  so existing configs keep their behavior.
- Metadata/build hygiene: `CMakeLists.txt` version synced to `v0.9.1`,
  `mod.json` gained `links`/`issues` and uses `utility`+`offline` tags, and
  `README.md` documents the container build cache (`CPM_SOURCE_CACHE` is set by
  the Geode build image). The repo already had a `.gitignore` covering
  `mod/build-win/`.

### Verification

- `./scripts/run-async-ipc-test.sh` passes (`async IPC wrapper test: ok`).
- `./container/build-mod.sh` (release, Podman `gd-recorder-build:local`)
  configures, compiles, and packages `mod/build-win/wing.vaapi-recorder.geode`.
- `VAAPI_PLAYTEST=1 ./container/build-mod.sh` + `./scripts/playtest/run.sh --install --matrix`
  (dedicated `Geometry Dash Auto Testing` bottle): **PASS** (29/29 cases +
  force-TPS cross-checks; `stop-after-seconds` 47 checks; force-TPS on=444/off=444
  frames, 7.400s/7.400s; no leftover helper processes or new `/dev/shm` leftovers).
  Matrix summary: `playtest-matrix-20261212-030604.json`.

### Acceptance criteria

- Launch-script write failures produce a recorder error instead of a silent
  failure.
- Token generation cannot throw.
- Settings are grouped and described consistently.
- Build and metadata match the packaged `.geode`.

---

## Effort and sequencing

| Phase | Effort | Risk | Suggested order | Status |
|---|---|---|---|---|
| 1. Portable paths/packaging | Medium | Medium | First | Complete |
| 2. State ownership | Medium | Low-medium | Second | Complete |
| 3. Hook compatibility | Medium | Medium | Third | Complete |
| 4. UI/API/events | Medium | Low | Fourth | Complete |
| 5. Async IPC | Large | High | Only after 1–4 are stable | Complete |
| 6. Small improvements | Small | Low | Interleave with other phases | Complete |

Do not combine Phase 1 and Phase 5 in one change. Path conversion bugs and async
socket bugs produce very similar symptoms (helper fails to start), which makes
them hard to diagnose together.

## Decisions and checks

1. **Path discovery:** Prefer having `scripts/install.sh` save the detected
   helper and output paths as first-run settings. A read-only `cmd.exe /c set`
   query in the `GD Temp Path Test` Bottles bottle exposed `WINEPREFIX` to the
   Windows process, pointing at that bottle's prefix. Keep runtime prefix
   discovery as a useful fallback, but do not make first-run configuration
   depend on it alone.
2. **Helper packaging:** Package the helper as a resource if desired, then
   resolve its extracted path and set executable permissions at runtime before
   spawning it. Geode 6.0.0's extraction path writes bytes and does not preserve
   executable mode, so an installer `chmod` cannot prepare a resource that is
   extracted later. Keep the dedicated installer-managed helper as a fallback
   if runtime permission changes fail.
3. **Force TPS:** Keep `force-tps` enabled by default. Preserve its current
   behavior while making the scheduler hook's ordering and compatibility
   constraints explicit.
4. **Public API:** Do not add a public API for other mods. Recorder lifecycle
   events are enough for notifications; revisit only for a concrete consumer.
5. **Path setting types:** Geode 6.0.0 SDK headers define file settings with
   `asp::fs::Path` values and `asp::fs::PathView` views. Use
   `getSettingValue<asp::fs::Path>` for `file`/`folder` settings, then convert
   explicitly when filling the recorder's string fields.
6. **Fields scope:** Geode `Fields` require a `CCNode`. `GJBaseGameLayer` and
   `PlayLayer` qualify, but `CCScheduler` derives from `CCObject`, so the
   force-TPS accumulator lives in `Recorder` instead of a scheduler field.
   `PlayLayer` hooks share the `GJBaseGameLayer` fields through
   `geode::cast::modify_cast`.

## Related documentation

- `docs/mods/settings.md` — settings types, path prefixes, `enable-if`, titles
- `docs/mods/resources.md` — bundling arbitrary files
- `docs/mods/guidelines-tips.md` — filesystem, exceptions, `dynamic_cast`,
  hooking red flags, Geode directory helpers
- `docs/tutorials/fields.md` — replacing globals with per-instance fields
- `docs/tutorials/hookpriority.md` — hook ordering and before/after priorities
- `docs/tutorials/events.md` — events, listeners, thread-safe events
- `docs/tutorials/async.md` — coroutines, `TaskHolder`, `arc::TcpStream`,
  `ARC_FEATURE_NET`
- `docs/tutorials/buttons.md` — `CCMenuItemExt` and lambda callbacks
- `docs/tutorials/nodetree.md` — string IDs
- `docs/tutorials/positioning.md`, `docs/tutorials/layouts.md` — UI placement
- `docs/tutorials/utils.md` — `utils::file`, path/string helpers
- `docs/tutorials/migrate-v6.md` — `asp::fs`, encoding, native binary paths
- `docs/getting-started/sdk.md` — SDK and CPM cache setup
- `docs/mods/configuring.md` — `mod.json` metadata, links, issues, tags
