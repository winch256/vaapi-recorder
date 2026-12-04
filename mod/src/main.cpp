#include <Geode/Geode.hpp>

#include <Geode/loader/GameEvent.hpp>
#include <Geode/loader/Mod.hpp>
#include <Geode/loader/SettingV3.hpp>
#include <Geode/binding/ButtonSprite.hpp>
#include <Geode/binding/CCMenuItemSpriteExtra.hpp>
#include <Geode/binding/FMODAudioEngine.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/LevelInfoLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/ShaderLayer.hpp>
#include <Geode/ui/Notification.hpp>
#include <Geode/utils/general.hpp>

#include <Geode/cocos/platform/CCEGLView.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <random>
#include <string>
#include <utility>

#include "recorder.hpp"
#include "../../shared/protocol.hpp"

using namespace geode::prelude;
using namespace vaapi_recorder;

namespace {

void notify(std::string const& text, geode::NotificationIcon icon) {
    geode::queueInMainThread([text, icon] {
        geode::Notification::create(text, icon, 3.f)->show();
    });
}

int64_t intSetting(char const* key) {
    return Mod::get()->getSettingValue<int64_t>(key);
}

std::string stringSetting(char const* key) {
    return Mod::get()->getSettingValue<std::string>(key);
}

double doubleSetting(char const* key) {
    return Mod::get()->getSettingValue<double>(key);
}

bool boolSetting(char const* key) {
    return Mod::get()->getSettingValue<bool>(key);
}

std::pair<uint32_t, uint32_t> tileLayout(std::string const& value) {
    if (value == "2x1") return {2, 1};
    if (value == "2x2") return {2, 2};
    if (value == "4x2") return {4, 2};
    return {0, 0}; // Auto: omit -tiles entirely
}

std::string baseName(std::string const& path) {
    auto slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string sanitizeLevelName(std::string value) {
    for (char& c : value) {
        if (std::isalnum(static_cast<unsigned char>(c))) continue;
        c = '_';
    }
    // Collapse repeated underscores to keep filenames tidy.
    std::string result;
    for (char c : value) {
        if (c == '_' && !result.empty() && result.back() == '_') continue;
        result.push_back(c);
    }
    if (result.empty()) result = "level";
    return result;
}

uint32_t evenDimension(float value) {
    auto rounded = std::clamp<int64_t>(std::lround(value), 2, 4096);
    // NV12 needs even dimensions. Wine can report 1081 for a 1080-pixel
    // window; rounding that up produced a 1920x1082 recording. Round down so
    // the captured region matches the window the player actually sees.
    if (rounded % 2 != 0) --rounded;
    return static_cast<uint32_t>(rounded);
}

bool g_levelDone = false;
bool g_popupShown = false;
bool g_capturing = false;
bool g_pendingRecord = false;
bool g_diedWhileRecording = false;
bool g_waitingForMusic = false;
bool g_musicQueryWarned = false;
constexpr int kRecordMenuTag = 0x52454331; // "RECP"
float g_totalTime = 0.f;
float g_afterEndTimer = 0.f;
float g_extraTime = 0.f;
float g_lastFrameTime = 0.f;
// Remaining real time to burn when force-tps is active. A double avoids
// drift across thousands of 1/240 s substeps.
double g_tpsAccumulator = 0.0;
constexpr float kForcedTick = 1.f / 240.f;
constexpr int kMaxForcedTicksPerFrame = 32;

bool isBackgroundMusicPlaying() {
    auto* engine = FMODAudioEngine::sharedEngine();
    if (!engine || !engine->m_backgroundMusicChannel) {
        if (!g_musicQueryWarned) {
            g_musicQueryWarned = true;
            log::warn("Music-end stop: background music channel unavailable; using the fixed delay");
        }
        return false;
    }

    bool playing = false;
    auto result = engine->m_backgroundMusicChannel->isPlaying(&playing);
    if (result != FMOD_OK) {
        if (!g_musicQueryWarned) {
            g_musicQueryWarned = true;
            log::warn("Music-end stop: isPlaying failed ({}); using the fixed delay",
                      static_cast<int>(result));
        }
        return false;
    }
    return playing;
}

void resetCaptureTiming() {
    g_levelDone = false;
    g_popupShown = false;
    g_totalTime = 0.f;
    g_afterEndTimer = 0.f;
    g_extraTime = 0.f;
    g_lastFrameTime = 0.f;
    g_tpsAccumulator = 0.0;
    g_waitingForMusic = false;
    g_musicQueryWarned = false;
}

void startRecording() {
    auto& recorder = Recorder::get();
    if (recorder.isBusy()) return;

    auto* playLayer = PlayLayer::get();
    if (!playLayer || !playLayer->m_level) {
        notify("Start a level before recording.", geode::NotificationIcon::Warning);
        return;
    }

    resetCaptureTiming();
    g_diedWhileRecording = false;

    RecorderSettings settings;
    // Always capture the game's real framebuffer so the video matches what the
    // player sees. Resizing the design resolution for a manual output size
    // cropped or letterboxed the preview and complicated UI placement.
    auto frame = cocos2d::CCEGLView::sharedOpenGLView()->getFrameSize();
    settings.width = evenDimension(frame.width);
    settings.height = evenDimension(frame.height);
    geode::log::info("Recording at game resolution {}x{}", settings.width, settings.height);

    settings.fps = static_cast<uint32_t>(std::clamp<int64_t>(intSetting("fps"), 1, 120));
    settings.codec = static_cast<uint32_t>(protocol::Codec::AV1);
    settings.quality = static_cast<uint32_t>(std::clamp<int64_t>(intSetting("global-quality"), 1, 51));
    settings.asyncDepth = static_cast<uint32_t>(std::clamp<int64_t>(intSetting("async-depth"), 1, 64));
    settings.bDepth = static_cast<uint32_t>(std::clamp<int64_t>(intSetting("b-depth"), 1, 4));

    // Users choose seconds; the wire protocol carries frames for ffmpeg -g.
    auto keyframeSeconds = std::clamp(doubleSetting("keyframe-seconds"), 0.5, 10.0);
    settings.gop = std::min<uint32_t>(
        10000, std::max<uint32_t>(1, static_cast<uint32_t>(std::lround(settings.fps * keyframeSeconds)))
    );

    auto layout = tileLayout(stringSetting("tile-layout"));
    settings.tileColumns = layout.first;
    settings.tileRows = layout.second;
    settings.tileGroups = 1; // Kept internal; tile layout alone is enough.
    settings.queueDepth = static_cast<uint32_t>(
        std::clamp<int64_t>(intSetting("frame-queue-depth"), 1, 8)
    );
    settings.flags = protocol::FrameFlags::None;
    settings.audioEnabled = boolSetting("record-audio");
    settings.debugTiming = boolSetting("debug-timing");
    // Snapshot the per-frame auto-stop/visual settings with the session. The
    // game hooks then read these without touching Mod storage every frame.
    settings.endscreenSeconds = std::clamp(doubleSetting("endscreen-seconds"), 0.0, 30.0);
    settings.autoStopOnMusic = stringSetting("auto-stop-mode") == "Delay + music end";
    settings.forceTps = boolSetting("force-tps");
    settings.hidePreview = boolSetting("hide-preview");
    settings.port = static_cast<uint16_t>(std::clamp<int64_t>(intSetting("ipc-port"), 1024, 65535));
    // PCM uses the adjacent port on the same loopback interface. Keep the
    // pair adjacent so users only need to configure one port.
    settings.audioPort = settings.port == 65535
        ? static_cast<uint16_t>(settings.port - 1)
        : static_cast<uint16_t>(settings.port + 1);
    settings.helperPath = stringSetting("helper-path");
    settings.ffmpegPath = stringSetting("ffmpeg-path");
    settings.device = stringSetting("vaapi-device");

    std::random_device random;
    settings.token = (static_cast<uint64_t>(random()) << 32) | random();
    if (settings.token == 0) settings.token = 1;

    auto name = sanitizeLevelName(playLayer->m_level->m_levelName);
    auto id = playLayer->m_level->m_levelID.value();
    auto directory = stringSetting("output-directory");
    while (!directory.empty() && directory.back() == '/') directory.pop_back();
    settings.output = directory + "/" + name + "_" + std::to_string(id) + ".mp4";

    std::string error;
    if (!Recorder::get().start(settings, error)) {
        notify("Recorder failed: " + error, geode::NotificationIcon::Error);
        return;
    }

    notify("Starting recording...", geode::NotificationIcon::Info);
}

void stopRecording(bool discard = false) {
    auto& recorder = Recorder::get();
    switch (recorder.state()) {
        case RecorderState::Idle:
            return;
        case RecorderState::Finalizing:
            notify("Recording is still finalizing the previous take.",
                   geode::NotificationIcon::Info);
            return;
        case RecorderState::Aborting:
            return;
        case RecorderState::Starting:
            // Nothing has been captured yet; treat stop as a clean cancel.
            if (recorder.cancel()) {
                notify("Recording cancelled; footage discarded.",
                       geode::NotificationIcon::Info);
            }
            return;
        case RecorderState::Recording:
            break;
    }

    if (discard) {
        if (recorder.cancel()) {
            notify("Recording cancelled; footage discarded.",
                   geode::NotificationIcon::Info);
        }
    } else if (recorder.stop()) {
        notify("Stopping recording; finalizing AV1 video...",
               geode::NotificationIcon::Info);
    }
}

void consumePendingRecord() {
    if (!g_pendingRecord) return;
    auto* playLayer = PlayLayer::get();
    if (!playLayer || !playLayer->m_level) return;

    g_pendingRecord = false;
    geode::log::debug("Starting deferred recording from the level menu button");
    startRecording();
}

} // namespace

class $modify(RecordLevelInfoLayer, LevelInfoLayer) {
    bool init(GJGameLevel* level, bool challenge) {
        if (!LevelInfoLayer::init(level, challenge)) return false;
        if (getChildByTag(kRecordMenuTag)) return true;

        auto* sprite = ButtonSprite::create("REC", 0.5f);
        if (!sprite) return true;
        auto* item = CCMenuItemSpriteExtra::create(
            sprite, this, menu_selector(RecordLevelInfoLayer::onRecordPlay)
        );
        if (!item) return true;

        // A small dedicated menu in the top-left corner keeps the utility
        // button away from the level title, stats, and play controls.
        auto* menu = cocos2d::CCMenu::create();
        menu->setTag(kRecordMenuTag);
        menu->addChild(item);
        auto winSize = cocos2d::CCDirector::sharedDirector()->getWinSize();
        menu->setPosition({26.f, winSize.height - 72.f});
        addChild(menu, 100);

        geode::log::debug("Added VAAPI Record button at ({}, {})",
                          menu->getPositionX(), menu->getPositionY());
        return true;
    }

