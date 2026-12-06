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
inline void onRecordButtonProbe(float, float, float, float, float, float) {}
inline void onLevelInfoControlProbe(int, float, float, float, float) {}
inline void onNotification(std::string const&, std::string const&) {}
inline bool consumeAutoRecordButtonRequest() { return false; }
inline bool ownsRecordButtonStart() { return false; }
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
void onRecordButtonProbe(float x, float y, float width, float height, float screenWidth, float screenHeight);
void onLevelInfoControlProbe(int tag, float left, float bottom, float right, float top);
void onNotification(std::string const& text, std::string const& icon);
bool consumeAutoRecordButtonRequest();
bool ownsRecordButtonStart();

} // namespace vaapi_recorder::playtest

#endif
