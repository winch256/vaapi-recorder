#pragma once

#include <cstdint>
#include <string>

#include "../../shared/protocol.hpp"

namespace vaapi_recorder {

struct LaunchInfo {
    std::string helperPath;
    /// Optional installer-managed helper. Used when the primary helper cannot
    /// be made executable in the sandbox.
    std::string helperFallbackPath;
    std::string ffmpegPath;
    std::string device;
    std::string output;
    std::string sessionLog;
    uint16_t port = 0;
    uint16_t audioPort = 0;
    uint64_t token = 0;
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
    bool debugTiming = false;
};

/// Launches the native Linux helper from the Windows mod through Wine's
/// `start /unix`. A generated /tmp bootstrap script carries all arguments so
/// paths with spaces and shell metacharacters work; the command line itself
/// stays space-free.
bool spawnHelper(LaunchInfo const& info, std::string& error);

} // namespace vaapi_recorder
