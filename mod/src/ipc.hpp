#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

#include "../../shared/protocol.hpp"

#include <arc/net/TcpStream.hpp>
#include <arc/time/Sleep.hpp>
#include <arc/util/Result.hpp>

#include <optional>

namespace vaapi_recorder {

struct StreamSettings {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 60;
    uint32_t codec = static_cast<uint32_t>(protocol::Codec::AV1);
    uint32_t quality = 20;
    uint32_t asyncDepth = 4;
    uint32_t bDepth = 1;
    uint32_t gop = 120;
    uint32_t tileColumns = 0;
    uint32_t tileRows = 0;
    uint32_t tileGroups = 1;
    uint32_t flags = 0;
    uint32_t audioSampleRate = 0;   // 0 disables the audio input
    uint32_t audioChannels = 0;
    uint16_t port = 27183;
    uint16_t audioPort = 27184;
    uint64_t token = 0;
    std::string output;
};

/// Coroutine wrapper around the video control connection. Arc's TcpStream
/// handles partial writes and non-blocking I/O internally, so this class only
/// owns the protocol framing and cancellation checks.
class AsyncIpc {
public:
    AsyncIpc() = default;
    ~AsyncIpc();

    AsyncIpc(AsyncIpc const&) = delete;
    AsyncIpc& operator=(AsyncIpc const&) = delete;
    AsyncIpc(AsyncIpc&&) = default;
    AsyncIpc& operator=(AsyncIpc&&) = default;

    arc::Future<arc::Result<>> connect(StreamSettings const& settings,
                                       std::atomic<bool> const* canceled);
    arc::Future<arc::Result<>> sendFrame(uint8_t const* data, size_t size, uint32_t index);
    /// Discards frames already sent, keeps the session open, and reads the new output ack.
    /// `generation` must match the reset sent on the audio stream.
    arc::Future<arc::Result<>> discardAttempt(uint32_t generation);
    /// Discards the whole session; the helper exits without writing a video.
    arc::Future<arc::Result<>> abort();
    /// Sends the explicit stop marker with expected counts and waits for final status.
    arc::Future<arc::Result<>> finish(uint32_t frames, uint64_t audioSamples,
                                      protocol::FinalStatus& status);
    void close();
    bool connected() const;
    std::string const& outputPath() const { return m_outputPath; }

private:
    arc::Future<arc::Result<>> sendAll(void const* data, size_t size);
    arc::Future<arc::Result<>> receiveExact(void* data, size_t size);
    arc::Future<arc::Result<>> sendPayload(protocol::MessageType type, uint8_t const* data,
                                           size_t size, uint32_t index);
    bool cancelled() const;
    arc::Result<> cancelError();

    std::optional<arc::TcpStream> m_stream;
    std::string m_outputPath;
    std::atomic<bool> const* m_cancel = nullptr;
};

/// Coroutine wrapper for the dedicated PCM connection. It is deliberately
/// independent of the video socket: ffmpeg backpressure may stall video, but
/// audio keeps streaming with its own sample clock.
class AsyncAudioIpc {
public:
    AsyncAudioIpc() = default;
    ~AsyncAudioIpc();

    AsyncAudioIpc(AsyncAudioIpc const&) = delete;
    AsyncAudioIpc& operator=(AsyncAudioIpc const&) = delete;
    AsyncAudioIpc(AsyncAudioIpc&&) = default;
    AsyncAudioIpc& operator=(AsyncAudioIpc&&) = default;

    arc::Future<arc::Result<>> connect(uint16_t port, uint64_t token, uint32_t sampleRate,
                                       uint32_t channels,
                                       std::atomic<bool> const* canceled);
    arc::Future<arc::Result<>> sendPcm(uint8_t const* data, size_t size, uint32_t generation,
                                       uint64_t sampleIndex);
    arc::Future<arc::Result<>> reset(uint32_t generation);
    arc::Future<arc::Result<>> finish(uint32_t generation, uint64_t sampleIndex);
    arc::Future<arc::Result<>> abort(uint32_t generation);
    void close();
    bool connected() const;

private:
    arc::Future<arc::Result<>> sendAll(void const* data, size_t size);
    arc::Future<arc::Result<>> receiveExact(void* data, size_t size);
    arc::Future<arc::Result<>> sendControl(protocol::AudioMessageType type, uint32_t generation,
                                           uint64_t sampleIndex);
    bool cancelled() const;
    arc::Result<> cancelError();

    std::optional<arc::TcpStream> m_stream;
    std::atomic<bool> const* m_cancel = nullptr;
};

} // namespace vaapi_recorder
