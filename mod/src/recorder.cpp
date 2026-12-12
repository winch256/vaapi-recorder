#include "recorder.hpp"

#include "audio.hpp"
#include "sandbox_path.hpp"
#include "timing.hpp"

#include <Geode/cocos/include/CCProtocols.h>
#include <Geode/cocos/platform/win32/CCGL.h>
#include <Geode/loader/Log.hpp>
#include <Geode/utils/general.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <string_view>

#ifdef VAAPI_ASYNC_IPC
#include <arc/time/Timeout.hpp>
#else
#include <thread>
#endif

namespace {

void postStateChange(vaapi_recorder::RecorderState oldState,
                     vaapi_recorder::RecorderState newState) {
    if (oldState == newState) return;
    geode::queueInMainThread([oldState, newState] {
        vaapi_recorder::RecordingStateChangedEvent().send(oldState, newState);
    });
}

} // namespace

namespace vaapi_recorder {

namespace {

using Clock = std::chrono::steady_clock;

double elapsedMs(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

/// Sets a boolean for exactly the lifetime of a capture call. The visit hooks
/// read this to distinguish the offscreen FBO render from the normal on-screen
/// render; a scope guard guarantees it is cleared even on an early return.
class ScopedCaptureFlag {
public:
    explicit ScopedCaptureFlag(bool& flag) : m_flag(flag) { m_flag = true; }
    ~ScopedCaptureFlag() { m_flag = false; }

    ScopedCaptureFlag(ScopedCaptureFlag const&) = delete;
    ScopedCaptureFlag& operator=(ScopedCaptureFlag const&) = delete;

private:
    bool& m_flag;
};

/// Converts every sandbox path and verifies the files the helper needs. This
/// runs synchronously on the game thread right before a start, so missing
/// helpers or an unusable output folder become a normal notification instead of
/// a delayed spawn/IPC timeout on the background worker.
bool prepareRecorderPaths(RecorderSettings& settings, std::string& error) {
    if (!settings.pathError.empty()) {
        error = settings.pathError;
        return false;
    }

    auto convert = [&](std::string& value, std::string_view label) {
        auto result = toSandboxPath(value);
        if (result.isErr()) {
            error = std::string(label) + ": " + result.unwrapErr();
            return false;
        }
        value = result.unwrap();
        return true;
    };

    if (!convert(settings.helperPath, "Helper path")) return false;

    auto helper = requireSandboxFile(settings.helperPath, "Helper");
    if (helper.isErr()) {
        bool usedFallback = false;
        if (!settings.helperFallbackPath.empty()) {
            std::string fallback = settings.helperFallbackPath;
            if (convert(fallback, "Installer helper")) {
                auto fallbackFile = requireSandboxFile(fallback, "Installer helper");
                if (fallbackFile.isOk()) {
                    geode::log::warn(
                        "Bundled helper unavailable ({}); using installer helper at {}",
                        helper.unwrapErr(), fallback
                    );
                    settings.helperPath = fallback;
                    usedFallback = true;
                }
            }
        }
        if (!usedFallback) {
            error = helper.unwrapErr() +
                ". Reinstall the mod with scripts/install.sh or set a valid Helper Unix Path.";
            return false;
        }
        settings.helperFallbackPath.clear();
    } else if (!settings.helperFallbackPath.empty()) {
        // Only keep a fallback that actually exists; otherwise the chmod retry
        // in wine_spawn would produce a second, less useful error.
        std::string fallback = settings.helperFallbackPath;
        auto convertedFallback = toSandboxPath(fallback);
        if (convertedFallback.isOk() &&
            requireSandboxFile(convertedFallback.unwrap(), "Installer helper").isOk()) {
            settings.helperFallbackPath = convertedFallback.unwrap();
        } else {
            settings.helperFallbackPath.clear();
        }
    }

    if (!convert(settings.ffmpegPath, "ffmpeg path")) return false;
    auto ffmpeg = requireSandboxFile(settings.ffmpegPath, "ffmpeg");
    if (ffmpeg.isErr()) {
        error = ffmpeg.unwrapErr() + ". Set ffmpeg Path in the mod settings.";
        return false;
    }

    if (!convert(settings.device, "VAAPI device")) return false;

    if (settings.output.empty()) {
        error = "Output path is empty.";
        return false;
    }
    if (!convert(settings.output, "Output path")) return false;

    const auto slash = settings.output.find_last_of('/');
    if (slash == std::string::npos || slash == 0) {
        error = "Output path must be inside a folder: " + settings.output;
        return false;
    }
    auto directory = requireSandboxDirectory(
        settings.output.substr(0, slash), "Output directory"
    );
    if (directory.isErr()) {
        error = directory.unwrapErr();
        return false;
    }

    if (!settings.sessionLog.empty()) {
        if (!convert(settings.sessionLog, "Session log")) return false;
    }
    return true;
}

class ProjectionDelegate : public cocos2d::CCDirectorDelegate {
public:
    void updateProjection() override {
        kmGLMatrixMode(KM_GL_PROJECTION);
        kmGLLoadIdentity();

        kmMat4 orthoMatrix;
        auto size = cocos2d::CCDirector::sharedDirector()->m_obWinSizeInPoints;
        kmMat4OrthographicProjection(&orthoMatrix, 0, size.width, size.height, 0, -1024, 1024);
        kmGLMultMatrix(&orthoMatrix);

        kmGLMatrixMode(KM_GL_MODELVIEW);
        kmGLLoadIdentity();
    }
};

} // namespace

struct Recorder::Session {
    RecorderSettings settings;
    FrameQueue queue;
    AudioQueue audio;
    IpcClient ipc;
    AudioIpcClient audioIpc;
#ifdef VAAPI_ASYNC_IPC
    geode::async::TaskHolder<void> audioTask;
    // Wakes the video finalizer and lifecycle teardown as soon as the audio
    // task publishes the final sample count, instead of polling audioDone.
    arc::Notify audioDoneNotify;
#else
    std::jthread audioThread;
#endif
    std::atomic<uint32_t> captured{0};
    std::atomic<uint32_t> duplicated{0};
    std::atomic<uint32_t> dropped{0};
    // Audio has its own sample clock and IPC worker. These atomics coordinate
    // attempt resets, errors, and finalization with the video worker.
    std::atomic<uint64_t> audioSamplesSent{0};
    std::atomic<uint32_t> audioGeneration{0};
    std::atomic<uint32_t> resetGeneration{0};
    std::atomic<bool> audioDiscardRequested{false};
    std::atomic<bool> audioAbortRequested{false};
    std::atomic<bool> audioDone{false};
    // Set by the lifecycle worker on failure/cancel, and by the main thread on
    // stop/cancel. Either path makes the other side discard instead of commit.
    std::atomic<bool> abortRequested{false};
    std::atomic<bool> cancelRequested{false};
    // Set on the main thread once the DSP, FBO, and projection delegate are
    // torn down. The audio worker drains until this is true so it cannot miss
    // the final DSP block.
    std::atomic<bool> captureStopped{false};
    std::atomic<bool> cleanupDone{false};
    // PCM before the first video frame is helper startup pre-roll, not part
    // of the take. The audio worker waits for this gate, then clears the ring
    // at the producer's current head so sample 0 matches video frame 0.
    std::atomic<bool> audioGateOpen{false};
    std::vector<float> audioScratch; // audio worker-owned

    // Timing. Disabled unless the debug timing setting is on, so the
    // production path only pays a relaxed atomic load per recorded stage.
    bool timingEnabled = false;
    // True when the session actually uses the PBO readback path. A requested
    // PBO setup that fails leaves this false and capture uses glReadPixels.
    bool pboActive = false;
    DurationHistogram reserve;
    DurationHistogram render;
    DurationHistogram readback;
    DurationHistogram pboCopy;
    DurationHistogram publish;
    DurationHistogram socketSend;
    DurationHistogram audioSocketSend;
    DurationHistogram frameTotal;
    DurationHistogram finalize;
    Clock::time_point startBegin;
    double startupRequestMs = -1.0;
    double startupAudioMs = -1.0;
    double startupSpawnMs = -1.0;
    double startupVideoConnectMs = -1.0;
    double startupAudioConnectMs = -1.0;
    double startupSetupMs = -1.0;
    double startupTotalMs = -1.0;
    std::atomic<double> firstFrameMs{-1.0};

    // PBO path diagnostics, main-thread only.
    uint64_t pboPolls = 0;
    uint64_t pboReady = 0;
    uint64_t pboNotReady = 0;
    uint64_t pboIssues = 0;
    uint64_t pboCopies = 0;
    uint64_t pboCopyFailures = 0;
    uint64_t pboNoFree = 0;
};

void FrameQueue::notifyWaiters() {
    m_notEmpty.notify_one();
#ifdef VAAPI_ASYNC_IPC
    // Must not be called while holding m_mutex: Arc wake paths may run
    // continuations synchronously, and waitAsync() takes the lock.
    m_notify.notifyOne();
#endif
}

void FrameQueue::reset(size_t depth, size_t frameSize) {
    depth = std::max<size_t>(1, depth);

    std::vector<std::vector<uint8_t>> slots(depth, std::vector<uint8_t>(frameSize, 0));
    std::vector<size_t> freeSlots(depth);
    for (size_t i = 0; i < depth; ++i) freeSlots[i] = i;
    std::vector<uint8_t> lastFrame(frameSize, 0);

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_slots.swap(slots);
        m_free.swap(freeSlots);
        m_ready.clear();
        m_lastFrame.swap(lastFrame);
        m_hasLastFrame = false;
        m_frameSize = frameSize;
        m_stopping = false;
    }
    m_discardRequested.store(false, std::memory_order_release);
    m_generation.store(0, std::memory_order_release);
    notifyWaiters();
}

void FrameQueue::stop() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stopping = true;
    }
    notifyWaiters();
}

bool FrameQueue::reserve(size_t& slot, uint64_t& generation) {
    bool wake = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopping) return false;

        generation = m_generation.load(std::memory_order_acquire);
        if (m_free.empty()) {
            m_ready.push_back({kDuplicate, true, generation});
            slot = kDuplicate;
            wake = true;
        } else {
            slot = m_free.back();
            m_free.pop_back();
        }
    }
    if (wake) notifyWaiters();
    return true;
}

