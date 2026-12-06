#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "recorder.hpp"

class GJGameLevel;

namespace vaapi_recorder {

/// Optional per-session overrides. Any unset field falls back to the user's
/// saved mod setting so the normal keybind/REC paths behave exactly as before.
struct SessionOverrides {
    std::optional<uint32_t> fps;
    std::optional<uint32_t> quality;
    std::optional<uint32_t> asyncDepth;
    std::optional<uint32_t> bDepth;
    std::optional<double> keyframeSeconds;
    std::optional<uint32_t> gop;
    std::optional<std::string> tileLayout;
    std::optional<uint32_t> queueDepth;
    std::optional<bool> audioEnabled;
    std::optional<bool> debugTiming;
    std::optional<bool> usePbo;
    std::optional<double> endscreenSeconds;
    std::optional<bool> autoStopOnMusic;
    std::optional<bool> forceTps;
    std::optional<bool> hidePreview;
    std::optional<uint16_t> port;
    std::optional<std::string> helperPath;
    std::optional<std::string> ffmpegPath;
    std::optional<std::string> device;
    std::optional<std::string> sessionLog;
    /// Full Unix path. When set it wins over outputDirectory.
    std::optional<std::string> output;
    std::optional<std::string> outputDirectory;
};

/// Build an immutable recorder snapshot for the given level. Must be called on
/// the main thread (Mod settings / framebuffer size are read here).
RecorderSettings buildRecorderSettings(
    GJGameLevel* level, SessionOverrides const& overrides = {}
);

/// Start the recorder from an already-built snapshot. Resets per-session
/// capture timing first. `error` is filled when the start is rejected.
bool startRecordingWithSettings(RecorderSettings const& settings, std::string& error);

/// Convenience wrapper used by the normal REC button / keybind path.
bool startRecordingWithOverrides(SessionOverrides const& overrides, std::string& error);

/// Reset the frame/timing counters without touching the recorder state.
void resetCaptureState();

/// Stop or abort the active recording. Mirrors the in-game keybind behaviour.
void stopRecordingForPlaytest(bool discard);

} // namespace vaapi_recorder
