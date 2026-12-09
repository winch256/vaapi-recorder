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
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/modify/ShaderLayer.hpp>
#include <Geode/ui/Notification.hpp>
#include <Geode/utils/general.hpp>

#include <Geode/cocos/platform/CCEGLView.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <random>
#include <string>
#include <string_view>
#include <utility>

#include "recorder.hpp"
#include "recording_session.hpp"
#include "sandbox_path.hpp"
#ifdef VAAPI_PLAYTEST
#include "playtest.hpp"
#endif
#include "../../shared/protocol.hpp"

using namespace geode::prelude;
using namespace vaapi_recorder;

namespace {

void notify(std::string const& text, geode::NotificationIcon icon) {
#ifdef VAAPI_PLAYTEST
    auto iconName = icon == geode::NotificationIcon::Success ? "success" :
        icon == geode::NotificationIcon::Error ? "error" : "info";
    vaapi_recorder::playtest::onNotification(text, iconName);
#endif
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

/// File and folder settings are stored as `asp::fs::Path` in Geode 6.
std::string pathSetting(char const* key) {
    return Mod::get()->getSettingValue<asp::fs::Path>(key).string();
}

bool settingIsDefault(char const* key) {
    auto setting = Mod::get()->getSetting(key);
    return setting && setting->isDefaultValue();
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

    std::string error;
    if (!startRecordingWithOverrides({}, error)) {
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
#ifdef VAAPI_PLAYTEST
    if (vaapi_recorder::playtest::ownsRecordButtonStart()) {
        geode::log::debug("Playtest REC activation will use the harness settings snapshot");
        return;
    }
#endif
    geode::log::debug("Starting deferred recording from the level menu button");
    startRecording();
}

} // namespace

namespace vaapi_recorder {

RecorderSettings buildRecorderSettings(GJGameLevel* level, SessionOverrides const& overrides) {
    RecorderSettings settings;

    // Always capture the game's real framebuffer so the video matches what the
    // player sees. Resizing the design resolution for a manual output size
    // cropped or letterboxed the preview and complicated UI placement.
    auto frame = cocos2d::CCEGLView::sharedOpenGLView()->getFrameSize();
    settings.width = evenDimension(frame.width);
    settings.height = evenDimension(frame.height);
    geode::log::info("Recording at game resolution {}x{}", settings.width, settings.height);

    auto fps = static_cast<uint32_t>(std::clamp<int64_t>(intSetting("fps"), 1, 120));
    settings.fps = overrides.fps
        ? std::clamp<uint32_t>(*overrides.fps, 1, 120)
        : fps;
    settings.codec = static_cast<uint32_t>(protocol::Codec::AV1);
    auto quality = static_cast<uint32_t>(std::clamp<int64_t>(intSetting("global-quality"), 1, 51));
    settings.quality = overrides.quality
        ? std::clamp<uint32_t>(*overrides.quality, 1, 51)
        : quality;
    auto asyncDepth = static_cast<uint32_t>(std::clamp<int64_t>(intSetting("async-depth"), 1, 64));
    settings.asyncDepth = overrides.asyncDepth
        ? std::clamp<uint32_t>(*overrides.asyncDepth, 1, 64)
        : asyncDepth;
    auto bDepth = static_cast<uint32_t>(std::clamp<int64_t>(intSetting("b-depth"), 1, 4));
    settings.bDepth = overrides.bDepth ? std::clamp<uint32_t>(*overrides.bDepth, 1, 4) : bDepth;

    // Users choose seconds; the wire protocol carries frames for ffmpeg -g.
    auto keyframeSeconds = std::clamp(
        overrides.keyframeSeconds.value_or(doubleSetting("keyframe-seconds")), 0.5, 10.0
    );
    settings.gop = overrides.gop
        ? std::clamp<uint32_t>(*overrides.gop, 1, 10000)
        : std::min<uint32_t>(
            10000,
            std::max<uint32_t>(
                1, static_cast<uint32_t>(std::lround(settings.fps * keyframeSeconds))
            )
        );

    auto layout = tileLayout(overrides.tileLayout.value_or(stringSetting("tile-layout")));
    settings.tileColumns = layout.first;
    settings.tileRows = layout.second;
    settings.tileGroups = 1; // Kept internal; tile layout alone is enough.
    auto queueDepth = static_cast<uint32_t>(
        std::clamp<int64_t>(intSetting("frame-queue-depth"), 1, 8)
    );
    settings.queueDepth = overrides.queueDepth
        ? std::clamp<uint32_t>(*overrides.queueDepth, 1, 8)
        : queueDepth;
    settings.flags = protocol::FrameFlags::None;
    settings.audioEnabled = overrides.audioEnabled.value_or(boolSetting("record-audio"));
    settings.debugTiming = overrides.debugTiming.value_or(boolSetting("debug-timing"));
    settings.usePbo = overrides.usePbo.value_or(boolSetting("use-pbo"));
    // Snapshot the per-frame auto-stop/visual settings with the session. The
    // game hooks then read these without touching Mod storage every frame.
    settings.endscreenSeconds = std::clamp(
        overrides.endscreenSeconds.value_or(doubleSetting("endscreen-seconds")), 0.0, 30.0
    );
    settings.autoStopOnMusic = overrides.autoStopOnMusic.value_or(
        stringSetting("auto-stop-mode") == "Delay + music end"
    );
    settings.forceTps = overrides.forceTps.value_or(boolSetting("force-tps"));
    settings.hidePreview = overrides.hidePreview.value_or(boolSetting("hide-preview"));
    auto port = static_cast<uint16_t>(std::clamp<int64_t>(intSetting("ipc-port"), 1024, 65535));
    settings.port = overrides.port
        ? static_cast<uint16_t>(std::clamp<int32_t>(*overrides.port, 1024, 65535))
        : port;
    // PCM uses the adjacent port on the same loopback interface. Keep the
    // pair adjacent so users only need to configure one port.
    settings.audioPort = settings.port == 65535
        ? static_cast<uint16_t>(settings.port - 1)
        : static_cast<uint16_t>(settings.port + 1);
    auto recordPathError = [&settings](std::string_view label, std::string const& message) {
        if (!settings.pathError.empty()) settings.pathError += "; ";
        settings.pathError += std::string(label) + ": " + message;
    };

    // Helper: a fresh install uses the copy extracted from the .geode. The
    // setting default points at {mod_resources_dir}, which Geode resolves to the
    // temporary unzip directory; after extraction the file actually lives in
    // Mod::getResourcesDir(). Prefer that real location and keep the
    // installer-managed helper as an executable-bit fallback.
    std::string helperRaw;
    if (overrides.helperPath) {
        helperRaw = *overrides.helperPath;
    } else if (settingIsDefault("helper-path")) {
        auto resource = Mod::get()->getResourcesDir() / "vaapi-recorder-helper";
        if (auto converted = toSandboxPath(resource.string()); converted.isOk()) {
            settings.helperPath = converted.unwrap();
        }
        if (auto seeded = installDefault("helperPath")) {
            if (auto converted = toSandboxPath(*seeded); converted.isOk() &&
                converted.unwrap() != settings.helperPath) {
                settings.helperFallbackPath = converted.unwrap();
            }
        }
        if (settings.helperPath.empty()) helperRaw = pathSetting("helper-path");
    } else {
        helperRaw = pathSetting("helper-path");
    }
    if (settings.helperPath.empty() && !helperRaw.empty()) {
        if (auto converted = toSandboxPath(helperRaw); converted.isOk()) {
            settings.helperPath = converted.unwrap();
        } else {
            recordPathError("Helper path", converted.unwrapErr());
        }
    }
    if (settings.helperPath.empty() && settings.helperFallbackPath.empty() &&
        helperRaw.empty()) {
        recordPathError("Helper path", "the bundled helper could not be resolved");
    }

    auto ffmpegRaw = overrides.ffmpegPath.value_or(stringSetting("ffmpeg-path"));
    if (auto converted = toSandboxPath(ffmpegRaw); converted.isOk()) {
        settings.ffmpegPath = converted.unwrap();
    } else {
        recordPathError("ffmpeg path", converted.unwrapErr());
    }

    auto deviceRaw = overrides.device.value_or(stringSetting("vaapi-device"));
    if (auto converted = toSandboxPath(deviceRaw); converted.isOk()) {
        settings.device = converted.unwrap();
    } else {
        recordPathError("VAAPI device", converted.unwrapErr());
    }
    settings.sessionLog = overrides.sessionLog.value_or("");

    std::random_device random;
    settings.token = (static_cast<uint64_t>(random()) << 32) | random();
    if (settings.token == 0) settings.token = 1;

    if (overrides.output) {
        if (auto converted = toSandboxPath(*overrides.output); converted.isOk()) {
            settings.output = converted.unwrap();
        } else {
            recordPathError("Output path", converted.unwrapErr());
        }
    } else {
        std::string outputDirectory;
        if (overrides.outputDirectory) {
            outputDirectory = *overrides.outputDirectory;
        } else if (settingIsDefault("output-directory")) {
            // install.sh seeds the folder it created so a fresh bottle does not
            // depend on the game's save directory being writable.
            if (auto seeded = installDefault("outputDirectory")) {
                outputDirectory = *seeded;
            } else {
                outputDirectory = pathSetting("output-directory");
            }
        } else {
            outputDirectory = pathSetting("output-directory");
        }

        if (auto converted = toSandboxPath(outputDirectory); converted.isOk()) {
            auto name = sanitizeLevelName(level ? level->m_levelName : std::string("level"));
            auto id = level ? level->m_levelID.value() : 0;
            auto directory = converted.unwrap();
            while (!directory.empty() && directory.back() == '/') directory.pop_back();
            settings.output = directory + "/" + name + "_" + std::to_string(id) + ".mp4";
        } else {
            recordPathError("Output directory", converted.unwrapErr());
        }
    }
    return settings;
}

bool startRecordingWithSettings(RecorderSettings const& settings, std::string& error) {
    auto& recorder = Recorder::get();
    if (recorder.isBusy()) {
        error = "recorder is busy";
        return false;
    }

    auto* playLayer = PlayLayer::get();
    if (!playLayer || !playLayer->m_level) {
        error = "start a level before recording";
        return false;
    }

    resetCaptureTiming();
    g_diedWhileRecording = false;
    return recorder.start(settings, error);
}

bool startRecordingWithOverrides(SessionOverrides const& overrides, std::string& error) {
    auto* playLayer = PlayLayer::get();
    auto settings = buildRecorderSettings(playLayer ? playLayer->m_level : nullptr, overrides);
    return startRecordingWithSettings(settings, error);
}

void resetCaptureState() {
    resetCaptureTiming();
    g_diedWhileRecording = false;
}

void stopRecordingForPlaytest(bool discard) {
    stopRecording(discard);
}

} // namespace vaapi_recorder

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

        // Place the utility control below the back button with enough vertical
        // clearance for its hitbox on the compact game viewport.
        auto* menu = cocos2d::CCMenu::create();
        menu->setTag(kRecordMenuTag);
        menu->addChild(item);
        auto winSize = cocos2d::CCDirector::sharedDirector()->getWinSize();
        menu->setPosition({26.f, winSize.height - 100.f});
        addChild(menu, 100);

#ifdef VAAPI_PLAYTEST
        auto const size = item->getContentSize();
        vaapi_recorder::playtest::onRecordButtonProbe(
            menu->getPositionX() + item->getPositionX(),
            menu->getPositionY() + item->getPositionY(),
            size.width, size.height, winSize.width, winSize.height);
        auto* layerChildren = getChildren();
        for (unsigned int i = 0; layerChildren && i < layerChildren->count(); ++i) {
            auto* otherMenu = dynamic_cast<cocos2d::CCMenu*>(
                layerChildren->objectAtIndex(i));
            if (!otherMenu || otherMenu == menu || otherMenu->getTag() == kRecordMenuTag ||
                !otherMenu->isVisible()) continue;

            auto* menuItems = otherMenu->getChildren();
            for (unsigned int j = 0; menuItems && j < menuItems->count(); ++j) {
                auto* control = dynamic_cast<cocos2d::CCMenuItem*>(
                    menuItems->objectAtIndex(j));
                if (!control || !control->isVisible()) continue;

                auto const controlSize = control->getContentSize();
                auto const anchor = control->getAnchorPoint();
                auto const left = -anchor.x * controlSize.width;
                auto const right = (1.f - anchor.x) * controlSize.width;
                auto const bottom = -anchor.y * controlSize.height;
                auto const top = (1.f - anchor.y) * controlSize.height;
                std::array<cocos2d::CCPoint, 4> corners{
                    control->convertToWorldSpace({left, bottom}),
                    control->convertToWorldSpace({left, top}),
                    control->convertToWorldSpace({right, bottom}),
                    control->convertToWorldSpace({right, top}),
                };
                float minX = corners[0].x, maxX = corners[0].x;
                float minY = corners[0].y, maxY = corners[0].y;
                for (auto const& point : corners) {
                    minX = std::min(minX, point.x);
                    maxX = std::max(maxX, point.x);
                    minY = std::min(minY, point.y);
                    maxY = std::max(maxY, point.y);
                }
                vaapi_recorder::playtest::onLevelInfoControlProbe(
                    control->getTag(), minX, minY, maxX, maxY);
            }
        }
        if (vaapi_recorder::playtest::consumeAutoRecordButtonRequest()) {
            geode::queueInMainThread([this, item] { this->onRecordPlay(item); });
        }
#endif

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
#ifdef VAAPI_PLAYTEST
        vaapi_recorder::playtest::onRecorderError(error);
#endif
    });
    Recorder::get().setCompletionCallback(
        [](bool ok, std::string const& message, std::string const& path) {
            if (ok) {
                geode::log::info("Recording available at {}", path);
                notify("Recording saved: " + baseName(path), geode::NotificationIcon::Success);
            } else {
                notify("Recording failed: " + message, geode::NotificationIcon::Error);
            }
#ifdef VAAPI_PLAYTEST
            vaapi_recorder::playtest::onRecordingComplete(ok, message, path);
#endif
        });
    Recorder::get().setStartedCallback([] {
        notify("Recording started.", geode::NotificationIcon::Success);
#ifdef VAAPI_PLAYTEST
        vaapi_recorder::playtest::onRecordingStarted();
#endif
    });