void FrameQueue::publish(size_t slot, uint64_t generation) {
    if (slot == kDuplicate) return;
    bool wake = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopping) {
            m_free.push_back(slot);
            return;
        }
        m_ready.push_back({slot, false, generation});
        wake = true;
    }
    if (wake) notifyWaiters();
}

void FrameQueue::publishDuplicate() {
    bool wake = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopping) return;
        m_ready.push_back({kDuplicate, true, m_generation.load(std::memory_order_acquire)});
        wake = true;
    }
    if (wake) notifyWaiters();
}

void FrameQueue::release(size_t slot) {
    if (slot == kDuplicate) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    m_free.push_back(slot);
}

FrameQueue::WaitResult FrameQueue::wait(Message& out) {
    std::unique_lock<std::mutex> lock(m_mutex);
    m_notEmpty.wait(lock, [this] {
        return m_discardRequested.load(std::memory_order_acquire) ||
               !m_ready.empty() || m_stopping;
    });

    if (m_discardRequested.load(std::memory_order_acquire)) return WaitResult::Discard;
    if (!m_ready.empty()) {
        out = m_ready.front();
        m_ready.pop_front();
        return WaitResult::Frame;
    }
    return WaitResult::Stop;
}

#ifdef VAAPI_ASYNC_IPC
arc::Future<FrameQueue::WaitResult> FrameQueue::waitAsync(Message& out) {
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_discardRequested.load(std::memory_order_acquire)) {
                co_return WaitResult::Discard;
            }
            if (!m_ready.empty()) {
                out = m_ready.front();
                m_ready.pop_front();
                co_return WaitResult::Frame;
            }
            if (m_stopping) {
                co_return WaitResult::Stop;
            }
        }
        co_await m_notify.notified();
    }
}
#endif

bool FrameQueue::consumeDiscard() {
    return m_discardRequested.exchange(false, std::memory_order_acq_rel);
}

void FrameQueue::clearLocked() {
    while (!m_ready.empty()) {
        auto message = m_ready.front();
        m_ready.pop_front();
        if (!message.duplicate && message.slot != kDuplicate) m_free.push_back(message.slot);
    }
}

void FrameQueue::requestDiscard() {
    // Bump first so in-flight messages are recognized as stale even if the
    // worker wakes before clearLocked() finishes.
    m_generation.fetch_add(1, std::memory_order_acq_rel);
    m_discardRequested.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        clearLocked();
        m_hasLastFrame = false;
    }
    notifyWaiters();
}

uint8_t* FrameQueue::data(size_t slot) {
    if (slot == kDuplicate || slot >= m_slots.size()) return nullptr;
    return m_slots[slot].data();
}

void FrameQueue::rememberFrame(size_t slot) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (slot >= m_slots.size()) return;
    // Swapping pointers keeps the dedicated last-frame buffer at constant
    // cost and immediately frees the ring slot for the producer.
    m_lastFrame.swap(m_slots[slot]);
    m_hasLastFrame = true;
}

bool FrameQueue::hasLastFrame() {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_hasLastFrame;
}

uint8_t* FrameQueue::lastFrameData() {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_hasLastFrame ? m_lastFrame.data() : nullptr;
}

class Recorder::RenderTexture {
public:
    RenderTexture(uint32_t width, uint32_t height) : m_width(width), m_height(height) {}

    void begin(bool usePbo) {
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &m_oldFBO);

        constexpr int bitsPerPixel = 32;
        auto bytesPerRow = m_width * bitsPerPixel / 8;
        if (bytesPerRow % 8 == 0) glPixelStorei(GL_UNPACK_ALIGNMENT, 8);
        else if (bytesPerRow % 4 == 0) glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        else if (bytesPerRow % 2 == 0) glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
        else glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

        glGenTextures(1, &m_texture);
        glBindTexture(GL_TEXTURE_2D, m_texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, m_width, m_height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, nullptr);

        glGetIntegerv(GL_RENDERBUFFER_BINDING, &m_oldRBO);
        glGenFramebuffers(1, &m_fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, m_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, m_texture, 0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

        glBindRenderbuffer(GL_RENDERBUFFER, m_oldRBO);
        glBindFramebuffer(GL_FRAMEBUFFER, m_oldFBO);

        if (usePbo) m_pboActive = createPboRing();
    }

    void end() {
        destroyPboRing();
        if (m_texture) glDeleteTextures(1, &m_texture);
        if (m_fbo) glDeleteFramebuffers(1, &m_fbo);
        m_texture = 0;
        m_fbo = 0;
    }

    bool pboActive() const { return m_pboActive; }

    int acquirePbo() {
        if (!m_pboActive) return -1;
        for (size_t i = 0; i < kPboCount; ++i) {
            if (!m_pbo[i].pending) return static_cast<int>(i);
        }
        return -1;
    }

    void capture(cocos2d::CCNode* node, uint8_t* buffer, size_t bufferSize,
                 DurationHistogram* renderTiming = nullptr,
                 DurationHistogram* readbackTiming = nullptr) {
        if (!node || !buffer || bufferSize < frameBytes()) return;

        glViewport(0, 0, m_width, m_height);
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &m_oldFBO);
        glBindFramebuffer(GL_FRAMEBUFFER, m_fbo);

        auto renderBegin = renderTiming ? Clock::now() : Clock::time_point{};
        auto director = cocos2d::CCDirector::sharedDirector();
        director->setProjection(cocos2d::kCCDirectorProjectionCustom);
        node->visit();
        director->setProjection(cocos2d::kCCDirectorProjection2D);
        if (renderTiming) renderTiming->record(Clock::now() - renderBegin);

        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        auto readbackBegin = readbackTiming ? Clock::now() : Clock::time_point{};
        glReadPixels(0, 0, m_width, m_height, GL_RGBA, GL_UNSIGNED_BYTE, buffer);
        if (readbackTiming) readbackTiming->record(Clock::now() - readbackBegin);

        glBindFramebuffer(GL_FRAMEBUFFER, m_oldFBO);
        director->setViewport();
    }

    /// Renders into the FBO and starts an asynchronous readback into `slot`.
    /// The fence is polled with zero timeout on a later tick so the game thread
    /// never waits for the GPU.
    void renderAndIssuePbo(cocos2d::CCNode* node, int slot, uint64_t generation,
                           DurationHistogram* renderTiming = nullptr,
                           DurationHistogram* readbackTiming = nullptr) {
        if (!m_pboActive || slot < 0 || slot >= static_cast<int>(kPboCount) || !node) return;

        auto& pbo = m_pbo[static_cast<size_t>(slot)];
        glViewport(0, 0, m_width, m_height);
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &m_oldFBO);
        glBindFramebuffer(GL_FRAMEBUFFER, m_fbo);

        auto renderBegin = renderTiming ? Clock::now() : Clock::time_point{};
        auto director = cocos2d::CCDirector::sharedDirector();
        director->setProjection(cocos2d::kCCDirectorProjectionCustom);
        node->visit();
        director->setProjection(cocos2d::kCCDirectorProjection2D);
        if (renderTiming) renderTiming->record(Clock::now() - renderBegin);

        GLint oldPbo = 0;
        glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &oldPbo);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo.buffer);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        auto readbackBegin = readbackTiming ? Clock::now() : Clock::time_point{};
        glReadPixels(0, 0, m_width, m_height, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        pbo.fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        if (!pbo.fence) {
            // Fence creation can fail under an out-of-memory/GL error. Finish
            // once so the mapped data is valid and the ring keeps working.
            glFinish();
        } else {
            // Submit the readback now. Wine's command stream is not guaranteed
            // to flush the pack operation before the next game tick otherwise.
            glFlush();
        }
        if (readbackTiming) readbackTiming->record(Clock::now() - readbackBegin);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, oldPbo);

        pbo.pending = true;
        pbo.generation = generation;
        pbo.sequence = ++m_pboSequence;

        glBindFramebuffer(GL_FRAMEBUFFER, m_oldFBO);
        director->setViewport();
    }

    /// Returns the index of the oldest completed frame for `generation`, or -1.
    /// `maxWait` is normally zero, which polls without blocking. Stale frames
    /// from a discarded attempt are recycled as soon as their fence completes.
    int pollPbo(uint64_t generation, std::chrono::nanoseconds maxWait) {
        if (!m_pboActive) return -1;
        const auto deadline = Clock::now() + maxWait;
        for (;;) {
            int oldest = -1;
            uint64_t oldestSequence = 0;
            for (size_t i = 0; i < kPboCount; ++i) {
                if (!m_pbo[i].pending) continue;
                if (oldest < 0 || m_pbo[i].sequence < oldestSequence) {
                    oldest = static_cast<int>(i);
                    oldestSequence = m_pbo[i].sequence;
                }
            }
            if (oldest < 0) return -1;

            auto& pbo = m_pbo[static_cast<size_t>(oldest)];
            GLenum status = GL_ALREADY_SIGNALED;
            if (pbo.fence) {
                auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    deadline - Clock::now()).count();
                if (maxWait.count() <= 0 || remaining < 0) remaining = 0;
                // Flush the command stream even when polling with a zero
                // timeout. Under Wine the fence is not guaranteed to have been
                // submitted by the time the next game tick polls it otherwise.
                const GLbitfield flags = GL_SYNC_FLUSH_COMMANDS_BIT;
                status = glClientWaitSync(pbo.fence, flags,
                                          static_cast<GLuint64>(remaining));
            }
            if (status == GL_TIMEOUT_EXPIRED) return -1;
            if (status == GL_WAIT_FAILED) {
                recyclePbo(pbo);
                return -1;
            }

            if (pbo.generation != generation) {
                recyclePbo(pbo);
                continue;
            }
            return oldest;
        }
    }

    /// Copies a completed PBO into the queue slot and recycles it.
    /// glGetBufferSubData is used instead of map+memcpy: on Mesa/Wine it copies
    /// straight out of the pack buffer and measured materially faster in the
    /// 1080p playtest (p50 copy ~0.7 ms instead of ~1.0 ms).
    bool copyPbo(int slot, uint8_t* buffer, size_t bufferSize,
                 DurationHistogram* copyTiming = nullptr) {
        if (!m_pboActive || slot < 0 || slot >= static_cast<int>(kPboCount)) return false;
        auto& pbo = m_pbo[static_cast<size_t>(slot)];
        if (!pbo.pending) return false;

        const size_t bytes = frameBytes();
        bool ok = false;
        if (buffer && bufferSize >= bytes) {
            GLint oldPbo = 0;
            glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &oldPbo);
            glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo.buffer);
            auto copyBegin = copyTiming ? Clock::now() : Clock::time_point{};
            glGetBufferSubData(GL_PIXEL_PACK_BUFFER, 0,
                               static_cast<GLsizeiptr>(bytes), buffer);
            GLenum error = glGetError();
            ok = error == GL_NO_ERROR;
            if (!ok && m_copyFailureLogs < 3) {
                geode::log::warn("PBO copy failed (GL error {:#x})",
                                 static_cast<unsigned>(error));
                ++m_copyFailureLogs;
            }
            if (copyTiming) copyTiming->record(Clock::now() - copyBegin);
            glBindBuffer(GL_PIXEL_PACK_BUFFER, oldPbo);
        }
        recyclePbo(pbo);
        return ok;
    }

    void dropPbo(int slot) {
        if (slot < 0 || slot >= static_cast<int>(kPboCount)) return;
        recyclePbo(m_pbo[static_cast<size_t>(slot)]);
    }

