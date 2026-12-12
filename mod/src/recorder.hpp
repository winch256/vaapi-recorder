#pragma once

#include <Geode/Geode.hpp>
#include <Geode/loader/Event.hpp>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#ifdef VAAPI_ASYNC_IPC
#include <Geode/utils/async.hpp>
#include <arc/sync/Notify.hpp>
#include <arc/runtime/Runtime.hpp>
#else
// Sync lifecycle/audio workers only. The async build uses Arc tasks and never
// includes or instantiates any std::jthread/stop_token plumbing.
#include <stop_token>
#include <thread>
#endif

#include "audio.hpp"
#include "ipc.hpp"
#include "wine_spawn.hpp"

namespace vaapi_recorder {

enum class RecorderState {
    Idle,
    Starting,
    Recording,
    Finalizing,
    Aborting,
};

struct RecordingStartedEvent : geode::Event<RecordingStartedEvent, bool()> {};

struct RecordingStoppedEvent
    : geode::Event<RecordingStoppedEvent, bool(bool ok, std::string message, std::string path)> {};

struct RecordingFailedEvent : geode::Event<RecordingFailedEvent, bool(std::string message)> {};

struct RecordingStateChangedEvent
    : geode::Event<RecordingStateChangedEvent, bool(RecorderState oldState, RecorderState newState)> {};

struct RecorderSettings : StreamSettings {
    std::string helperPath;
    /// Installer-managed helper to try if the bundled resource helper cannot be
    /// made executable. Empty when no fallback was found.
    std::string helperFallbackPath;
    std::string ffmpegPath;
    std::string device;
    /// Optional helper-side session log. Empty leaves the normal installs
    /// untouched; the playtest harness points this at the result directory.
    std::string sessionLog;
    /// Populated by buildRecorderSettings when a path setting cannot be
    /// converted. Recorder::start turns it into a user-facing notification.
    std::string pathError;
    uint32_t queueDepth = 3;
    bool audioEnabled = true;
    bool debugTiming = false;
    // Opt-out for the asynchronous pixel-pack-buffer readback path. When false
    // (or when PBO setup fails) capture falls back to synchronous glReadPixels.
    bool usePbo = true;
    // Cached with the session so per-frame hooks never query Mod settings.
    double endscreenSeconds = 3.4;
    bool autoStopOnMusic = false;
    bool forceTps = false;
    bool hidePreview = false;
};

/// Bounded single-producer/single-consumer frame handoff.
///
/// The game thread reserves a writable slot, fills it with glReadPixels, then
/// publishes it. The IPC worker owns every published slot until it has been
/// sent. If no slot is free, the producer enqueues a cheap duplicate marker
/// instead of blocking, so a slow socket cannot stall the game thread.
class FrameQueue {
public:
    static constexpr size_t kDuplicate = std::numeric_limits<size_t>::max();

    enum class WaitResult { Frame, Discard, Stop };

    struct Message {
        size_t slot = kDuplicate;
        bool duplicate = false;
        uint64_t generation = 0;
    };

    FrameQueue() = default;

    void reset(size_t depth, size_t frameSize);
    void stop();

    /// Reserves a writable slot. Returns false after stop(). When full,
    /// sets slot to kDuplicate after queueing a duplicate marker.
    bool reserve(size_t& slot, uint64_t& generation);
    void publish(size_t slot, uint64_t generation);
    /// Queues a duplicate marker directly. Used by the PBO path when the oldest
    /// readback has not completed and the last published frame should be resent.
    void publishDuplicate();
    void release(size_t slot);

    WaitResult wait(Message& out);
#ifdef VAAPI_ASYNC_IPC
    /// Async waiter for the Arc runtime. Parks on a Notify so publish/discard/stop
    /// wake the lifecycle task immediately, with no polling sleep.
    arc::Future<WaitResult> waitAsync(Message& out);
#endif
    bool consumeDiscard();
    /// Invalidates queued frames and frees their slots for the next attempt.
    void requestDiscard();

    uint8_t* data(size_t slot);
    /// Keeps the just-sent frame in a dedicated buffer, freeing its ring slot.
    void rememberFrame(size_t slot);
    bool hasLastFrame();
    uint8_t* lastFrameData();
    size_t size() const { return m_frameSize; }
    uint64_t generation() const { return m_generation.load(std::memory_order_acquire); }

private:
    void clearLocked();
    void notifyWaiters();

    std::vector<std::vector<uint8_t>> m_slots;
    std::vector<size_t> m_free;
    std::deque<Message> m_ready;
    std::vector<uint8_t> m_lastFrame;
    bool m_hasLastFrame = false;
    std::mutex m_mutex;
    std::condition_variable m_notEmpty;
#ifdef VAAPI_ASYNC_IPC
    // Wakes waitAsync() without holding m_mutex. The coroutine rechecks the
    // queue under the lock after every wake.
    arc::Notify m_notify;
#endif
    std::atomic<bool> m_discardRequested{false};
    std::atomic<uint64_t> m_generation{0};
    size_t m_frameSize = 0;
    bool m_stopping = false;
};

class Recorder {
public:
    class RenderTexture;

