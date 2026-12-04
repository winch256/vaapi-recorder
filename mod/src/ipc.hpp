#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

#include "../../shared/protocol.hpp"

#ifdef _WIN32
#include <winsock2.h>
using SocketHandle = SOCKET;
#else
using SocketHandle = int;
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

} // namespace vaapi_recorder
