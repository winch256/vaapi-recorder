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

SocketHandle connectLoopback(uint16_t port, std::string& error,
                             std::atomic<bool> const* canceled) {
    // The helper opens its audio listener only after the video handshake, so
    // allow enough time for the TCP connect to succeed without blocking FMOD.
    constexpr int kAttempts = 400;
    for (int attempt = 0; attempt < kAttempts; ++attempt) {
        if (canceled && canceled->load(std::memory_order_acquire)) {
            error = "recording start was cancelled";
            return INVALID_SOCKET;
        }

        SocketHandle socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (socket == INVALID_SOCKET) {
            error = "socket failed: " + std::to_string(WSAGetLastError());
            return INVALID_SOCKET;
        }

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::connect(socket, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
            return socket;
        }

        ::closesocket(socket);
        if (attempt == kAttempts - 1) {
            error = "could not connect to helper on port " + std::to_string(port);
            return INVALID_SOCKET;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    return INVALID_SOCKET;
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

bool IpcClient::connect(StreamSettings const& settings, std::string& error,
                        std::atomic<bool> const* canceled) {
    if (!ensureWinsock(error)) return false;
    close();
    m_outputPath.clear();

    m_socket = connectLoopback(settings.port, error, canceled);
    if (m_socket == INVALID_SOCKET) return false;
    if (canceled && canceled->load(std::memory_order_acquire)) {
        error = "recording start was cancelled";
        close();
        return false;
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
        error = "failed to send frame";
        close();
        return false;
    }
    return true;
}

bool IpcClient::sendFrame(uint8_t const* data, size_t size, uint32_t index, std::string& error) {
    return sendPayload(protocol::MessageType::Video, data, size, index, error);
}

bool IpcClient::discardAttempt(uint32_t generation, std::string& error) {
    if (m_socket == INVALID_SOCKET) {
        error = "IPC socket is closed";
        return false;
    }

    FrameHeader control{};
    control.size = sizeof(generation);
    control.index = kResetFrameIndex;
    control.type = static_cast<uint32_t>(MessageType::Video);
    if (!sendAll(m_socket, reinterpret_cast<uint8_t const*>(&control), sizeof(control)) ||
        !sendAll(m_socket, reinterpret_cast<uint8_t const*>(&generation), sizeof(generation))) {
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

bool IpcClient::finish(uint32_t frames, uint64_t audioSamples,
                       FinalStatus& status, std::string& error) {
    if (m_socket == INVALID_SOCKET) {
        error = "IPC socket is closed";
        return false;
    }

    FinishRequest request;
    request.frames = frames;
    request.audioSamples = audioSamples;
    FrameHeader stop{};
    stop.size = sizeof(request);
    stop.index = kFinalFrameIndex;
    stop.type = static_cast<uint32_t>(MessageType::Video);
    if (!sendAll(m_socket, reinterpret_cast<uint8_t const*>(&stop), sizeof(stop)) ||
        !sendAll(m_socket, reinterpret_cast<uint8_t const*>(&request), sizeof(request))) {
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

AudioIpcClient::~AudioIpcClient() {
    close();
}

bool AudioIpcClient::connected() const {
    return m_socket != INVALID_SOCKET;
}

void AudioIpcClient::close() {
    if (m_socket != INVALID_SOCKET) {
        ::shutdown(m_socket, SD_BOTH);
        ::closesocket(m_socket);
        m_socket = INVALID_SOCKET;
    }
}

bool AudioIpcClient::connect(uint16_t port, uint64_t token, uint32_t sampleRate,
                             uint32_t channels, std::string& error,
                             std::atomic<bool> const* canceled) {
    if (!ensureWinsock(error)) return false;
    close();

    m_socket = connectLoopback(port, error, canceled);
    if (m_socket == INVALID_SOCKET) return false;
    if (canceled && canceled->load(std::memory_order_acquire)) {
        error = "recording start was cancelled";
        close();
        return false;
    }

    int noDelay = 1;
    ::setsockopt(m_socket, IPPROTO_TCP, TCP_NODELAY,
                 reinterpret_cast<char const*>(&noDelay), sizeof(noDelay));

    AudioHandshake handshake;
    handshake.token = token;
    handshake.sampleRate = sampleRate;
    handshake.channels = channels;
    if (!sendAll(m_socket, reinterpret_cast<uint8_t const*>(&handshake), sizeof(handshake))) {
        error = "failed to send audio handshake";
        close();
        return false;
    }

    Ack ack;
    if (!recvAll(m_socket, reinterpret_cast<uint8_t*>(&ack), sizeof(ack))) {
        error = "helper closed before acknowledging the audio stream";
        close();
        return false;
    }
    if (ack.accepted != kAckAccepted) {
        error = "helper rejected the audio handshake";
        close();
        return false;
    }

    geode::log::debug("Audio IPC connected to native helper on port {}", port);
    return true;
}

bool AudioIpcClient::sendPcm(uint8_t const* data, size_t size, uint32_t generation,
                             uint64_t sampleIndex, std::string& error) {
    if (m_socket == INVALID_SOCKET) {
        error = "audio IPC socket is closed";
        return false;
    }
    if (!data || size == 0 || size > 0xFFFFFFFFull) {
        error = "empty or oversized PCM payload";
        return false;
    }

    AudioHeader header;
    header.size = static_cast<uint32_t>(size);
    header.type = static_cast<uint32_t>(AudioMessageType::Pcm);
    header.generation = generation;
    header.sampleIndex = sampleIndex;
    if (!sendAll(m_socket, reinterpret_cast<uint8_t const*>(&header), sizeof(header)) ||
        !sendAll(m_socket, data, size)) {
        error = "failed to send PCM";
        close();
        return false;
    }
    return true;
}

bool AudioIpcClient::sendControl(protocol::AudioMessageType type, uint32_t generation,
                                 uint64_t sampleIndex, std::string& error) {
    if (m_socket == INVALID_SOCKET) {
        error = "audio IPC socket is closed";
        return false;
    }

    AudioHeader header;
    header.type = static_cast<uint32_t>(type);
    header.generation = generation;
    header.sampleIndex = sampleIndex;
    if (!sendAll(m_socket, reinterpret_cast<uint8_t const*>(&header), sizeof(header))) {
        error = "failed to send audio control";
        close();
        return false;
    }
    return true;
}

bool AudioIpcClient::reset(uint32_t generation, std::string& error) {
    if (!sendControl(AudioMessageType::Reset, generation, 0, error)) return false;
    geode::log::debug("Audio attempt reset to generation {}", generation);
    return true;
}

bool AudioIpcClient::finish(uint32_t generation, uint64_t sampleIndex, std::string& error) {
    if (!sendControl(AudioMessageType::Final, generation, sampleIndex, error)) return false;
    close();
    return true;
}

bool AudioIpcClient::abort(uint32_t generation, std::string& error) {
    if (!sendControl(AudioMessageType::Abort, generation, 0, error)) return false;
    close();
    return true;
}

} // namespace vaapi_recorder
