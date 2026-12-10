# Docs-Driven Improvement Plan

Status: Phases 1–4 complete; Phases 5–6 proposed.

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
- [ ] Non-ASCII output path (not exercised).

---

## Phase 2: Move capture state into `Fields` and `Recorder`

**Priority:** high
**Risk:** low-medium
**Status:** complete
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
**Status:** complete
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
**Status:** complete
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
**Primary docs:** `tutorials/async.md`

### Problem

The recorder owns two `std::jthread`s, uses blocking socket operations, and polls
with `std::this_thread::sleep_for(1ms)`. The async tutorial recommends
`arc::TcpStream` for networking, `arc::sleep` for waiting, and
`async::TaskHolder` for object-bound task lifetimes.

### Tasks

1. Enable the required Arc features in `mod/CMakeLists.txt` before
   `add_subdirectory($ENV{GEODE_SDK} ...)`:

   ```cmake
   set(ARC_FEATURE_NET ON CACHE BOOL "" FORCE)
   ```

2. Replace the lifecycle `std::jthread` with an `async::TaskHolder<void>` and an
   `arc::Future<>` coroutine that:
   - spawns the helper,
   - connects both sockets with `arc::TcpStream`,
   - performs the handshake,
   - runs the video send/finalize loop.

3. Replace 1 ms polling sleeps with `arc::sleep` or socket readiness waits.

4. Decide the audio worker separately. The FMOD DSP producer is real-time and
   lock-free, so keep that path as-is. The audio socket worker may move to async
   only if notification/synchronization can avoid blocking the FMOD thread.

5. Remove `std::stop_token` plumbing that is replaced by
   `TaskHolder::cancel()`/`abort()`, but keep the existing cancel/abort
   semantics.

6. Keep the current state machine and callbacks/events unchanged until the async
   version passes the same tests.

### Acceptance criteria

- No raw `std::jthread` remains in the lifecycle/video path.
- Cancel during `Starting` still interrupts connect retries promptly.
- Finalization still waits for both streams and reports the final path.
- Audio continuity is unchanged.
- No blocking call runs on an Arc runtime thread.

### Verification

- Full recording with audio.
- Cancel during helper startup.
- Kill the helper mid-recording.
- Port collision and connect timeout.
- Run timing statistics with `debug-timing` enabled and compare p50/p95 values.

This phase should be developed behind a branch or compile-time switch if
possible, because it is the highest-risk change in the plan.

---

## Phase 6: Smaller code and metadata improvements

**Priority:** low
**Risk:** low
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
| 5. Async IPC | Large | High | Only after 1–4 are stable | Proposed |
| 6. Small improvements | Small | Low | Interleave with other phases | Proposed |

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
