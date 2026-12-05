// Native VAAPI encoder helper for the Wine Geometry Dash recorder prototype.
// Receives framed RGBA frames over loopback TCP and pipes them into ffmpeg.
// AV1 VAAPI is the only encoder exposed; quality is CQP via -global_quality.

#include "../../shared/protocol.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

using namespace vaapi_recorder::protocol;

// Async-signal-safe cancellation flag. readExact() checks it between syscalls,
// and the signal handlers are installed without SA_RESTART so a blocked read or
// select wakes up promptly.
volatile std::sig_atomic_t g_cancelRequested = 0;

void handleSignal(int) {
    g_cancelRequested = 1;
}

void installSignalHandlers() {
    struct sigaction action {};
    action.sa_handler = handleSignal;
    sigemptyset(&action.sa_mask);
    action.sa_flags = 0;
    ::sigaction(SIGTERM, &action, nullptr);
    ::sigaction(SIGINT, &action, nullptr);
    // The Wine session that launched the helper can deliver a hangup when the
    // game dies. Treat it like a normal cancel so buffered sessions are
    // cleaned up instead of leaving crash debris behind.
    ::sigaction(SIGHUP, &action, nullptr);
}

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct Options {
    uint16_t port = 0;
    uint16_t audioPort = 0;
    uint64_t token = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 60;
    uint32_t codec = static_cast<uint32_t>(Codec::AV1);
    uint32_t quality = 20;       // -global_quality
    uint32_t asyncDepth = 4;     // -async_depth
    uint32_t bDepth = 1;         // -b_depth
    uint32_t gop = 120;          // -g
    uint32_t tileColumns = 0;    // -tiles columns; 0 = auto
    uint32_t tileRows = 0;       // -tiles rows; 0 = auto
    uint32_t tileGroups = 1;     // -tile_groups
    std::string output;
    std::string log;
    std::string ffmpeg = "/usr/bin/ffmpeg";
    std::string device = "/dev/dri/renderD128";
    bool debugTiming = false;
    int watchdogSeconds = 30; // post-connection quiet-period abort; 0 disables
    bool testFailRestart = false; // test-only fault injection for the reset path
};

using SteadyClock = std::chrono::steady_clock;

std::mutex g_logMutex;
std::ofstream g_logSink;

/// Opens an optional sidecar for every logLine() call. The playtest harness
/// passes this because Wine hides the helper's stderr; normal installs leave
/// it empty and keep writing only to stderr.
void openSessionLog(const std::string& path) {
    if (path.empty()) return;
    namespace fs = std::filesystem;
    std::error_code ec;
    auto parent = fs::path(path).parent_path();
    if (!parent.empty()) fs::create_directories(parent, ec);
    std::lock_guard<std::mutex> lock(g_logMutex);
    g_logSink.open(path, std::ios::binary | std::ios::trunc);
    if (!g_logSink) {
        std::fprintf(stderr, "[vaapi-helper][warn] cannot open session log %s\n", path.c_str());
    }
}

void logLine(const char* level, const std::string& message) {
    std::fprintf(stderr, "[vaapi-helper][%s] %s\n", level, message.c_str());
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_logSink) {
        g_logSink << "[vaapi-helper][" << level << "] " << message << '\n';
        g_logSink.flush();
    }
}

double elapsedMs(SteadyClock::time_point start) {
    return std::chrono::duration<double, std::milli>(SteadyClock::now() - start).count();
}

double spanMs(SteadyClock::time_point start, SteadyClock::time_point end) {
    return std::chrono::duration<double, std::milli>(end - start).count();
}

std::string formatMs(double value) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.2f", value);
    return buffer;
}

std::string errorMessage(const std::string& what) {
    return what + ": " + std::strerror(errno);
}

bool parseArgs(int argc, char** argv, Options& out) {
    auto next = [&](int& i) -> bool { return ++i < argc; };
    for (int i = 1; i < argc; ++i) {
        std::string key = argv[i];
        if (key == "--port") {
            if (!next(i)) return false;
            int port = std::atoi(argv[i]);
            if (port < 1024 || port > 65535) return false;
            out.port = static_cast<uint16_t>(port);
        } else if (key == "--audio-port") {
            if (!next(i)) return false;
            int port = std::atoi(argv[i]);
            if (port < 1024 || port > 65535) return false;
            out.audioPort = static_cast<uint16_t>(port);
        } else if (key == "--token") {
            if (!next(i)) return false;
            out.token = std::strtoull(argv[i], nullptr, 10);
        } else if (key == "--width") {
            if (!next(i)) return false;
            out.width = static_cast<uint32_t>(std::atoi(argv[i]));
        } else if (key == "--height") {
            if (!next(i)) return false;
            out.height = static_cast<uint32_t>(std::atoi(argv[i]));
        } else if (key == "--fps") {
            if (!next(i)) return false;
            out.fps = static_cast<uint32_t>(std::atoi(argv[i]));
        } else if (key == "--codec") {
            if (!next(i)) return false;
            out.codec = static_cast<uint32_t>(std::atoi(argv[i]));
        } else if (key == "--global-quality") {
            if (!next(i)) return false;
            out.quality = static_cast<uint32_t>(std::atoi(argv[i]));
        } else if (key == "--async-depth") {
            if (!next(i)) return false;
            out.asyncDepth = static_cast<uint32_t>(std::atoi(argv[i]));
        } else if (key == "--b-depth") {
            if (!next(i)) return false;
            out.bDepth = static_cast<uint32_t>(std::atoi(argv[i]));
        } else if (key == "--gop") {
            if (!next(i)) return false;
            out.gop = static_cast<uint32_t>(std::atoi(argv[i]));
        } else if (key == "--tiles") {
            if (!next(i)) return false;
            std::string value = argv[i];
            auto x = value.find('x');
            if (x == std::string::npos) return false;
            out.tileColumns = static_cast<uint32_t>(std::atoi(value.substr(0, x).c_str()));
            out.tileRows = static_cast<uint32_t>(std::atoi(value.substr(x + 1).c_str()));
        } else if (key == "--tile-groups") {
            if (!next(i)) return false;
            out.tileGroups = static_cast<uint32_t>(std::atoi(argv[i]));
        } else if (key == "--output") {
            if (!next(i)) return false;
            out.output = argv[i];
        } else if (key == "--log") {
            if (!next(i)) return false;
            out.log = argv[i];
        } else if (key == "--ffmpeg") {
            if (!next(i)) return false;
            out.ffmpeg = argv[i];
        } else if (key == "--device") {
            if (!next(i)) return false;
            out.device = argv[i];
        } else if (key == "--debug-timing") {
            out.debugTiming = true;
        } else if (key == "--watchdog-seconds") {
            if (!next(i)) return false;
            int seconds = std::atoi(argv[i]);
            if (seconds < 0 || seconds > 3600) return false;
            out.watchdogSeconds = seconds;
        } else if (key == "--test-fail-restart") {
            out.testFailRestart = true;
        } else if (key == "--help") {
            std::fprintf(stderr,
                "usage: vaapi-recorder-helper --port N --audio-port N --token N "
                "--width N --height N --fps N --global-quality N --async-depth N "
                "--b-depth N --gop N --output PATH [--tiles CxR] [--tile-groups N] "
                "[--codec N] [--ffmpeg PATH] [--device PATH] [--debug-timing] "
                "[--watchdog-seconds N] [--log PATH]\n"
                "  global-quality: 1-51 CQP value (0 means unset)\n"
                "  async-depth:    1-64\n"
                "  b-depth:        1-4\n"
                "  gop:            1-10000 keyframe interval in frames\n"
                "  tiles:          optional CxR, e.g. 2x2; 0x0 or omitted = auto\n"
                "  watchdog:       quiet-period abort in seconds; 0 disables\n"
                "  audio:          f32le rate/channels arrive in the v9 audio handshake\n");
            std::exit(0);
        } else {
            logLine("warn", "unknown argument: " + key);
        }
    }

    if (out.codec != static_cast<uint32_t>(Codec::AV1)) return false;
    if (out.quality == 0 || out.quality > 51) return false;
    if (out.asyncDepth == 0 || out.asyncDepth > 64) return false;
    if (out.bDepth == 0 || out.bDepth > 4) return false;
    if (out.gop == 0 || out.gop > 10000) return false;
    if (out.tileColumns > 4 || out.tileRows > 4) return false;
    if ((out.tileColumns == 0) != (out.tileRows == 0)) return false;
    if (out.tileGroups == 0 || out.tileGroups > 16) return false;
    if (out.output.size() >= sizeof(Ack{}.path)) return false;

    return out.port != 0 && out.audioPort != 0 && out.audioPort != out.port &&
           out.token != 0 && out.width != 0 && out.height != 0 &&
           out.fps != 0 && !out.output.empty();
}

bool readExact(int fd, void* buffer, size_t length) {
    auto* bytes = static_cast<uint8_t*>(buffer);
    size_t done = 0;
    while (done < length) {
        if (g_cancelRequested) return false;
        ssize_t got = ::read(fd, bytes + done, length - done);
        if (got == 0) return false;
        if (got < 0) {
            if (errno == EINTR) {
                if (g_cancelRequested) return false;
                continue;
            }
            // SO_RCVTIMEO expiry is a failed read, never a commit.
            return false;
        }
        done += static_cast<size_t>(got);
    }
    return true;
}

bool setReceiveTimeout(int fd, int seconds) {
    timeval tv{};
    tv.tv_sec = seconds > 0 ? seconds : 1;
    return ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0;
}

