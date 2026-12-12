#include <Geode/Geode.hpp>

#include <Geode/loader/GameEvent.hpp>
#include <Geode/loader/Mod.hpp>
#include <Geode/loader/SettingV3.hpp>
#include <Geode/binding/ButtonSprite.hpp>
#include <Geode/binding/FMODAudioEngine.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/LevelInfoLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/modify/ShaderLayer.hpp>
#include <Geode/ui/Notification.hpp>
#include <Geode/utils/casts.hpp>
#include <Geode/utils/cocos.hpp>
#include <Geode/utils/general.hpp>

#include <Geode/cocos/platform/CCEGLView.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <ctime>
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
    std::string result;
    result.reserve(value.size());
    // Walk UTF-8 code units but only keep ASCII alphanumerics. This avoids
    // splitting multi-byte sequences (a raw byte test could emit invalid UTF-8)
    // while still producing a safe filename on both the sandbox and Windows.
    for (unsigned char c : value) {
        if (c < 0x80 && std::isalnum(c)) {
            result.push_back(static_cast<char>(c));
            continue;
        }
        // Skip UTF-8 continuation bytes so a single non-ASCII code point becomes
        // one underscore, not 2-4 underscores.
        if (c >= 0x80 && (c & 0b1100'0000) == 0b1000'0000) continue;
        if (!result.empty() && result.back() == '_') continue;
        result.push_back('_');
    }
    while (!result.empty() && result.back() == '_') result.pop_back();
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

constexpr float kForcedTick = 1.f / 240.f;
constexpr int kMaxForcedTicksPerFrame = 32;

/// Defined with the GJBaseGameLayer hook below; timing that survives a respawn
/// but must not leak into the next level lives in per-layer Fields.
void resetLayerCaptureTiming(GJBaseGameLayer* layer);

bool isBackgroundMusicPlaying(bool& warned) {
    auto* engine = FMODAudioEngine::sharedEngine();
    if (!engine || !engine->m_backgroundMusicChannel) {
        if (!warned) {
            warned = true;
            log::warn("Music-end stop: background music channel unavailable; using the fixed delay");
        }
        return false;
    }

    bool playing = false;
    auto result = engine->m_backgroundMusicChannel->isPlaying(&playing);
    if (result != FMOD_OK) {
        if (!warned) {
            warned = true;
            log::warn("Music-end stop: isPlaying failed ({}); using the fixed delay",
                      static_cast<int>(result));
        }
        return false;
    }
    return playing;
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
    auto& recorder = Recorder::get();
    if (!recorder.hasPendingRecording()) return;
    auto* playLayer = PlayLayer::get();
    if (!playLayer || !playLayer->m_level) return;

    recorder.clearPendingRecording();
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
    // Prefer the new boolean setting. Keep the legacy string setting as a
    // fallback so existing configs keep their behavior after upgrades.
    bool waitForMusicEnd = true;
    if (auto setting = Mod::get()->getSetting("wait-for-music-end")) {
        (void)setting;
        waitForMusicEnd = boolSetting("wait-for-music-end");
    } else {
        auto autoStopMode = stringSetting("auto-stop-mode");
        waitForMusicEnd = autoStopMode != "Fixed delay";
    }
    settings.autoStopOnMusic = overrides.autoStopOnMusic.value_or(waitForMusicEnd);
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

    // std::random_device may throw on some implementations; keep recording
    // startup non-throwing by falling back to a mixed time/address seed.
    auto randomToken = []() -> uint64_t {
        try {
            std::random_device random;
            std::uniform_int_distribution<uint32_t> dist;
            auto token = (static_cast<uint64_t>(dist(random)) << 32) | dist(random);
            if (token != 0) return token;
        } catch (...) {
        }
        auto now = static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count()
        );
        auto t = static_cast<uint64_t>(std::time(nullptr));
        auto mix = now ^ (t << 32) ^ (t >> 3) ^ reinterpret_cast<uintptr_t>(&now);
        // xorshift64* mix so a weak clock source still fills all bits.
        mix ^= mix >> 12;
        mix ^= mix << 25;
        mix ^= mix >> 27;
        return mix * 2685821657736338717ULL;
    };
    settings.token = randomToken();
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

    resetLayerCaptureTiming(playLayer);
    recorder.clearPlayerDied();
    return recorder.start(settings, error);
}

