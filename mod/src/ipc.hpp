#pragma once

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
    uint64_t token = 0;
    std::string output;
};

class IpcClient {
public:
    ~IpcClient();

    bool connect(StreamSettings const& settings, std::string& error);
    bool sendFrame(uint8_t const* data, size_t size, uint32_t index, std::string& error);
    /// Sends interleaved float32 PCM belonging to `index`.
    bool sendAudio(uint8_t const* data, size_t size, uint32_t index, std::string& error);
    /// Discards frames already sent, keeps the session open, and reads the new output ack.
    bool discardAttempt(std::string& error);
    /// Discards the whole session; the helper exits without writing a video.
    bool abort(std::string& error);
    /// Sends the explicit stop marker and waits for the helper's final status.
    bool finish(protocol::FinalStatus& status, std::string& error);
    void close();
    bool connected() const;
    std::string const& outputPath() const { return m_outputPath; }

private:
    bool sendPayload(protocol::MessageType type, uint8_t const* data, size_t size,
                     uint32_t index, std::string& error);

    SocketHandle m_socket = static_cast<SocketHandle>(-1);
    std::string m_outputPath;
};

} // namespace vaapi_recorder
