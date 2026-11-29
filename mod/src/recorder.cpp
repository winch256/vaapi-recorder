#include "recorder.hpp"

#include "audio.hpp"

#include <Geode/cocos/include/CCProtocols.h>
#include <Geode/cocos/platform/win32/CCGL.h>
#include <Geode/loader/Log.hpp>
#include <Geode/utils/general.hpp>

#include <algorithm>
#include <thread>

namespace vaapi_recorder {

namespace {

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
    std::atomic<uint32_t> captured{0};
    std::atomic<uint32_t> duplicated{0};
    std::atomic<uint32_t> dropped{0};
    std::atomic<uint32_t> audioUnderruns{0};
    uint64_t audioSamplesSent = 0; // worker-owned
    std::vector<float> audioScratch; // worker-owned
};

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
    m_notEmpty.notify_all();
}

void FrameQueue::stop() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stopping = true;
    }
    m_notEmpty.notify_all();
}

bool FrameQueue::reserve(size_t& slot, uint64_t& generation) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_stopping) return false;

    generation = m_generation.load(std::memory_order_acquire);
    if (m_free.empty()) {
        m_ready.push_back({kDuplicate, true, generation});
        m_notEmpty.notify_one();
        slot = kDuplicate;
        return true;
    }

    slot = m_free.back();
    m_free.pop_back();
    return true;
}

void FrameQueue::publish(size_t slot, uint64_t generation) {
    if (slot == kDuplicate) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_stopping) {
        m_free.push_back(slot);
        return;
    }
    m_ready.push_back({slot, false, generation});
    m_notEmpty.notify_one();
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
    m_notEmpty.notify_all();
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

    void begin() {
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
    }

    void end() const {
        if (m_texture) glDeleteTextures(1, &m_texture);
        if (m_fbo) glDeleteFramebuffers(1, &m_fbo);
    }

    void capture(cocos2d::CCNode* node, uint8_t* buffer, size_t bufferSize) {
        if (!node || !buffer || bufferSize < static_cast<size_t>(m_width) * m_height * 4) return;

        glViewport(0, 0, m_width, m_height);
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &m_oldFBO);
        glBindFramebuffer(GL_FRAMEBUFFER, m_fbo);

        auto director = cocos2d::CCDirector::sharedDirector();
        director->setProjection(cocos2d::kCCDirectorProjectionCustom);
        node->visit();
        director->setProjection(cocos2d::kCCDirectorProjection2D);

        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, m_width, m_height, GL_RGBA, GL_UNSIGNED_BYTE, buffer);

        glBindFramebuffer(GL_FRAMEBUFFER, m_oldFBO);
        director->setViewport();
    }

private:
    uint32_t m_width;
    uint32_t m_height;
    GLuint m_fbo = 0;
    GLuint m_texture = 0;
    GLint m_oldFBO = 0;
    GLint m_oldRBO = 0;
};

Recorder::Recorder() = default;
Recorder::~Recorder() = default;

Recorder& Recorder::get() {
    static Recorder instance;
    return instance;
}

void Recorder::setErrorCallback(std::function<void(std::string)> callback) {
    m_errorCallback = std::move(callback);
}

void Recorder::setCompletionCallback(CompletionCallback callback) {
    m_completionCallback = std::move(callback);
}

void Recorder::reportError(std::string const& error) {
    geode::log::error("Recorder error: {}", error);
    auto callback = m_errorCallback;
    if (callback) {
        geode::queueInMainThread([callback, error] { callback(error); });
    }
}

void Recorder::reportCompletion(bool ok, std::string message, std::string path) {
    geode::log::info("Recording finalized: ok={} path={} message={}", ok, path, message);
    auto callback = m_completionCallback;
    if (callback) {
        geode::queueInMainThread([callback, ok, message, path] {
            callback(ok, message, path);
        });
    }
}

void Recorder::logFrameStats(Session const& session, uint32_t sent) const {
    geode::log::debug(
        "Frame handoff: sent {} (captured {}, duplicated {}, dropped {}); "
        "audio: {} Hz/{} ch, underrun frames {}, dropped frames {}",
        sent,
        session.captured.load(std::memory_order_relaxed),
        session.duplicated.load(std::memory_order_relaxed),
        session.dropped.load(std::memory_order_relaxed),
        session.settings.audioSampleRate,
        session.settings.audioChannels,
        session.audioUnderruns.load(std::memory_order_relaxed),
        session.audio.droppedFrames());
}