bool startRecordingWithOverrides(SessionOverrides const& overrides, std::string& error) {
    auto* playLayer = PlayLayer::get();
    auto settings = buildRecorderSettings(playLayer ? playLayer->m_level : nullptr, overrides);
    return startRecordingWithSettings(settings, error);
}

void resetCaptureState() {
    resetLayerCaptureTiming(PlayLayer::get());
    Recorder::get().clearPlayerDied();
}

void stopRecordingForPlaytest(bool discard) {
    stopRecording(discard);
}

} // namespace vaapi_recorder

class $modify(RecordLevelInfoLayer, LevelInfoLayer) {
    bool init(GJGameLevel* level, bool challenge) {
        if (!LevelInfoLayer::init(level, challenge)) return false;
        if (getChildByID("vaapi-record-menu"_spr)) return true;

        auto* sprite = ButtonSprite::create("REC", 0.5f);
        if (!sprite) return true;
        auto* item = CCMenuItemExt::createSpriteExtra(sprite, [this](CCMenuItemSpriteExtra* sender) {
            this->activateRecord(sender);
        });
        if (!item) return true;
        item->setID("vaapi-record-button"_spr);

        // Place the utility control below the back button with enough vertical
        // clearance for its hitbox on the compact game viewport.
        auto* menu = cocos2d::CCMenu::create();
        menu->setID("vaapi-record-menu"_spr);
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
            auto* otherMenu = geode::cast::typeinfo_cast<cocos2d::CCMenu*>(
                layerChildren->objectAtIndex(i));
            if (!otherMenu || otherMenu == menu || !otherMenu->isVisible()) continue;
            if (otherMenu->getID() == "vaapi-record-menu"_spr) continue;

            auto* menuItems = otherMenu->getChildren();
            for (unsigned int j = 0; menuItems && j < menuItems->count(); ++j) {
                auto* control = geode::cast::typeinfo_cast<cocos2d::CCMenuItem*>(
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
            geode::queueInMainThread([this] {
                this->activateRecord(this->getChildByIDRecursive("vaapi-record-button"_spr));
            });
        }
#endif

        geode::log::debug("Added VAAPI Record button at ({}, {})",
                          menu->getPositionX(), menu->getPositionY());
        return true;
    }

    void activateRecord(cocos2d::CCObject* sender) {
        Recorder::get().requestPendingRecording();
        geode::log::debug("Record button pressed; deferring start until PlayLayer is ready");
        LevelInfoLayer::onPlay(sender);
    }

    void keyBackClicked() {
        Recorder::get().clearPendingRecording();
        LevelInfoLayer::keyBackClicked();
    }
};

$on_mod(Loaded) {
    static std::vector<geode::ListenerHandle> s_recorderListeners;

    s_recorderListeners.push_back(
        RecordingStartedEvent().listen([] {
            notify("Recording started.", geode::NotificationIcon::Success);
#ifdef VAAPI_PLAYTEST
            vaapi_recorder::playtest::onRecordingStarted();
#endif
            return geode::ListenerResult::Propagate;
        })
    );

    s_recorderListeners.push_back(
        RecordingStoppedEvent().listen([](bool ok, std::string message, std::string path) {
            if (ok) {
                geode::log::info("Recording available at {}", path);
                notify("Recording saved: " + baseName(path), geode::NotificationIcon::Success);
            } else {
                notify("Recording failed: " + message, geode::NotificationIcon::Error);
            }
#ifdef VAAPI_PLAYTEST
            vaapi_recorder::playtest::onRecordingComplete(ok, message, path);
#endif
            return geode::ListenerResult::Propagate;
        })
    );

    s_recorderListeners.push_back(
        RecordingFailedEvent().listen([](std::string error) {
            notify("Recorder error: " + error, geode::NotificationIcon::Error);
#ifdef VAAPI_PLAYTEST
            vaapi_recorder::playtest::onRecorderError(error);
#endif
            return geode::ListenerResult::Propagate;
        })
    );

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
            resetLayerCaptureTiming(playLayer);
            startRecording();
        });
}