    void onRecordPlay(cocos2d::CCObject* sender) {
        g_pendingRecord = true;
        geode::log::debug("Record button pressed; deferring start until PlayLayer is ready");
        LevelInfoLayer::onPlay(sender);
    }

    void keyBackClicked() {
        g_pendingRecord = false;
        LevelInfoLayer::keyBackClicked();
    }
};

$on_mod(Loaded) {
    Recorder::get().setErrorCallback([](std::string const& error) {
        notify("Recorder error: " + error, geode::NotificationIcon::Error);
    });
    Recorder::get().setCompletionCallback(
        [](bool ok, std::string const& message, std::string const& path) {
            if (ok) {
                geode::log::info("Recording available at {}", path);
                notify("Recording saved: " + baseName(path), geode::NotificationIcon::Success);
            } else {
                notify("Recording failed: " + message, geode::NotificationIcon::Error);
            }
        });
    Recorder::get().setStartedCallback([] {
        notify("Recording started.", geode::NotificationIcon::Success);
    });
}

$on_game(Loaded) {
    listenForKeybindSettingPresses("record-keybind",
        [](Keybind const&, bool down, bool repeat, double) {
            if (!down || repeat) return;

            auto* playLayer = PlayLayer::get();
            if (!playLayer) {
                notify("Start a level before recording.", geode::NotificationIcon::Warning);
                return;
            }

            if (Recorder::get().isBusy()) {
                stopRecording();
                return;
            }

            playLayer->resetLevelFromStart();
            resetCaptureTiming();
            startRecording();
        });
}

class $modify(SchedulerHook, cocos2d::CCScheduler) {
    void update(float dt) {
        if (!Recorder::get().isRecording() || !Recorder::get().forceTps()) {
            g_tpsAccumulator = 0.0;
            cocos2d::CCScheduler::update(dt);
            return;
        }

        // Forcing TPS must not change how much game time passes per real
        // second. Replacing dt with 1/240 slowed the whole game (and its
        // recorded video) to a quarter speed while FMOD audio stayed in real
        // time. Instead, consume the real elapsed time in fixed 240 Hz
        // substeps, which raises simulation precision without slowing play.
        if (dt > 0.f) g_tpsAccumulator += static_cast<double>(dt);

        int ticks = 0;
        while (g_tpsAccumulator >= kForcedTick && ticks < kMaxForcedTicksPerFrame) {
            cocos2d::CCScheduler::update(kForcedTick);
            g_tpsAccumulator -= kForcedTick;
            ++ticks;
        }
        if (ticks == kMaxForcedTicksPerFrame) {
            // Never accumulate an unbounded debt after a long stall; dropping
            // the excess keeps the preview responsive.
            g_tpsAccumulator = std::fmod(g_tpsAccumulator, static_cast<double>(kForcedTick));
        }
    }
};

class $modify(GameLayerHook, GJBaseGameLayer) {
    void update(float dt) {
        // Fallback in case the scene-transition hook runs before PlayLayer::get()
        // is populated. Guarded by the pending flag, so it starts only once.
        consumePendingRecord();
        if (!Recorder::get().isRecording() || m_gameState.m_currentProgress <= 0) {
            GJBaseGameLayer::update(dt);
            return;
        }

        float endscreen = static_cast<float>(Recorder::get().endscreenSeconds());
        bool autoStopOnMusic = Recorder::get().autoStopOnMusic();
        if (g_levelDone) {
            if (g_afterEndTimer > endscreen && !g_popupShown) {
                if (!autoStopOnMusic || !isBackgroundMusicPlaying()) {
                    g_popupShown = true;
                    if (autoStopOnMusic) {
                        log::info("Auto-stop at {:.2f}s after level end: background music stopped",
                                  g_afterEndTimer);
                    }
                    stopRecording();
                    GJBaseGameLayer::update(dt);
                    return;
                }
                if (!g_waitingForMusic) {
                    g_waitingForMusic = true;
                    log::info("Auto-stop waiting for background music to stop at {:.2f}s",
                              g_afterEndTimer);
                }
            }
            g_afterEndTimer += dt;
        }

        float fps = static_cast<float>(std::max<uint32_t>(1, Recorder::get().fps()));
        float timewarp = std::max(0.0001f, m_gameState.m_timeWarp);
        g_totalTime += dt;

        float frameDt = 1.f / fps * timewarp;
        float time = g_totalTime + g_extraTime - g_lastFrameTime;
        if (time >= frameDt) {
            g_extraTime = time - frameDt;
            g_lastFrameTime = g_totalTime;
            g_capturing = true;
            Recorder::get().captureFrame(PlayLayer::get());
            g_capturing = false;
        }

        GJBaseGameLayer::update(dt);
    }