bool Recorder::start(RecorderSettings settings, std::string& error) {
    if (m_recording.exchange(true)) {
        error = "Recording is already active.";
        return false;
    }
    m_abortRequested.store(false, std::memory_order_release);

    auto session = std::make_shared<Session>();
    session->settings = std::move(settings);

    if (session->settings.audioEnabled) {
        uint32_t rate = 0;
        uint32_t channels = 0;
        if (!AudioCapture::get().start(&session->audio, rate, channels, error)) {
            m_recording.store(false);
            return false;
        }
        session->settings.audioSampleRate = rate;
        session->settings.audioChannels = channels;
    } else {
        session->settings.audioSampleRate = 0;
        session->settings.audioChannels = 0;
    }

    LaunchInfo launch;
    launch.helperPath = session->settings.helperPath;
    launch.ffmpegPath = session->settings.ffmpegPath;
    launch.device = session->settings.device;
    launch.output = session->settings.output;
    launch.port = session->settings.port;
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

    if (!spawnHelper(launch, error)) {
        AudioCapture::get().stop();
        m_recording.store(false);
        return false;
    }

    auto frameSize = static_cast<size_t>(session->settings.width) *
                     session->settings.height * 4u;
    session->queue.reset(session->settings.queueDepth, frameSize);

    m_session = session;
    m_currentSession.store(session.get(), std::memory_order_release);
    m_renderTexture = std::make_unique<RenderTexture>(
        session->settings.width, session->settings.height);
    m_renderTexture->begin();

    auto director = cocos2d::CCDirector::sharedDirector();
    m_oldProjectionDelegate = director->m_pProjectionDelegate;
    m_newProjectionDelegate = new ProjectionDelegate();
    director->m_pProjectionDelegate = m_newProjectionDelegate;

    geode::log::info(
        "Recording started: {}x{}@{} -> {} (AV1 CQP {}, async_depth {}, b_depth {}, gop {}, "
        "tiles {}x{}, frame queue {}, audio {})",
        session->settings.width, session->settings.height, session->settings.fps,
        session->settings.output, session->settings.quality, session->settings.asyncDepth,
        session->settings.bDepth, session->settings.gop, session->settings.tileColumns,
        session->settings.tileRows, session->settings.queueDepth,
        session->settings.audioSampleRate
            ? std::to_string(session->settings.audioSampleRate) + " Hz/" +
                  std::to_string(session->settings.audioChannels) + " ch"
            : "disabled");

    std::thread([this, session] { worker(session); }).detach();
    return true;
}