bool writeAll(int fd, const void* buffer, size_t length) {
    auto* bytes = static_cast<const uint8_t*>(buffer);
    size_t done = 0;
    while (done < length) {
        ssize_t sent = ::write(fd, bytes + done, length - done);
        if (sent < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        done += static_cast<size_t>(sent);
    }
    return true;
}

bool sendAck(int fd, uint8_t accepted, const std::string& path) {
    Ack ack;
    ack.accepted = accepted;
    ack.pathLength = static_cast<uint32_t>(std::min<size_t>(path.size(), sizeof(ack.path) - 1));
    std::memcpy(ack.path, path.data(), ack.pathLength);
    ack.path[ack.pathLength] = '\0';
    return writeAll(fd, &ack, sizeof(ack));
}

bool sendFinalStatus(int fd, bool ok, uint64_t frames, int ffmpegExit,
                     const std::string& reason, const std::string& path) {
    FinalStatus status;
    status.magic = kStatusMagic;
    status.ok = ok ? 1 : 0;
    status.frames = static_cast<uint32_t>(std::min<uint64_t>(frames, 0xFFFFFFFFu));
    status.ffmpegExit = ffmpegExit;
    status.reasonLength = static_cast<uint32_t>(std::min<size_t>(reason.size(), sizeof(status.reason)));
    std::memcpy(status.reason, reason.data(), status.reasonLength);
    status.pathLength = static_cast<uint32_t>(std::min<size_t>(path.size(), sizeof(status.path) - 1));
    std::memcpy(status.path, path.data(), status.pathLength);
    status.path[status.pathLength] = '\0';
    return writeAll(fd, &status, sizeof(status));
}

void flipVertical(uint8_t* data, uint32_t width, uint32_t height) {
    const size_t rowBytes = static_cast<size_t>(width) * 4u;
    std::vector<uint8_t> row(rowBytes);
    for (uint32_t y = 0; y < height / 2; ++y) {
        uint8_t* top = data + static_cast<size_t>(y) * rowBytes;
        uint8_t* bottom = data + static_cast<size_t>(height - 1 - y) * rowBytes;
        std::memcpy(row.data(), top, rowBytes);
        std::memcpy(top, bottom, rowBytes);
        std::memcpy(bottom, row.data(), rowBytes);
    }
}

std::string jsonEscape(const std::string& value) {
    std::string result;
    for (unsigned char c : value) {
        switch (c) {
            case '\\': result += "\\\\"; break;
            case '"':  result += "\\\""; break;
            case '\n': result += "\\n"; break;
            case '\r': result += "\\r"; break;
            case '\t': result += "\\t"; break;
            default:
                if (c < 0x20) {
                    char escaped[7];
                    std::snprintf(escaped, sizeof(escaped), "\\u%04x", c);
                    result += escaped;
                } else {
                    result += static_cast<char>(c);
                }
        }
    }
    return result;
}

void writeStatus(const std::string& path, bool ok, uint64_t frames, int ffmpegExit,
                 const std::string& reason = {}) {
    std::ofstream file(path, std::ios::trunc);
    if (!file) return;
    file << "{\n"
         << "  \"ok\": " << (ok ? "true" : "false") << ",\n"
         << "  \"frames\": " << frames << ",\n"
         << "  \"ffmpeg_exit\": " << ffmpegExit << ",\n"
         << "  \"reason\": \"" << jsonEscape(reason) << "\"\n"
         << "}\n";
}

bool waitForClient(int listener, int timeoutSeconds) {
    fd_set readfds;
    FD_ZERO(&readfds);
    FD_SET(listener, &readfds);
    timeval tv{timeoutSeconds, 0};
    int ready = ::select(listener + 1, &readfds, nullptr, nullptr, &tv);
    return ready > 0 && FD_ISSET(listener, &readfds);
}

/// Wait for the PCM client while also watching the video socket. The mod
/// connects video first, then audio; if that second connection fails it sends
/// an abort on the video socket. Detecting it here avoids publishing any
/// diagnostic artifacts for a session that was explicitly discarded.
enum class AudioWaitResult { Ready, Timeout, Canceled, Error };

AudioWaitResult waitForAudioClient(int listener, int videoClient, int timeoutSeconds) {
    const uint32_t videoType = static_cast<uint32_t>(MessageType::Video);
    fd_set readfds;
    FD_ZERO(&readfds);
    FD_SET(listener, &readfds);
    FD_SET(videoClient, &readfds);
    timeval tv{timeoutSeconds, 0};
    const int ready = ::select(std::max(listener, videoClient) + 1, &readfds,
                               nullptr, nullptr, &tv);
    if (ready < 0) {
        if (errno == EINTR && g_cancelRequested) return AudioWaitResult::Canceled;
        return AudioWaitResult::Error;
    }
    if (ready == 0) return AudioWaitResult::Timeout;
    if (FD_ISSET(listener, &readfds)) return AudioWaitResult::Ready;

    if (FD_ISSET(videoClient, &readfds)) {
        FrameHeader header{};
        const ssize_t got = ::recv(videoClient, &header, sizeof(header), MSG_PEEK);
        if (got <= 0) return AudioWaitResult::Canceled;
        if (static_cast<size_t>(got) >= sizeof(header) &&
            header.type == videoType && header.size == 0) {
            return AudioWaitResult::Canceled;
        }
        // No video frames are expected before the PCM handshake. Treat any
        // other early payload as a discarded attempt rather than storing it.
        return AudioWaitResult::Canceled;
    }
    return AudioWaitResult::Error;
}

/// Never overwrite an existing recording: append _2, _3, ... before the extension.
std::string uniquePath(const std::string& requested) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path base(requested);
    if (!fs::exists(base, ec)) return requested;

    const auto stem = base.stem().string();
    const auto extension = base.extension().string();
    const auto parent = base.parent_path();

    for (int suffix = 2; suffix < 10000; ++suffix) {
        fs::path candidate = parent / (stem + "_" + std::to_string(suffix) + extension);
        if (!fs::exists(candidate, ec)) return candidate.string();
    }
    logLine("warn", "could not find a free filename; falling back to requested path");
    return requested;
}

struct RamAttempt {
    std::string video;
    std::string audio;   // raw f32le PCM until the final mux
    std::string mixed;   // video + FLAC, still in RAM
    std::string log;
};

void removePath(const std::string& path) {
    if (path.empty()) return;
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

void clearRamAttempt(RamAttempt& attempt) {
    removePath(attempt.video);
    removePath(attempt.audio);
    removePath(attempt.mixed);
    removePath(attempt.log);
    attempt.video.clear();
    attempt.audio.clear();
    attempt.mixed.clear();
    attempt.log.clear();
}

/// mkstemp gives us a unique, file-descriptor-backed path in tmpfs.
bool makeRamAttempt(RamAttempt& attempt, bool audioEnabled, std::string& error) {
    char name[] = "/dev/shm/vaapi-recorder-XXXXXX";
    int fd = ::mkstemp(name);
    if (fd < 0) {
        error = errorMessage("mkstemp in /dev/shm");
        return false;
    }
    ::close(fd);
    attempt.video = name;
    attempt.audio = audioEnabled ? name + std::string(".pcm") : std::string();
    attempt.mixed = audioEnabled ? name + std::string(".mux.mp4") : std::string();
    attempt.log = attempt.video + ".log";
    return true;
}

/// State shared by the video loop and the dedicated PCM reader thread.
struct SharedAudioState {
    std::mutex mutex;
    int fd = -1;
    std::atomic<uint32_t> generation{0};
    std::atomic<uint64_t> expectedSample{0};
    std::atomic<bool> paused{false};
    std::atomic<bool> stop{false};
    std::atomic<bool> aborted{false};
    std::atomic<bool> done{false};
    std::atomic<bool> failed{false};
    std::atomic<bool> sawFinal{false};
    std::atomic<uint64_t> finalSampleIndex{0};
    uint64_t writtenSamples = 0; // guarded by mutex
    uint64_t staleSamples = 0;   // guarded by mutex
    uint64_t gapSamples = 0;     // guarded by mutex
};

void closeSharedPcm(SharedAudioState& audio) {
    std::lock_guard<std::mutex> lock(audio.mutex);
    if (audio.fd >= 0) ::close(audio.fd);
    audio.fd = -1;
}

bool openSharedPcm(const std::string& path, SharedAudioState& audio, std::string& error) {
    closeSharedPcm(audio);
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        error = errorMessage("open RAM audio buffer");
        return false;
    }
    std::lock_guard<std::mutex> lock(audio.mutex);
    audio.fd = fd;
    return true;
}

void resetPcmBuffer(SharedAudioState& audio, uint32_t generation) {
    std::lock_guard<std::mutex> lock(audio.mutex);
    if (audio.fd >= 0) {
        ::lseek(audio.fd, 0, SEEK_SET);
        ::ftruncate(audio.fd, 0);
    }
    audio.generation.store(generation, std::memory_order_release);
    audio.expectedSample.store(0, std::memory_order_release);
    audio.writtenSamples = 0;
    audio.staleSamples = 0;
    audio.gapSamples = 0;
}

bool writePcmChunk(SharedAudioState& audio, uint32_t generation, uint64_t sampleIndex,
                   const uint8_t* data, size_t size, size_t sampleBytes) {
    const uint64_t frames = size / sampleBytes;
    std::lock_guard<std::mutex> lock(audio.mutex);
    if (audio.paused.load(std::memory_order_acquire) ||
        generation != audio.generation.load(std::memory_order_acquire) ||
        sampleIndex < audio.expectedSample.load(std::memory_order_acquire)) {
        // A stale message from a discarded attempt must never be muxed.
        audio.staleSamples += frames;
        return true;
    }
    const uint64_t expected = audio.expectedSample.load(std::memory_order_acquire);
    if (sampleIndex > expected) {
        // Missing samples are recorded as a gap in the log; never pad with
        // silence, because that would alter the captured mix.
        audio.gapSamples += sampleIndex - expected;
    }
    if (audio.fd < 0 || !writeAll(audio.fd, data, size)) return false;
    audio.expectedSample.store(sampleIndex + frames, std::memory_order_release);
    audio.writtenSamples += frames;
    return true;
}