private:
    static constexpr size_t kPboCount = 3;

    struct PboSlot {
        GLuint buffer = 0;
        GLsync fence = nullptr;
        uint64_t generation = 0;
        uint64_t sequence = 0;
        bool pending = false;
    };

    size_t frameBytes() const {
        return static_cast<size_t>(m_width) * m_height * 4u;
    }

    bool createPboRing() {
        // Clear stale errors so setup only reports failures caused here.
        while (glGetError() != GL_NO_ERROR) {}
        auto version = reinterpret_cast<char const*>(glGetString(GL_VERSION));
        auto renderer = reinterpret_cast<char const*>(glGetString(GL_RENDERER));
        geode::log::debug("PBO setup: GL_VERSION={} GL_RENDERER={} pboExtension={}",
                         version ? version : "?",
                         renderer ? renderer : "?",
                         static_cast<bool>(GLEW_ARB_pixel_buffer_object ||
                                           GLEW_EXT_pixel_buffer_object));
        GLint oldPbo = 0;
        glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &oldPbo);
        for (auto& pbo : m_pbo) {
            glGenBuffers(1, &pbo.buffer);
            if (!pbo.buffer) {
                glBindBuffer(GL_PIXEL_PACK_BUFFER, oldPbo);
                destroyPboRing();
                return false;
            }
            glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo.buffer);
            glBufferData(GL_PIXEL_PACK_BUFFER,
                         static_cast<GLsizeiptr>(frameBytes()), nullptr, GL_STREAM_READ);
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, oldPbo);
        if (glGetError() != GL_NO_ERROR) {
            destroyPboRing();
            return false;
        }
        return true;
    }

    void destroyPboRing() {
        for (auto& pbo : m_pbo) {
            if (pbo.fence) glDeleteSync(pbo.fence);
            if (pbo.buffer) glDeleteBuffers(1, &pbo.buffer);
            pbo = {};
        }
        m_pboActive = false;
    }

    void recyclePbo(PboSlot& pbo) {
        // Keep the GL buffer handle; only clear the per-capture state so the
        // slot can be reused. destroyPboRing() is the one that deletes buffers.
        if (pbo.fence) glDeleteSync(pbo.fence);
        pbo.fence = nullptr;
        pbo.generation = 0;
        pbo.sequence = 0;
        pbo.pending = false;
    }

    uint32_t m_width;
    uint32_t m_height;
    GLuint m_fbo = 0;
    GLuint m_texture = 0;
    GLint m_oldFBO = 0;
    GLint m_oldRBO = 0;
    std::array<PboSlot, kPboCount> m_pbo{};
    uint64_t m_pboSequence = 0;
    bool m_pboActive = false;
    int m_copyFailureLogs = 0;
};

Recorder::Recorder() {
#ifndef VAAPI_ASYNC_IPC
    m_lifecycle = std::jthread([this](std::stop_token stopToken) {
        lifecycle(std::move(stopToken));
    });
#endif
    // VAAPI_ASYNC_IPC: the lifecycle task is spawned per session by start().
}

Recorder::~Recorder() {
    if (auto session = m_session) {
        session->cancelRequested.store(true, std::memory_order_release);
        session->abortRequested.store(true, std::memory_order_release);
        session->audioAbortRequested.store(true, std::memory_order_release);
        session->queue.stop();
#ifdef VAAPI_ASYNC_IPC
        // The audio task holds its own Session reference, so cancel it directly
        // rather than waiting for the Session to be destroyed.
        session->audioTask.cancel();
        session->audioDoneNotify.notifyOne();
#endif
    }
#ifdef VAAPI_ASYNC_IPC
    // Destruction is the only hard-abort path. The TaskHolder cancels the
    // in-flight coroutine; stop()/cancel() deliberately use the session flags
    // so the task can still send FINAL/ABORT and run finishSessionState.
    m_lifecycleTask.cancel();
#else
    {
        std::lock_guard<std::mutex> lock(m_commandMutex);
        m_shutdown = true;
    }
    m_commandCv.notify_all();
    m_lifecycle.request_stop();
    if (m_lifecycle.joinable()) m_lifecycle.join();
#endif
}

RecorderState Recorder::state() const {
    return m_state.load(std::memory_order_acquire);
}

uint32_t Recorder::fps() const {
    auto session = m_session;
    return session ? session->settings.fps : 60;
}

double Recorder::endscreenSeconds() const {
    auto session = m_session;
    return session ? session->settings.endscreenSeconds : 3.4;
}

bool Recorder::autoStopOnMusic() const {
    auto session = m_session;
    return session ? session->settings.autoStopOnMusic : false;
}

bool Recorder::forceTps() const {
    auto session = m_session;
    return session ? session->settings.forceTps : false;
}

bool Recorder::hidePreview() const {
    auto session = m_session;
    return session ? session->settings.hidePreview : false;
}

bool Recorder::isCapturing() const {
    return m_capturing;
}

bool Recorder::hasPendingRecording() const {
    return m_pendingRecord;
}

void Recorder::requestPendingRecording() {
    m_pendingRecord = true;
}

void Recorder::clearPendingRecording() {
    m_pendingRecord = false;
}

void Recorder::markPlayerDied() {
    if (isRecording()) m_diedWhileRecording = true;
}

bool Recorder::consumeRespawnDiscard() {
    const bool discard = m_diedWhileRecording && isRecording();
    m_diedWhileRecording = false;
    return discard;
}

void Recorder::clearPlayerDied() {
    m_diedWhileRecording = false;
}

double Recorder::forceTpsAccumulator() const {
    return m_forceTpsAccumulator;
}

void Recorder::setForceTpsAccumulator(double value) {
    m_forceTpsAccumulator = value;
}

Recorder& Recorder::get() {
    static Recorder instance;
    return instance;
}

void Recorder::reportError(std::string const& error) {
    geode::log::error("Recorder error: {}", error);
    geode::queueInMainThread([error] {
        RecordingFailedEvent().send(error);
    });
}

void Recorder::reportCompletion(bool ok, std::string message, std::string path) {
    geode::log::info("Recording finalized: ok={} path={} message={}", ok, path, message);
    geode::queueInMainThread([ok, message = std::move(message), path = std::move(path)]() mutable {
        RecordingStoppedEvent().send(ok, std::move(message), std::move(path));
    });
}

void Recorder::reportStarted() {
    // Only announce a session that is still recording when the event is
    // observed. The user may have stopped or cancelled while the start worker
    // was handing off.
    geode::queueInMainThread([this] {
        if (m_state.load(std::memory_order_acquire) == RecorderState::Recording) {
            RecordingStartedEvent().send();
        }
    });
}

void Recorder::logFrameStats(Session const& session, uint32_t sent) const {
    geode::log::debug(
        "Frame handoff: sent {} (captured {}, duplicated {}, dropped {}); "
        "audio: {} Hz/{} ch, sent {} samples, produced {}, consumed {}, "
        "ring peak {}, dropped {}",
        sent,
        session.captured.load(std::memory_order_relaxed),
        session.duplicated.load(std::memory_order_relaxed),
        session.dropped.load(std::memory_order_relaxed),
        session.settings.audioSampleRate,
        session.settings.audioChannels,
        session.audioSamplesSent.load(std::memory_order_relaxed),
        session.audio.producedFrames(),
        session.audio.consumedFrames(),
        session.audio.peakPendingFrames(),
        session.audio.droppedFrames());

    if (session.pboActive) {
        geode::log::info(
            "PBO readback: polls {}, ready {}, not-ready {}, issues {}, copies {}, "
            "copy failures {}, no free buffer {}",
            session.pboPolls, session.pboReady, session.pboNotReady, session.pboIssues,
            session.pboCopies, session.pboCopyFailures, session.pboNoFree);
    }

    if (!session.timingEnabled) return;

    auto frame = session.frameTotal.summary();
    auto reserve = session.reserve.summary();
    auto render = session.render.summary();
    auto readback = session.readback.summary();
    auto pboCopy = session.pboCopy.summary();
    auto publish = session.publish.summary();
    auto send = session.socketSend.summary();
    auto audioSend = session.audioSocketSend.summary();
    auto finalize = session.finalize.summary();

    geode::log::info(
        "Timing ms: frame p50/p95/p99 {:.3f}/{:.3f}/{:.3f} (max {:.3f}, n={}); "
        "other stages p50/p95: "
        "reserve {:.3f}/{:.3f}, render {:.3f}/{:.3f}, "
        "readback {:.3f}/{:.3f}, pbo copy {:.3f}/{:.3f}, publish {:.3f}/{:.3f}, "
        "video send {:.3f}/{:.3f}, audio send {:.3f}/{:.3f}",
        frame.p50Ms, frame.p95Ms, frame.p99Ms, frame.maxMs, frame.count,
        reserve.p50Ms, reserve.p95Ms, render.p50Ms, render.p95Ms,
        readback.p50Ms, readback.p95Ms, pboCopy.p50Ms, pboCopy.p95Ms,
        publish.p50Ms, publish.p95Ms,
        send.p50Ms, send.p95Ms, audioSend.p50Ms, audioSend.p95Ms);
    geode::log::info(
        "Timing startup: request {:.2f} ms, total {:.2f} ms (audio {:.2f}, spawn {:.2f}, "
        "video connect {:.2f}, audio connect {:.2f}, setup {:.2f}); "
        "first frame {:.2f} ms; finalize {:.2f} ms (n={})",
        session.startupRequestMs, session.startupTotalMs, session.startupAudioMs,
        session.startupSpawnMs, session.startupVideoConnectMs,
        session.startupAudioConnectMs, session.startupSetupMs,
        session.firstFrameMs.load(std::memory_order_relaxed),
        finalize.count ? finalize.p50Ms : -1.0, finalize.count);
}

