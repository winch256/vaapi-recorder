#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

#include "../../shared/protocol.hpp"

#ifdef VAAPI_ASYNC_IPC
#include <arc/net/TcpStream.hpp>
#include <arc/time/Sleep.hpp>
#include <arc/util/Result.hpp>

#include <optional>
#else
#ifdef _WIN32
#include <winsock2.h>
using SocketHandle = SOCKET;
#else
using SocketHandle = int;
#endif
#endif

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

#ifdef VAAPI_ASYNC_IPC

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

/// Synchronous facade kept for the existing Recorder/Session call sites.
/// It blocks on the Arc coroutine via the shared runtime, and is replaced by
/// direct `co_await`s when the workers are migrated in Steps 5.3-5.5.
class IpcClient {
public:
    ~IpcClient();

    bool connect(StreamSettings const& settings, std::string& error,
                 std::atomic<bool> const* canceled = nullptr);
    bool sendFrame(uint8_t const* data, size_t size, uint32_t index, std::string& error);
    bool discardAttempt(uint32_t generation, std::string& error);
    bool abort(std::string& error);
    bool finish(uint32_t frames, uint64_t audioSamples,
                protocol::FinalStatus& status, std::string& error);
    void close();
    bool connected() const;
    std::string const& outputPath() const { return m_async.outputPath(); }

#ifdef VAAPI_ASYNC_IPC
    AsyncIpc& async() { return m_async; }
    AsyncIpc const& async() const { return m_async; }
#endif

private:
    AsyncIpc m_async;
};

/// Synchronous facade for the PCM connection; see IpcClient.
class AudioIpcClient {
public:
    ~AudioIpcClient();

    bool connect(uint16_t port, uint64_t token, uint32_t sampleRate,
                 uint32_t channels, std::string& error,
                 std::atomic<bool> const* canceled = nullptr);
    bool sendPcm(uint8_t const* data, size_t size, uint32_t generation,
                 uint64_t sampleIndex, std::string& error);
    bool reset(uint32_t generation, std::string& error);
    bool finish(uint32_t generation, uint64_t sampleIndex, std::string& error);
    bool abort(uint32_t generation, std::string& error);
    void close();
    bool connected() const;

#ifdef VAAPI_ASYNC_IPC
    AsyncAudioIpc& async() { return m_async; }
    AsyncAudioIpc const& async() const { return m_async; }
#endif

private:
    AsyncAudioIpc m_async;
};

#else

class IpcClient {
public:
    ~IpcClient();

    bool connect(StreamSettings const& settings, std::string& error,
                 std::atomic<bool> const* canceled = nullptr);
    bool sendFrame(uint8_t const* data, size_t size, uint32_t index, std::string& error);
    /// Discards frames already sent, keeps the session open, and reads the new output ack.
    /// `generation` must match the reset sent on the audio stream.
    bool discardAttempt(uint32_t generation, std::string& error);
    /// Discards the whole session; the helper exits without writing a video.
    bool abort(std::string& error);
    /// Sends the explicit stop marker with expected counts and waits for final status.
    bool finish(uint32_t frames, uint64_t audioSamples,
                protocol::FinalStatus& status, std::string& error);
    void close();
    bool connected() const;
    std::string const& outputPath() const { return m_outputPath; }

private:
    bool sendPayload(protocol::MessageType type, uint8_t const* data, size_t size,
                     uint32_t index, std::string& error);

    SocketHandle m_socket = static_cast<SocketHandle>(-1);
    std::string m_outputPath;
};

/// Dedicated PCM connection. It is deliberately independent of the video
/// socket: glReadPixels / ffmpeg backpressure may stall video, but audio keeps
/// streaming with its own sample clock.
class AudioIpcClient {
public:
    ~AudioIpcClient();

    bool connect(uint16_t port, uint64_t token, uint32_t sampleRate,
                 uint32_t channels, std::string& error,
                 std::atomic<bool> const* canceled = nullptr);
    bool sendPcm(uint8_t const* data, size_t size, uint32_t generation,
                 uint64_t sampleIndex, std::string& error);
    bool reset(uint32_t generation, std::string& error);
    bool finish(uint32_t generation, uint64_t sampleIndex, std::string& error);
    bool abort(uint32_t generation, std::string& error);
    void close();
    bool connected() const;

private:
    bool sendControl(protocol::AudioMessageType type, uint32_t generation,
                     uint64_t sampleIndex, std::string& error);

    SocketHandle m_socket = static_cast<SocketHandle>(-1);
};

#endif

} // namespace vaapi_recorder