void audioReader(int client, int videoClient, const Handshake& videoHandshake,
                 const std::string& outputPath, SharedAudioState& audio,
                 std::atomic<int64_t>& lastActivityMs) {
    auto touch = [&] { lastActivityMs.store(nowMs(), std::memory_order_release); };
    AudioHandshake request{};
    if (!readExact(client, &request, sizeof(request))) {
        logLine("error", "audio handshake was not received");
        audio.failed.store(true, std::memory_order_release);
        audio.done.store(true, std::memory_order_release);
        return;
    }
    const bool valid = request.magic == kMagic && request.version == kVersion &&
        request.token == videoHandshake.token &&
        request.sampleRate == videoHandshake.audioSampleRate &&
        request.channels == videoHandshake.audioChannels &&
        request.channels > 0 && request.channels <= 8;
    if (!sendAck(client, valid ? kAckAccepted : kAckRejected, outputPath) || !valid) {
        logLine("error", "invalid audio handshake");
        audio.failed.store(true, std::memory_order_release);
        audio.done.store(true, std::memory_order_release);
        if (videoClient >= 0) ::shutdown(videoClient, SHUT_RDWR);
        return;
    }

    const size_t sampleBytes = static_cast<size_t>(videoHandshake.audioChannels) * sizeof(float);
    std::vector<uint8_t> payload;
    for (;;) {
        AudioHeader header{};
        if (!readExact(client, &header, sizeof(header))) {
            if (!audio.stop.load(std::memory_order_acquire) &&
                !audio.aborted.load(std::memory_order_acquire)) {
                logLine("error", "audio stream closed before its final marker");
                audio.failed.store(true, std::memory_order_release);
                if (videoClient >= 0) ::shutdown(videoClient, SHUT_RDWR);
            }
            break;
        }
        touch();
        const auto type = static_cast<AudioMessageType>(header.type);
        if (type == AudioMessageType::Abort && header.size == 0) {
            audio.aborted.store(true, std::memory_order_release);
            audio.stop.store(true, std::memory_order_release);
            if (videoClient >= 0) ::shutdown(videoClient, SHUT_RDWR);
            break;
        }
        if (type == AudioMessageType::Final) {
            if (header.size != 0) {
                logLine("error", "invalid audio final marker");
                audio.failed.store(true, std::memory_order_release);
                if (videoClient >= 0) ::shutdown(videoClient, SHUT_RDWR);
                break;
            }
            audio.finalSampleIndex.store(header.sampleIndex, std::memory_order_release);
            audio.sawFinal.store(true, std::memory_order_release);
            break;
        }
        if (type == AudioMessageType::Reset && header.size == 0) {
            resetPcmBuffer(audio, header.generation);
            continue;
        }
        if (type != AudioMessageType::Pcm || header.size == 0 ||
            header.size % sampleBytes != 0) {
            logLine("error", "invalid audio message");
            audio.failed.store(true, std::memory_order_release);
            if (videoClient >= 0) ::shutdown(videoClient, SHUT_RDWR);
            break;
        }
        payload.resize(header.size);
        if (!readExact(client, payload.data(), payload.size())) {
            logLine("error", "truncated PCM payload");
            audio.failed.store(true, std::memory_order_release);
            if (videoClient >= 0) ::shutdown(videoClient, SHUT_RDWR);
            break;
        }
        if (!writePcmChunk(audio, header.generation, header.sampleIndex,
                           payload.data(), payload.size(), sampleBytes)) {
            logLine("error", "failed to buffer PCM in RAM");
            audio.failed.store(true, std::memory_order_release);
            if (videoClient >= 0) ::shutdown(videoClient, SHUT_RDWR);
            break;
        }
        touch();
    }

    audio.done.store(true, std::memory_order_release);
}

bool ensureParent(const std::string& path, std::string& error) {
    namespace fs = std::filesystem;
    auto parent = fs::path(path).parent_path();
    if (parent.empty()) return true;
    std::error_code ec;
    fs::create_directories(parent, ec);
    if (ec) {
        error = "cannot create output directory: " + ec.message();
        return false;
    }
    return true;
}