#ifdef VAAPI_PLAYTEST
    vaapi_recorder::playtest::onModLoaded();
#endif
}

$on_game(Loaded) {
#ifdef VAAPI_PLAYTEST
    vaapi_recorder::playtest::onGameLoaded();
#endif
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
#ifdef VAAPI_PLAYTEST
        vaapi_recorder::playtest::onGameUpdate(dt);
#endif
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
                    } else {
                        log::info("Auto-stop at {:.2f}s after level end: fixed delay",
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
#ifdef VAAPI_PLAYTEST
            vaapi_recorder::playtest::onCapturedFrame();
#endif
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
#ifdef VAAPI_PLAYTEST
        vaapi_recorder::playtest::onPlayLayerEntered();
#endif
    }

    void onQuit() {
        g_pendingRecord = false;
        g_diedWhileRecording = false;
        // Leaving the level throws away the attempt: no MP4, no status file.
        ::stopRecording(true);
#ifdef VAAPI_PLAYTEST
        vaapi_recorder::playtest::onQuit();
#endif
        PlayLayer::onQuit();
    }

    void levelComplete() {
        g_diedWhileRecording = false;
        PlayLayer::levelComplete();
        g_levelDone = true;
#ifdef VAAPI_PLAYTEST
        vaapi_recorder::playtest::onLevelComplete();
#endif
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
#ifdef VAAPI_PLAYTEST
        vaapi_recorder::playtest::onRespawn(shouldDiscard);
#endif
    }
};

class $modify(PlayerDeathHook, PlayerObject) {
    void playerDestroyed(bool noEffects) {
        if (Recorder::get().isRecording()) {
            g_diedWhileRecording = true;
#ifdef VAAPI_PLAYTEST
            vaapi_recorder::playtest::onPlayerDeath();
#endif
        }
        PlayerObject::playerDestroyed(noEffects);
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