// Hook ordering policy
//
// The named First/Last priorities provide a deterministic order when no other
// mod is installed. The before/after relationships against the optional
// EclipseMenu are soft anchors: they keep that order explicit when EclipseMenu
// is loaded and its priorities change. EclipseMenu 1.10.2 hooks every path
// below (speedhack, TPS bypass, internal recorder, and visit/transform fixes),
// but this mod must keep working without it, so the anchors never become a
// dependency. Do not replace either layer with raw priority numbers or
// Priority arithmetic.
class $modify(SchedulerHook, cocos2d::CCScheduler) {
    static void onModify(auto& self) {
        auto const name = "cocos2d::CCScheduler::update";

        // Force-TPS owns the outer scheduler loop: every fixed 1/240 s substep
        // below calls the original, so speedhacks, frame limiters, and other
        // scheduler hooks all see the same substeps as vanilla update targets.
        // First is the generic guarantee; the anchor is what actually gets us
        // ahead of EclipseMenu's FrameStepper, which hooks the scheduler at
        // FIRST_HOOK_PRIORITY (-0x500000), earlier than the named First value.
        if (!self.setHookPriorityPre(name, Priority::First)) {
            log::warn("Failed to set {} hook priority", name);
        }
        // EclipseMenu is an optional compatibility anchor, not a dependency.
        // setHookPriorityBeforePre returns Err when it is absent, which is
        // normal and leaves the Priority::First fallback in place.
        (void)self.setHookPriorityBeforePre(name, "eclipse.eclipse-menu");

        // This hook cannot be replaced by scheduleSelector. Selectors are
        // processed after all update targets, and a selector can only run its
        // own callback; it cannot replace dt for the other update targets. A
        // selector that calls the scheduler again would also recurse. Force-TPS
        // must wrap the whole scheduler pass.
    }

    void update(float dt) {
        auto& recorder = Recorder::get();
        if (!recorder.isRecording() || !recorder.forceTps()) {
            recorder.setForceTpsAccumulator(0.0);
            cocos2d::CCScheduler::update(dt);
            return;
        }

        // Forcing TPS must not change how much game time passes per real
        // second. Replacing dt with 1/240 slowed the whole game (and its
        // recorded video) to a quarter speed while FMOD audio stayed in real
        // time. Instead, consume the real elapsed time in fixed 240 Hz
        // substeps, which raises simulation precision without slowing play.
        //
        // CCScheduler is a CCObject, not a CCNode, so Geode Fields cannot be
        // attached to it. The recorder owns the singleton scheduler's
        // accumulator alongside the rest of the per-session state.
        double accumulator = recorder.forceTpsAccumulator();
        if (dt > 0.f) accumulator += static_cast<double>(dt);

        int ticks = 0;
        while (accumulator >= kForcedTick && ticks < kMaxForcedTicksPerFrame) {
            cocos2d::CCScheduler::update(kForcedTick);
            accumulator -= kForcedTick;
            ++ticks;
        }
        if (ticks == kMaxForcedTicksPerFrame) {
            // Never accumulate an unbounded debt after a long stall; dropping
            // the excess keeps the preview responsive.
            accumulator = std::fmod(accumulator, static_cast<double>(kForcedTick));
        }
        recorder.setForceTpsAccumulator(accumulator);
    }
};

class $modify(GameLayerHook, GJBaseGameLayer) {
    struct Fields {
        // Initialized per GJBaseGameLayer instance, so a second level starts
        // clean even if the previous PlayLayer is still alive.
        bool m_levelDone = false;
        bool m_popupShown = false;
        bool m_waitingForMusic = false;
        bool m_musicQueryWarned = false;
        float m_totalTime = 0.f;
        float m_afterEndTimer = 0.f;
        float m_extraTime = 0.f;
        float m_lastFrameTime = 0.f;
    };

    static void onModify(auto& self) {
        auto const name = "GJBaseGameLayer::update";

        // Run after other update hooks, immediately before the vanilla
        // simulation body. This keeps frame pacing on the dt that actually
        // reaches the simulation even when a speedhack/physics mod scales dt or
        // calls the original more than once. The capture still happens before
        // vanilla update and before render, so the FBO point is unchanged.
        //
        // Do not move this tick to scheduleSelector. Cocos processes update
        // targets before selector timers, so a selector would run after the
        // current simulation tick and capture the next tick's state instead of
        // the state the current frame renders.
        if (!self.setHookPriorityPre(name, Priority::Last)) {
            log::warn("Failed to set {} hook priority", name);
        }
        // Optional EclipseMenu anchor; absent is normal. The absolute
        // Priority::Last fallback already runs after ordinary gameplay hooks;
        // the anchor also puts us after EclipseMenu's SAFE-priority TPS and
        // recorder update hooks, so capture sees their final dt.
        (void)self.setHookPriorityAfterPre(name, "eclipse.eclipse-menu");
    }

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