    void visit() {
        // EclipseMenu suppresses the on-screen preview while capturing, but
        // its toggle is optional. Mirror that with our own setting.
        if (Recorder::get().isRecording() && Recorder::get().hidePreview() && !g_capturing) return;
        GJBaseGameLayer::visit();
    }
};

class $modify(PlayLayerHook, PlayLayer) {
    void onEnterTransitionDidFinish() {
        PlayLayer::onEnterTransitionDidFinish();
        consumePendingRecord();
    }

    void onQuit() {
        g_pendingRecord = false;
        g_diedWhileRecording = false;
        // Leaving the level throws away the attempt: no MP4, no status file.
        ::stopRecording(true);
        PlayLayer::onQuit();
    }

    void levelComplete() {
        g_diedWhileRecording = false;
        PlayLayer::levelComplete();
        g_levelDone = true;
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (Recorder::get().isRecording()) g_diedWhileRecording = true;
        PlayLayer::destroyPlayer(player, object);
    }

    void loadFromCheckpoint(CheckpointObject* object) {
        if (Recorder::get().isRecording()) g_diedWhileRecording = true;
        PlayLayer::loadFromCheckpoint(object);
    }

    void resetLevel() {
        bool shouldDiscard = g_diedWhileRecording && Recorder::get().isRecording();
        g_diedWhileRecording = false;

        PlayLayer::resetLevel();
        resetCaptureTiming();
        if (shouldDiscard) Recorder::get().discardFrames();
    }
};

class $modify(ShaderLayerHook, ShaderLayer) {
    void visit() {
        // Capture renders the scene with an inverted-Y projection so the
        // bottom-up glReadPixels rows come out upright. Shader layers draw
        // their own fullscreen quad and ignore that projection, so they must
        // be flipped for the FBO render only. g_capturing is set strictly
        // around Recorder::captureFrame(), so the normal on-screen visit is
        // left alone and the player can see the game normally while recording.
        if (g_capturing) {
            setScaleY(-1);
            ShaderLayer::visit();
            setScaleY(1);
            return;
        }
        ShaderLayer::visit();
    }
};