#ifdef VAAPI_ASYNC_IPC
void Recorder::finishSessionStateAsync(std::shared_ptr<Session> session) {
    // Mirror finishSessionState() but callable from the async lifecycle.
    // The actual teardown/state transition still happens on the main thread.
    finishSessionState(std::move(session));
}

arc::Future<bool> Recorder::waitForAudioDoneAsync(std::shared_ptr<Session> session) {
    // Use one overall deadline, so a spurious or early wake cannot extend the
    // bound. The notify is only a wake-up; audioDone is the source of truth.
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    while (!session->audioDone.load(std::memory_order_acquire)) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - Clock::now());
        if (remaining.count() <= 0) co_return false;
        auto result = co_await arc::timeout(
            asp::time::Duration::fromMillis(static_cast<uint64_t>(remaining.count())),
            session->audioDoneNotify.notified());
        if (!result) co_return false;
    }
    co_return true;
}

arc::Future<> Recorder::finalizeAndReportAsync(std::shared_ptr<Session> session, uint32_t sentFrames) {
    // The audio worker owns the final sample count. Wait for its drain (the
    // helper rejects a FINAL whose counts do not match), but never block the
    // runtime forever if the audio socket is wedged.
    uint64_t audioSamples = 0;
    if (session->settings.audioEnabled) {
        if (!co_await waitForAudioDoneAsync(session)) {
            geode::log::warn("Audio worker did not finish before FINAL; sending current count");
        }
        audioSamples = session->audioSamplesSent.load(std::memory_order_acquire);
    }

    protocol::FinalStatus status;
    const auto finalizeBegin = session->timingEnabled ? Clock::now() : Clock::time_point{};
    auto finishResult = co_await session->ipc.async().finish(sentFrames, audioSamples, status);
    if (session->timingEnabled) {
        session->finalize.record(Clock::now() - finalizeBegin);
    }
    std::string path = session->ipc.outputPath().empty()
        ? session->settings.output : session->ipc.outputPath();

    if (finishResult) {
        auto reasonLength = std::min<uint32_t>(status.reasonLength, sizeof(status.reason));
        std::string reason(status.reason, reasonLength);
        geode::log::info("IPC final status: frames={} ffmpeg_exit={} ok={}",
                         status.frames, status.ffmpegExit, status.ok != 0);
        if (status.ok) {
            reportCompletion(true, "Recording saved.", path);
        } else {
            reportCompletion(false,
                reason.empty() ? "ffmpeg failed to finalize the video" : reason, path);
        }
    } else {
        reportCompletion(false, finishResult.unwrapErr(), path);
    }
    co_return;
}

arc::Future<> Recorder::runAudioWorkerAsync(std::shared_ptr<Session> session) {
    const uint32_t channels = session->settings.audioChannels;
    constexpr uint32_t kChunkFrames = 4096;
    session->audioScratch.resize(static_cast<size_t>(kChunkFrames) * channels);

    uint64_t sent = 0;
    uint32_t generation = 0;

    auto fail = [this, session](std::string const& message) {
        session->audioAbortRequested.store(true, std::memory_order_release);
        session->abortRequested.store(true, std::memory_order_release);
        session->queue.stop();
        RecorderState expected = RecorderState::Recording;
        m_state.compare_exchange_strong(expected, RecorderState::Aborting,
                                        std::memory_order_acq_rel);
        reportError(message);
    };
    // A send/reset that observes the session stopping is not an error: the
    // abort path should report once, not turn an intentional cancel into a
    // user-visible failure.
    auto stopping = [session] {
        return session->audioAbortRequested.load(std::memory_order_acquire) ||
               session->cancelRequested.load(std::memory_order_acquire);
    };

    // Discard changes arrive from the game thread. Both streams carry the
    // same generation so the helper can drop in-flight stale PCM safely.
    auto applyReset = [&]() -> arc::Future<bool> {
        generation = session->resetGeneration.load(std::memory_order_acquire);
        auto resetResult = co_await session->audioIpc.async().reset(generation);
        if (!resetResult) {
            if (!stopping()) {
                auto resetError = resetResult.unwrapErr();
                fail(resetError.empty() ? "failed to reset audio stream" : resetError);
            }
            co_return false;
        }
        sent = 0;
        session->audioSamplesSent.store(0, std::memory_order_release);
        co_return true;
    };

    auto pump = [&]() -> arc::Future<bool> {
        const uint32_t got = session->audio.read(session->audioScratch.data(), kChunkFrames);
        if (got == 0) co_return true;

        // A reset may have landed while the samples were being copied.
        if (session->resetGeneration.load(std::memory_order_acquire) != generation) {
            const bool resetOk = co_await applyReset();
            co_return resetOk;
        }
        const auto bytes = static_cast<size_t>(got) * channels * sizeof(float);
        const auto audioSendBegin = session->timingEnabled ? Clock::now() : Clock::time_point{};
        auto sendResult = co_await session->audioIpc.async().sendPcm(
            reinterpret_cast<uint8_t const*>(session->audioScratch.data()), bytes,
            generation, sent);
        if (session->timingEnabled) {
            session->audioSocketSend.record(Clock::now() - audioSendBegin);
        }
        if (!sendResult) {
            if (!stopping()) {
                auto sendError = sendResult.unwrapErr();
                fail(sendError.empty() ? "failed to send PCM" : sendError);
            }
            co_return false;
        }
        sent += got;
        session->audioSamplesSent.store(sent, std::memory_order_release);
        co_return true;
    };

    while (!session->audioAbortRequested.load(std::memory_order_acquire)) {
        if (!session->audioGateOpen.load(std::memory_order_acquire)) {
            // Nothing has been captured yet, so any PCM in the ring is
            // pre-roll. Do not publish it before video frame 0 exists.
            if (session->captureStopped.load(std::memory_order_acquire)) break;
            co_await arc::sleep(asp::time::Duration::fromMillis(1));
            continue;
        }
        if (session->resetGeneration.load(std::memory_order_acquire) != generation) {
            if (!co_await applyReset()) break;
        }
        if (!co_await pump()) break;
        if (!session->audio.hasPending()) {
            // captureStopped is published only after the DSP has been removed,
            // so once it is set and the ring is empty this is the real tail.
            if (session->captureStopped.load(std::memory_order_acquire)) break;
            co_await arc::sleep(asp::time::Duration::fromMillis(1));
        }
    }

    if (session->audioAbortRequested.load(std::memory_order_acquire)) {
        auto abortResult = co_await session->audioIpc.async().abort(
            session->resetGeneration.load(std::memory_order_acquire));
        if (!abortResult) {
            auto abortError = abortResult.unwrapErr();
            if (!abortError.empty()) {
                geode::log::warn("Could not abort audio stream: {}", abortError);
            }
        }
    } else {
        // The DSP has been stopped by teardown(); drain whatever it already
        // published, then tell the helper that the audio tail is complete.
        if (!session->audioGateOpen.load(std::memory_order_acquire)) {
            // A stop before the first frame produced no video; discard the
            // startup pre-roll instead of muxing audio with no picture.
            session->audio.clear();
        }
        for (;;) {
            const uint32_t got = session->audio.read(session->audioScratch.data(), kChunkFrames);
            if (got == 0) break;
            const auto bytes = static_cast<size_t>(got) * channels * sizeof(float);
            const auto audioSendBegin = session->timingEnabled ? Clock::now() : Clock::time_point{};
            auto sendResult = co_await session->audioIpc.async().sendPcm(
                reinterpret_cast<uint8_t const*>(session->audioScratch.data()), bytes,
                generation, sent);
            if (session->timingEnabled) {
                session->audioSocketSend.record(Clock::now() - audioSendBegin);
            }
            if (!sendResult) {
                if (!stopping()) {
                    auto sendError = sendResult.unwrapErr();
                    fail(sendError.empty() ? "failed to drain PCM" : sendError);
                }
                break;
            }
            sent += got;
            session->audioSamplesSent.store(sent, std::memory_order_release);
        }
        auto finishResult = co_await session->audioIpc.async().finish(
            session->resetGeneration.load(std::memory_order_acquire), sent);
        if (!finishResult) {
            auto finishError = finishResult.unwrapErr();
            if (!finishError.empty()) reportError(finishError);
        }
    }
    session->audioDone.store(true, std::memory_order_release);
    session->audioDoneNotify.notifyOne();
    co_return;
}