        auto* fields = m_fields.self();
        float endscreen = static_cast<float>(Recorder::get().endscreenSeconds());
        bool autoStopOnMusic = Recorder::get().autoStopOnMusic();
        if (fields->m_levelDone) {
            if (fields->m_afterEndTimer > endscreen && !fields->m_popupShown) {
                if (!autoStopOnMusic || !isBackgroundMusicPlaying(fields->m_musicQueryWarned)) {
                    fields->m_popupShown = true;
                    if (autoStopOnMusic) {
                        log::info("Auto-stop at {:.2f}s after level end: background music stopped",
                                  fields->m_afterEndTimer);
                    } else {
                        log::info("Auto-stop at {:.2f}s after level end: fixed delay",
                                  fields->m_afterEndTimer);
                    }
                    stopRecording();
                    GJBaseGameLayer::update(dt);
                    return;
                }
                if (!fields->m_waitingForMusic) {
                    fields->m_waitingForMusic = true;
                    log::info("Auto-stop waiting for background music to stop at {:.2f}s",
                              fields->m_afterEndTimer);
                }
            }
            fields->m_afterEndTimer += dt;
        }

        float fps = static_cast<float>(std::max<uint32_t>(1, Recorder::get().fps()));
        float timewarp = std::max(0.0001f, m_gameState.m_timeWarp);
        fields->m_totalTime += dt;

        float frameDt = 1.f / fps * timewarp;
        float time = fields->m_totalTime + fields->m_extraTime - fields->m_lastFrameTime;
        if (time >= frameDt) {
            fields->m_extraTime = time - frameDt;
            fields->m_lastFrameTime = fields->m_totalTime;
            Recorder::get().captureFrame(PlayLayer::get());
#ifdef VAAPI_PLAYTEST
            vaapi_recorder::playtest::onCapturedFrame();
#endif
        }

        GJBaseGameLayer::update(dt);
    }

    void visit() {
        // EclipseMenu suppresses the on-screen preview while capturing, but
        // its toggle is optional. Mirror that with our own setting. The capture
        // render must still draw so the FBO is not left blank.
        if (Recorder::get().isRecording() && Recorder::get().hidePreview() &&
            !Recorder::get().isCapturing()) {
            return;
        }
        GJBaseGameLayer::visit();
    }
};

namespace {

/// Access the GJBaseGameLayer fields from PlayLayer hooks. PlayLayer derives
/// from GJBaseGameLayer, so the same per-instance Fields storage is reachable
/// through Geode's documented modify cast.
GameLayerHook::Fields* layerFields(GJBaseGameLayer* layer) {
    if (!layer) return nullptr;
    return geode::cast::modify_cast<GameLayerHook*>(layer)->m_fields.self();
}

void resetLayerCaptureTiming(GJBaseGameLayer* layer) {
    if (auto* fields = layerFields(layer)) {
        fields->m_levelDone = false;
        fields->m_popupShown = false;
        fields->m_waitingForMusic = false;
        fields->m_musicQueryWarned = false;
        fields->m_totalTime = 0.f;
        fields->m_afterEndTimer = 0.f;
        fields->m_extraTime = 0.f;
        fields->m_lastFrameTime = 0.f;
    }
    // The scheduler accumulator is session state, not per-layer state.
    Recorder::get().setForceTpsAccumulator(0.0);
}

} // namespace

class $modify(PlayLayerHook, PlayLayer) {
    static void onModify(auto& self) {
        // These lifecycle hooks are outermost (lowest priority): First makes
        // our pre-code run before, and our post-code run after, every other
        // mod's handler. Death/checkpoint bookkeeping must happen before
        // another mod can trigger a respawn, while level-done and capture
        // timing resets must happen after their completion/reset handlers
        // return. onEnterTransitionDidFinish() therefore starts a pending REC
        // session only once level setup is complete, and onQuit() stops
        // recording before other teardown runs.
        for (auto const name : {
                 "PlayLayer::onEnterTransitionDidFinish",
                 "PlayLayer::onQuit",
                 "PlayLayer::levelComplete",
                 "PlayLayer::loadFromCheckpoint",
                 "PlayLayer::resetLevel",
             }) {
            if (!self.setHookPriorityPre(name, Priority::First)) {
                log::warn("Failed to set {} hook priority", name);
            }
            // Optional EclipseMenu anchor; absent is normal and leaves the
            // absolute Priority::First fallback in place. The anchor keeps us
            // ahead of its SAFE/very-early lifecycle hooks when it is loaded.
            (void)self.setHookPriorityBeforePre(name, "eclipse.eclipse-menu");
        }
    }

