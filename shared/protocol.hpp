#pragma once

#include <cstdint>

namespace vaapi_recorder::protocol {

constexpr uint32_t kMagic = 0x57415231;        // "WAR1"
constexpr uint32_t kVersion = 9;               // FINAL carries expected frame/sample counts
constexpr uint8_t kAckAccepted = 1;
constexpr uint8_t kAckRejected = 0;
constexpr uint32_t kFinalFrameIndex = 0xFFFFFFFFu;
constexpr uint32_t kResetFrameIndex = 0xFFFFFFFEu; // discard attempt, keep session
constexpr uint32_t kAbortFrameIndex = 0xFFFFFFFDu; // discard everything, end session
constexpr uint32_t kStatusMagic = 0x57415354;  // "WAST"

// AV1 is the only encoder exposed by the mod. Keeping the numeric value from
// earlier versions avoids changing meaning if an old log mentions codec 2.
enum class Codec : uint32_t {
    AV1 = 2,
};

enum FrameFlags : uint32_t {
    None = 0,
    FlipVertical = 1u << 0,
};

// Video and audio use separate TCP streams so a slow ffmpeg pipe can never
// starve PCM delivery. Zero-size video messages with the special indices below
// remain the discard/final controls.
enum class MessageType : uint32_t {
    Video = 0,
};

enum class AudioMessageType : uint32_t {
    Pcm = 0,    // interleaved IEEE float32 little-endian PCM
    Reset = 1,  // discard buffered PCM and start a new attempt generation
    Final = 2,  // audio stream drained; helper may mux once video is done
    Abort = 3,  // discard the whole session
};

#pragma pack(push, 1)
struct Handshake {
    uint32_t magic = kMagic;
    uint32_t version = kVersion;
    uint64_t token = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 0;
    uint32_t codec = static_cast<uint32_t>(Codec::AV1);
    uint32_t quality = 20;        // -global_quality (CQP), 1-51
    uint32_t asyncDepth = 4;      // -async_depth, 1-64
    uint32_t bDepth = 1;          // -b_depth, 1-4
    uint32_t gop = 120;           // -g, derived from output FPS + keyframe seconds
    uint32_t tileColumns = 0;     // -tiles columns; 0 = auto
    uint32_t tileRows = 0;        // -tiles rows; 0 = auto
    uint32_t tileGroups = 1;      // -tile_groups, used only when tiles are set
    uint32_t flags = FrameFlags::None;
    uint32_t audioSampleRate = 0; // 0 disables audio; otherwise PCM sample rate
    uint32_t audioChannels = 0;   // 2 when audio is enabled
};
static_assert(sizeof(Handshake) == 72, "Handshake must be exactly 72 bytes");

struct FrameHeader {
    uint32_t size = 0;
    uint32_t index = 0;
    uint32_t type = static_cast<uint32_t>(MessageType::Video);
};
static_assert(sizeof(FrameHeader) == 12, "FrameHeader must be exactly 12 bytes");

// v9: the FINAL video control carries the expected video frame count and the
// expected audio sample count. The helper publishes only when both match what
// it actually received/buffered; socket EOF or a mismatch is never a commit.
struct FinishRequest {
    uint32_t frames = 0;
    uint64_t audioSamples = 0;
};
static_assert(sizeof(FinishRequest) == 12, "FinishRequest must be exactly 12 bytes");

// Sent on the dedicated audio connection after the video handshake. The helper
// validates it against the video stream's audio settings before accepting PCM.
struct AudioHandshake {
    uint32_t magic = kMagic;
    uint32_t version = kVersion;
    uint64_t token = 0;
    uint32_t sampleRate = 0;
    uint32_t channels = 0;
};
static_assert(sizeof(AudioHandshake) == 24, "AudioHandshake must be exactly 24 bytes");

// Audio samples are numbered from the start of the current attempt; the number
// is the sample clock, so video never paces or edits PCM.
struct AudioHeader {
    uint32_t size = 0;
    uint32_t type = static_cast<uint32_t>(AudioMessageType::Pcm);
    uint32_t generation = 0;
    uint64_t sampleIndex = 0;
};
static_assert(sizeof(AudioHeader) == 20, "AudioHeader must be exactly 20 bytes");

// Sent immediately after the output path. The helper may have renamed the
// file (e.g. _2 suffix), so the mod needs the final path back.
struct Ack {
    uint8_t accepted = kAckRejected;
    uint8_t reserved[3] = {};
    uint32_t pathLength = 0;
    char path[1024] = {};
};
static_assert(sizeof(Ack) == 1032, "Ack layout changed");

// Sent after a zero-size frame with kFinalFrameIndex, once ffmpeg has exited.
// The path is the file actually written to storage; it may differ from the
// handshake ack if a conflicting file appeared while recording was in RAM.
struct FinalStatus {
    uint32_t magic = kStatusMagic;
    uint8_t ok = 0;
    uint8_t reserved[3] = {};
    uint32_t frames = 0;
    int32_t ffmpegExit = 0;
    uint32_t reasonLength = 0;
    char reason[256] = {};
    uint32_t pathLength = 0;
    char path[1024] = {};
};
static_assert(sizeof(FinalStatus) == 1304, "FinalStatus layout changed");
#pragma pack(pop)

inline const char* codecName(uint32_t codec) {
    return codec == static_cast<uint32_t>(Codec::AV1) ? "av1_vaapi" : "";
}

inline bool usesTiles(const Handshake& handshake) {
    return handshake.tileColumns > 0 && handshake.tileRows > 0;
}

} // namespace vaapi_recorder::protocol