arc::Future<> Recorder::runVideoWorkerAsync(std::shared_ptr<Session> session) {
    geode::utils::thread::setName("VAAPI Recorder IPC");

    auto abortSession = [this, session](std::string const& message, uint32_t sent) -> arc::Future<> {
        // A socket failure caused by an intentional cancel is not an error;
        // the helper still needs the abort marker, but the user should not see
        // a recorder failure for a take they already discarded.
        const bool stopping = session->cancelRequested.load(std::memory_order_acquire) ||
                              session->abortRequested.load(std::memory_order_acquire);
        session->abortRequested.store(true, std::memory_order_release);
        session->audioAbortRequested.store(true, std::memory_order_release);
        session->queue.stop();
        session->ipc.close();
        if (!stopping) reportError(message);
        logFrameStats(*session, sent);
        RecorderState expected = RecorderState::Recording;
        m_state.compare_exchange_strong(expected, RecorderState::Aborting,
                                        std::memory_order_acq_rel);
        co_return;
    };

    auto finishSession = [this, session](uint32_t sent) -> arc::Future<> {
        if (session->abortRequested.load(std::memory_order_acquire)) {
            session->audioAbortRequested.store(true, std::memory_order_release);
            if (session->ipc.connected()) {
                auto abortResult = co_await session->ipc.async().abort();
                if (!abortResult) {
                    geode::log::warn("Could not request helper discard: {}", abortResult.unwrapErr());
                }
            }
        } else {
            co_await finalizeAndReportAsync(session, sent);
        }
        session->ipc.close();
        logFrameStats(*session, sent);
        co_return;
    };

    if (m_state.load(std::memory_order_acquire) != RecorderState::Recording) {
        session->queue.stop();
        co_await finishSession(0);
        co_return;
    }

    uint32_t index = 0;
    uint64_t frameGeneration = session->queue.generation();

    for (;;) {
        // Handle discard request (queued by discardFrames()).
        if (session->queue.consumeDiscard()) {
            const uint32_t generation = session->resetGeneration.load(std::memory_order_acquire);
            auto discardResult = co_await session->ipc.async().discardAttempt(generation);
            if (!discardResult) {
                co_await abortSession(discardResult.unwrapErr(), index);
                co_return;
            }
            index = 0;
            frameGeneration = session->queue.generation();
            continue;
        }

        FrameQueue::Message message;
        auto result = co_await session->queue.waitAsync(message);
        if (result == FrameQueue::WaitResult::Discard) continue;
        if (result == FrameQueue::WaitResult::Stop) break;

        if (message.generation != frameGeneration ||
            (message.duplicate && !session->queue.hasLastFrame())) {
            session->queue.release(message.slot);
            session->dropped.fetch_add(1, std::memory_order_relaxed);
            continue;
        }

        auto* pixels = message.duplicate ? session->queue.lastFrameData()
                                         : session->queue.data(message.slot);
        bool sentFrame = false;
        std::string sendError;
        if (pixels) {
            const auto sendBegin = session->timingEnabled ? Clock::now() : Clock::time_point{};
            auto sendResult = co_await session->ipc.async().sendFrame(
                pixels, session->queue.size(), index);
            if (session->timingEnabled) {
                session->socketSend.record(Clock::now() - sendBegin);
            }
            sentFrame = static_cast<bool>(sendResult);
            if (!sendResult) sendError = sendResult.unwrapErr();
        }
        if (!pixels || !sentFrame) {
            co_await abortSession(sendError.empty() ? "frame queue slot is unavailable" : sendError, index);
            co_return;
        }
        ++index;

        if (!message.duplicate) {
            // Remember in a dedicated buffer, then return the ring slot so
            // the producer can capture again even at depth 1.
            session->queue.rememberFrame(message.slot);
            session->queue.release(message.slot);
        }
    }

    co_await finishSession(index);
    co_return;
}

arc::Future<> Recorder::runLifecycleAsync(std::shared_ptr<Session> session) {
    auto canceled = [&] {
        return session->cancelRequested.load(std::memory_order_acquire);
    };

    auto finish = [&]() -> arc::Future<> {
        session->queue.stop();
        finishSessionStateAsync(session);
        co_return;
    };

    auto fail = [&](std::string message) -> arc::Future<> {
        if (!canceled()) reportError(message);
        co_await finish();
        co_return;
    };

    LaunchInfo launch;
    launch.helperPath = session->settings.helperPath;
    launch.helperFallbackPath = session->settings.helperFallbackPath;
    launch.ffmpegPath = session->settings.ffmpegPath;
    launch.device = session->settings.device;
    launch.output = session->settings.output;
    launch.sessionLog = session->settings.sessionLog;
    launch.port = session->settings.port;
    launch.audioPort = session->settings.audioPort;
    launch.token = session->settings.token;
    launch.width = session->settings.width;
    launch.height = session->settings.height;
    launch.fps = session->settings.fps;
    launch.codec = session->settings.codec;
    launch.quality = session->settings.quality;
    launch.asyncDepth = session->settings.asyncDepth;
    launch.bDepth = session->settings.bDepth;
    launch.gop = session->settings.gop;
    launch.tileColumns = session->settings.tileColumns;
    launch.tileRows = session->settings.tileRows;
    launch.tileGroups = session->settings.tileGroups;
    launch.debugTiming = session->settings.debugTiming;

    std::string error;
    if (canceled()) {
        co_await finish();
        co_return;
    }

    // spawnHelper uses CreateProcessA and file I/O; run it off the async
    // runtime's blocking pool (not the async executor thread).
    bool spawned = false;
    std::string spawnError;
    co_await arc::spawnBlocking<void>([&] {
        spawned = spawnHelper(launch, spawnError);
    });
    if (!spawned) {
        co_await fail(spawnError);
        co_return;
    }
    session->startupSpawnMs = elapsedMs(session->startBegin);

    // The helper opens its PCM listener only after the video handshake, so the
    // video socket must be connected before audio starts retrying.
    const auto videoConnectBegin = Clock::now();
    auto videoConn = co_await session->ipc.async().connect(session->settings, &session->cancelRequested);
    if (!videoConn) {
        co_await fail(videoConn.unwrapErr());
        co_return;
    }
    session->startupVideoConnectMs = elapsedMs(videoConnectBegin);

    if (session->settings.audioEnabled) {
        const auto audioConnectBegin = Clock::now();
        auto audioConn = co_await session->audioIpc.async().connect(
            session->settings.audioPort, session->settings.token,
            session->settings.audioSampleRate, session->settings.audioChannels,
            &session->cancelRequested);
        if (!audioConn) {
            std::string abortError;
            (void)co_await session->ipc.async().abort();
            session->ipc.close();
            co_await fail(audioConn.unwrapErr());
            co_return;
        }
        session->startupAudioConnectMs = elapsedMs(audioConnectBegin);
    }

    RecorderState expected = RecorderState::Starting;
    if (!m_state.compare_exchange_strong(expected, RecorderState::Recording,
                                         std::memory_order_acq_rel)) {
        // cancel() won the race while the sockets were being prepared.
        (void)co_await session->ipc.async().abort();
        session->ipc.close();
        session->audioIpc.close();
        co_await finish();
        co_return;
    }
    postStateChange(RecorderState::Starting, RecorderState::Recording);

    if (session->cancelRequested.load(std::memory_order_acquire)) {
        // cancel() set the flag just before the state flipped to Recording.
        // Discard instead of announcing a session the user already stopped.
        expected = RecorderState::Recording;
        if (m_state.compare_exchange_strong(expected, RecorderState::Aborting,
                                            std::memory_order_acq_rel)) {
            postStateChange(RecorderState::Recording, RecorderState::Aborting);
        }
        (void)co_await session->ipc.async().abort();
        session->ipc.close();
        session->audioIpc.close();
        co_await finish();
        co_return;
    }

    session->startupTotalMs = elapsedMs(session->startBegin);
    geode::log::info(
        "Recording started: {}x{}@{} -> {} (AV1 CQP {}, async_depth {}, b_depth {}, gop {}, "
        "tiles {}x{}, frame queue {}, audio {}, readback {})",
        session->settings.width, session->settings.height, session->settings.fps,
        session->settings.output, session->settings.quality, session->settings.asyncDepth,
        session->settings.bDepth, session->settings.gop, session->settings.tileColumns,
        session->settings.tileRows, session->settings.queueDepth,
        session->settings.audioSampleRate
            ? std::to_string(session->settings.audioSampleRate) + " Hz/" +
                  std::to_string(session->settings.audioChannels) + " ch"
            : "disabled",
        session->pboActive ? "PBO async" : "synchronous");
    if (session->timingEnabled) {
        geode::log::info(
            "Startup timing: request {:.2f} ms, total {:.2f} ms (audio {:.2f}, spawn {:.2f}, "
            "video connect {:.2f}, audio connect {:.2f}, setup {:.2f})",
            session->startupRequestMs, session->startupTotalMs, session->startupAudioMs,
            session->startupSpawnMs, session->startupVideoConnectMs,
            session->startupAudioConnectMs, session->startupSetupMs);
    }

    // The audio task runs independently of the FMOD DSP thread. It only reads
    // the lock-free ring and writes the dedicated PCM socket, so it can live on
    // the Arc runtime just like the video worker.
    if (session->settings.audioEnabled) {
        auto audioSession = session;
        session->audioTask.spawn(
            "VAAPI Recorder audio",
            [this, audioSession]() { return runAudioWorkerAsync(audioSession); },
            []() {}
        );
    }

    reportStarted();
    co_await runVideoWorkerAsync(session);

    // In the normal path finalizeAndReportAsync() already waited for the audio
    // tail before sending FINAL. On abort, the video worker only sets the abort
    // flag, so wait for the audio task to send its abort marker before closing
    // the socket under it.
    if (session->settings.audioEnabled) {
        if (!co_await waitForAudioDoneAsync(session)) {
            geode::log::warn("Audio worker did not finish before session teardown; cancelling it");
            session->audioTask.cancel();
        }
    }

    session->ipc.close();
    session->audioIpc.close();
    finishSessionStateAsync(session);
    co_return;
}
#else
void Recorder::lifecycle(std::stop_token stopToken) {
    for (;;) {
        std::shared_ptr<Session> session;
        {
            std::unique_lock<std::mutex> lock(m_commandMutex);
            m_commandCv.wait(lock, [this] {
                return m_shutdown || m_pendingSession != nullptr;
            });
            if (m_shutdown || stopToken.stop_requested()) return;
            session = std::move(m_pendingSession);
            m_pendingSession.reset();
        }
        runSession(std::move(session));
    }
}
#endif