void Recorder::teardown() {
    // Stop new PCM from entering the session's queue, but leave already
    // buffered samples for the worker to pair with the final video frames.
    AudioCapture::get().stop();
    if (m_session) m_session->queue.stop();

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

void Recorder::stop() {
    if (!m_recording.exchange(false)) return;
    teardown();
    geode::log::info("Recording stopped; helper is finalizing the file.");
}

void Recorder::cancel() {
    // Set the flag before clearing m_recording: the worker exits its loop as
    // soon as it sees m_recording false, and must already know to discard.
    m_abortRequested.store(true, std::memory_order_release);
    if (!m_recording.exchange(false, std::memory_order_acq_rel)) {
        m_abortRequested.store(false, std::memory_order_release);
        return;
    }
    teardown();
    geode::log::info("Recording cancelled; helper will discard the footage.");
}

void Recorder::discardFrames() {
    if (!m_recording.load(std::memory_order_acquire) || !m_session) return;
    m_session->queue.requestDiscard();
    m_session->audio.clear();
    // The next real frame clears audio again just before publish, so samples
    // captured during the level reset never lead the first picture.
    m_session->captured.store(0, std::memory_order_release);
}

void Recorder::captureFrame(cocos2d::CCNode* node) {
    auto session = m_session;
    if (!session || !m_recording.load(std::memory_order_acquire)) return;

    size_t slot = FrameQueue::kDuplicate;
    uint64_t generation = 0;
    if (!session->queue.reserve(slot, generation)) return;

    if (slot == FrameQueue::kDuplicate) {
        session->duplicated.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    if (session->captured.load(std::memory_order_relaxed) == 0) {
        session->audio.clear();
    }

    if (m_renderTexture) {
        m_renderTexture->capture(node, session->queue.data(slot), session->queue.size());
    }
    session->queue.publish(slot, generation);
    session->captured.fetch_add(1, std::memory_order_relaxed);
}

void Recorder::worker(std::shared_ptr<Session> session) {
    geode::utils::thread::setName("VAAPI Recorder IPC");

    auto isCurrent = [this, session] {
        return m_currentSession.load(std::memory_order_acquire) == session.get();
    };
    auto abort = [this, session, isCurrent](std::string const& message, uint32_t sent) {
        if (isCurrent()) {
            m_recording.store(false);
            AudioCapture::get().stop();
        }
        session->queue.stop();
        session->ipc.close();
        reportError(message);
        logFrameStats(*session, sent);
    };

    std::string error;
    if (!session->ipc.connect(session->settings, error)) {
        abort(error, 0);
        return;
    }

    auto finalizeAndReport = [this, session]() {
        protocol::FinalStatus status;
        std::string finishError;
        bool gotStatus = session->ipc.finish(status, finishError);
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
        if (m_abortRequested.exchange(false, std::memory_order_acq_rel)) {
            std::string abortError;
            if (!session->ipc.abort(abortError)) {
                geode::log::warn("Could not request helper discard: {}", abortError);
            }
        } else {
            finalizeAndReport();
        }
        session->ipc.close();
        logFrameStats(*session, sent);
    };

    if (!m_recording.load() || !isCurrent()) {
        session->queue.stop();
        finishSession(0);
        return;
    }

    uint32_t index = 0;
    uint64_t generation = session->queue.generation();

    auto handleDiscard = [&]() -> bool {
        if (!session->queue.consumeDiscard()) return true;

        std::string discardError;
        if (!session->ipc.discardAttempt(discardError)) {
            abort(discardError, index);
            return false;
        }

        index = 0;
        generation = session->queue.generation();
        session->audioSamplesSent = 0;
        return true;
    };

    // PCM is paired with video by frame index, so A/V sync does not depend on
    // when the FMOD thread happened to fill the ring.
    auto sendAudioForFrame = [&](uint32_t frameIndex) -> bool {
        const uint32_t sampleRate = session->settings.audioSampleRate;
        const uint32_t channels = session->settings.audioChannels;
        if (sampleRate == 0 || channels == 0) return true;

        const uint64_t target = static_cast<uint64_t>(frameIndex + 1u) * sampleRate /
                                session->settings.fps;
        if (target <= session->audioSamplesSent) return true;
        const uint32_t wanted = static_cast<uint32_t>(target - session->audioSamplesSent);

        session->audioScratch.resize(static_cast<size_t>(wanted) * channels);
        const uint32_t got = session->audio.read(session->audioScratch.data(), wanted);
        if (got < wanted) {
            session->audioUnderruns.fetch_add(wanted - got, std::memory_order_relaxed);
        }
        const auto bytes = static_cast<size_t>(wanted) * channels * sizeof(float);
        if (!session->ipc.sendAudio(
                reinterpret_cast<uint8_t const*>(session->audioScratch.data()), bytes,
                frameIndex, error)) {
            abort(error.empty() ? "failed to send audio" : error, frameIndex);
            return false;
        }
        session->audioSamplesSent = target;
        return true;
    };

    while (m_recording.load() && isCurrent()) {
        if (!handleDiscard()) return;

        FrameQueue::Message message;
        auto result = session->queue.wait(message);
        if (result == FrameQueue::WaitResult::Discard) continue;
        if (result == FrameQueue::WaitResult::Stop) break;

        if (message.generation != generation ||
            (message.duplicate && !session->queue.hasLastFrame())) {
            session->queue.release(message.slot);
            session->dropped.fetch_add(1, std::memory_order_relaxed);
            continue;
        }

        if (!sendAudioForFrame(index)) return;

        auto* pixels = message.duplicate ? session->queue.lastFrameData()
                                         : session->queue.data(message.slot);
        if (!pixels || !session->ipc.sendFrame(pixels, session->queue.size(), index, error)) {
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

} // namespace vaapi_recorder