bool copyFileExclusive(const std::string& source, const std::string& destination,
                       std::string& error) {
    int input = ::open(source.c_str(), O_RDONLY);
    if (input < 0) {
        error = errorMessage("open RAM video");
        return false;
    }

    int output = ::open(destination.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (output < 0) {
        error = errorMessage("create final video");
        ::close(input);
        return false;
    }

    std::vector<uint8_t> buffer(64u * 1024u);
    bool ok = true;
    for (;;) {
        ssize_t got = ::read(input, buffer.data(), buffer.size());
        if (got < 0) {
            if (errno == EINTR) continue;
            error = errorMessage("read RAM video");
            ok = false;
            break;
        }
        if (got == 0) break;
        if (!writeAll(output, buffer.data(), static_cast<size_t>(got))) {
            error = errorMessage("write final video");
            ok = false;
            break;
        }
    }

    ::close(input);
    ::close(output);
    if (!ok) removePath(destination); // never leave a partial final video
    return ok;
}

bool copyLogFile(const std::string& source, const std::string& destination,
                 std::string& error) {
    std::ifstream input(source, std::ios::binary);
    if (!input) {
        error = "cannot open RAM ffmpeg log";
        return false;
    }
    std::ofstream output(destination, std::ios::binary | std::ios::trunc);
    if (!output) {
        error = "cannot write final ffmpeg log";
        return false;
    }
    output << input.rdbuf();
    // Inserting an empty streambuf sets failbit even though the copy succeeded.
    if (output.bad()) {
        error = "cannot finish final ffmpeg log";
        return false;
    }
    return true;
}

/// Copies the RAM-encoded video to storage only after ffmpeg finalized it.
bool publishVideo(const std::string& ramVideo, const std::string& requested,
                  std::string& finalPath, std::string& error) {
    if (!ensureParent(requested, error)) return false;

    for (int attempt = 0; attempt < 100; ++attempt) {
        auto candidate = uniquePath(requested);
        std::string copyError;
        if (copyFileExclusive(ramVideo, candidate, copyError)) {
            finalPath = candidate;
            return true;
        }

        std::error_code ec;
        if (!std::filesystem::exists(candidate, ec) && !ec) {
            error = copyError;
            return false;
        }
        // Someone created the name between uniquePath() and open(); try _N.
    }

    error = "could not reserve a free final filename";
    return false;
}

struct EncoderProcess {
    pid_t child = -1;
    int videoWrite = -1;
};

std::vector<char*> buildArgv(std::vector<std::string>& args) {
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (auto& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);
    return argv;
}

bool startEncoder(const Options& opt, const Handshake& handshake,
                  const std::string& output, const std::string& logPath,
                  EncoderProcess& encoder) {
    int pipeFd[2];
    if (::pipe(pipeFd) < 0) {
        logLine("error", errorMessage("pipe"));
        return false;
    }

    pid_t child = ::fork();
    if (child < 0) {
        logLine("error", errorMessage("fork"));
        ::close(pipeFd[0]);
        ::close(pipeFd[1]);
        return false;
    }

    if (child == 0) {
        if (pipeFd[0] != STDIN_FILENO) {
            ::dup2(pipeFd[0], STDIN_FILENO);
            ::close(pipeFd[0]);
        }
        ::close(pipeFd[1]);

        int logFd = ::open(logPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (logFd >= 0) {
            ::dup2(logFd, STDERR_FILENO);
            ::close(logFd);
        }

        const std::string dimensions = std::to_string(handshake.width) + "x" +
                                       std::to_string(handshake.height);
        const std::string gop = std::to_string(handshake.gop);
        const std::string filter = (handshake.flags & FrameFlags::FlipVertical)
            ? "vflip,format=nv12,hwupload"
            : "format=nv12,hwupload";

        std::vector<std::string> args = {
            opt.ffmpeg,
            "-hide_banner",
            "-loglevel", "warning",
            "-vaapi_device", opt.device,
            "-f", "rawvideo",
            "-pixel_format", "rgba",
            "-video_size", dimensions,
            "-framerate", std::to_string(handshake.fps),
            "-i", "pipe:0",
            "-vf", filter,
            "-c:v", codecName(handshake.codec),
            "-rc_mode", "CQP",
            "-global_quality", std::to_string(handshake.quality),
            "-g", gop,
            "-async_depth", std::to_string(handshake.asyncDepth),
            "-b_depth", std::to_string(handshake.bDepth),
        };
        if (usesTiles(handshake)) {
            args.push_back("-tiles");
            args.push_back(std::to_string(handshake.tileColumns) + "x" +
                           std::to_string(handshake.tileRows));
            args.push_back("-tile_groups");
            args.push_back(std::to_string(handshake.tileGroups));
        }
        args.push_back("-an");
        args.push_back("-movflags");
        args.push_back("+faststart");
        args.push_back("-f");
        args.push_back("mp4");
        args.push_back("-y");
        args.push_back(output);

        auto argv = buildArgv(args);
        ::execvp(opt.ffmpeg.c_str(), argv.data());
        std::fprintf(stderr, "execvp failed: %s\n", std::strerror(errno));
        ::_exit(127);
    }

    ::close(pipeFd[0]);
    encoder.child = child;
    encoder.videoWrite = pipeFd[1];
    return true;
}

bool waitForPid(pid_t child, int timeoutMs, int& status) {
    const auto deadline = SteadyClock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        if (g_cancelRequested) return false;
        pid_t result = ::waitpid(child, &status, WNOHANG);
        if (result == child) return true;
        if (result < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (SteadyClock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

/// Bounded reap. A wedged ffmpeg/ffprobe is killed instead of blocking the
/// helper forever; the caller treats the forced kill as a failed process.
bool reapWithTimeout(pid_t child, int timeoutMs, int& status, bool& killed) {
    killed = false;
    if (waitForPid(child, timeoutMs, status)) return true;
    if (child > 0) {
        logLine("error", "child process " + std::to_string(child) +
                            " did not exit in time; sending SIGKILL");
        ::kill(child, SIGKILL);
    }
    killed = true;
    int ignored = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {
    }
    (void)ignored;
    return false;
}

int waitForEncoder(EncoderProcess& encoder, int timeoutMs) {
    if (encoder.child <= 0) return -1;
    int status = 0;
    bool killed = false;
    const bool reaped = reapWithTimeout(encoder.child, timeoutMs, status, killed);
    encoder.child = -1;
    if (!reaped || killed) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

int stopEncoder(EncoderProcess& encoder, bool discard) {
    if (encoder.videoWrite >= 0) {
        ::close(encoder.videoWrite);
        encoder.videoWrite = -1;
    }
    if (encoder.child > 0 && discard) ::kill(encoder.child, SIGKILL);
    return waitForEncoder(encoder, discard ? 5000 : 15000);
}

/// Muxes the finalized RAM-only video with the buffered PCM into a second
/// RAM file. Keeping this separate avoids a two-pipe ffmpeg deadlock while
/// both inputs are still being written.
int muxAudio(const Options& opt, const Handshake& handshake,
             const std::string& video, const std::string& audio,
             const std::string& output, const std::string& logPath,
             std::string& error) {
    pid_t child = ::fork();
    if (child < 0) {
        error = errorMessage("fork for mux");
        return -1;
    }

    if (child == 0) {
        int devNull = ::open("/dev/null", O_RDONLY);
        if (devNull >= 0) {
            ::dup2(devNull, STDIN_FILENO);
            ::close(devNull);
        }
        int logFd = ::open(logPath.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (logFd >= 0) {
            ::dup2(logFd, STDERR_FILENO);
            ::close(logFd);
        }

        std::vector<std::string> args = {
            opt.ffmpeg,
            "-hide_banner",
            "-loglevel", "warning",
            "-i", video,
            "-f", "f32le",
            "-ar", std::to_string(handshake.audioSampleRate),
            "-ac", std::to_string(handshake.audioChannels),
            "-i", audio,
            "-map", "0:v:0",
            "-map", "1:a:0",
            "-c:v", "copy",
            "-c:a", "flac",
            "-sample_fmt", "s32",
            "-movflags", "+faststart",
            "-f", "mp4",
            "-y", output,
        };
        auto argv = buildArgv(args);
        ::execvp(opt.ffmpeg.c_str(), argv.data());
        std::fprintf(stderr, "execvp failed: %s\n", std::strerror(errno));
        ::_exit(127);
    }

    int status = 0;
    bool killed = false;
    if (!reapWithTimeout(child, 60000, status, killed)) {
        error = killed ? "mux process timed out and was killed"
                       : errorMessage("waitpid for mux");
        return -1;
    }
    if (!WIFEXITED(status)) {
        error = "mux process terminated abnormally";
        return -1;
    }
    return WEXITSTATUS(status);
}

struct Mp4Box {
    size_t offset = 0;
    size_t size = 0;
    size_t header = 8;
    std::string type;
};

uint16_t readBe16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t readBe32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

uint64_t readBe64(const uint8_t* p) {
    return (static_cast<uint64_t>(readBe32(p)) << 32) | readBe32(p + 4);
}

void writeBe32(uint8_t* p, uint32_t value) {
    p[0] = static_cast<uint8_t>(value >> 24);
    p[1] = static_cast<uint8_t>(value >> 16);
    p[2] = static_cast<uint8_t>(value >> 8);
    p[3] = static_cast<uint8_t>(value);
}

std::vector<Mp4Box> readBoxes(const uint8_t* data, size_t begin, size_t end,
                              std::string& error) {
    std::vector<Mp4Box> boxes;
    size_t off = begin;
    while (off + 8 <= end) {
        const uint32_t rawSize = readBe32(data + off);
        size_t header = 8;
        uint64_t boxSize = rawSize;
        if (rawSize == 1) {
            if (off + 16 > end) {
                error = "truncated 64-bit MP4 box header";
                return {};
            }
            boxSize = readBe64(data + off + 8);
            header = 16;
        } else if (rawSize == 0) {
            boxSize = end - off;
        }
        if (boxSize < header || boxSize > end - off) {
            error = "invalid MP4 box size at byte " + std::to_string(off);
            return {};
        }
        const std::string type(reinterpret_cast<const char*>(data + off + 4), 4);
        boxes.push_back({off, static_cast<size_t>(boxSize), header, type});
        off += static_cast<size_t>(boxSize);
    }
    if (off != end) {
        error = "trailing bytes in MP4 box list";
        return {};
    }
    return boxes;
}

const Mp4Box* findBox(const std::vector<Mp4Box>& boxes, const char* type) {
    for (const auto& box : boxes) {
        if (box.type == type) return &box;
    }
    return nullptr;
}

/// AMD's VAAPI AV1 encoder can write a 1080p container while the bitstream
/// itself decodes as 1082p. Probe one decoded frame so the crop is based on
/// what players actually see, not just the MP4 sample-entry dimensions.
bool probeDecodedSize(const Options& opt, const std::string& path,
                      uint32_t& width, uint32_t& height, std::string& error) {
    const auto slash = opt.ffmpeg.find_last_of('/');
    const std::string ffprobe = slash == std::string::npos
        ? "ffprobe"
        : opt.ffmpeg.substr(0, slash + 1) + "ffprobe";

    int pipeFd[2];
    if (::pipe(pipeFd) < 0) {
        error = errorMessage("pipe for ffprobe");
        return false;
    }
    pid_t child = ::fork();
    if (child < 0) {
        error = errorMessage("fork for ffprobe");
        ::close(pipeFd[0]);
        ::close(pipeFd[1]);
        return false;
    }
    if (child == 0) {
        if (pipeFd[1] != STDOUT_FILENO) {
            ::dup2(pipeFd[1], STDOUT_FILENO);
            ::close(pipeFd[1]);
        }
        ::close(pipeFd[0]);
        std::vector<std::string> args = {
            ffprobe,
            "-v", "error",
            "-select_streams", "v:0",
            "-show_entries", "frame=width,height",
            "-of", "csv=p=0",
            "-read_intervals", "%+#1",
            path,
        };
        auto argv = buildArgv(args);
        ::execvp(ffprobe.c_str(), argv.data());
        ::_exit(127);
    }

    ::close(pipeFd[1]);
    std::string output;
    char buffer[256];
    bool probeTimedOut = false;
    const auto probeDeadline = SteadyClock::now() + std::chrono::seconds(30);
    for (;;) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            probeDeadline - SteadyClock::now()).count();
        if (remaining <= 0) {
            error = "ffprobe output timed out";
            probeTimedOut = true;
            break;
        }
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(pipeFd[0], &readfds);
        timeval tv{};
        tv.tv_sec = static_cast<time_t>(remaining / 1000);
        tv.tv_usec = static_cast<suseconds_t>((remaining % 1000) * 1000);
        const int ready = ::select(pipeFd[0] + 1, &readfds, nullptr, nullptr, &tv);
        if (ready == 0) {
            error = "ffprobe output timed out";
            probeTimedOut = true;
            break;
        }
        if (ready < 0) {
            if (errno == EINTR) {
                if (g_cancelRequested) break;
                continue;
            }
            error = errorMessage("select for ffprobe output");
            break;
        }
        const ssize_t readBytes = ::read(pipeFd[0], buffer, sizeof(buffer));
        if (readBytes < 0) {
            if (errno == EINTR) continue;
            error = errorMessage("read ffprobe output");
            break;
        }
        if (readBytes == 0) break;
        output.append(buffer, static_cast<size_t>(readBytes));
    }
    ::close(pipeFd[0]);

    int status = 0;
    bool killed = false;
    if (probeTimedOut) {
        ::kill(child, SIGKILL);
        while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {
        }
        return false;
    }
    if (!reapWithTimeout(child, 30000, status, killed)) {
        error = killed ? "ffprobe timed out and was killed"
                       : errorMessage("waitpid for ffprobe");
        return false;
    }
    if (!error.empty()) return false;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        error = "ffprobe exited with code " +
                std::to_string(WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        return false;
    }

    const auto comma = output.find(',');
    if (comma == std::string::npos) {
        error = "unexpected ffprobe frame output: " + output;
        return false;
    }
    width = static_cast<uint32_t>(std::strtoul(output.c_str(), nullptr, 10));
    height = static_cast<uint32_t>(std::strtoul(output.c_str() + comma + 1, nullptr, 10));
    if (width == 0 || height == 0) {
        error = "invalid decoded frame size from ffprobe: " + output;
        return false;
    }
    return true;
}

/// Older ffmpeg releases do not record AV1 crop side data when AMD's VAAPI
/// encoder pads unaligned dimensions. The MP4 can advertise the requested
/// 1920x1080 while the AV1 bitstream still decodes as 1920x1082. Emulate
/// ffmpeg's fix by writing a clean-aperture (`clap`) atom sized to remove the
/// padded rows from the decoded frame.
bool normalizeAv1Crop(const std::string& path, uint32_t requestedWidth,
                      uint32_t requestedHeight, uint32_t decodedWidth,
                      uint32_t decodedHeight, bool& changed,
                      std::string& error) {
    changed = false;
    error.clear();

    int fd = ::open(path.c_str(), O_RDWR);
    if (fd < 0) {
        error = errorMessage("open MP4 for crop normalization");
        return false;
    }

    struct stat fileInfo {};
    if (::fstat(fd, &fileInfo) < 0 || fileInfo.st_size <= 0) {
        error = errorMessage("stat MP4 for crop normalization");
        ::close(fd);
        return false;
    }
    size_t size = static_cast<size_t>(fileInfo.st_size);
    void* mapping = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED) {
        error = errorMessage("mmap MP4 for crop normalization");
        ::close(fd);
        return false;
    }
    uint8_t* data = static_cast<uint8_t*>(mapping);

    auto fail = [&](const std::string& message) {
        error = message;
        ::munmap(mapping, size);
        ::close(fd);
        return false;
    };

    auto top = readBoxes(data, 0, size, error);
    if (!error.empty()) return fail(error);
    const Mp4Box* moov = findBox(top, "moov");
    if (!moov) return fail("MP4 has no moov box");

    auto moovChildren = readBoxes(data, moov->offset + moov->header,
                                  moov->offset + moov->size, error);
    if (!error.empty()) return fail(error);
    const Mp4Box* trak = findBox(moovChildren, "trak");
    if (!trak) return fail("MP4 has no trak box");

    auto trakChildren = readBoxes(data, trak->offset + trak->header,
                                  trak->offset + trak->size, error);
    if (!error.empty()) return fail(error);
    const Mp4Box* mdia = findBox(trakChildren, "mdia");
    if (!mdia) return fail("MP4 has no mdia box");

    auto mdiaChildren = readBoxes(data, mdia->offset + mdia->header,
                                  mdia->offset + mdia->size, error);
    if (!error.empty()) return fail(error);
    const Mp4Box* minf = findBox(mdiaChildren, "minf");
    if (!minf) return fail("MP4 has no minf box");

    auto minfChildren = readBoxes(data, minf->offset + minf->header,
                                  minf->offset + minf->size, error);
    if (!error.empty()) return fail(error);
    const Mp4Box* stbl = findBox(minfChildren, "stbl");
    if (!stbl) return fail("MP4 has no stbl box");

    auto stblChildren = readBoxes(data, stbl->offset + stbl->header,
                                  stbl->offset + stbl->size, error);
    if (!error.empty()) return fail(error);
    const Mp4Box* stsd = findBox(stblChildren, "stsd");
    if (!stsd || stsd->size < 17) return fail("MP4 has no stsd box");

    auto entries = readBoxes(data, stsd->offset + stsd->header + 8,
                             stsd->offset + stsd->size, error);
    if (!error.empty()) return fail(error);
    const Mp4Box* av01 = findBox(entries, "av01");
    if (!av01 || av01->size < 86) return fail("MP4 has no AV1 sample entry");

    const uint8_t* entry = data + av01->offset;
    const uint32_t trackWidth = readBe16(entry + 32);
    const uint32_t trackHeight = readBe16(entry + 34);

    auto av01Children = readBoxes(data, av01->offset + 86,
                                  av01->offset + av01->size, error);
    if (!error.empty()) return fail(error);
    if (findBox(av01Children, "clap")) {
        ::munmap(mapping, size);
        ::close(fd);
        return true;
    }

    // `clap` applies to the decoded AV1 frame, so its aperture is the MP4
    // track size minus the padding measured by ffprobe.
    const uint32_t cropRight = decodedWidth > requestedWidth
        ? decodedWidth - requestedWidth : 0;
    const uint32_t cropBottom = decodedHeight > requestedHeight
        ? decodedHeight - requestedHeight : 0;
    if (cropRight == 0 && cropBottom == 0) {
        ::munmap(mapping, size);
        ::close(fd);
        return true;
    }
    if (decodedWidth < requestedWidth || decodedHeight < requestedHeight ||
        trackWidth <= cropRight || trackHeight <= cropBottom) {
        return fail("cannot crop decoded AV1 frame " + std::to_string(decodedWidth) + "x" +
                    std::to_string(decodedHeight) + " to " +
                    std::to_string(requestedWidth) + "x" +
                    std::to_string(requestedHeight));
    }
    const uint32_t apertureWidth = trackWidth - cropRight;
    const uint32_t apertureHeight = trackHeight - cropBottom;

    const std::array<Mp4Box const*, 7> chain = {
        moov, trak, mdia, minf, stbl, stsd, av01,
    };
    for (const Mp4Box* box : chain) {
        if (box->header != 8) return fail("64-bit MP4 box sizes are not supported");
    }

    constexpr size_t kClapSize = 40;
    const size_t insertAt = av01->offset + 86;

    std::array<uint8_t, kClapSize> clap{};
    writeBe32(clap.data(), kClapSize);
    std::memcpy(clap.data() + 4, "clap", 4);
    writeBe32(clap.data() + 8, apertureWidth);
    writeBe32(clap.data() + 12, 1);
    writeBe32(clap.data() + 16, apertureHeight);
    writeBe32(clap.data() + 20, 1);
    // movenc writes negative centred offsets for a right/bottom crop.
    writeBe32(clap.data() + 24, static_cast<uint32_t>(-static_cast<int32_t>(cropRight / 2)));
    writeBe32(clap.data() + 28, 1);
    writeBe32(clap.data() + 32, static_cast<uint32_t>(-static_cast<int32_t>(cropBottom / 2)));
    writeBe32(clap.data() + 36, 1);

    for (const Mp4Box* box : chain) {
        writeBe32(data + box->offset, static_cast<uint32_t>(box->size + kClapSize));
    }

    // With faststart, moov precedes mdat, so inserting the atom shifts every
    // sample offset past the insertion point.
    const Mp4Box* stco = findBox(stblChildren, "stco");
    if (stco && stco->header == 8 && stco->size >= 16) {
        const uint32_t count = readBe32(data + stco->offset + 12);
        for (uint32_t i = 0; i < count; ++i) {
            uint8_t* slot = data + stco->offset + 16 + i * 4;
            const uint32_t offset = readBe32(slot);
            if (offset > insertAt) writeBe32(slot, offset + kClapSize);
        }
    }
    const Mp4Box* co64 = findBox(stblChildren, "co64");
    if (co64 && co64->header == 8 && co64->size >= 16) {
        const uint32_t count = readBe32(data + co64->offset + 12);
        for (uint32_t i = 0; i < count; ++i) {
            uint8_t* slot = data + co64->offset + 16 + i * 8;
            const uint64_t offset = readBe64(slot);
            if (offset > insertAt) {
                const uint64_t shifted = offset + kClapSize;
                writeBe32(slot, static_cast<uint32_t>(shifted >> 32));
                writeBe32(slot + 4, static_cast<uint32_t>(shifted));
            }
        }
    }

    const size_t newSize = size + kClapSize;
    if (::ftruncate(fd, static_cast<off_t>(newSize)) < 0) {
        return fail(errorMessage("grow MP4 for crop atom"));
    }
    ::munmap(mapping, size);
    mapping = ::mmap(nullptr, newSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED) {
        error = errorMessage("remap MP4 for crop atom");
        ::close(fd);
        return false;
    }
    uint8_t* grown = static_cast<uint8_t*>(mapping);
    std::memmove(grown + insertAt + kClapSize, grown + insertAt, size - insertAt);
    std::memcpy(grown + insertAt, clap.data(), clap.size());
    ::msync(grown, newSize, MS_SYNC);
    ::munmap(grown, newSize);
    ::close(fd);

    changed = true;
    error.clear();
    return true;
}


enum class Outcome {
    Completed,
    AbortedByClient,
    StreamError,
    EncoderError,
    Canceled,
};

const char* outcomeName(Outcome outcome) {
    switch (outcome) {
        case Outcome::Completed: return "completed";
        case Outcome::AbortedByClient: return "aborted";
        case Outcome::StreamError: return "stream error";
        case Outcome::EncoderError: return "encoder error";
        case Outcome::Canceled: return "canceled";
    }
    return "unknown";
}

struct WatchdogArgs {
    std::atomic<int64_t>* lastActivityMs = nullptr;
    std::atomic<bool>* stop = nullptr;
    std::atomic<bool>* finalizing = nullptr;
    std::atomic<bool>* expired = nullptr;
    int seconds = 30;
    int videoClient = -1;
    int audioClient = -1;
};

struct Session {
    const Options& opt;
    std::string plannedOutput;
    std::string statusPath;
    int client = -1;
    int audioClient = -1;
    RamAttempt ram;
    SharedAudioState audioState;
    std::thread audioThread;
    std::thread watchdogThread;
    std::atomic<int64_t> lastActivityMs{0};
    std::atomic<bool> watchdogStop{false};
    std::atomic<bool> watchdogExpired{false};
    std::atomic<bool> finalizing{false};
    EncoderProcess encoder;
    uint64_t frameCount = 0;
    Outcome outcome = Outcome::StreamError;
    std::string reason;
    int ffmpegExit = -1;
    bool audioEnabled = false;

    explicit Session(const Options& o) : opt(o) {}
    ~Session() { cleanup(); }

    void touch() { lastActivityMs.store(nowMs(), std::memory_order_release); }

    void note(const std::string& level, const std::string& msg) { logLine(level.c_str(), msg); }

    void joinAudio() {
        audioState.stop.store(true, std::memory_order_release);
        if (audioClient >= 0) ::shutdown(audioClient, SHUT_RDWR);
        if (audioThread.joinable()) audioThread.join();
        if (audioClient >= 0) {
            ::close(audioClient);
            audioClient = -1;
        }
    }

    void stopWatchdog() {
        watchdogStop.store(true, std::memory_order_release);
        if (watchdogThread.joinable()) watchdogThread.join();
    }

    void cleanup() {
        stopWatchdog();
        if (encoder.child > 0 || encoder.videoWrite >= 0) {
            stopEncoder(encoder, true);
        }
        audioState.stop.store(true, std::memory_order_release);
        audioState.aborted.store(audioState.aborted.load(std::memory_order_acquire) ||
                                 outcome == Outcome::AbortedByClient ||
                                 outcome == Outcome::Canceled,
                                 std::memory_order_release);
        if (audioClient >= 0) ::shutdown(audioClient, SHUT_RDWR);
        if (audioThread.joinable()) audioThread.join();
        if (audioClient >= 0) {
            ::close(audioClient);
            audioClient = -1;
        }
        closeSharedPcm(audioState);
        clearRamAttempt(ram);
        if (client >= 0) {
            ::close(client);
            client = -1;
        }
    }

    void startWatchdog() {
        if (opt.watchdogSeconds <= 0) return;
        WatchdogArgs args;
        args.lastActivityMs = &lastActivityMs;
        args.stop = &watchdogStop;
        args.finalizing = &finalizing;
        args.expired = &watchdogExpired;
        args.seconds = opt.watchdogSeconds;
        args.videoClient = client;
        args.audioClient = audioClient;
        watchdogThread = std::thread([args] {
            const int64_t limit = static_cast<int64_t>(args.seconds) * 1000;
            while (!args.stop->load(std::memory_order_acquire)) {
                if (!args.finalizing->load(std::memory_order_acquire)) {
                    const int64_t last = args.lastActivityMs->load(std::memory_order_acquire);
                    if (last != 0 && nowMs() - last > limit) {
                        args.expired->store(true, std::memory_order_release);
                        if (args.videoClient >= 0) ::shutdown(args.videoClient, SHUT_RDWR);
                        if (args.audioClient >= 0) ::shutdown(args.audioClient, SHUT_RDWR);
                        return;
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
        });
    }

    int failAfterAck(const std::string& what, Outcome why, int exitCode) {
        outcome = why;
        reason = what;
        ffmpegExit = exitCode;
        if (outcome == Outcome::Canceled || outcome == Outcome::AbortedByClient) {
            note("info", "session ended: " + std::string(outcomeName(outcome)));
            return 0;
        }
        if (outcome == Outcome::EncoderError) {
            auto diagnosticPath = uniquePath(plannedOutput);
            std::string ignored;
            ensureParent(diagnosticPath, ignored);
            auto diagnosticLog = diagnosticPath + ".ffmpeg.log";
            std::string logCopyError;
            copyLogFile(ram.log, diagnosticLog, logCopyError);
            if (!reason.empty()) reason += "; see " + diagnosticLog;
            else reason = "see " + diagnosticLog;
            writeStatus(diagnosticPath + ".status.json", false, frameCount, ffmpegExit, reason);
            sendFinalStatus(client, false, frameCount, ffmpegExit, reason, diagnosticPath);
            return 1;
        }
        // Stream/setup failures are reported over the live socket only.
        sendFinalStatus(client, false, frameCount, ffmpegExit, reason, plannedOutput);
        return 1;
    }
};

int run(const Options& opt) {
    installSignalHandlers();
    const auto runStart = SteadyClock::now();
    Session session(opt);
    session.plannedOutput = uniquePath(opt.output);
    if (session.plannedOutput != opt.output) {
        logLine("info", "output already exists; using " + session.plannedOutput);
    }
    session.statusPath = session.plannedOutput + ".status.json";

    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(session.plannedOutput).parent_path(), ec);
    if (ec) {
        logLine("error", "cannot create output directory: " + ec.message());
        writeStatus(session.statusPath, false, 0, -1, "cannot create output directory");
        return 1;
    }

    ::signal(SIGPIPE, SIG_IGN);

    auto canceledBeforeAck = [&] {
        if (!g_cancelRequested) return false;
        logLine("info", "helper interrupted before recording started; no artifacts");
        return true;
    };

    int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) {
        logLine("error", errorMessage("socket"));
        writeStatus(session.statusPath, false, 0, -1, "socket failed");
        return 1;
    }
    int reuse = 1;
    ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(opt.port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        logLine("error", errorMessage("bind"));
        ::close(listener);
        writeStatus(session.statusPath, false, 0, -1, "bind failed");
        return 1;
    }
    if (::listen(listener, 1) < 0) {
        logLine("error", errorMessage("listen"));
        ::close(listener);
        writeStatus(session.statusPath, false, 0, -1, "listen failed");
        return 1;
    }

    logLine("info", "listening on 127.0.0.1:" + std::to_string(opt.port));
    if (!waitForClient(listener, 20)) {
        ::close(listener);
        if (canceledBeforeAck()) return 1;
        logLine("error", "no client connected within 20s");
        writeStatus(session.statusPath, false, 0, -1, "client timeout");
        return 1;
    }

    session.client = ::accept(listener, nullptr, nullptr);
    ::close(listener);
    if (session.client < 0) {
        if (canceledBeforeAck()) return 1;
        logLine("error", errorMessage("accept"));
        writeStatus(session.statusPath, false, 0, -1, "accept failed");
        return 1;
    }

    Handshake handshake{};
    if (!readExact(session.client, &handshake, sizeof(handshake)) ||
        handshake.magic != kMagic || handshake.version != kVersion ||
        handshake.token != opt.token || handshake.width == 0 || handshake.height == 0 ||
        handshake.width % 2 != 0 || handshake.height % 2 != 0 || handshake.fps == 0 ||
        handshake.codec != static_cast<uint32_t>(Codec::AV1) ||
        handshake.quality == 0 || handshake.quality > 51 ||
        handshake.asyncDepth == 0 || handshake.asyncDepth > 64 ||
        handshake.bDepth == 0 || handshake.bDepth > 4 ||
        handshake.gop == 0 || handshake.gop > 10000 ||
        handshake.tileColumns > 4 || handshake.tileRows > 4 ||
        (handshake.tileColumns == 0) != (handshake.tileRows == 0) ||
        handshake.tileGroups == 0 || handshake.tileGroups > 16 ||
        (handshake.audioSampleRate == 0
             ? handshake.audioChannels != 0
             : handshake.audioSampleRate < 8000 || handshake.audioSampleRate > 192000 ||
                   handshake.audioChannels == 0 || handshake.audioChannels > 8)) {
        if (canceledBeforeAck()) return 1;
        logLine("error", "invalid or unsupported handshake");
        sendAck(session.client, kAckRejected, {});
        writeStatus(session.statusPath, false, 0, -1, "invalid handshake");
        return 1;
    }

    uint32_t pathLength = 0;
    if (!readExact(session.client, &pathLength, sizeof(pathLength)) || pathLength == 0 || pathLength > 4096) {
        if (canceledBeforeAck()) return 1;
        logLine("error", "invalid output path length");
        sendAck(session.client, kAckRejected, {});
        writeStatus(session.statusPath, false, 0, -1, "invalid path");
        return 1;
    }
    std::string clientPath(pathLength, '\0');
    if (!readExact(session.client, clientPath.data(), pathLength)) {
        if (canceledBeforeAck()) return 1;
        logLine("error", "failed to read output path");
        sendAck(session.client, kAckRejected, {});
        writeStatus(session.statusPath, false, 0, -1, "invalid path");
        return 1;
    }
    if (clientPath != opt.output) {
        logLine("warn", "client output path differs from argv; using argv path");
    }

    session.audioEnabled = handshake.audioSampleRate != 0;
    std::string ramError;
    if (!makeRamAttempt(session.ram, session.audioEnabled, ramError)) {
        if (canceledBeforeAck()) return 1;
        logLine("error", "RAM buffer failed: " + ramError);
        sendAck(session.client, kAckRejected, {});
        writeStatus(session.statusPath, false, 0, -1, "RAM buffer failed: " + ramError);
        return 1;
    }
    if (session.audioEnabled && !openSharedPcm(session.ram.audio, session.audioState, ramError)) {
        if (canceledBeforeAck()) return 1;
        logLine("error", "RAM audio buffer failed: " + ramError);
        sendAck(session.client, kAckRejected, {});
        writeStatus(session.statusPath, false, 0, -1, "RAM audio buffer failed: " + ramError);
        return 1;
    }
    logLine("info", "buffering " + std::string(session.audioEnabled ? "video and audio" : "video") +
                        " in RAM at " + session.ram.video);

    if (!sendAck(session.client, kAckAccepted, session.plannedOutput)) {
        if (canceledBeforeAck()) return 1;
        logLine("error", "failed to send ack");
        writeStatus(session.statusPath, false, 0, -1, "ack failed");
        return 1;
    }
    if (opt.watchdogSeconds > 0) {
        setReceiveTimeout(session.client, opt.watchdogSeconds + 1);
    }
    session.touch();

    if (session.audioEnabled) {
        int audioListener = ::socket(AF_INET, SOCK_STREAM, 0);
        if (audioListener >= 0) {
            int audioReuse = 1;
            ::setsockopt(audioListener, SOL_SOCKET, SO_REUSEADDR, &audioReuse, sizeof(audioReuse));
            sockaddr_in audioAddr{};
            audioAddr.sin_family = AF_INET;
            audioAddr.sin_port = htons(opt.audioPort);
            audioAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            if (::bind(audioListener, reinterpret_cast<sockaddr*>(&audioAddr), sizeof(audioAddr)) < 0 ||
                ::listen(audioListener, 1) < 0) {
                logLine("error", "audio listener failed: " + std::string(std::strerror(errno)));
                ::close(audioListener);
                audioListener = -1;
            }
        }
        const AudioWaitResult audioWait = audioListener < 0
            ? AudioWaitResult::Error
            : waitForAudioClient(audioListener, session.client, 20);
        if (audioWait == AudioWaitResult::Canceled) {
            logLine("info", "recording aborted before PCM client connected; discarding footage");
            if (audioListener >= 0) ::close(audioListener);
            return 0;
        }
        if (audioWait != AudioWaitResult::Ready) {
            const char* reason = audioWait == AudioWaitResult::Timeout
                ? "no audio client connected within 20s"
                : "audio listener failed";
            logLine("error", reason);
            if (audioListener >= 0) ::close(audioListener);
            return session.failAfterAck(reason, Outcome::StreamError, -1);
        }
        session.audioClient = ::accept(audioListener, nullptr, nullptr);
        ::close(audioListener);
        if (session.audioClient < 0) {
            logLine("error", errorMessage("accept audio client"));
            return session.failAfterAck("audio accept failed", Outcome::StreamError, -1);
        }
        if (opt.watchdogSeconds > 0) {
            setReceiveTimeout(session.audioClient, opt.watchdogSeconds + 1);
        }
        session.touch();
        const std::string audioAckPath = session.plannedOutput;
        session.audioThread = std::thread([&session, handshake, audioAckPath] {
            audioReader(session.audioClient, session.client, handshake, audioAckPath,
                        session.audioState, session.lastActivityMs);
        });
        logLine("info", "accepted PCM client on 127.0.0.1:" + std::to_string(opt.audioPort));
    }

    session.startWatchdog();

    const uint32_t videoType = static_cast<uint32_t>(MessageType::Video);
    const std::string audioInfo = session.audioEnabled
        ? std::to_string(handshake.audioSampleRate) + " Hz/" +
              std::to_string(handshake.audioChannels) + " ch f32le -> 32-bit FLAC"
        : "disabled";
    const std::string tiles = usesTiles(handshake)
        ? std::to_string(handshake.tileColumns) + "x" + std::to_string(handshake.tileRows)
        : "auto";
    logLine("info", "streaming " + std::to_string(handshake.width) + "x" +
                        std::to_string(handshake.height) + "@" + std::to_string(handshake.fps) +
                        " as av1_vaapi (CQP " + std::to_string(handshake.quality) +
                        ", async_depth " + std::to_string(handshake.asyncDepth) +
                        ", b_depth " + std::to_string(handshake.bDepth) +
                        ", gop " + std::to_string(handshake.gop) +
                        ", tiles " + tiles + ", audio " + audioInfo + ")");

    if (!startEncoder(opt, handshake, session.ram.video, session.ram.log, session.encoder)) {
        return session.failAfterAck("could not start ffmpeg", Outcome::EncoderError, -1);
    }

    const size_t expected = static_cast<size_t>(handshake.width) * handshake.height * 4u;
    std::vector<uint8_t> frame(expected);
    bool sawFinal = false;
    FinishRequest finish{};
    double firstFrameMs = -1.0;
    const auto receiveStart = SteadyClock::now();

    auto failStream = [&](const std::string& msg) {
        session.outcome = Outcome::StreamError;
        session.reason = msg;
    };
    auto failEncoder = [&](const std::string& msg) {
        session.outcome = Outcome::EncoderError;
        session.reason = msg;
    };

    for (;;) {
        if (g_cancelRequested) {
            session.outcome = Outcome::Canceled;
            session.reason = "helper interrupted";
            break;
        }
        if (session.watchdogExpired.load(std::memory_order_acquire)) {
            failStream("watchdog timeout: client stopped sending data");
            break;
        }
        FrameHeader header{};
        if (!readExact(session.client, &header, sizeof(header))) {
            if (g_cancelRequested) session.outcome = Outcome::Canceled;
            else if (session.watchdogExpired.load(std::memory_order_acquire))
                failStream("watchdog timeout: client stopped sending data");
            else if (session.audioState.aborted.load(std::memory_order_acquire))
                session.outcome = Outcome::AbortedByClient;
            else failStream("video stream closed before an explicit FINAL");
            break;
        }
        session.touch();

        const bool zeroControl = header.size == 0 && header.type == videoType;
        if (header.type == videoType && header.index == kResetFrameIndex &&
            header.size == sizeof(uint32_t)) {
            uint32_t generation = 0;
            if (!readExact(session.client, &generation, sizeof(generation))) {
                failStream("truncated discard generation");
                break;
            }
            logLine("info", "discarding attempt after " + std::to_string(session.frameCount) + " frames");
            session.audioState.paused.store(true, std::memory_order_release);
            stopEncoder(session.encoder, true);
            closeSharedPcm(session.audioState);
            clearRamAttempt(session.ram);

            if (opt.testFailRestart) {
                logLine("error", "test-fail-restart: simulating restart failure");
                sendAck(session.client, kAckRejected, {});
                session.outcome = Outcome::EncoderError;
                session.reason = "simulated restart failure";
                break;
            }

            std::string restartError;
            if (!makeRamAttempt(session.ram, session.audioEnabled, restartError)) {
                logLine("error", "failed to allocate RAM buffer after discard: " + restartError);
                sendAck(session.client, kAckRejected, {});
                session.outcome = Outcome::EncoderError;
                session.reason = "failed to allocate RAM buffer after discard: " + restartError;
                break;
            }
            if (session.audioEnabled && !openSharedPcm(session.ram.audio, session.audioState, restartError)) {
                logLine("error", "failed to reset RAM audio buffer: " + restartError);
                sendAck(session.client, kAckRejected, {});
                session.outcome = Outcome::EncoderError;
                session.reason = "failed to reset RAM audio buffer: " + restartError;
                break;
            }
            if (session.audioEnabled) {
                resetPcmBuffer(session.audioState, generation);
                session.audioState.paused.store(false, std::memory_order_release);
            }

            session.plannedOutput = uniquePath(opt.output);
            if (session.plannedOutput != opt.output) {
                logLine("info", "next output will be " + session.plannedOutput);
            }
            session.frameCount = 0;
            session.outcome = Outcome::StreamError;
            session.reason.clear();

            if (!startEncoder(opt, handshake, session.ram.video, session.ram.log, session.encoder)) {
                logLine("error", "failed to restart ffmpeg after discard");
                sendAck(session.client, kAckRejected, {});
                session.outcome = Outcome::EncoderError;
                session.reason = "failed to restart ffmpeg after discard";
                break;
            }
            if (!sendAck(session.client, kAckAccepted, session.plannedOutput)) {
                logLine("error", "failed to send discard ack");
                stopEncoder(session.encoder, true);
                session.outcome = Outcome::StreamError;
                session.reason = "failed to send discard ack";
                break;
            }
            session.touch();
            continue;
        }

        if (zeroControl && header.index == kAbortFrameIndex) {
            logLine("info", "recording aborted; discarding buffered footage");
            session.outcome = Outcome::AbortedByClient;
            session.audioState.aborted.store(true, std::memory_order_release);
            session.audioState.stop.store(true, std::memory_order_release);
            if (session.audioClient >= 0) ::shutdown(session.audioClient, SHUT_RDWR);
            break;
        }

        if (header.type == videoType && header.index == kFinalFrameIndex &&
            header.size == sizeof(FinishRequest)) {
            if (!readExact(session.client, &finish, sizeof(finish))) {
                failStream("truncated FINAL request");
                break;
            }
            sawFinal = true;
            session.outcome = Outcome::Completed;
            session.touch();
            break;
        }
        if (zeroControl && header.index == kFinalFrameIndex) {
            failStream("FINAL missing v9 frame/sample counts");
            break;
        }
        if (header.size == 0 || header.type != videoType) {
            failStream("unexpected control message on the video stream");
            break;
        }

        if (header.size != expected || header.index != session.frameCount) {
            failStream("unexpected video frame message (size " +
                       std::to_string(header.size) + ", index " +
                       std::to_string(header.index) + ", expected " +
                       std::to_string(session.frameCount) + ")");
            break;
        }
        if (!readExact(session.client, frame.data(), expected)) {
            failStream("truncated frame payload");
            break;
        }
        if (handshake.flags & FrameFlags::FlipVertical) {
            flipVertical(frame.data(), handshake.width, handshake.height);
        }
        if (!writeAll(session.encoder.videoWrite, frame.data(), frame.size())) {
            failEncoder("ffmpeg closed its video input early");
            break;
        }
        if (session.frameCount == 0) firstFrameMs = elapsedMs(runStart);
        ++session.frameCount;
        session.touch();
    }

    const auto receiveEnd = SteadyClock::now();
    session.finalizing.store(true, std::memory_order_release);
    const bool graceful = session.outcome == Outcome::Completed;
    if (!graceful) {
        // Every failure path discards: never give ffmpeg a chance to finalize
        // and never wait forever for an audio stream that already failed.
        session.audioState.stop.store(true, std::memory_order_release);
        if (session.audioClient >= 0) ::shutdown(session.audioClient, SHUT_RDWR);
    }
    session.ffmpegExit = stopEncoder(session.encoder, !graceful);
    const auto encoderDone = SteadyClock::now();

    if (session.audioThread.joinable()) session.audioThread.join();
    if (session.audioClient >= 0) {
        ::close(session.audioClient);
        session.audioClient = -1;
    }
    const auto audioDone = SteadyClock::now();
    closeSharedPcm(session.audioState);
    {
        std::lock_guard<std::mutex> lock(session.audioState.mutex);
        logLine("info", "PCM buffered: " + std::to_string(session.audioState.writtenSamples) +
                            " samples, stale " + std::to_string(session.audioState.staleSamples) +
                            ", gap " + std::to_string(session.audioState.gapSamples));
    }

    const bool audioAborted = session.audioState.aborted.load(std::memory_order_acquire);
    if (audioAborted && session.outcome != Outcome::Canceled) {
        session.outcome = Outcome::AbortedByClient;
    }

    if (session.outcome != Outcome::AbortedByClient && session.outcome != Outcome::Canceled) {
        if (session.watchdogExpired.load(std::memory_order_acquire)) {
            session.outcome = Outcome::StreamError;
            if (session.reason.empty()) session.reason = "watchdog timeout: client stopped sending data";
        }
        if (g_cancelRequested) {
            session.outcome = Outcome::Canceled;
            session.reason = "helper interrupted";
        }
        if (session.audioState.failed.load(std::memory_order_acquire)) {
            session.outcome = Outcome::StreamError;
            if (session.reason.empty()) session.reason = "audio stream transfer failed";
        }
        if (session.ffmpegExit != 0) {
            if (session.outcome == Outcome::StreamError && session.reason.empty()) {
                session.outcome = Outcome::EncoderError;
            } else if (session.outcome != Outcome::StreamError) {
                session.outcome = Outcome::EncoderError;
            }
            if (session.reason.empty()) {
                session.reason = "ffmpeg exited with code " + std::to_string(session.ffmpegExit);
            } else {
                session.reason += "; ffmpeg exited with code " + std::to_string(session.ffmpegExit);
            }
        }
        if (session.outcome != Outcome::StreamError && session.outcome != Outcome::EncoderError) {
            if (!sawFinal) {
                session.outcome = Outcome::StreamError;
                if (session.reason.empty()) session.reason = "video stream closed before an explicit FINAL";
            } else if (finish.frames != session.frameCount) {
                session.outcome = Outcome::StreamError;
                session.reason = "FINAL frame count mismatch: expected " +
                                 std::to_string(finish.frames) + " got " +
                                 std::to_string(session.frameCount);
            } else if (session.audioEnabled) {
                bool sawAudioFinal = session.audioState.sawFinal.load(std::memory_order_acquire);
                uint64_t audioFinalSamples = session.audioState.finalSampleIndex.load(std::memory_order_acquire);
                const uint64_t receivedSamples =
                    session.audioState.expectedSample.load(std::memory_order_acquire);
                if (!sawAudioFinal) {
                    session.outcome = Outcome::StreamError;
                    session.reason = "audio stream missing FINAL marker";
                } else if (audioFinalSamples != finish.audioSamples) {
                    session.outcome = Outcome::StreamError;
                    session.reason = "FINAL audio sample mismatch: video FINAL expected " +
                                     std::to_string(finish.audioSamples) +
                                     " audio FINAL reported " + std::to_string(audioFinalSamples);
                } else if (receivedSamples != finish.audioSamples) {
                    session.outcome = Outcome::StreamError;
                    session.reason = "FINAL audio sample mismatch: expected " +
                                     std::to_string(finish.audioSamples) + " received " +
                                     std::to_string(receivedSamples);
                }
            } else if (finish.audioSamples != 0) {
                session.outcome = Outcome::StreamError;
                session.reason = "FINAL audio sample mismatch: audio disabled but FINAL expected " +
                                 std::to_string(finish.audioSamples);
            }
        }
    }

    bool ok = session.outcome != Outcome::AbortedByClient &&
              session.outcome != Outcome::Canceled &&
              session.outcome != Outcome::StreamError &&
              session.outcome != Outcome::EncoderError &&
              sawFinal && session.ffmpegExit == 0;

    const auto cropStart = SteadyClock::now();
    if (ok) {
        uint32_t decodedWidth = 0;
        uint32_t decodedHeight = 0;
        std::string probeError;
        if (!probeDecodedSize(opt, session.ram.video, decodedWidth, decodedHeight, probeError)) {
            logLine("warn", "could not probe decoded AV1 size: " + probeError);
        } else {
            bool cropped = false;
            std::string cropError;
            if (!normalizeAv1Crop(session.ram.video, handshake.width, handshake.height,
                                  decodedWidth, decodedHeight, cropped, cropError)) {
                logLine("warn", "could not normalize AV1 crop: " + cropError);
            } else if (cropped) {
                logLine("info", "cropped padded AV1 frame from " +
                                    std::to_string(decodedWidth) + "x" +
                                    std::to_string(decodedHeight) + " to " +
                                    std::to_string(handshake.width) + "x" +
                                    std::to_string(handshake.height));
            }
        }
    }
    const auto cropEnd = SteadyClock::now();

    const auto muxStart = SteadyClock::now();
    if (ok && session.audioEnabled) {
        std::string muxError;
        int muxExit = muxAudio(opt, handshake, session.ram.video, session.ram.audio,
                               session.ram.mixed, session.ram.log, muxError);
        if (muxExit != 0) {
            ok = false;
            session.outcome = Outcome::EncoderError;
            session.reason = muxError.empty()
                ? "audio mux exited with code " + std::to_string(muxExit)
                : muxError + "; audio mux exited with code " + std::to_string(muxExit);
        } else {
            logLine("info", "muxed PCM into RAM file " + session.ram.mixed);
        }
    }
    const auto muxEnd = SteadyClock::now();

    std::string finalPath;
    const auto publishStart = SteadyClock::now();
    if (ok) {
        const std::string& source = session.audioEnabled ? session.ram.mixed : session.ram.video;
        std::string publishError;
        if (!publishVideo(source, session.plannedOutput, finalPath, publishError)) {
            ok = false;
            session.outcome = Outcome::EncoderError;
            session.reason = publishError;
            finalPath = uniquePath(session.plannedOutput);
        }
    } else {
        finalPath = uniquePath(session.plannedOutput);
    }
    const auto publishEnd = SteadyClock::now();

    // Diagnostics are written only for encoder/publish failures. Stream
    // failures (EOF, watchdog, count mismatch) and explicit aborts leave no
    // MP4, status, or log artifacts.
    const bool diagnosticsAllowed = ok || session.outcome == Outcome::EncoderError;
    std::string finalLogPath;
    std::string logCopyError;
    const auto logCopyStart = SteadyClock::now();
    if (diagnosticsAllowed) {
        std::string ignored;
        ensureParent(finalPath, ignored);
        finalLogPath = finalPath + ".ffmpeg.log";
        if (!copyLogFile(session.ram.log, finalLogPath, logCopyError) && session.reason.empty()) {
            session.reason = logCopyError;
        } else if (!session.reason.empty()) {
            session.reason += "; see " + finalLogPath;
        } else if (session.outcome == Outcome::EncoderError) {
            session.reason = "see " + finalLogPath;
        }
    }
    const auto logCopyEnd = SteadyClock::now();

    if (opt.debugTiming) {
        logLine("info",
                "timing: startup=" + formatMs(spanMs(runStart, receiveStart)) +
                " ms first_frame=" +
                formatMs(firstFrameMs >= 0.0 ? firstFrameMs : -1.0) +
                " ms receive=" + formatMs(spanMs(receiveStart, receiveEnd)) +
                " ms stop_encoder=" + formatMs(spanMs(receiveEnd, encoderDone)) +
                " ms audio_join=" + formatMs(spanMs(encoderDone, audioDone)) +
                " ms crop=" + formatMs(spanMs(cropStart, cropEnd)) +
                " ms mux=" + formatMs(spanMs(muxStart, muxEnd)) +
                " ms publish=" + formatMs(spanMs(publishStart, publishEnd)) +
                " ms log_copy=" + formatMs(spanMs(logCopyStart, logCopyEnd)) +
                " ms finalize=" + formatMs(spanMs(receiveEnd, publishEnd)) +
                " ms total=" + formatMs(elapsedMs(runStart)) + " ms");
    }

    logLine(ok ? "info" : "error",
            "finished frames=" + std::to_string(session.frameCount) +
            " ffmpeg_exit=" + std::to_string(session.ffmpegExit) +
            " outcome=" + outcomeName(session.outcome) +
            (session.reason.empty() ? std::string() : " reason=" + session.reason) +
            " stored=" + (ok ? finalPath : "none"));

    if (ok) {
        writeStatus(finalPath + ".status.json", true, session.frameCount, session.ffmpegExit, session.reason);
        sendFinalStatus(session.client, true, session.frameCount, session.ffmpegExit, session.reason, finalPath);
        return 0;
    }

    if (session.outcome == Outcome::AbortedByClient || session.outcome == Outcome::Canceled) {
        // Explicit abort/cancel: no artifacts.
        return 0;
    }

    if (session.outcome == Outcome::EncoderError) {
        writeStatus(finalPath + ".status.json", false, session.frameCount,
                    session.ffmpegExit, session.reason);
        sendFinalStatus(session.client, false, session.frameCount, session.ffmpegExit,
                        session.reason, finalPath);
        return 1;
    }

    // Stream failure: report over the live socket only, never via artifacts.
    sendFinalStatus(session.client, false, session.frameCount, session.ffmpegExit,
                    session.reason, session.plannedOutput);
    return 1;
}

} // namespace

int main(int argc, char** argv) {
    Options opt;
    if (!parseArgs(argc, argv, opt)) {
        std::fprintf(stderr, "invalid arguments; try --help\n");
        return 2;
    }
    openSessionLog(opt.log);
    return run(opt);
}