bool Recorder::start(RecorderSettings settings, std::string& error) {
    if (!prepareRecorderPaths(settings, error)) {
        return false;
    }

    RecorderState expected = RecorderState::Idle;
    if (!m_state.compare_exchange_strong(expected, RecorderState::Starting,
                                         std::memory_order_acq_rel)) {
        switch (expected) {
            case RecorderState::Starting:
                error = "Recording is already starting.";
                break;
            case RecorderState::Recording:
                error = "Recording is already active.";
                break;
            case RecorderState::Finalizing:
                error = "The previous recording is still finalizing.";
                break;
            case RecorderState::Aborting:
                error = "The previous recording is still shutting down.";
                break;
            default:
                error = "Recorder is busy.";
                break;
        }
        return false;
    }
    postStateChange(expected, RecorderState::Starting);

    const auto startBegin = Clock::now();
    auto session = std::make_shared<Session>();
    session->settings = std::move(settings);
    session->startBegin = startBegin;
    session->timingEnabled = session->settings.debugTiming;
    session->reserve.setEnabled(session->timingEnabled);
    session->render.setEnabled(session->timingEnabled);
    session->readback.setEnabled(session->timingEnabled);
    session->pboCopy.setEnabled(session->timingEnabled);
    session->publish.setEnabled(session->timingEnabled);
    session->socketSend.setEnabled(session->timingEnabled);
    session->audioSocketSend.setEnabled(session->timingEnabled);
    session->frameTotal.setEnabled(session->timingEnabled);
    session->finalize.setEnabled(session->timingEnabled);

    if (session->settings.audioEnabled) {
        uint32_t rate = 0;
        uint32_t channels = 0;
        if (!AudioCapture::get().start(&session->audio, rate, channels, error)) {
            m_state.store(RecorderState::Idle, std::memory_order_release);
            postStateChange(RecorderState::Starting, RecorderState::Idle);
            return false;
        }
        session->settings.audioSampleRate = rate;
        session->settings.audioChannels = channels;
    } else {
        session->settings.audioSampleRate = 0;
        session->settings.audioChannels = 0;
    }
    session->startupAudioMs = elapsedMs(startBegin);

    // The frame queue, FBO, and projection delegate are main-thread resources.
    // Create them before the worker wakes so the first captured frame has a
    // destination, but do not expose Recording until the sockets are ready.
    const auto setupBegin = Clock::now();
    auto frameSize = static_cast<size_t>(session->settings.width) *
                     session->settings.height * 4u;
    session->queue.reset(session->settings.queueDepth, frameSize);

    m_session = session;
    m_renderTexture = std::make_unique<RenderTexture>(
        session->settings.width, session->settings.height);
    m_renderTexture->begin(session->settings.usePbo);
    session->pboActive = m_renderTexture->pboActive();
    if (session->settings.usePbo && !session->pboActive) {
        geode::log::warn("PBO readback setup failed; using synchronous glReadPixels");
    }

    auto director = cocos2d::CCDirector::sharedDirector();
    m_oldProjectionDelegate = director->m_pProjectionDelegate;
    m_newProjectionDelegate = new ProjectionDelegate();
    director->m_pProjectionDelegate = m_newProjectionDelegate;
    session->startupSetupMs = elapsedMs(setupBegin);

    geode::log::info(
        "Recording requested: {}x{}@{} -> {} (AV1 CQP {}, async_depth {}, b_depth {}, gop {}, "
        "tiles {}x{}, frame queue {}, audio {}, readback {})",
        session->settings.width, session->settings.height, session->settings.fps,
        session->settings.output, session->settings.quality, session->settings.asyncDepth,
        session->settings.bDepth, session->settings.gop, session->settings.tileColumns,
        session->settings.tileRows, session->settings.queueDepth,
        session->settings.audioSampleRate
            ? std::to_string(session->settings.audioSampleRate) + " Hz/" +
                  std::to_string(session->settings.audioChannels) + " ch"
            : "disabled",
        session->pboActive ? "PBO async" : "synchronous");

    // The game-thread cost of a start request. Everything after this point is
    // spawn/connect/handshake on the lifecycle worker.
    session->startupRequestMs = elapsedMs(startBegin);
    if (session->timingEnabled) {
        geode::log::info("Start request: {:.2f} ms on the main thread",
                         session->startupRequestMs);
    }

#ifdef VAAPI_ASYNC_IPC
    // Run the lifecycle as an Arc task owned by the recorder. stop()/cancel()
    // signal it through the session flags; only Recorder destruction aborts it.
    m_lifecycleTask.spawn(
        "VAAPI Recorder lifecycle",
        [this, session]() { return runLifecycleAsync(session); },
        []() {}
    );
#else
    {
        std::lock_guard<std::mutex> lock(m_commandMutex);
        m_pendingSession = session;
    }
    m_commandCv.notify_one();
#endif
    return true;
}

void Recorder::teardownCapture(bool flushPending) {
    // Flush the last in-flight PBO(s) before stopping the queue so a normal
    // stop does not lose the final frame. Cancel/failure paths skip this.
    if (flushPending) flushPendingFrames();

    // Stop new PCM from entering the ring, but leave already buffered samples
    // for the audio worker to drain. Audio is no longer paced by video frames.
    AudioCapture::get().stop();
    if (m_session) {
        m_session->captureStopped.store(true, std::memory_order_release);
        m_session->queue.stop();
    }

    if (m_renderTexture) {
        m_renderTexture->end();
        m_renderTexture.reset();
    }

    auto director = cocos2d::CCDirector::sharedDirector();
    if (m_newProjectionDelegate && director->m_pProjectionDelegate == m_newProjectionDelegate) {
        director->m_pProjectionDelegate = m_oldProjectionDelegate;
        delete m_newProjectionDelegate;
    }
    m_newProjectionDelegate = nullptr;
    m_oldProjectionDelegate = nullptr;
    director->setProjection(cocos2d::kCCDirectorProjection2D);
}

void Recorder::flushPendingFrames() {
    auto session = m_session;
    if (!session || !m_renderTexture || !m_renderTexture->pboActive()) return;

    // Bounded wait so a wedged GPU cannot hang the stop keybind. Normal
    // readbacks complete in well under a frame, so this is almost always empty.
    const auto deadline = Clock::now() + std::chrono::milliseconds(100);
    for (;;) {
        auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(
            deadline - Clock::now());
        if (remaining.count() < 0) break;

        const int pbo = m_renderTexture->pollPbo(session->queue.generation(), remaining);
        if (pbo < 0) break;

        size_t slot = FrameQueue::kDuplicate;
        uint64_t generation = 0;
        if (!session->queue.reserve(slot, generation)) {
            m_renderTexture->dropPbo(pbo);
            break;
        }
        if (slot == FrameQueue::kDuplicate) {
            // reserve() already queued the duplicate marker.
            m_renderTexture->dropPbo(pbo);
            session->duplicated.fetch_add(1, std::memory_order_relaxed);
            continue;
        }

        bool copied = m_renderTexture->copyPbo(
            pbo, session->queue.data(slot), session->queue.size(),
            session->timingEnabled ? &session->pboCopy : nullptr);
        if (copied) {
            session->queue.publish(slot, generation);
            session->captured.fetch_add(1, std::memory_order_relaxed);
            if (session->timingEnabled) {
                double expectedFirstFrame = -1.0;
                session->firstFrameMs.compare_exchange_strong(
                    expectedFirstFrame, elapsedMs(session->startBegin),
                    std::memory_order_relaxed);
            }
        } else {
            session->queue.release(slot);
        }
    }
}

bool Recorder::stop() {
    // Harvest the last in-flight PBO frame while the state still reads Recording
    // so the video worker is still draining the queue. teardownCapture() also
    // flushes as a backstop, but by then the worker may already have left its
    // loop, which would strand the final frame.
    flushPendingFrames();

    RecorderState expected = RecorderState::Recording;
    if (!m_state.compare_exchange_strong(expected, RecorderState::Finalizing,
                                         std::memory_order_acq_rel)) {
        return false;
    }
    postStateChange(expected, RecorderState::Finalizing);
    teardownCapture(true);
    if (m_session) m_session->cleanupDone.store(true, std::memory_order_release);
    geode::log::info("Recording stopped; helper is finalizing the file.");
    return true;
}

bool Recorder::cancel() {
    for (;;) {
        const auto current = m_state.load(std::memory_order_acquire);
        if (current == RecorderState::Idle || current == RecorderState::Finalizing) {
            return false;
        }
        if (current == RecorderState::Aborting) return true;

        auto session = m_session;
        if (session) {
            session->cancelRequested.store(true, std::memory_order_release);
            session->abortRequested.store(true, std::memory_order_release);
            session->audioAbortRequested.store(true, std::memory_order_release);
        }

        RecorderState expected = current;
        if (!m_state.compare_exchange_strong(expected, RecorderState::Aborting,
                                             std::memory_order_acq_rel)) {
            // The start worker moved Starting -> Recording; retry on that path.
            continue;
        }
        postStateChange(expected, RecorderState::Aborting);

        teardownCapture(false);
        if (session) session->cleanupDone.store(true, std::memory_order_release);
        geode::log::info(current == RecorderState::Starting
            ? "Recording start cancelled; no footage will be written."
            : "Recording cancelled; helper will discard the footage.");
        return true;
    }
}

void Recorder::finishSessionState(std::shared_ptr<Session> const& session) {
    // Always finish on the main thread: m_session, the FBO, and the projection
    // delegate are main-thread state. The lambda also covers start failures,
    // where the background worker exits before capture was ever torn down.
    geode::queueInMainThread([this, session] {
        if (m_session == session) {
            if (!session->cleanupDone.exchange(true, std::memory_order_acq_rel)) {
                teardownCapture(false);
            }
            m_session.reset();
        }

        // Only clear the states this session can be in; never clobber a newer
        // session. Starting covers spawn/connect/handshake failure, where the
        // worker exits before recording ever began.
        RecorderState expected = RecorderState::Aborting;
        if (!m_state.compare_exchange_strong(expected, RecorderState::Idle,
                                             std::memory_order_acq_rel)) {
            expected = RecorderState::Finalizing;
            if (!m_state.compare_exchange_strong(expected, RecorderState::Idle,
                                                 std::memory_order_acq_rel)) {
                expected = RecorderState::Starting;
                if (!m_state.compare_exchange_strong(expected, RecorderState::Idle,
                                                     std::memory_order_acq_rel)) {
                    return;
                }
            }
        }
        postStateChange(expected, RecorderState::Idle);
    });
}

