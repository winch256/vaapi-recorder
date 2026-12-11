// Host-side test for the VAAPI_ASYNC_IPC wrapper.
//
// The test starts small in-process mock video/audio helpers, then exercises the
// synchronous IpcClient/AudioIpcClient facades and the AsyncIpc cancellation
// path. It deliberately uses the same ipc.cpp as the mod, so a successful run
// proves the coroutine framing matches shared/protocol.hpp.

#include "ipc.hpp"
#include "protocol.hpp"

#include <arc/runtime/Runtime.hpp>
#include <qsox/BaseSocket.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace proto = vaapi_recorder::protocol;
using namespace vaapi_recorder;

namespace {

int g_failures = 0;

#define CHECK(condition)                                                          \
    do {                                                                         \
        if (!(condition)) {                                                      \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,         \
                         #condition);                                            \
            ++g_failures;                                                        \
        }                                                                        \
    } while (false)

bool readExact(int fd, void* data, size_t size) {
    auto* bytes = static_cast<uint8_t*>(data);
    size_t received = 0;
    while (received < size) {
        auto chunk = ::recv(fd, bytes + received, size - received, 0);
        if (chunk <= 0) return false;
        received += static_cast<size_t>(chunk);
    }
    return true;
}

bool writeAll(int fd, void const* data, size_t size) {
    auto const* bytes = static_cast<uint8_t const*>(data);
    size_t sent = 0;
    while (sent < size) {
        auto chunk = ::send(fd, bytes + sent, size - sent, MSG_NOSIGNAL);
        if (chunk <= 0) return false;
        sent += static_cast<size_t>(chunk);
    }
    return true;
}

void setSocketTimeouts(int fd, int seconds) {
    timeval timeout{};
    timeout.tv_sec = seconds;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
}

void setAckPath(proto::Ack& ack, std::string const& path) {
    ack.accepted = proto::kAckAccepted;
    ack.pathLength = static_cast<uint32_t>(path.size());
    std::memcpy(ack.path, path.data(), path.size());
}

void setStatusPath(proto::FinalStatus& status, std::string const& path) {
    status.pathLength = static_cast<uint32_t>(path.size());
    std::memcpy(status.path, path.data(), path.size());
}

class Server {
public:
    Server() {
        m_fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (m_fd < 0) return;

        int reuse = 1;
        ::setsockopt(m_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = 0;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::bind(m_fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
            ::listen(m_fd, 1) != 0) {
            ::close(m_fd);
            m_fd = -1;
            return;
        }

        socklen_t length = sizeof(address);
        if (::getsockname(m_fd, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
            ::close(m_fd);
            m_fd = -1;
            return;
        }
        m_port = ntohs(address.sin_port);
    }

    ~Server() {
        if (m_fd >= 0) ::close(m_fd);
    }

    Server(Server const&) = delete;
    Server& operator=(Server const&) = delete;

    bool valid() const { return m_fd >= 0; }
    uint16_t port() const { return m_port; }

    int acceptOne() {
        pollfd entry{};
        entry.fd = m_fd;
        entry.events = POLLIN;
        if (::poll(&entry, 1, 10'000) <= 0) return -1;

        int client = ::accept(m_fd, nullptr, nullptr);
        if (client >= 0) setSocketTimeouts(client, 10);
        return client;
    }

private:
    int m_fd = -1;
    uint16_t m_port = 0;
};

struct VideoServerResult {
    bool handshakeOk = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t token = 0;
    std::string requestedPath;
    int payloadFrames = 0;
    int resets = 0;
    bool aborted = false;
    uint32_t finalFrames = 0;
    uint64_t finalAudioSamples = 0;
    std::string error;
};

void videoServer(int fd, std::string const& output, VideoServerResult& out) {
    if (fd < 0) {
        out.error = "accept failed";
        return;
    }

    proto::Handshake handshake{};
    if (!readExact(fd, &handshake, sizeof(handshake))) {
        out.error = "read handshake";
        ::close(fd);
        return;
    }
    out.handshakeOk = handshake.magic == proto::kMagic &&
                      handshake.version == proto::kVersion;
    out.width = handshake.width;
    out.height = handshake.height;
    out.token = handshake.token;

    uint32_t pathLength = 0;
    if (!readExact(fd, &pathLength, sizeof(pathLength)) || pathLength > 4096) {
        out.error = "read output path length";
        ::close(fd);
        return;
    }
    out.requestedPath.assign(pathLength, '\0');
    if (pathLength > 0 && !readExact(fd, out.requestedPath.data(), pathLength)) {
        out.error = "read output path";
        ::close(fd);
        return;
    }

    proto::Ack ack{};
    setAckPath(ack, output + ".ack");
    if (!writeAll(fd, &ack, sizeof(ack))) {
        out.error = "write handshake ack";
        ::close(fd);
        return;
    }

    std::vector<uint8_t> payload;
    while (true) {
        proto::FrameHeader header{};
        if (!readExact(fd, &header, sizeof(header))) {
            out.error = "read frame header";
            break;
        }

        if (header.index == proto::kResetFrameIndex) {
            uint32_t generation = 0;
            if (!readExact(fd, &generation, sizeof(generation))) {
                out.error = "read reset generation";
                break;
            }
            setAckPath(ack, output + ".reset" + std::to_string(generation));
            if (!writeAll(fd, &ack, sizeof(ack))) {
                out.error = "write reset ack";
                break;
            }
            ++out.resets;
            continue;
        }

        if (header.index == proto::kAbortFrameIndex) {
            out.aborted = true;
            break;
        }

        if (header.index == proto::kFinalFrameIndex) {
            proto::FinishRequest request{};
            if (!readExact(fd, &request, sizeof(request))) {
                out.error = "read finish request";
                break;
            }
            out.finalFrames = request.frames;
            out.finalAudioSamples = request.audioSamples;

            proto::FinalStatus status{};
            status.magic = proto::kStatusMagic;
            status.ok = 1;
            status.frames = request.frames;
            status.ffmpegExit = 0;
            setStatusPath(status, output + ".final");
            if (!writeAll(fd, &status, sizeof(status))) {
                out.error = "write final status";
            }
            break;
        }

        if (header.size == 0 || header.size > 8u * 1024u * 1024u) {
            out.error = "invalid payload size";
            break;
        }

        payload.resize(header.size);
        // Read slowly so large sends exercise Arc's partial-write handling.
        size_t received = 0;
        while (received < payload.size()) {
            size_t chunk = std::min<size_t>(4096, payload.size() - received);
            if (!readExact(fd, payload.data() + received, chunk)) {
                out.error = "read payload";
                ::close(fd);
                return;
            }
            received += chunk;
            if ((received / 4096) % 8 == 0) {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        }

        for (size_t i = 0; i < payload.size(); ++i) {
            auto expected = static_cast<uint8_t>((header.index * 131u + i) * 31u);
            if (payload[i] != expected) {
                out.error = "payload pattern mismatch";
                ::close(fd);
                return;
            }
        }
        ++out.payloadFrames;
    }

    ::close(fd);
}

struct AudioServerResult {
    bool handshakeOk = false;
    uint32_t sampleRate = 0;
    uint32_t channels = 0;
    uint64_t pcmSamples = 0;
    int resets = 0;
    int finals = 0;
    int aborts = 0;
    uint64_t finalSampleIndex = 0;
    std::string error;
};

void audioServer(int fd, AudioServerResult& out) {
    if (fd < 0) {
        out.error = "accept failed";
        return;
    }

    proto::AudioHandshake handshake{};
    if (!readExact(fd, &handshake, sizeof(handshake))) {
        out.error = "read audio handshake";
        ::close(fd);
        return;
    }
    out.handshakeOk = handshake.magic == proto::kMagic &&
                      handshake.version == proto::kVersion;
    out.sampleRate = handshake.sampleRate;
    out.channels = handshake.channels;

    proto::Ack ack{};
    ack.accepted = proto::kAckAccepted;
    if (!writeAll(fd, &ack, sizeof(ack))) {
        out.error = "write audio ack";
        ::close(fd);
        return;
    }

    std::vector<uint8_t> payload;
    while (true) {
        proto::AudioHeader header{};
        if (!readExact(fd, &header, sizeof(header))) {
            out.error = "read audio header";
            break;
        }

        switch (static_cast<proto::AudioMessageType>(header.type)) {
            case proto::AudioMessageType::Pcm: {
                if (header.size == 0 || header.size % sizeof(float) != 0) {
                    out.error = "invalid PCM size";
                    ::close(fd);
                    return;
                }
                payload.resize(header.size);
                if (!readExact(fd, payload.data(), payload.size())) {
                    out.error = "read PCM";
                    ::close(fd);
                    return;
                }
                out.pcmSamples += header.size / sizeof(float);
                break;
            }
            case proto::AudioMessageType::Reset:
                ++out.resets;
                break;
            case proto::AudioMessageType::Final:
                ++out.finals;
                out.finalSampleIndex = header.sampleIndex;
                ::close(fd);
                return;
            case proto::AudioMessageType::Abort:
                ++out.aborts;
                ::close(fd);
                return;
            default:
                out.error = "unknown audio message type";
                ::close(fd);
                return;
        }
    }

    ::close(fd);
}

std::string errorText(arc::Result<> const& result) {
    return result ? std::string() : result.unwrapErr();
}

void testVideoIpc(arc::Runtime& runtime) {
    Server server;
    CHECK(server.valid());

    StreamSettings settings;
    settings.width = 640;
    settings.height = 360;
    settings.fps = 60;
    settings.codec = static_cast<uint32_t>(proto::Codec::AV1);
    settings.quality = 23;
    settings.token = 0x1122334455667788ull;
    settings.port = server.port();
    settings.output = "/tmp/opencode/async-ipc-test/video.mp4";

    VideoServerResult serverResult;
    std::thread serverThread([&] {
        videoServer(server.acceptOne(), settings.output, serverResult);
    });

    IpcClient ipc;
    std::string error;
    CHECK(ipc.connect(settings, error));
    CHECK(error.empty());
    CHECK(ipc.connected());
    CHECK(ipc.outputPath() == settings.output + ".ack");

    constexpr uint32_t kFrameBytes = 1024 * 1024;
    std::vector<uint8_t> frame(kFrameBytes);
    for (uint32_t index = 0; index < 4; ++index) {
        for (size_t i = 0; i < frame.size(); ++i) {
            frame[i] = static_cast<uint8_t>((index * 131u + i) * 31u);
        }
        CHECK(ipc.sendFrame(frame.data(), frame.size(), index, error));
        CHECK(error.empty());
    }

    CHECK(ipc.discardAttempt(7, error));
    CHECK(error.empty());
    CHECK(ipc.outputPath() == settings.output + ".reset7");

    for (uint32_t index = 0; index < 4; ++index) {
        for (size_t i = 0; i < frame.size(); ++i) {
            frame[i] = static_cast<uint8_t>((index * 131u + i) * 31u);
        }
        CHECK(ipc.sendFrame(frame.data(), frame.size(), index, error));
        CHECK(error.empty());
    }

    proto::FinalStatus status{};
    CHECK(ipc.finish(4, 96'000, status, error));
    CHECK(error.empty());
    CHECK(status.magic == proto::kStatusMagic);
    CHECK(status.ok == 1);
    CHECK(status.frames == 4);
    CHECK(ipc.outputPath() == settings.output + ".final");

    ipc.close();
    serverThread.join();

    CHECK(serverResult.error.empty());
    CHECK(serverResult.handshakeOk);
    CHECK(serverResult.width == settings.width);
    CHECK(serverResult.height == settings.height);
    CHECK(serverResult.token == settings.token);
    CHECK(serverResult.requestedPath == settings.output);
    CHECK(serverResult.payloadFrames == 8);
    CHECK(serverResult.resets == 1);
    CHECK(!serverResult.aborted);
    CHECK(serverResult.finalFrames == 4);
    CHECK(serverResult.finalAudioSamples == 96'000);

    if (!serverResult.error.empty()) {
        std::fprintf(stderr, "video mock helper: %s\n", serverResult.error.c_str());
    }
}

void testAudioIpc() {
    Server server;
    CHECK(server.valid());

    AudioServerResult serverResult;
    std::thread serverThread([&] { audioServer(server.acceptOne(), serverResult); });

    AudioIpcClient audio;
    std::string error;
    CHECK(audio.connect(server.port(), 0x8877665544332211ull, 48'000, 2, error));
    CHECK(error.empty());
    CHECK(audio.connected());

    std::vector<float> pcm(4800 * 2, 0.25f);
    uint64_t sampleIndex = 0;
    for (uint32_t index = 0; index < 3; ++index) {
        CHECK(audio.sendPcm(reinterpret_cast<uint8_t const*>(pcm.data()),
                            pcm.size() * sizeof(float), 0, sampleIndex, error));
        CHECK(error.empty());
        sampleIndex += pcm.size() / 2;
    }

    CHECK(audio.reset(1, error));
    CHECK(error.empty());
    sampleIndex = 0;
    for (uint32_t index = 0; index < 2; ++index) {
        CHECK(audio.sendPcm(reinterpret_cast<uint8_t const*>(pcm.data()),
                            pcm.size() * sizeof(float), 1, sampleIndex, error));
        CHECK(error.empty());
        sampleIndex += pcm.size() / 2;
    }

    CHECK(audio.finish(1, sampleIndex, error));
    CHECK(error.empty());
    CHECK(!audio.connected());

    serverThread.join();

    CHECK(serverResult.error.empty());
    CHECK(serverResult.handshakeOk);
    CHECK(serverResult.sampleRate == 48'000);
    CHECK(serverResult.channels == 2);
    CHECK(serverResult.pcmSamples == pcm.size() * 5);
    CHECK(serverResult.resets == 1);
    CHECK(serverResult.finals == 1);
    CHECK(serverResult.aborts == 0);
    CHECK(serverResult.finalSampleIndex == sampleIndex);

    if (!serverResult.error.empty()) {
        std::fprintf(stderr, "audio mock helper: %s\n", serverResult.error.c_str());
    }
}

void testCancellation(arc::Runtime& runtime) {
    StreamSettings settings;
    settings.output = "/tmp/opencode/async-ipc-test/cancel.mp4";
    settings.port = 1; // Closed port: connect attempts keep retrying until cancelled.

    {
        std::atomic<bool> cancel{true};
        AsyncIpc ipc;
        auto result = runtime.blockOn(ipc.connect(settings, &cancel));
        CHECK(!result);
        CHECK(errorText(result) == "recording start was cancelled");
        CHECK(!ipc.connected());
    }

    {
        std::atomic<bool> cancel{false};
        AsyncIpc ipc;
        std::thread canceller([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            cancel.store(true, std::memory_order_release);
        });

        auto begin = std::chrono::steady_clock::now();
        auto result = runtime.blockOn(ipc.connect(settings, &cancel));
        auto elapsed = std::chrono::steady_clock::now() - begin;
        canceller.join();

        CHECK(!result);
        CHECK(errorText(result) == "recording start was cancelled");
        CHECK(!ipc.connected());
        CHECK(elapsed < std::chrono::seconds(2));
    }
}

} // namespace

int main() {
    if (auto init = qsox::initSockets(); !init) {
        std::fprintf(stderr, "socket initialization failed: %s\n",
                     init.unwrapErr().message().c_str());
        return 1;
    }

    auto runtime = arc::Runtime::create(4);
    arc::setGlobalRuntime(runtime.get());

    testVideoIpc(*runtime);
    testAudioIpc();
    testCancellation(*runtime);

    if (g_failures == 0) {
        std::fprintf(stderr, "async IPC wrapper test: ok\n");
        return 0;
    }

    std::fprintf(stderr, "async IPC wrapper test: %d failure(s)\n", g_failures);
    return 1;
}