    void onEnterTransitionDidFinish() {
        PlayLayer::onEnterTransitionDidFinish();
        consumePendingRecord();
#ifdef VAAPI_PLAYTEST
        vaapi_recorder::playtest::onPlayLayerEntered();
#endif
    }

    void onQuit() {
        auto& recorder = Recorder::get();
        recorder.clearPendingRecording();
        recorder.clearPlayerDied();
        // Leaving the level throws away the attempt: no MP4, no status file.
        ::stopRecording(true);
#ifdef VAAPI_PLAYTEST
        vaapi_recorder::playtest::onQuit();
#endif
        PlayLayer::onQuit();
    }

    void levelComplete() {
        Recorder::get().clearPlayerDied();
        PlayLayer::levelComplete();
        if (auto* fields = layerFields(this)) fields->m_levelDone = true;
#ifdef VAAPI_PLAYTEST
        vaapi_recorder::playtest::onLevelComplete();
#endif
    }

    void loadFromCheckpoint(CheckpointObject* object) {
        Recorder::get().markPlayerDied();
        PlayLayer::loadFromCheckpoint(object);
    }

    void resetLevel() {
        auto& recorder = Recorder::get();
        bool shouldDiscard = recorder.consumeRespawnDiscard();

        PlayLayer::resetLevel();
        resetLayerCaptureTiming(this);
        if (shouldDiscard) recorder.discardFrames();
#ifdef VAAPI_PLAYTEST
        vaapi_recorder::playtest::onRespawn(shouldDiscard);
#endif
    }
};

class $modify(PlayerDeathHook, PlayerObject) {
    static void onModify(auto& self) {
        auto const name = "PlayerObject::playerDestroyed";

        // Mark the death before other death hooks run so a subsequent reset in
        // the same tick still discards the failed attempt. Optional EclipseMenu
        // anchor; absent is normal and leaves Priority::First in place.
        if (!self.setHookPriorityPre(name, Priority::First)) {
            log::warn("Failed to set {} hook priority", name);
        }
        (void)self.setHookPriorityBeforePre(name, "eclipse.eclipse-menu");
    }

    void playerDestroyed(bool noEffects) {
        auto& recorder = Recorder::get();
        if (recorder.isRecording()) {
            recorder.markPlayerDied();
#ifdef VAAPI_PLAYTEST
            vaapi_recorder::playtest::onPlayerDeath();
#endif
        }
        PlayerObject::playerDestroyed(noEffects);
    }
};

class $modify(ShaderLayerHook, ShaderLayer) {
    static void onModify(auto& self) {
        auto const name = "ShaderLayer::visit";

        // Apply the capture-only Y-flip as the innermost visit hook, after
        // other mods have finished adjusting the shader layer's transform. The
        // flip then wraps only the original draw, so scaling/transform fixes
        // compose instead of being overwritten. Optional EclipseMenu anchor;
        // absent is normal and leaves Priority::Last in place.
        if (!self.setHookPriorityPre(name, Priority::Last)) {
            log::warn("Failed to set {} hook priority", name);
        }
        (void)self.setHookPriorityAfterPre(name, "eclipse.eclipse-menu");
    }

    void visit() {
        // Capture renders the scene with an inverted-Y projection so the
        // bottom-up glReadPixels rows come out upright. Shader layers draw
        // their own fullscreen quad and ignore that projection, so they must
        // be flipped for the FBO render only. Recorder::isCapturing() is set by
        // a scope guard inside captureFrame(), so the normal on-screen visit is
        // left alone and the player can see the game normally while recording.
        if (Recorder::get().isCapturing()) {
            // Preserve any scale/transform another visit hook established;
            // negating it keeps their composition intact instead of assuming
            // the layer was at scale 1.
            float const originalScaleY = getScaleY();
            setScaleY(-originalScaleY);
            ShaderLayer::visit();
            setScaleY(originalScaleY);
            return;
        }
        ShaderLayer::visit();
    }
};