    static Recorder& get();

    Recorder();
    ~Recorder();

    /// Requests a recording. Returns immediately; the helper is spawned and the
    /// sockets are connected on the owned lifecycle thread. Lifecycle events are
    /// posted on the main thread when the session starts, fails, or completes.
    bool start(RecorderSettings settings, std::string& error);
    /// Finalizes and publishes the video. Returns false unless Recording.
    bool stop();
    /// Ends the session and makes the helper discard all footage. Returns false
    /// once finalization has begun. Works during Starting as well as Recording.
    bool cancel();
    bool isRecording() const { return state() == RecorderState::Recording; }
    bool isBusy() const { return state() != RecorderState::Idle; }
    RecorderState state() const;

    /// True only while `captureFrame` is inside its FBO render. Used by the
    /// visit hooks to let shader layers flip for the capture render without
    /// affecting the on-screen preview. Main thread only.
    bool isCapturing() const;

    /// Deferred start requested from the level info screen. The flag is cleared
    /// by the first hook that can resolve PlayLayer::get() (or by the level
    /// info back button). Main thread only.
    bool hasPendingRecording() const;
    void requestPendingRecording();
    void clearPendingRecording();

    /// Death/respawn discard state shared by the player, PlayLayer, and
    /// GJBaseGameLayer hooks. Marking is a no-op unless a session is actually
    /// recording. Main thread only.
    void markPlayerDied();
    /// Returns true when a death should discard the current attempt and clears
    /// the flag in all cases.
    bool consumeRespawnDiscard();
    void clearPlayerDied();

    /// Remaining real time to burn when force-tps is active. `CCScheduler` is a
    /// CCObject rather than a CCNode, so Geode `Fields` cannot be attached to
    /// it; the singleton scheduler's accumulator lives with the session state.
    /// Main thread only.
    double forceTpsAccumulator() const;
    void setForceTpsAccumulator(double value);

    /// Discards frames already queued but keeps recording for the next attempt.
    void discardFrames();
    /// Captures one frame into the session and sets `isCapturing()` for the
    /// duration of the FBO render, including all early-return paths.
    void captureFrame(cocos2d::CCNode* node);
    // Immutable per-session snapshot read by the frame hooks. Return safe
    // defaults when no session exists.
    uint32_t fps() const;
    double endscreenSeconds() const;
    bool autoStopOnMusic() const;
    bool forceTps() const;
    bool hidePreview() const;

private:
    struct Session;

#ifdef VAAPI_ASYNC_IPC
    arc::Future<> runLifecycleAsync(std::shared_ptr<Session> session);
    arc::Future<> runVideoWorkerAsync(std::shared_ptr<Session> session);
    arc::Future<> runAudioWorkerAsync(std::shared_ptr<Session> session);
    /// Waits for the audio task to publish its final sample count. The bound
    /// keeps a wedged audio socket from holding the session open forever.
    arc::Future<bool> waitForAudioDoneAsync(std::shared_ptr<Session> session);
    arc::Future<> finalizeAndReportAsync(std::shared_ptr<Session> session, uint32_t sentFrames);
    void finishSessionStateAsync(std::shared_ptr<Session> session);
#else
    void lifecycle(std::stop_token stopToken);
    void runSession(std::shared_ptr<Session> session);
    void runVideoWorker(std::shared_ptr<Session> session);
    void audioWorker(std::shared_ptr<Session> session);
#endif
    void finishSessionState(std::shared_ptr<Session> const& session);
    void teardownCapture(bool flushPending);
    void flushPendingFrames();
    void reportError(std::string const& error);
    void reportCompletion(bool ok, std::string message, std::string path);
    void reportStarted();
    void logFrameStats(Session const& session, uint32_t sent) const;

    std::unique_ptr<RenderTexture> m_renderTexture;
    std::shared_ptr<Session> m_session;
#ifdef VAAPI_ASYNC_IPC
    // One task per session, spawned by start(). shutdown uses TaskHolder's
    // abort; stop()/cancel() use the session flags so the task can still send
    // the FINAL/ABORT markers and finish session state before exiting.
    geode::async::TaskHolder<void> m_lifecycleTask;
#else
    std::jthread m_lifecycle;
    // Command channel for the persistent sync lifecycle thread.
    std::mutex m_commandMutex;
    std::condition_variable m_commandCv;
    std::shared_ptr<Session> m_pendingSession;
    bool m_shutdown = false;
#endif
    std::atomic<RecorderState> m_state{RecorderState::Idle};
    // Main-thread hook state. None of these are touched by the workers.
    bool m_capturing = false;
    bool m_pendingRecord = false;
    bool m_diedWhileRecording = false;
    double m_forceTpsAccumulator = 0.0;
    cocos2d::CCDirectorDelegate* m_oldProjectionDelegate = nullptr;
    cocos2d::CCDirectorDelegate* m_newProjectionDelegate = nullptr;
};

} // namespace vaapi_recorder
