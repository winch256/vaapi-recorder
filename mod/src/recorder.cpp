#include "recorder.hpp"

#include "audio.hpp"
#include "timing.hpp"

#include <Geode/cocos/include/CCProtocols.h>
#include <Geode/cocos/platform/win32/CCGL.h>
#include <Geode/loader/Log.hpp>
#include <Geode/utils/general.hpp>

#include <algorithm>
#include <chrono>
#include <thread>

namespace vaapi_recorder {

namespace {

using Clock = std::chrono::steady_clock;

double elapsedMs(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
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
    // PCM before the first video frame is helper startup pre-roll, not part
    // of the take. The audio worker waits for this gate, then clears the ring
    // at the producer's current head so sample 0 matches video frame 0.
    std::atomic<bool> audioGateOpen{false};
    std::vector<float> audioScratch; // audio worker-owned

    // Phase 0 timing. Disabled unless the debug timing setting is on, so the
    // production path only pays a relaxed atomic load per recorded stage.
    bool timingEnabled = false;
    DurationHistogram reserve;
    DurationHistogram render;
    DurationHistogram readback;
    DurationHistogram publish;
    DurationHistogram socketSend;
    DurationHistogram audioSocketSend;
    DurationHistogram frameTotal;
    DurationHistogram finalize;
    Clock::time_point startBegin;
    double startupAudioMs = -1.0;
    double startupSpawnMs = -1.0;
    double startupVideoConnectMs = -1.0;
    double startupAudioConnectMs = -1.0;
    double startupSetupMs = -1.0;
    double startupTotalMs = -1.0;
    std::atomic<double> firstFrameMs{-1.0};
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

    void capture(cocos2d::CCNode* node, uint8_t* buffer, size_t bufferSize,
                 DurationHistogram* renderTiming = nullptr,
                 DurationHistogram* readbackTiming = nullptr) {
        if (!node || !buffer || bufferSize < static_cast<size_t>(m_width) * m_height * 4) return;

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

    if (!session.timingEnabled) return;

    auto frame = session.frameTotal.summary();
    auto reserve = session.reserve.summary();
    auto render = session.render.summary();
    auto readback = session.readback.summary();
    auto publish = session.publish.summary();
    auto send = session.socketSend.summary();
    auto audioSend = session.audioSocketSend.summary();
    auto finalize = session.finalize.summary();

    geode::log::info(
        "Timing p50/p95 ms: frame {:.3f}/{:.3f} (max {:.3f}, n={}), "
        "reserve {:.3f}/{:.3f}, render {:.3f}/{:.3f}, "
        "readback {:.3f}/{:.3f}, publish {:.3f}/{:.3f}, "
        "video send {:.3f}/{:.3f}, audio send {:.3f}/{:.3f}",
        frame.p50Ms, frame.p95Ms, frame.maxMs, frame.count,
        reserve.p50Ms, reserve.p95Ms, render.p50Ms, render.p95Ms,
        readback.p50Ms, readback.p95Ms, publish.p50Ms, publish.p95Ms,
        send.p50Ms, send.p95Ms, audioSend.p50Ms, audioSend.p95Ms);
    geode::log::info(
        "Timing startup: total {:.2f} ms (audio {:.2f}, spawn {:.2f}, "
        "video connect {:.2f}, audio connect {:.2f}, setup {:.2f}); "
        "first frame {:.2f} ms; finalize {:.2f} ms (n={})",
        session.startupTotalMs, session.startupAudioMs, session.startupSpawnMs,
        session.startupVideoConnectMs, session.startupAudioConnectMs,
        session.startupSetupMs, session.firstFrameMs.load(std::memory_order_relaxed),
        finalize.count ? finalize.p50Ms : -1.0, finalize.count);
}

bool Recorder::start(RecorderSettings settings, std::string& error) {
    const auto startBegin = Clock::now();
    if (m_recording.exchange(true)) {
        error = "Recording is already active.";
        return false;
    }
    m_abortRequested.store(false, std::memory_order_release);

    auto session = std::make_shared<Session>();
    session->settings = std::move(settings);
    session->startBegin = startBegin;
    session->timingEnabled = session->settings.debugTiming;
    session->reserve.setEnabled(session->timingEnabled);
    session->render.setEnabled(session->timingEnabled);
    session->readback.setEnabled(session->timingEnabled);
    session->publish.setEnabled(session->timingEnabled);
    session->socketSend.setEnabled(session->timingEnabled);
    session->audioSocketSend.setEnabled(session->timingEnabled);
    session->frameTotal.setEnabled(session->timingEnabled);
    session->finalize.setEnabled(session->timingEnabled);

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
    session->startupAudioMs = elapsedMs(startBegin);

    LaunchInfo launch;
    launch.helperPath = session->settings.helperPath;
    launch.ffmpegPath = session->settings.ffmpegPath;
    launch.device = session->settings.device;
    launch.output = session->settings.output;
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

    if (!spawnHelper(launch, error)) {
        AudioCapture::get().stop();
        m_recording.store(false);
        return false;
    }
    session->startupSpawnMs = elapsedMs(startBegin);

    // The helper opens its PCM listener only after the video handshake, so the
    // video socket must be connected before audio starts retrying. The worker
    // below reuses this connection instead of opening a second one.
    const auto videoConnectBegin = Clock::now();
    if (!session->ipc.connect(session->settings, error)) {
        AudioCapture::get().stop();
        m_recording.store(false);
        return false;
    }
    session->startupVideoConnectMs = elapsedMs(videoConnectBegin);

    if (session->settings.audioEnabled) {
        // connectLoopback retries here, keeping FMOD's callback independent of
        // native helper startup timing.
        const auto audioConnectBegin = Clock::now();
        if (!session->audioIpc.connect(session->settings.audioPort, session->settings.token,
                                       session->settings.audioSampleRate,
                                       session->settings.audioChannels, error)) {
            std::string abortError;
            session->ipc.abort(abortError);
            session->ipc.close();
            AudioCapture::get().stop();
            m_recording.store(false);
            return false;
        }
        session->startupAudioConnectMs = elapsedMs(audioConnectBegin);
    }

    const auto setupBegin = Clock::now();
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
    session->startupSetupMs = elapsedMs(setupBegin);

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

    session->startupTotalMs = elapsedMs(startBegin);
    if (session->timingEnabled) {
        geode::log::info(
            "Startup timing: total {:.2f} ms (audio {:.2f}, spawn {:.2f}, "
            "video connect {:.2f}, audio connect {:.2f}, setup {:.2f})",
            session->startupTotalMs, session->startupAudioMs,
            session->startupSpawnMs, session->startupVideoConnectMs,
            session->startupAudioConnectMs, session->startupSetupMs);
    }

    if (session->settings.audioEnabled) {
        std::thread([this, session] { audioWorker(session); }).detach();
    }
    std::thread([this, session] { worker(session); }).detach();
    return true;
}

void Recorder::teardown() {
    // Stop new PCM from entering the ring, but leave already buffered samples
    // for the audio worker to drain. Audio is no longer paced by video frames.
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
    // Set the flag before clearing m_recording: both workers exit their loops
    // as soon as they see m_recording false, and must already know to discard.
    auto* session = m_session.get();
    if (session) session->audioAbortRequested.store(true, std::memory_order_release);
    m_abortRequested.store(true, std::memory_order_release);
    if (!m_recording.exchange(false, std::memory_order_acq_rel)) {
        m_abortRequested.store(false, std::memory_order_release);
        if (session) session->audioAbortRequested.store(false, std::memory_order_release);
        return;
    }
    teardown();
    geode::log::info("Recording cancelled; helper will discard the footage.");
}

void Recorder::discardFrames() {
    if (!m_recording.load(std::memory_order_acquire) || !m_session) return;
    // One generation is shared by both streams. The video worker sends it in
    // the reset frame payload; the audio worker sends it on the PCM socket.
    const uint32_t generation = m_session->audioGeneration.fetch_add(1) + 1u;
    m_session->resetGeneration.store(generation, std::memory_order_release);
    m_session->audioDiscardRequested.store(true, std::memory_order_release);
    m_session->queue.requestDiscard();
    m_session->audio.clear();
    m_session->captured.store(0, std::memory_order_release);
}

void Recorder::captureFrame(cocos2d::CCNode* node) {
    auto session = m_session;
    if (!session || !m_recording.load(std::memory_order_acquire)) return;

    const auto frameBegin = session->timingEnabled ? Clock::now() : Clock::time_point{};
    size_t slot = FrameQueue::kDuplicate;
    uint64_t generation = 0;
    const auto reserveBegin = session->timingEnabled ? Clock::now() : Clock::time_point{};
    const bool reserved = session->queue.reserve(slot, generation);
    if (session->timingEnabled) {
        session->reserve.record(Clock::now() - reserveBegin);
    }
    if (!reserved) return;

    if (slot == FrameQueue::kDuplicate) {
        session->duplicated.fetch_add(1, std::memory_order_relaxed);
        if (session->timingEnabled) {
            session->frameTotal.record(Clock::now() - frameBegin);
        }
        return;
    }

    // Audio may legitimately lead video: do not clear the tap here. A short
    // lead is corrected by the helper when it muxes by sample clock.

    if (m_renderTexture) {
        m_renderTexture->capture(
            node, session->queue.data(slot), session->queue.size(),
            session->timingEnabled ? &session->render : nullptr,
            session->timingEnabled ? &session->readback : nullptr);
    }
    const auto publishBegin = session->timingEnabled ? Clock::now() : Clock::time_point{};
    session->queue.publish(slot, generation);
    if (session->timingEnabled) {
        session->publish.record(Clock::now() - publishBegin);
    }

    // Align PCM to the first real frame. Helper startup and the loopback
    // handshake can produce a few hundred ms of audio before any picture
    // exists; sending it would make the muxed audio trail the video.
    if (!session->audioGateOpen.exchange(true, std::memory_order_acq_rel)) {
        session->audio.clear();
        geode::log::debug("Audio aligned to frame 0 at sample {}",
                          session->audio.producedFrames());
    }
    session->captured.fetch_add(1, std::memory_order_relaxed);
    if (session->timingEnabled) {
        double expectedFirstFrame = -1.0;
        session->firstFrameMs.compare_exchange_strong(
            expectedFirstFrame, elapsedMs(session->startBegin),
            std::memory_order_relaxed);
        session->frameTotal.record(Clock::now() - frameBegin);
    }
}

void Recorder::audioWorker(std::shared_ptr<Session> session) {
    geode::utils::thread::setName("VAAPI Recorder Audio");

    auto isCurrent = [this, session] {
        return m_currentSession.load(std::memory_order_acquire) == session.get();
    };
    const uint32_t channels = session->settings.audioChannels;
    constexpr uint32_t kChunkFrames = 4096;
    session->audioScratch.resize(static_cast<size_t>(kChunkFrames) * channels);

    uint64_t sent = 0;
    uint32_t generation = 0;
    std::string error;

    auto fail = [&](std::string const& message) {
        session->audioAbortRequested.store(true, std::memory_order_release);
        m_abortRequested.store(true, std::memory_order_release);
        if (isCurrent()) m_recording.store(false, std::memory_order_release);
        session->queue.stop();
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

    while (m_recording.load(std::memory_order_acquire)) {
        if (session->audioAbortRequested.load(std::memory_order_acquire)) break;
        if (!session->audioGateOpen.load(std::memory_order_acquire)) {
            // Nothing has been captured yet, so any PCM in the ring is
            // pre-roll. Do not publish it before video frame 0 exists.
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        if (session->resetGeneration.load(std::memory_order_acquire) != generation) {
            if (!applyReset()) break;
        }
        if (!pump()) break;
        if (!session->audio.hasPending()) {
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

void Recorder::worker(std::shared_ptr<Session> session) {
    geode::utils::thread::setName("VAAPI Recorder IPC");

    auto isCurrent = [this, session] {
        return m_currentSession.load(std::memory_order_acquire) == session.get();
    };
    auto abort = [this, session, isCurrent](std::string const& message, uint32_t sent) {
        session->audioAbortRequested.store(true, std::memory_order_release);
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
    // start() connects synchronously so the helper can open its PCM listener
    // before the audio client retries. Keep this fallback for robustness.
    if (!session->ipc.connected() && !session->ipc.connect(session->settings, error)) {
        abort(error, 0);
        return;
    }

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
        if (m_abortRequested.exchange(false, std::memory_order_acq_rel)) {
            session->audioAbortRequested.store(true, std::memory_order_release);
            std::string abortError;
            if (!session->ipc.abort(abortError)) {
                geode::log::warn("Could not request helper discard: {}", abortError);
            }
        } else {
            finalizeAndReport(sent);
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
    uint64_t frameGeneration = session->queue.generation();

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

    while (m_recording.load() && isCurrent()) {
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

} // namespace vaapi_recorder
