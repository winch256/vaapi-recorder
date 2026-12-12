#include "ipc.hpp"

#include "../../shared/protocol.hpp"

#include <Geode/loader/Log.hpp>

#include <arc/runtime/Runtime.hpp>
#include <qsox/BaseSocket.hpp>

#include <mutex>
#include <string>
#include <utility>

namespace vaapi_recorder {
namespace {

using namespace vaapi_recorder::protocol;

/// qsox does not call WSAStartup on its own. Keep the one-time startup outside
/// the coroutine so it behaves like the old ensureWinsock() helper.
std::string socketInitError() {
    static std::once_flag once;
    static std::string error;
    std::call_once(once, [] {
        auto result = qsox::initSockets();
        if (!result) {
            error = result.unwrapErr().message();
        }
    });
    return error;
}

} // namespace

AsyncIpc::~AsyncIpc() {
    close();
}

bool AsyncIpc::connected() const {
    return m_stream.has_value();
}

void AsyncIpc::close() {
    m_stream.reset();
}

bool AsyncIpc::cancelled() const {
    return m_cancel && m_cancel->load(std::memory_order_acquire);
}

arc::Result<> AsyncIpc::cancelError() {
    close();
    return arc::Err(std::string("recording start was cancelled"));
}

arc::Future<arc::Result<>> AsyncIpc::connect(StreamSettings const& settings,
                                             std::atomic<bool> const* canceled) {
    close();
    m_outputPath.clear();
    m_cancel = canceled;

    if (auto initError = socketInitError(); !initError.empty()) {
        co_return arc::Err("socket initialization failed: " + initError);
    }
    if (cancelled()) co_return cancelError();

    constexpr int kAttempts = 400;
    const std::string address = "127.0.0.1:" + std::to_string(settings.port);
    std::string lastError;
    bool opened = false;

    for (int attempt = 0; attempt < kAttempts; ++attempt) {
        if (cancelled()) co_return cancelError();

        auto result = co_await arc::TcpStream::connect(address);
        if (cancelled()) co_return cancelError();
        if (result) {
            m_stream.emplace(std::move(result).unwrap());
            opened = true;
            break;
        }

        lastError = result.unwrapErr().message();
        if (attempt + 1 < kAttempts) {
            co_await arc::sleep(asp::time::Duration::fromMillis(25));
            if (cancelled()) co_return cancelError();
        }
    }

    if (!opened) {
        co_return arc::Err("could not connect to helper on port " + std::to_string(settings.port) +
                           (lastError.empty() ? "" : " (" + lastError + ")"));
    }

    auto noDelay = m_stream->setNoDelay(true);
    if (!noDelay) {
        auto message = noDelay.unwrapErr().message();
        close();
        co_return arc::Err("failed to configure IPC socket: " + message);
    }

    Handshake handshake;
    handshake.token = settings.token;
    handshake.width = settings.width;
    handshake.height = settings.height;
    handshake.fps = settings.fps;
    handshake.codec = settings.codec;
    handshake.quality = settings.quality;
    handshake.asyncDepth = settings.asyncDepth;
    handshake.bDepth = settings.bDepth;
    handshake.gop = settings.gop;
    handshake.tileColumns = settings.tileColumns;
    handshake.tileRows = settings.tileRows;
    handshake.tileGroups = settings.tileGroups;
    handshake.flags = settings.flags;
    handshake.audioSampleRate = settings.audioSampleRate;
    handshake.audioChannels = settings.audioChannels;

    if (auto sent = co_await sendAll(&handshake, sizeof(handshake)); !sent) {
        if (cancelled()) co_return cancelError();
        close();
        co_return arc::Err(std::string("failed to send handshake"));
    }

    uint32_t pathLength = static_cast<uint32_t>(settings.output.size());
    if (auto sent = co_await sendAll(&pathLength, sizeof(pathLength)); !sent) {
        if (cancelled()) co_return cancelError();
        close();
        co_return arc::Err(std::string("failed to send output path"));
    }
    if (auto sent = co_await sendAll(settings.output.data(), pathLength); !sent) {
        if (cancelled()) co_return cancelError();
        close();
        co_return arc::Err(std::string("failed to send output path"));
    }

    Ack ack;
    if (auto received = co_await receiveExact(&ack, sizeof(ack)); !received) {
        if (cancelled()) co_return cancelError();
        close();
        co_return arc::Err(std::string("helper closed before acknowledging the handshake"));
    }
    if (ack.accepted != kAckAccepted || ack.pathLength == 0 ||
        ack.pathLength > sizeof(ack.path)) {
        close();
        co_return arc::Err(std::string("helper rejected the handshake"));
    }
    m_outputPath.assign(ack.path, ack.pathLength);

    geode::log::debug("IPC connected to native helper on port {} -> {}",
                      settings.port, m_outputPath);
    // Startup cancellation is handled. From here the worker can only abort on
    // a clean message boundary; letting an in-flight frame fail halfway would
    // leave the helper reading payload bytes as headers.
    m_cancel = nullptr;
    co_return arc::Ok();
}

arc::Future<arc::Result<>> AsyncIpc::sendAll(void const* data, size_t size) {
    if (cancelled()) co_return cancelError();
    if (!m_stream) co_return arc::Err(std::string("IPC socket is closed"));

    auto result = co_await m_stream->sendAll(data, size);
    if (cancelled()) co_return cancelError();
    if (!result) {
        auto message = result.unwrapErr().message();
        close();
        co_return arc::Err(message);
    }
    co_return arc::Ok();
}

arc::Future<arc::Result<>> AsyncIpc::receiveExact(void* data, size_t size) {
    if (cancelled()) co_return cancelError();
    if (!m_stream) co_return arc::Err(std::string("IPC socket is closed"));

    auto result = co_await m_stream->receiveExact(data, size);
    if (cancelled()) co_return cancelError();
    if (!result) {
        auto message = result.unwrapErr().message();
        close();
        co_return arc::Err(message);
    }
    co_return arc::Ok();
}

arc::Future<arc::Result<>> AsyncIpc::sendPayload(protocol::MessageType type,
                                                 uint8_t const* data, size_t size,
                                                 uint32_t index) {
    if (!m_stream) co_return arc::Err(std::string("IPC socket is closed"));
    if (!data || size == 0) co_return arc::Err(std::string("empty IPC payload"));

    FrameHeader header;
    header.size = static_cast<uint32_t>(size);
    header.index = index;
    header.type = static_cast<uint32_t>(type);

    if (auto sent = co_await sendAll(&header, sizeof(header)); !sent) {
        if (cancelled()) co_return cancelError();
        close();
        co_return arc::Err(std::string("failed to send frame"));
    }
    if (auto sent = co_await sendAll(data, size); !sent) {
        if (cancelled()) co_return cancelError();
        close();
        co_return arc::Err(std::string("failed to send frame"));
    }
    co_return arc::Ok();
}

arc::Future<arc::Result<>> AsyncIpc::sendFrame(uint8_t const* data, size_t size,
                                               uint32_t index) {
    co_return co_await sendPayload(protocol::MessageType::Video, data, size, index);
}

arc::Future<arc::Result<>> AsyncIpc::discardAttempt(uint32_t generation) {
    if (!m_stream) co_return arc::Err(std::string("IPC socket is closed"));

    FrameHeader control{};
    control.size = sizeof(generation);
    control.index = kResetFrameIndex;
    control.type = static_cast<uint32_t>(MessageType::Video);

    if (auto sent = co_await sendAll(&control, sizeof(control)); !sent) {
        if (cancelled()) co_return cancelError();
        close();
        co_return arc::Err(std::string("failed to request discard"));
    }
    if (auto sent = co_await sendAll(&generation, sizeof(generation)); !sent) {
        if (cancelled()) co_return cancelError();
        close();
        co_return arc::Err(std::string("failed to request discard"));
    }

    Ack ack;
    if (auto received = co_await receiveExact(&ack, sizeof(ack)); !received) {
        if (cancelled()) co_return cancelError();
        close();
        co_return arc::Err(std::string("helper closed while discarding the attempt"));
    }
    if (ack.accepted != kAckAccepted || ack.pathLength == 0 ||
        ack.pathLength > sizeof(ack.path)) {
        close();
        co_return arc::Err(std::string("helper rejected the discard request"));
    }
    m_outputPath.assign(ack.path, ack.pathLength);
    geode::log::debug("Discarded attempt; continuing in {}", m_outputPath);
    co_return arc::Ok();
}

arc::Future<arc::Result<>> AsyncIpc::abort() {
    if (!m_stream) co_return arc::Err(std::string("IPC socket is closed"));

    FrameHeader control{};
    control.index = kAbortFrameIndex;
    control.type = static_cast<uint32_t>(MessageType::Video);

    if (auto sent = co_await sendAll(&control, sizeof(control)); !sent) {
        close();
        co_return arc::Err(std::string("failed to request recording discard"));
    }
    geode::log::debug("Requested helper discard; no video will be published");
    co_return arc::Ok();
}

arc::Future<arc::Result<>> AsyncIpc::finish(uint32_t frames, uint64_t audioSamples,
                                            FinalStatus& status) {
    if (!m_stream) co_return arc::Err(std::string("IPC socket is closed"));

    FinishRequest request;
    request.frames = frames;
    request.audioSamples = audioSamples;
    FrameHeader stop{};
    stop.size = sizeof(request);
    stop.index = kFinalFrameIndex;
    stop.type = static_cast<uint32_t>(MessageType::Video);

    if (auto sent = co_await sendAll(&stop, sizeof(stop)); !sent) {
        if (cancelled()) co_return cancelError();
        close();
        co_return arc::Err(std::string("failed to signal end of recording"));
    }
    if (auto sent = co_await sendAll(&request, sizeof(request)); !sent) {
        if (cancelled()) co_return cancelError();
        close();
        co_return arc::Err(std::string("failed to signal end of recording"));
    }

    if (auto received = co_await receiveExact(&status, sizeof(status)); !received) {
        if (cancelled()) co_return cancelError();
        close();
        co_return arc::Err(std::string("helper closed without reporting the final status"));
    }
    if (status.magic != kStatusMagic) {
        close();
        co_return arc::Err(std::string("helper sent an invalid final status"));
    }
    // The helper may have chosen a different storage name while the video was
    // buffered in RAM. Prefer the path it actually wrote.
    if (status.pathLength > 0 && status.pathLength <= sizeof(status.path)) {
        m_outputPath.assign(status.path, status.pathLength);
    }
    co_return arc::Ok();
}

AsyncAudioIpc::~AsyncAudioIpc() {
    close();
}

bool AsyncAudioIpc::connected() const {
    return m_stream.has_value();
}

void AsyncAudioIpc::close() {
    m_stream.reset();
}

bool AsyncAudioIpc::cancelled() const {
    return m_cancel && m_cancel->load(std::memory_order_acquire);
}

arc::Result<> AsyncAudioIpc::cancelError() {
    close();
    return arc::Err(std::string("recording start was cancelled"));
}

arc::Future<arc::Result<>> AsyncAudioIpc::connect(uint16_t port, uint64_t token,
                                                   uint32_t sampleRate, uint32_t channels,
                                                   std::atomic<bool> const* canceled) {
    close();
    m_cancel = canceled;

    if (auto initError = socketInitError(); !initError.empty()) {
        co_return arc::Err("socket initialization failed: " + initError);
    }
    if (cancelled()) co_return cancelError();

    constexpr int kAttempts = 400;
    const std::string address = "127.0.0.1:" + std::to_string(port);
    std::string lastError;
    bool opened = false;

    for (int attempt = 0; attempt < kAttempts; ++attempt) {
        if (cancelled()) co_return cancelError();

        auto result = co_await arc::TcpStream::connect(address);
        if (cancelled()) co_return cancelError();
        if (result) {
            m_stream.emplace(std::move(result).unwrap());
            opened = true;
            break;
        }

        lastError = result.unwrapErr().message();
        if (attempt + 1 < kAttempts) {
            co_await arc::sleep(asp::time::Duration::fromMillis(25));
            if (cancelled()) co_return cancelError();
        }
    }

    if (!opened) {
        co_return arc::Err("could not connect to helper on port " + std::to_string(port) +
                           (lastError.empty() ? "" : " (" + lastError + ")"));
    }

    auto noDelay = m_stream->setNoDelay(true);
    if (!noDelay) {
        auto message = noDelay.unwrapErr().message();
        close();
        co_return arc::Err("failed to configure audio IPC socket: " + message);
    }

    AudioHandshake handshake;
    handshake.token = token;
    handshake.sampleRate = sampleRate;
    handshake.channels = channels;
    if (auto sent = co_await sendAll(&handshake, sizeof(handshake)); !sent) {
        if (cancelled()) co_return cancelError();
        close();
        co_return arc::Err(std::string("failed to send audio handshake"));
    }

    Ack ack;
    if (auto received = co_await receiveExact(&ack, sizeof(ack)); !received) {
        if (cancelled()) co_return cancelError();
        close();
        co_return arc::Err(std::string("helper closed before acknowledging the audio stream"));
    }
    if (ack.accepted != kAckAccepted) {
        close();
        co_return arc::Err(std::string("helper rejected the audio handshake"));
    }

    geode::log::debug("Audio IPC connected to native helper on port {}", port);
    // As with the video stream, cancellation is a startup concern. Once the
    // connection is established the audio worker aborts between PCM chunks so
    // the helper never sees a truncated payload.
    m_cancel = nullptr;
    co_return arc::Ok();
}

arc::Future<arc::Result<>> AsyncAudioIpc::sendAll(void const* data, size_t size) {
    if (cancelled()) co_return cancelError();
    if (!m_stream) co_return arc::Err(std::string("audio IPC socket is closed"));

    auto result = co_await m_stream->sendAll(data, size);
    if (cancelled()) co_return cancelError();
    if (!result) {
        auto message = result.unwrapErr().message();
        close();
        co_return arc::Err(message);
    }
    co_return arc::Ok();
}

arc::Future<arc::Result<>> AsyncAudioIpc::receiveExact(void* data, size_t size) {
    if (cancelled()) co_return cancelError();
    if (!m_stream) co_return arc::Err(std::string("audio IPC socket is closed"));

    auto result = co_await m_stream->receiveExact(data, size);
    if (cancelled()) co_return cancelError();
    if (!result) {
        auto message = result.unwrapErr().message();
        close();
        co_return arc::Err(message);
    }
    co_return arc::Ok();
}

arc::Future<arc::Result<>> AsyncAudioIpc::sendPcm(uint8_t const* data, size_t size,
                                                   uint32_t generation,
                                                   uint64_t sampleIndex) {
    if (!m_stream) co_return arc::Err(std::string("audio IPC socket is closed"));
    if (!data || size == 0 || size > 0xFFFFFFFFull) {
        co_return arc::Err(std::string("empty or oversized PCM payload"));
    }

    AudioHeader header;
    header.size = static_cast<uint32_t>(size);
    header.type = static_cast<uint32_t>(AudioMessageType::Pcm);
    header.generation = generation;
    header.sampleIndex = sampleIndex;

    if (auto sent = co_await sendAll(&header, sizeof(header)); !sent) {
        if (cancelled()) co_return cancelError();
        close();
        co_return arc::Err(std::string("failed to send PCM"));
    }
    if (auto sent = co_await sendAll(data, size); !sent) {
        if (cancelled()) co_return cancelError();
        close();
        co_return arc::Err(std::string("failed to send PCM"));
    }
    co_return arc::Ok();
}

arc::Future<arc::Result<>> AsyncAudioIpc::sendControl(AudioMessageType type,
                                                       uint32_t generation,
                                                       uint64_t sampleIndex) {
    if (!m_stream) co_return arc::Err(std::string("audio IPC socket is closed"));

    AudioHeader header;
    header.type = static_cast<uint32_t>(type);
    header.generation = generation;
    header.sampleIndex = sampleIndex;

    if (auto sent = co_await sendAll(&header, sizeof(header)); !sent) {
        if (cancelled()) co_return cancelError();
        close();
        co_return arc::Err(std::string("failed to send audio control"));
    }
    co_return arc::Ok();
}

arc::Future<arc::Result<>> AsyncAudioIpc::reset(uint32_t generation) {
    if (auto result = co_await sendControl(AudioMessageType::Reset, generation, 0); !result) {
        co_return result;
    }
    geode::log::debug("Audio attempt reset to generation {}", generation);
    co_return arc::Ok();
}

arc::Future<arc::Result<>> AsyncAudioIpc::finish(uint32_t generation, uint64_t sampleIndex) {
    auto result = co_await sendControl(AudioMessageType::Final, generation, sampleIndex);
    if (!result) co_return result;
    close();
    co_return arc::Ok();
}

arc::Future<arc::Result<>> AsyncAudioIpc::abort(uint32_t generation) {
    auto result = co_await sendControl(AudioMessageType::Abort, generation, 0);
    if (!result) co_return result;
    close();
    co_return arc::Ok();
}

} // namespace vaapi_recorder
