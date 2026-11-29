#include "ipc.hpp"

#include "../../shared/protocol.hpp"

#include <Geode/loader/Log.hpp>

#include <chrono>
#include <cstring>
#include <thread>

#ifdef _WIN32
#include <ws2tcpip.h>
#endif

namespace vaapi_recorder {
namespace {

using namespace vaapi_recorder::protocol;

bool ensureWinsock(std::string& error) {
    static bool initialized = false;
    if (initialized) return true;
    WSADATA data;
    int res = WSAStartup(MAKEWORD(2, 2), &data);
    if (res != 0) {
        error = "WSAStartup failed: " + std::to_string(res);
        return false;
    }
    initialized = true;
    return true;
}

bool sendAll(SocketHandle socket, uint8_t const* data, size_t length) {
    size_t sent = 0;
    while (sent < length) {
        int chunk = ::send(socket, reinterpret_cast<char const*>(data + sent),
                           static_cast<int>(length - sent), 0);
        if (chunk == SOCKET_ERROR) return false;
        sent += static_cast<size_t>(chunk);
    }
    return true;
}

bool recvAll(SocketHandle socket, uint8_t* data, size_t length) {
    size_t received = 0;
    while (received < length) {
        int chunk = ::recv(socket, reinterpret_cast<char*>(data + received),
                           static_cast<int>(length - received), 0);
        if (chunk <= 0) return false;
        received += static_cast<size_t>(chunk);
    }
    return true;
}

} // namespace

IpcClient::~IpcClient() {
    close();
}

bool IpcClient::connected() const {
    return m_socket != INVALID_SOCKET;
}

void IpcClient::close() {
    if (m_socket != INVALID_SOCKET) {
        ::shutdown(m_socket, SD_BOTH);
        ::closesocket(m_socket);
        m_socket = INVALID_SOCKET;
    }
}

bool IpcClient::connect(StreamSettings const& settings, std::string& error) {
    if (!ensureWinsock(error)) return false;
    close();
    m_outputPath.clear();

    constexpr int kAttempts = 80;
    for (int attempt = 0; attempt < kAttempts; ++attempt) {
        m_socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (m_socket == INVALID_SOCKET) {
            error = "socket failed: " + std::to_string(WSAGetLastError());
            return false;
        }

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(settings.port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

        if (::connect(m_socket, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
            break;
        }
        close();
        if (attempt == kAttempts - 1) {
            error = "could not connect to helper on port " + std::to_string(settings.port);
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }

    int noDelay = 1;
    ::setsockopt(m_socket, IPPROTO_TCP, TCP_NODELAY,
                 reinterpret_cast<char const*>(&noDelay), sizeof(noDelay));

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

    if (!sendAll(m_socket, reinterpret_cast<uint8_t const*>(&handshake), sizeof(handshake))) {
        error = "failed to send handshake";
        close();
        return false;
    }

    uint32_t pathLength = static_cast<uint32_t>(settings.output.size());
    if (!sendAll(m_socket, reinterpret_cast<uint8_t const*>(&pathLength), sizeof(pathLength)) ||
        !sendAll(m_socket, reinterpret_cast<uint8_t const*>(settings.output.data()), pathLength)) {
        error = "failed to send output path";
        close();
        return false;
    }

    Ack ack;
    if (!recvAll(m_socket, reinterpret_cast<uint8_t*>(&ack), sizeof(ack))) {
        error = "helper closed before acknowledging the handshake";
        close();
        return false;
    }
    if (ack.accepted != kAckAccepted || ack.pathLength == 0 ||
        ack.pathLength > sizeof(ack.path)) {
        error = "helper rejected the handshake";
        close();
        return false;
    }
    m_outputPath.assign(ack.path, ack.pathLength);

    geode::log::debug("IPC connected to native helper on port {} -> {}",
                      settings.port, m_outputPath);
    return true;
}

bool IpcClient::sendPayload(protocol::MessageType type, uint8_t const* data, size_t size,
                            uint32_t index, std::string& error) {
    if (m_socket == INVALID_SOCKET) {
        error = "IPC socket is closed";
        return false;
    }
    if (!data || size == 0) {
        error = "empty IPC payload";
        return false;
    }

    FrameHeader header;
    header.size = static_cast<uint32_t>(size);
    header.index = index;
    header.type = static_cast<uint32_t>(type);
    if (!sendAll(m_socket, reinterpret_cast<uint8_t const*>(&header), sizeof(header)) ||
        !sendAll(m_socket, data, size)) {
        error = type == protocol::MessageType::Audio ? "failed to send audio"
                                                     : "failed to send frame";
        close();
        return false;
    }
    return true;
}

bool IpcClient::sendFrame(uint8_t const* data, size_t size, uint32_t index, std::string& error) {
    return sendPayload(protocol::MessageType::Video, data, size, index, error);
}

bool IpcClient::sendAudio(uint8_t const* data, size_t size, uint32_t index, std::string& error) {
    return sendPayload(protocol::MessageType::Audio, data, size, index, error);
}

bool IpcClient::discardAttempt(std::string& error) {
    if (m_socket == INVALID_SOCKET) {
        error = "IPC socket is closed";
        return false;
    }

    FrameHeader control{};
    control.index = kResetFrameIndex;
    control.type = static_cast<uint32_t>(MessageType::Video);
    if (!sendAll(m_socket, reinterpret_cast<uint8_t const*>(&control), sizeof(control))) {
        error = "failed to request discard";
        close();
        return false;
    }

    Ack ack;
    if (!recvAll(m_socket, reinterpret_cast<uint8_t*>(&ack), sizeof(ack))) {
        error = "helper closed while discarding the attempt";
        close();
        return false;
    }
    if (ack.accepted != kAckAccepted || ack.pathLength == 0 ||
        ack.pathLength > sizeof(ack.path)) {
        error = "helper rejected the discard request";
        close();
        return false;
    }
    m_outputPath.assign(ack.path, ack.pathLength);
    geode::log::debug("Discarded attempt; continuing in {}", m_outputPath);
    return true;
}

bool IpcClient::abort(std::string& error) {
    if (m_socket == INVALID_SOCKET) {
        error = "IPC socket is closed";
        return false;
    }

    FrameHeader control{};
    control.index = kAbortFrameIndex;
    control.type = static_cast<uint32_t>(MessageType::Video);
    if (!sendAll(m_socket, reinterpret_cast<uint8_t const*>(&control), sizeof(control))) {
        error = "failed to request recording discard";
        close();
        return false;
    }
    geode::log::debug("Requested helper discard; no video will be published");
    return true;
}

bool IpcClient::finish(FinalStatus& status, std::string& error) {
    if (m_socket == INVALID_SOCKET) {
        error = "IPC socket is closed";
        return false;
    }

    FrameHeader stop{};
    stop.index = kFinalFrameIndex;
    stop.type = static_cast<uint32_t>(MessageType::Video);
    if (!sendAll(m_socket, reinterpret_cast<uint8_t const*>(&stop), sizeof(stop))) {
        error = "failed to signal end of recording";
        close();
        return false;
    }

    if (!recvAll(m_socket, reinterpret_cast<uint8_t*>(&status), sizeof(status))) {
        error = "helper closed without reporting the final status";
        close();
        return false;
    }
    if (status.magic != kStatusMagic) {
        error = "helper sent an invalid final status";
        close();
        return false;
    }
    // The helper may have chosen a different storage name while the video was
    // buffered in RAM. Prefer the path it actually wrote.
    if (status.pathLength > 0 && status.pathLength <= sizeof(status.path)) {
        m_outputPath.assign(status.path, status.pathLength);
    }
    return true;
}

} // namespace vaapi_recorder