#ifndef VAAPI_ASYNC_IPC
void Recorder::runSession(std::shared_ptr<Session> session) {
    auto canceled = [&] {
        return session->cancelRequested.load(std::memory_order_acquire);
    };

    LaunchInfo launch;
    launch.helperPath = session->settings.helperPath;
    launch.helperFallbackPath = session->settings.helperFallbackPath;
    launch.ffmpegPath = session->settings.ffmpegPath;
    launch.device = session->settings.device;
    launch.output = session->settings.output;
    launch.sessionLog = session->settings.sessionLog;
    launch.port = session->settings.port;
    launch.audioPort = session->settings.audioPort;
    launch.token = session->settings.token;
    launch.width = session->settings.width;
    launch.height = session->settings.height;
    launch.fps = session->settings.fps;
    launch.codec = session->settings.codec;
    launch.quality = session->settings.quality;
    launch.asyncDepth = session->settings.asyncDepth;
    launch.bDepth = session->settings.bDepth;
    launch.gop = session->settings.gop;
    launch.tileColumns = session->settings.tileColumns;
    launch.tileRows = session->settings.tileRows;
    launch.tileGroups = session->settings.tileGroups;
    launch.debugTiming = session->settings.debugTiming;

    std::string error;
    if (canceled()) {
        finishSessionState(session);
        return;
    }
    if (!spawnHelper(launch, error)) {
        if (!canceled()) reportError(error);
        finishSessionState(session);
        return;
    }
    session->startupSpawnMs = elapsedMs(session->startBegin);

    // The helper opens its PCM listener only after the video handshake, so the
    // video socket must be connected before audio starts retrying.
    const auto videoConnectBegin = Clock::now();
    if (!session->ipc.connect(session->settings, error, &session->cancelRequested)) {
        if (!canceled()) reportError(error);
        finishSessionState(session);
        return;
    }
    session->startupVideoConnectMs = elapsedMs(videoConnectBegin);

    if (session->settings.audioEnabled) {
        const auto audioConnectBegin = Clock::now();
        if (!session->audioIpc.connect(session->settings.audioPort, session->settings.token,
                                       session->settings.audioSampleRate,
                                       session->settings.audioChannels, error,
                                       &session->cancelRequested)) {
            std::string abortError;
            session->ipc.abort(abortError);
            session->ipc.close();
            if (!canceled()) reportError(error);
            finishSessionState(session);
            return;
        }
        session->startupAudioConnectMs = elapsedMs(audioConnectBegin);
    }

    RecorderState expected = RecorderState::Starting;
    if (!m_state.compare_exchange_strong(expected, RecorderState::Recording,
                                         std::memory_order_acq_rel)) {
        // cancel() won the race while the sockets were being prepared.
        std::string abortError;
        session->ipc.abort(abortError);
        session->ipc.close();
        session->audioIpc.close();
        finishSessionState(session);
        return;
    }
    postStateChange(RecorderState::Starting, RecorderState::Recording);

    if (session->cancelRequested.load(std::memory_order_acquire)) {
        // cancel() set the flag just before the state flipped to Recording.
        // Discard instead of announcing a session the user already stopped.
        expected = RecorderState::Recording;
        if (m_state.compare_exchange_strong(expected, RecorderState::Aborting,
                                            std::memory_order_acq_rel)) {
            postStateChange(RecorderState::Recording, RecorderState::Aborting);
        }
        std::string abortError;
        session->ipc.abort(abortError);
        session->ipc.close();
        session->audioIpc.close();
        finishSessionState(session);
        return;
    }

    session->startupTotalMs = elapsedMs(session->startBegin);
    geode::log::info(
        "Recording started: {}x{}@{} -> {} (AV1 CQP {}, async_depth {}, b_depth {}, gop {}, "
        "tiles {}x{}, frame queue {}, audio {}, readback {})",
        session->settings.width, session->settings.height, session->settings.fps,
        session->settings.output, session->settings.quality, session->settings.asyncDepth,
        session->settings.bDepth, session->settings.gop, session->settings.tileColumns,
        session->settings.tileRows, session->settings.queueDepth,
        session->settings.audioSampleRate
            ? std::to_string(session->settings.audioSampleRate) + " Hz/" +
                  std::to_string(session->settings.audioChannels) + " ch"
            : "disabled",
        session->pboActive ? "PBO async" : "synchronous");
    if (session->timingEnabled) {
        geode::log::info(
            "Startup timing: request {:.2f} ms, total {:.2f} ms (audio {:.2f}, spawn {:.2f}, "
            "video connect {:.2f}, audio connect {:.2f}, setup {:.2f})",
            session->startupRequestMs, session->startupTotalMs, session->startupAudioMs,
            session->startupSpawnMs, session->startupVideoConnectMs,
            session->startupAudioConnectMs, session->startupSetupMs);
    }

    if (session->settings.audioEnabled) {
        session->audioThread = std::jthread([this, session] { audioWorker(session); });
    }
    reportStarted();
    runVideoWorker(session);

    if (session->audioThread.joinable()) session->audioThread.join();
    session->ipc.close();
    session->audioIpc.close();
    finishSessionState(session);
}
#endif // !VAAPI_ASYNC_IPC

void Recorder::discardFrames() {
    auto session = m_session;
    if (!session || !isRecording()) return;
    // One generation is shared by both streams. The video worker sends it in
    // the reset frame payload; the audio worker sends it on the PCM socket.
    const uint32_t generation = session->audioGeneration.fetch_add(1) + 1u;
    session->resetGeneration.store(generation, std::memory_order_release);
    session->audioDiscardRequested.store(true, std::memory_order_release);
    session->queue.requestDiscard();
    session->audio.clear();
    session->captured.store(0, std::memory_order_release);
}

void Recorder::captureFrame(cocos2d::CCNode* node) {
    auto session = m_session;
    if (!session || !isRecording()) return;

    ScopedCaptureFlag capturing(m_capturing);
    const bool timing = session->timingEnabled;
    const auto frameBegin = timing ? Clock::now() : Clock::time_point{};

    auto alignAudio = [&] {
        // Align PCM to the first real frame. Helper startup and the loopback
        // handshake can produce a few hundred ms of audio before any picture
        // exists; sending it would make the muxed audio trail the video. With
        // PBO this runs when frame 0 is issued, not when its copy is published
        // on the next tick, so sample 0 still matches video frame 0.
        if (!session->audioGateOpen.exchange(true, std::memory_order_acq_rel)) {
            session->audio.clear();
            geode::log::debug("Audio aligned to frame 0 at sample {}",
                              session->audio.producedFrames());
        }
    };

    auto markCaptured = [&] {
        session->captured.fetch_add(1, std::memory_order_relaxed);
        if (timing) {
            double expectedFirstFrame = -1.0;
            session->firstFrameMs.compare_exchange_strong(
                expectedFirstFrame, elapsedMs(session->startBegin),
                std::memory_order_relaxed);
        }
    };

    if (m_renderTexture && m_renderTexture->pboActive()) {
        const uint64_t generation = session->queue.generation();

        // Before starting a new readback, harvest the oldest completed one.
        // Zero timeout: a frame that is not ready becomes a duplicate marker,
        // exactly like the full synchronous queue today.
        const int ready = m_renderTexture->pollPbo(generation, std::chrono::nanoseconds{0});
        ++session->pboPolls;
        if (ready >= 0) {
            ++session->pboReady;
            size_t slot = FrameQueue::kDuplicate;
            uint64_t slotGeneration = 0;
            const auto reserveBegin = timing ? Clock::now() : Clock::time_point{};
            const bool reserved = session->queue.reserve(slot, slotGeneration);
            if (timing) session->reserve.record(Clock::now() - reserveBegin);
            if (!reserved) {
                m_renderTexture->dropPbo(ready);
                return;
            }

            if (slot == FrameQueue::kDuplicate) {
                // reserve() queued the duplicate marker because the queue is full.
                m_renderTexture->dropPbo(ready);
                session->duplicated.fetch_add(1, std::memory_order_relaxed);
            } else {
                const auto copyBegin = timing ? Clock::now() : Clock::time_point{};
                const bool copied = m_renderTexture->copyPbo(
                    ready, session->queue.data(slot), session->queue.size(),
                    timing ? &session->pboCopy : nullptr);
                if (copied) {
                    ++session->pboCopies;
                    const auto publishBegin = timing ? Clock::now() : Clock::time_point{};
                    session->queue.publish(slot, slotGeneration);
                    if (timing) session->publish.record(Clock::now() - publishBegin);
                    markCaptured();
                } else {
                    ++session->pboCopyFailures;
                    session->queue.release(slot);
                }
            }
        } else if (session->queue.hasLastFrame()) {
            ++session->pboNotReady;
            // The previous readback is still in flight; keep output paced with
            // the worker's retained last frame instead of blocking the game.
            session->queue.publishDuplicate();
            session->duplicated.fetch_add(1, std::memory_order_relaxed);
        } else {
            ++session->pboNotReady;
        }

        const int pbo = m_renderTexture->acquirePbo();
        if (pbo >= 0 && node) {
            ++session->pboIssues;
            // Capture the current picture into the next pack buffer. The fence
            // is checked on a later tick, so nothing here waits for the GPU.
            m_renderTexture->renderAndIssuePbo(
                node, pbo, session->queue.generation(),
                timing ? &session->render : nullptr,
                timing ? &session->readback : nullptr);
            alignAudio();
        } else if (pbo < 0) {
            ++session->pboNoFree;
        }

        if (timing) session->frameTotal.record(Clock::now() - frameBegin);
        return;
    }

    size_t slot = FrameQueue::kDuplicate;
    uint64_t generation = 0;
    const auto reserveBegin = timing ? Clock::now() : Clock::time_point{};
    const bool reserved = session->queue.reserve(slot, generation);
    if (timing) {
        session->reserve.record(Clock::now() - reserveBegin);
    }
    if (!reserved) return;

    if (slot == FrameQueue::kDuplicate) {
        session->duplicated.fetch_add(1, std::memory_order_relaxed);
        if (timing) {
            session->frameTotal.record(Clock::now() - frameBegin);
        }
        return;
    }

    // Audio may legitimately lead video: do not clear the tap here. A short
    // lead is corrected by the helper when it muxes by sample clock.

    if (m_renderTexture) {
        m_renderTexture->capture(
            node, session->queue.data(slot), session->queue.size(),
            timing ? &session->render : nullptr,
            timing ? &session->readback : nullptr);
    }
    const auto publishBegin = timing ? Clock::now() : Clock::time_point{};
    session->queue.publish(slot, generation);
    if (timing) {
        session->publish.record(Clock::now() - publishBegin);
    }

    alignAudio();
    markCaptured();
    if (timing) session->frameTotal.record(Clock::now() - frameBegin);
}

