#pragma once

#include <string>

#ifndef VAAPI_PLAYTEST
// The harness is compiled out of normal installs. Keep the header harmless so
// accidental includes cannot introduce a runtime path.
namespace vaapi_recorder::playtest {
inline void onModLoaded() {}
inline void onGameLoaded() {}
inline void onPlayLayerEntered() {}
inline void onCapturedFrame() {}
inline void onGameUpdate(float) {}
inline void onLevelComplete() {}
inline void onPlayerDeath() {}
inline void onRespawn(bool) {}
inline void onQuit() {}
inline void onRecordingStarted() {}
inline void onRecordingComplete(bool, std::string const&, std::string const&) {}
inline void onRecorderError(std::string const&) {}
} // namespace vaapi_recorder::playtest
#else

namespace vaapi_recorder::playtest {

void onModLoaded();
void onGameLoaded();
void onPlayLayerEntered();
void onCapturedFrame();
void onGameUpdate(float dt);
void onLevelComplete();
void onPlayerDeath();
void onRespawn(bool discarded);
void onQuit();
void onRecordingStarted();
void onRecordingComplete(bool ok, std::string const& message, std::string const& path);
void onRecorderError(std::string const& error);

} // namespace vaapi_recorder::playtest

#endif
