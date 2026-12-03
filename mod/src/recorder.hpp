#pragma once

#include <Geode/Geode.hpp>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "audio.hpp"
#include "ipc.hpp"
#include "wine_spawn.hpp"

namespace vaapi_recorder {

struct RecorderSettings : StreamSettings {
    std::string helperPath;
    std::string ffmpegPath;
    std::string device;
    uint32_t queueDepth = 3;
    bool audioEnabled = true;
    bool debugTiming = false;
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
    void release(size_t slot);

    WaitResult wait(Message& out);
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

    std::vector<std::vector<uint8_t>> m_slots;
    std::vector<size_t> m_free;
    std::deque<Message> m_ready;
    std::vector<uint8_t> m_lastFrame;
    bool m_hasLastFrame = false;
    std::mutex m_mutex;
    std::condition_variable m_notEmpty;
    std::atomic<bool> m_discardRequested{false};
    std::atomic<uint64_t> m_generation{0};
    size_t m_frameSize = 0;
    bool m_stopping = false;
};

class Recorder {
public:
    class RenderTexture;

    /// ok, user-facing message, final output path (after _N renaming).
    using CompletionCallback =
        std::function<void(bool ok, std::string const& message, std::string const& path)>;

    static Recorder& get();

    Recorder();
    ~Recorder();

    bool start(RecorderSettings settings, std::string& error);
    /// Finalizes and publishes the video.
    void stop();
    /// Ends the session and makes the helper discard all footage.
    void cancel();
    bool isRecording() const { return m_recording.load(std::memory_order_acquire); }
    /// Discards frames already queued but keeps recording for the next attempt.
    void discardFrames();
    void captureFrame(cocos2d::CCNode* node);
    void setErrorCallback(std::function<void(std::string)> callback);
    void setCompletionCallback(CompletionCallback callback);

private:
    struct Session;

    void worker(std::shared_ptr<Session> session);
    void audioWorker(std::shared_ptr<Session> session);
    void teardown();
    void reportError(std::string const& error);
    void reportCompletion(bool ok, std::string message, std::string path);
    void logFrameStats(Session const& session, uint32_t sent) const;

    std::unique_ptr<RenderTexture> m_renderTexture;
    std::shared_ptr<Session> m_session;
    std::atomic<Session*> m_currentSession{nullptr};
    std::atomic<bool> m_recording{false};
    std::atomic<bool> m_abortRequested{false};
    std::function<void(std::string)> m_errorCallback;
    CompletionCallback m_completionCallback;
    cocos2d::CCDirectorDelegate* m_oldProjectionDelegate = nullptr;
    cocos2d::CCDirectorDelegate* m_newProjectionDelegate = nullptr;
};

} // namespace vaapi_recorder