#ifndef VAAPI_ASYNC_IPC
void Recorder::audioWorker(std::shared_ptr<Session> session) {
    geode::utils::thread::setName("VAAPI Recorder Audio");

    const uint32_t channels = session->settings.audioChannels;
    constexpr uint32_t kChunkFrames = 4096;
    session->audioScratch.resize(static_cast<size_t>(kChunkFrames) * channels);

    uint64_t sent = 0;
    uint32_t generation = 0;
    std::string error;

    auto fail = [&](std::string const& message) {
        session->audioAbortRequested.store(true, std::memory_order_release);
        session->abortRequested.store(true, std::memory_order_release);
        session->queue.stop();
        RecorderState expected = RecorderState::Recording;
        m_state.compare_exchange_strong(expected, RecorderState::Aborting,
                                        std::memory_order_acq_rel);
        reportError(message);
    };

    // Discard changes arrive from the game thread. Both streams carry the
    // same generation so the helper can drop in-flight stale PCM safely.
    auto applyReset = [&]() -> bool {
        generation = session->resetGeneration.load(std::memory_order_acquire);
        if (!session->audioIpc.reset(generation, error)) {
            fail(error.empty() ? "failed to reset audio stream" : error);
            return false;
        }
        sent = 0;
        session->audioSamplesSent.store(0, std::memory_order_release);
        return true;
    };

    auto pump = [&]() -> bool {
        const uint32_t got = session->audio.read(session->audioScratch.data(), kChunkFrames);
        if (got == 0) return true;

        // A reset may have landed while the samples were being copied.
        if (session->resetGeneration.load(std::memory_order_acquire) != generation) {
            return applyReset();
        }
        const auto bytes = static_cast<size_t>(got) * channels * sizeof(float);
        const auto audioSendBegin = session->timingEnabled ? Clock::now() : Clock::time_point{};
        const bool sentPcm = session->audioIpc.sendPcm(
            reinterpret_cast<uint8_t const*>(session->audioScratch.data()), bytes,
            generation, sent, error);
        if (session->timingEnabled) {
            session->audioSocketSend.record(Clock::now() - audioSendBegin);
        }
        if (!sentPcm) {
            fail(error.empty() ? "failed to send PCM" : error);
            return false;
        }
        sent += got;
        session->audioSamplesSent.store(sent, std::memory_order_release);
        return true;
    };

    while (!session->audioAbortRequested.load(std::memory_order_acquire)) {
        if (!session->audioGateOpen.load(std::memory_order_acquire)) {
            // Nothing has been captured yet, so any PCM in the ring is
            // pre-roll. Do not publish it before video frame 0 exists.
            if (session->captureStopped.load(std::memory_order_acquire)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        if (session->resetGeneration.load(std::memory_order_acquire) != generation) {
            if (!applyReset()) break;
        }
        if (!pump()) break;
        if (!session->audio.hasPending()) {
            // captureStopped is published only after the DSP has been removed,
            // so once it is set and the ring is empty this is the real tail.
            if (session->captureStopped.load(std::memory_order_acquire)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    if (session->audioAbortRequested.load(std::memory_order_acquire)) {
        std::string abortError;
        if (!session->audioIpc.abort(
                session->resetGeneration.load(std::memory_order_acquire),
                abortError) && !abortError.empty()) {
            geode::log::warn("Could not abort audio stream: {}", abortError);
        }
    } else {
        // The DSP has been stopped by teardown(); drain whatever it already
        // published, then tell the helper that the audio tail is complete.
        if (!session->audioGateOpen.load(std::memory_order_acquire)) {
            // A stop before the first frame produced no video; discard the
            // startup pre-roll instead of muxing audio with no picture.
            session->audio.clear();
        }
        for (;;) {
            const uint32_t got = session->audio.read(session->audioScratch.data(), kChunkFrames);
            if (got == 0) break;
            const auto bytes = static_cast<size_t>(got) * channels * sizeof(float);
            const auto audioSendBegin = session->timingEnabled ? Clock::now() : Clock::time_point{};
            const bool sentPcm = session->audioIpc.sendPcm(
                reinterpret_cast<uint8_t const*>(session->audioScratch.data()), bytes,
                generation, sent, error);
            if (session->timingEnabled) {
                session->audioSocketSend.record(Clock::now() - audioSendBegin);
            }
            if (!sentPcm) {
                fail(error.empty() ? "failed to drain PCM" : error);
                break;
            }
            sent += got;
            session->audioSamplesSent.store(sent, std::memory_order_release);
        }
        std::string finishError;
        if (!session->audioIpc.finish(
                session->resetGeneration.load(std::memory_order_acquire),
                sent, finishError) && !finishError.empty()) {
            reportError(finishError);
        }
    }
    session->audioDone.store(true, std::memory_order_release);
}
#endif // !VAAPI_ASYNC_IPC

#ifndef VAAPI_ASYNC_IPC
void Recorder::runVideoWorker(std::shared_ptr<Session> session) {
    geode::utils::thread::setName("VAAPI Recorder IPC");

    auto abort = [this, session](std::string const& message, uint32_t sent) {
        session->abortRequested.store(true, std::memory_order_release);
        session->audioAbortRequested.store(true, std::memory_order_release);
        session->queue.stop();
        session->ipc.close();
        reportError(message);
        logFrameStats(*session, sent);
        RecorderState expected = RecorderState::Recording;
        m_state.compare_exchange_strong(expected, RecorderState::Aborting,
                                        std::memory_order_acq_rel);
    };

    auto finalizeAndReport = [this, session](uint32_t sentFrames) {
        // The audio worker owns the final sample count. Wait for its drain (the
        // helper rejects a FINAL whose counts do not match), but never block the
        // video worker forever if the audio socket is wedged.
        uint64_t audioSamples = 0;
        if (session->settings.audioEnabled) {
            const auto deadline = Clock::now() + std::chrono::seconds(5);
            while (!session->audioDone.load(std::memory_order_acquire) &&
                   Clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (!session->audioDone.load(std::memory_order_acquire)) {
                geode::log::warn("Audio worker did not finish before FINAL; sending current count");
            }
            audioSamples = session->audioSamplesSent.load(std::memory_order_acquire);
        }

        protocol::FinalStatus status;
        std::string finishError;
        const auto finalizeBegin = session->timingEnabled ? Clock::now() : Clock::time_point{};
        bool gotStatus = session->ipc.finish(sentFrames, audioSamples, status, finishError);
        if (session->timingEnabled) {
            session->finalize.record(Clock::now() - finalizeBegin);
        }
        std::string path = session->ipc.outputPath().empty()
            ? session->settings.output : session->ipc.outputPath();

        if (gotStatus) {
            auto reasonLength = std::min<uint32_t>(status.reasonLength, sizeof(status.reason));
            std::string reason(status.reason, reasonLength);
            geode::log::info("IPC final status: frames={} ffmpeg_exit={} ok={}",
                             status.frames, status.ffmpegExit, status.ok != 0);
            if (status.ok) {
                reportCompletion(true, "Recording saved.", path);
            } else {
                reportCompletion(false,
                    reason.empty() ? "ffmpeg failed to finalize the video" : reason, path);
            }
        } else {
            reportCompletion(false, finishError, path);
        }
    };

    auto finishSession = [this, session, finalizeAndReport](uint32_t sent) {
        if (session->abortRequested.load(std::memory_order_acquire)) {
            session->audioAbortRequested.store(true, std::memory_order_release);
            if (session->ipc.connected()) {
                std::string abortError;
                if (!session->ipc.abort(abortError)) {
                    geode::log::warn("Could not request helper discard: {}", abortError);
                }
            }
        } else {
            finalizeAndReport(sent);
        }
        session->ipc.close();
        logFrameStats(*session, sent);
    };

    if (m_state.load(std::memory_order_acquire) != RecorderState::Recording) {
        session->queue.stop();
        finishSession(0);
        return;
    }

    uint32_t index = 0;
    uint64_t frameGeneration = session->queue.generation();
    std::string error;

    auto handleDiscard = [&]() -> bool {
        if (!session->queue.consumeDiscard()) return true;

        const uint32_t generation = session->resetGeneration.load(std::memory_order_acquire);
        std::string discardError;
        if (!session->ipc.discardAttempt(generation, discardError)) {
            abort(discardError, index);
            return false;
        }

        index = 0;
        frameGeneration = session->queue.generation();
        return true;
    };

    // Exit only when the queue reports Stop, not on a state check here. stop()
    // flushes the final PBO frame while the state is still Recording, then
    // flips the state and calls queue.stop(); checking the state at the top of
    // this loop can observe the flip before stop() and strand that flushed
    // frame. wait() drains every published message before returning Stop.
    for (;;) {
        if (!handleDiscard()) return;

        FrameQueue::Message message;
        auto result = session->queue.wait(message);
        if (result == FrameQueue::WaitResult::Discard) continue;
        if (result == FrameQueue::WaitResult::Stop) break;

        if (message.generation != frameGeneration ||
            (message.duplicate && !session->queue.hasLastFrame())) {
            session->queue.release(message.slot);
            session->dropped.fetch_add(1, std::memory_order_relaxed);
            continue;
        }

        auto* pixels = message.duplicate ? session->queue.lastFrameData()
                                         : session->queue.data(message.slot);
        bool sentFrame = false;
        if (pixels) {
            const auto sendBegin = session->timingEnabled ? Clock::now() : Clock::time_point{};
            sentFrame = session->ipc.sendFrame(
                pixels, session->queue.size(), index, error);
            if (session->timingEnabled) {
                session->socketSend.record(Clock::now() - sendBegin);
            }
        }
        if (!pixels || !sentFrame) {
            abort(error.empty() ? "frame queue slot is unavailable" : error, index);
            return;
        }
        ++index;

        if (!message.duplicate) {
            // Remember in a dedicated buffer, then return the ring slot so
            // the producer can capture again even at depth 1.
            session->queue.rememberFrame(message.slot);
            session->queue.release(message.slot);
        }
    }

    finishSession(index);
}
#endif // !VAAPI_ASYNC_IPC

} // namespace vaapi_recorder
