#ifdef VAAPI_PLAYTEST

#include "playtest.hpp"

#include "playtest_levels.hpp"
#include "recorder.hpp"
#include "recording_session.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/FMODAudioEngine.hpp>
#include <Geode/binding/GJGameLevel.hpp>
#include <Geode/binding/LevelTools.hpp>
#include <Geode/binding/LocalLevelManager.hpp>
#include <Geode/binding/LevelInfoLayer.hpp>
#include <Geode/binding/PlayLayer.hpp>
#include <matjson.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace vaapi_recorder::playtest {

namespace {

constexpr char const* kJobPath = "C:/vaapi-recorder-playtest/job.json";
constexpr char const* kJobUsedPath = "C:/vaapi-recorder-playtest/job.json.used";
constexpr char const* kReportPath = "C:/vaapi-recorder-playtest/report.json";

struct Action {
    uint64_t atFrame = 0;
    std::string name;
};

struct UiControlRect {
    int tag = 0;
    float left = 0.f, bottom = 0.f, right = 0.f, top = 0.f;
};

enum class EndMode {
    StopAfterFrames,
    StopAfterSeconds,
    OnLevelComplete,
    OnDeath,
    Quit,
    Abort,
    // Leave the stop to the recorder's own auto-stop path (fixed delay or
    // music end). Used to exercise the real end-of-level logic.
    RecorderStop,
};

struct Job {
    std::string id;
    std::string levelName;
    std::string levelSource;
    std::string levelString;
    int builtinId = -1;
    std::string localName;
    int levelId = 7770001;
    SessionOverrides overrides;
    std::vector<Action> actions;
    EndMode endMode = EndMode::OnLevelComplete;
    uint64_t endFrames = 0;
    double endSeconds = 0.0;
    double musicStopAfterSeconds = 0.0;
    uint64_t deathDelayFrames = 30;
    int deathCount = 1;
    int soakCycles = 0;
    uint64_t soakFrames = 0;
    double timeoutSeconds = 120.0;
    bool probeStartWhileFinalizing = false;
};

struct State {
    bool active = false;
    bool levelLoaded = false;
    bool started = false;
    bool stopping = false;
    bool completed = false;
    bool reportWritten = false;
    bool timedOut = false;
    bool ok = false;

    uint64_t capturedFrames = 0;
    uint64_t nextAction = 0;
    uint64_t completeStopFrame = 0;
    uint64_t deathStopFrame = 0;
    uint64_t musicStopFrame = 0;
    bool musicStopped = false;
    bool deathObserved = false;
    int deathsSeen = 0;
    int discards = 0;
    int soakStartedCycles = 0;
    bool soakPending = false;
    std::chrono::steady_clock::time_point soakPendingSince;
    std::vector<std::string> soakOutputs;
    std::chrono::steady_clock::time_point startedSteady;

    Job job;
    RecorderSettings settings;
    int levelId = 0;
    std::string outcome;
    std::string reason;
    std::string error;
    std::string outputPath;
    std::string helperLogPath;
    std::string startedAt;
    std::string finishedAt;
    bool recordButtonSeen = false;
    float buttonX = 0.f, buttonY = 0.f, buttonWidth = 0.f, buttonHeight = 0.f;
    float screenWidth = 0.f, screenHeight = 0.f;
    std::vector<std::pair<std::string, std::string>> notifications;
    std::vector<UiControlRect> levelInfoControls;
    bool viaRecordButton = false;
    bool recordButtonRequestConsumed = false;
    bool overlapProbeDone = false;
    bool overlapProbeRejected = false;
    std::string overlapProbeError;
};

State g_state;

std::string nowIso() {
    auto now = std::chrono::system_clock::now();
    std::time_t raw = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
    if (auto* gmt = std::gmtime(&raw)) tm = *gmt;
    char buffer[32]{};
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buffer;
}

matjson::Value jsonObject(matjson::Value const& parent, char const* key) {
    if (parent.isObject() && parent.contains(key) && parent[key].isObject()) {
        return parent[key];
    }
    return matjson::Value::object();
}

matjson::Value jsonArray(matjson::Value const& parent, char const* key) {
    if (parent.isObject() && parent.contains(key) && parent[key].isArray()) {
        return parent[key];
    }
    return matjson::Value::array();
}

std::string jsonString(matjson::Value const& parent, char const* key, std::string fallback = {}) {
    if (!parent.isObject() || !parent.contains(key)) return fallback;
    return parent[key].asString().unwrapOr(fallback);
}

int64_t jsonInt(matjson::Value const& parent, char const* key, int64_t fallback) {
    if (!parent.isObject() || !parent.contains(key)) return fallback;
    return parent[key].asInt().unwrapOr(fallback);
}

double jsonDouble(matjson::Value const& parent, char const* key, double fallback) {
    if (!parent.isObject() || !parent.contains(key)) return fallback;
    return parent[key].asDouble().unwrapOr(fallback);
}

bool jsonBool(matjson::Value const& parent, char const* key, bool fallback) {
    if (!parent.isObject() || !parent.contains(key)) return fallback;
    return parent[key].asBool().unwrapOr(fallback);
}

std::optional<EndMode> parseEndMode(std::string const& text) {
    if (text == "stopAfterFrames") return EndMode::StopAfterFrames;
    if (text == "stopAfterSeconds") return EndMode::StopAfterSeconds;
    if (text == "onLevelComplete") return EndMode::OnLevelComplete;
    if (text == "onDeath") return EndMode::OnDeath;
    if (text == "quit") return EndMode::Quit;
    if (text == "abort") return EndMode::Abort;
    if (text == "recorderStop") return EndMode::RecorderStop;
    return std::nullopt;
}

void renameJobOutOfTheWay() {
    std::remove(kJobUsedPath);
    if (std::rename(kJobPath, kJobUsedPath) != 0) {
        // A leftover file is still harmless because onModLoaded only runs once
        // per process, but log it so a failed run is easy to diagnose.
        geode::log::warn("PLAYTEST could not rename {} (errno {})", kJobPath, errno);
    }
}

void writeReport() {
    if (g_state.reportWritten) return;
    g_state.reportWritten = true;
    g_state.finishedAt = nowIso();

    auto& job = g_state.job;
    auto level = matjson::makeObject({
        {"name", job.levelName},
        {"levelId", static_cast<int64_t>(g_state.levelId)},
        {"source", job.levelSource},
    });
    auto tiles = std::to_string(g_state.settings.tileColumns) + "x" +
        std::to_string(g_state.settings.tileRows);
    auto settings = matjson::makeObject({
        {"width", static_cast<int64_t>(g_state.settings.width)},
        {"height", static_cast<int64_t>(g_state.settings.height)},
        {"fps", static_cast<int64_t>(g_state.settings.fps)},
        {"audio", g_state.settings.audioEnabled},
        {"usePbo", g_state.settings.usePbo},
        {"queueDepth", static_cast<int64_t>(g_state.settings.queueDepth)},
        {"forceTps", g_state.settings.forceTps},
        {"quality", static_cast<int64_t>(g_state.settings.quality)},
        {"asyncDepth", static_cast<int64_t>(g_state.settings.asyncDepth)},
        {"bDepth", static_cast<int64_t>(g_state.settings.bDepth)},
        {"gop", static_cast<int64_t>(g_state.settings.gop)},
        {"tiles", tiles},
    });

    auto outputs = matjson::Value::array();
    for (auto const& path : g_state.soakOutputs) outputs.push(path);
    auto notificationList = matjson::Value::array();
    for (auto const& [text, icon] : g_state.notifications) {
        notificationList.push(matjson::makeObject({{"text", text}, {"icon", icon}}));
    }
    auto ui = matjson::makeObject({
        {"recordButtonSeen", g_state.recordButtonSeen},
        {"buttonX", static_cast<double>(g_state.buttonX)},
        {"buttonY", static_cast<double>(g_state.buttonY)},
        {"buttonWidth", static_cast<double>(g_state.buttonWidth)},
        {"buttonHeight", static_cast<double>(g_state.buttonHeight)},
        {"screenWidth", static_cast<double>(g_state.screenWidth)},
        {"screenHeight", static_cast<double>(g_state.screenHeight)},
    });
    auto controls = matjson::Value::array();
    for (auto const& rect : g_state.levelInfoControls) {
        controls.push(matjson::makeObject({
            {"tag", static_cast<int64_t>(rect.tag)},
            {"left", static_cast<double>(rect.left)},
            {"bottom", static_cast<double>(rect.bottom)},
            {"right", static_cast<double>(rect.right)},
            {"top", static_cast<double>(rect.top)},
        }));
    }
    ui["levelInfoControls"] = controls;

    auto report = matjson::makeObject({
        {"jobId", job.id},
        {"ok", g_state.ok},
        {"startedAt", g_state.startedAt},
        {"finishedAt", g_state.finishedAt},
        {"level", level},
        {"settings", settings},
        {"outcome", g_state.outcome},
        {"reason", g_state.reason},
        {"outputPath", g_state.outputPath},
        {"outputs", outputs},
        {"helperLog", g_state.helperLogPath},
        {"discards", static_cast<int64_t>(g_state.discards)},
        {"completedLevel", g_state.completed},
        {"error", g_state.error},
        {"ui", ui},
        {"notifications", notificationList},
        {"overlapProbeDone", g_state.overlapProbeDone},
        {"overlapProbeRejected", g_state.overlapProbeRejected},
        {"overlapProbeError", g_state.overlapProbeError},
    });

    std::ofstream out(kReportPath, std::ios::binary | std::ios::trunc);
    if (!out.good()) {
        geode::log::error("PLAYTEST could not open report {}", kReportPath);
        return;
    }
    auto text = report.dump(2);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.close();
    geode::log::info("PLAYTEST result ok={} outcome={} output={}",
                     g_state.ok, g_state.outcome, g_state.outputPath);
}

void finish(bool ok, std::string outcome, std::string reason, std::string error = {}) {
    if (g_state.reportWritten) return;
    g_state.ok = ok;
    g_state.outcome = std::move(outcome);
    g_state.reason = std::move(reason);
    if (!error.empty()) g_state.error = std::move(error);
    writeReport();
}

void failJob(std::string reason, std::string error) {
    g_state.active = false;
    finish(false, "error", std::move(reason), std::move(error));
}

void requestStop(std::string reason, bool discard = false) {
    if (!g_state.active || g_state.stopping) return;
    g_state.stopping = true;
    if (g_state.outcome.empty()) {
        g_state.outcome = discard ? "aborted" : (g_state.completed ? "completed" : "stopped");
    }
    g_state.reason = std::move(reason);
    geode::log::info("PLAYTEST stopping reason={}", g_state.reason);
    stopRecordingForPlaytest(discard);
}

void requestCycleStop() {
    if (!g_state.active || g_state.stopping) return;
    g_state.stopping = true;
    g_state.reason = "soakCycle";
    geode::log::info("PLAYTEST stopping reason=soakCycle cycle={}", g_state.soakStartedCycles);
    stopRecordingForPlaytest(false);
}

void performAction(std::string const& action) {
    geode::log::info("PLAYTEST action={} frame={}", action, g_state.capturedFrames);
    if (action == "start" || action == "wait" || action == "complete") {
        return;
    }
    if (action == "stop") {
        requestStop("stopAction");
        return;
    }
    if (action == "discard") {
        Recorder::get().discardFrames();
        ++g_state.discards;
        return;
    }
    if (action == "die") {
        // Use the real death notification; `destroyPlayer` also fires for
        // non-fatal collisions and does not reliably kill the player.
        if (auto* playLayer = PlayLayer::get(); playLayer && playLayer->m_player1) {
            playLayer->m_player1->playerDestroyed(false);
        }
        return;
    }
    if (action == "respawn") {
        // Respawning is automatic after a death; the action exists so a job
        // can document its intent and emit a marker.
        return;
    }
    if (action == "restart") {
        if (auto* playLayer = PlayLayer::get()) playLayer->resetLevel();
        return;
    }
    if (action == "quit") {
        g_state.outcome = "quit";
        g_state.reason = "quitAction";
        if (auto* playLayer = PlayLayer::get()) {
            playLayer->onQuit();
        } else {
            finish(true, "quit", "quitAction");
        }
        return;
    }
    geode::log::warn("PLAYTEST unknown action '{}'", action);
}

void processActions() {
    while (g_state.active && !g_state.stopping &&
           g_state.nextAction < g_state.job.actions.size() &&
           g_state.job.actions[g_state.nextAction].atFrame <= g_state.capturedFrames) {
        auto const& action = g_state.job.actions[g_state.nextAction];
        ++g_state.nextAction;
        performAction(action.name);
    }
}

void evaluateEndCondition() {
    if (!g_state.active || g_state.stopping) return;
    auto const& job = g_state.job;
    if (job.soakCycles > 0) {
        if (job.soakFrames > 0 && g_state.capturedFrames >= job.soakFrames) {
            requestCycleStop();
        }
        return;
    }
    switch (job.endMode) {
        case EndMode::StopAfterFrames:
            if (job.endFrames > 0 && g_state.capturedFrames >= job.endFrames) {
                requestStop("stopAfterFrames");
            }
            break;
        case EndMode::StopAfterSeconds:
            if (job.endSeconds > 0.0) {
                auto const fps = std::max<uint32_t>(1, g_state.settings.fps);
                auto const frames =
                    static_cast<uint64_t>(std::llround(job.endSeconds * static_cast<double>(fps)));
                if (g_state.capturedFrames >= frames) requestStop("stopAfterSeconds");
            }
            break;
        case EndMode::OnLevelComplete:
            if (g_state.completeStopFrame > 0 &&
                g_state.capturedFrames >= g_state.completeStopFrame) {
                requestStop("onLevelComplete");
            }
            break;
        case EndMode::OnDeath:
            if (g_state.deathStopFrame > 0 &&
                g_state.capturedFrames >= g_state.deathStopFrame) {
                requestStop("onDeath");
            }
            break;
        case EndMode::Abort:
            // Cancellation does not produce a recorder completion callback, so
            // the harness owns the report for this path.
            g_state.stopping = true;
            g_state.outputPath.clear();
            finish(true, "aborted", "abort");
            stopRecordingForPlaytest(true);
            break;
        case EndMode::Quit:
            if (auto* playLayer = PlayLayer::get()) {
                // PlayLayerHook calls the recorder cancel and then onQuit(),
                // which writes the report; do not set stopping first or that
                // report is skipped.
                playLayer->onQuit();
            } else {
                finish(true, "quit", "quit");
            }
            break;
        case EndMode::RecorderStop:
            // The game's own end-of-level timer (fixed delay or music end)
            // calls stopRecording(); onRecordingComplete writes the report.
            // Optionally end the background music deterministically so the
            // music-end branch is not gated on the song's real length.
            if (!g_state.musicStopped && g_state.musicStopFrame > 0 &&
                g_state.capturedFrames >= g_state.musicStopFrame) {
                g_state.musicStopped = true;
                if (auto* engine = FMODAudioEngine::sharedEngine();
                    engine && engine->m_backgroundMusicChannel) {
                    engine->m_backgroundMusicChannel->stop();
                }
                geode::log::info("PLAYTEST music_stopped frame={}",
                                 g_state.capturedFrames);
            }
            break;
        default:
            break;
    }
}

bool parseJob(std::string const& text, Job& job, std::string& error) {
    auto parsed = matjson::Value::parse(text);
    if (!parsed.isOk()) {
        error = parsed.unwrapErr().message;
        return false;
    }
    auto root = parsed.unwrap();
    if (!root.isObject()) {
        error = "job root must be an object";
        return false;
    }

    job.id = jsonString(root, "id", "unnamed");
    g_state.viaRecordButton = jsonString(root, "launch", "") == "recordButton";
    job.timeoutSeconds = jsonDouble(root, "timeoutSeconds", 120.0);

    auto level = jsonObject(root, "level");
    job.builtinId = static_cast<int>(jsonInt(level, "builtinId", -1));
    job.localName = jsonString(level, "localName", "");
    job.levelString = jsonString(level, "levelString", "");
    auto embedded = jsonString(level, "embedded", "");
    if (!embedded.empty() && embedded != "auto_flat" && embedded != "auto_death" &&
        embedded != "auto_shader") {
        error = "unknown embedded level '" + embedded + "'";
        return false;
    }
    if (job.levelString == "auto_flat" || job.levelString == "auto_death" ||
        job.levelString == "auto_shader") {
        embedded = job.levelString;
        job.levelString.clear();
    }
    if (job.builtinId >= 0) {
        job.levelSource = "builtin";
    } else if (!job.localName.empty()) {
        job.levelSource = "local";
    } else {
        job.levelSource = "embedded";
        if (embedded == "auto_death") {
            job.levelName = "VAAPI Auto Death";
            job.levelId = 7770002;
            if (job.levelString.empty()) job.levelString = makeAutoDeathLevel();
        } else if (embedded == "auto_shader") {
            job.levelName = "VAAPI Auto Shader";
            job.levelId = 7770003;
            if (job.levelString.empty()) job.levelString = makeAutoShaderLevel();
        } else {
            job.levelName = "VAAPI Auto";
            job.levelId = 7770001;
            if (job.levelString.empty()) job.levelString = kAutoFlat;
        }
    }

    auto record = jsonObject(root, "record");
    job.overrides.fps = static_cast<uint32_t>(
        std::clamp<int64_t>(jsonInt(record, "fps", 60), 1, 120));
    job.overrides.quality = static_cast<uint32_t>(
        std::clamp<int64_t>(jsonInt(record, "quality", 20), 1, 51));
    job.overrides.asyncDepth = static_cast<uint32_t>(
        std::clamp<int64_t>(jsonInt(record, "asyncDepth", 4), 1, 64));
    job.overrides.bDepth = static_cast<uint32_t>(
        std::clamp<int64_t>(jsonInt(record, "bDepth", 1), 1, 4));
    job.overrides.gop = static_cast<uint32_t>(
        std::clamp<int64_t>(jsonInt(record, "gop", 120), 1, 10000));
    job.overrides.queueDepth = static_cast<uint32_t>(
        std::clamp<int64_t>(jsonInt(record, "queueDepth", 3), 1, 8));
    job.overrides.audioEnabled = jsonBool(record, "audio", true);
    job.overrides.debugTiming = jsonBool(record, "debugTiming", false);
    job.overrides.usePbo = jsonBool(record, "usePbo", true);
    job.overrides.endscreenSeconds = std::clamp(jsonDouble(record, "endscreenSeconds", 1.0), 0.0, 30.0);
    job.overrides.autoStopOnMusic = jsonBool(record, "autoStopOnMusic", false);
    job.overrides.forceTps = jsonBool(record, "forceTps", false);
    job.overrides.hidePreview = jsonBool(record, "hidePreview", false);
    job.overrides.tileLayout = jsonString(record, "tiles", "Auto");

    auto output = jsonString(record, "output", "");
    if (!output.empty()) job.overrides.output = output;
    auto outputDirectory = jsonString(record, "outputDirectory", "");
    if (!outputDirectory.empty()) job.overrides.outputDirectory = outputDirectory;
    auto helperPath = jsonString(record, "helperPath", "");
    if (!helperPath.empty()) job.overrides.helperPath = helperPath;
    auto ffmpegPath = jsonString(record, "ffmpegPath", "");
    if (!ffmpegPath.empty()) job.overrides.ffmpegPath = ffmpegPath;
    auto device = jsonString(record, "device", "");
    if (!device.empty()) job.overrides.device = device;
    auto port = jsonInt(record, "ipcPort", 0);
    if (port > 0) job.overrides.port = static_cast<uint16_t>(std::clamp<int64_t>(port, 1024, 65535));

    auto actions = jsonArray(root, "actions");
    for (std::size_t i = 0; i < actions.size(); ++i) {
        auto const& entry = actions[i];
        if (!entry.isObject()) continue;
        Action action;
        action.atFrame = static_cast<uint64_t>(
            std::max<int64_t>(0, jsonInt(entry, "atFrame", 0)));
        action.name = jsonString(entry, "action", "");
        if (!action.name.empty()) job.actions.push_back(std::move(action));
    }
    std::stable_sort(job.actions.begin(), job.actions.end(),
                     [](Action const& a, Action const& b) { return a.atFrame < b.atFrame; });

    auto end = jsonObject(root, "end");
    auto modeText = jsonString(end, "mode", "onLevelComplete");
    auto mode = parseEndMode(modeText);
    if (!mode) {
        error = "unknown end.mode '" + modeText + "'";
        return false;
    }
    job.endMode = *mode;
    job.endFrames = static_cast<uint64_t>(std::max<int64_t>(0, jsonInt(end, "frames", 0)));
    job.endSeconds = std::max(0.0, jsonDouble(end, "seconds", 0.0));
    job.musicStopAfterSeconds = std::max(0.0, jsonDouble(end, "musicStopAfterSeconds", 0.0));
    job.deathDelayFrames = static_cast<uint64_t>(
        std::clamp<int64_t>(jsonInt(end, "delayFrames", 30), 0, 100000));
    job.deathCount = static_cast<int>(
        std::clamp<int64_t>(jsonInt(end, "deaths", 1), 1, 1000));
    auto soak = jsonObject(root, "soak");
    job.soakCycles = static_cast<int>(
        std::clamp<int64_t>(jsonInt(soak, "cycles", 0), 0, 100));
    job.soakFrames = static_cast<uint64_t>(
        std::clamp<int64_t>(jsonInt(soak, "frames", 0), 0, 1000000));
    if (job.soakCycles > 0 && job.soakFrames == 0) {
        error = "soak.frames must be positive when soak.cycles is set";
        return false;
    }
    job.probeStartWhileFinalizing = jsonBool(root, "probeStartWhileFinalizing", false);
    return true;
}

void loadJob() {
    std::ifstream in(kJobPath, std::ios::binary);
    if (!in.good()) return;

    std::ostringstream buffer;
    buffer << in.rdbuf();
    in.close();

    g_state.startedAt = nowIso();
    std::string error;
    if (!parseJob(buffer.str(), g_state.job, error)) {
        // Keep the bad job around for diagnosis but move it so a later launch
        // does not fail the same way again.
        renameJobOutOfTheWay();
        g_state.active = true;
        failJob("parseJob", error);
        return;
    }

    g_state.active = true;
    if (g_state.job.levelName.empty()) g_state.job.levelName = "VAAPI Auto";
    geode::log::info("PLAYTEST ready job={}", g_state.job.id);
    renameJobOutOfTheWay();
}

void loadEmbeddedLevel() {
    auto* level = GJGameLevel::create();
    if (!level) {
        failJob("loadLevel", "GJGameLevel::create() returned null");
        return;
    }
    level->m_levelName = g_state.job.levelName.empty() ? "VAAPI Auto" : g_state.job.levelName;
    level->m_levelID = g_state.job.levelId;
    level->m_levelString = g_state.job.levelString;
    level->m_levelType = GJLevelType::Saved;
    level->m_isEditable = false;
    level->m_levelLength = 1;
    level->m_songID = 0;
    level->m_audioTrack = 0;

    g_state.job.levelName = level->m_levelName;
    g_state.job.levelSource = "embedded";
    g_state.levelId = level->m_levelID.value();
    auto* scene = g_state.viaRecordButton
        ? LevelInfoLayer::scene(level, false) : PlayLayer::scene(level, false);
    if (!scene) {
        failJob("loadLevel", "PlayLayer::scene() returned null");
        return;
    }
    g_state.levelLoaded = true;
    geode::log::info("PLAYTEST level_loaded name={} id={}", level->m_levelName,
                     static_cast<int>(level->m_levelID));
    cocos2d::CCDirector::sharedDirector()->replaceScene(scene);
}

void loadJobLevel() {
    if (!g_state.active) return;

    if (g_state.job.builtinId >= 0) {
        auto* level = LevelTools::getLevel(g_state.job.builtinId, false);
        if (!level) {
            failJob("loadLevel", "builtin level not found");
            return;
        }
        g_state.job.levelName = level->m_levelName;
        g_state.job.levelSource = "builtin";
        g_state.levelId = level->m_levelID.value();
        g_state.levelLoaded = true;
        geode::log::info("PLAYTEST level_loaded name={} id={}", level->m_levelName,
                         static_cast<int>(level->m_levelID));
        auto* scene = g_state.viaRecordButton
            ? LevelInfoLayer::scene(level, false) : PlayLayer::scene(level, false);
        if (!scene) {
            failJob("loadLevel", "PlayLayer::scene() returned null");
            return;
        }
        cocos2d::CCDirector::sharedDirector()->replaceScene(scene);
        return;
    }

    if (!g_state.job.localName.empty()) {
        auto* manager = LocalLevelManager::get();
        auto* levels = manager ? manager->getAllLevelsWithName(g_state.job.localName) : nullptr;
        if (!levels || levels->count() == 0) {
            failJob("loadLevel", "local level '" + g_state.job.localName + "' not found");
            return;
        }
        auto* level = static_cast<GJGameLevel*>(levels->objectAtIndex(0));
        if (!level) {
            failJob("loadLevel", "local level lookup returned null");
            return;
        }
        g_state.job.levelName = level->m_levelName;
        g_state.job.levelSource = "local";
        g_state.levelId = level->m_levelID.value();
        g_state.levelLoaded = true;
        geode::log::info("PLAYTEST level_loaded name={} id={}", level->m_levelName,
                         static_cast<int>(level->m_levelID));
        auto* scene = g_state.viaRecordButton
            ? LevelInfoLayer::scene(level, false) : PlayLayer::scene(level, false);
        if (!scene) {
            failJob("loadLevel", "PlayLayer::scene() returned null");
            return;
        }
        cocos2d::CCDirector::sharedDirector()->replaceScene(scene);
        return;
    }

    loadEmbeddedLevel();
}

} // namespace

void onModLoaded() {
    loadJob();
}

void onGameLoaded() {
    if (!g_state.active || g_state.levelLoaded) return;
    loadJobLevel();
}

void onPlayLayerEntered() {
    if (!g_state.active || g_state.started) return;

    auto* playLayer = PlayLayer::get();
    if (!playLayer || !playLayer->m_level) {
        failJob("startRecording", "PlayLayer is not ready");
        return;
    }

    g_state.settings = buildRecorderSettings(playLayer->m_level, g_state.job.overrides);
    g_state.outputPath = g_state.settings.output;
    g_state.helperLogPath = g_state.settings.output + ".helper.log";
    g_state.settings.sessionLog = g_state.helperLogPath;
    g_state.musicStopFrame = 0;
    g_state.musicStopped = false;

    std::string error;
    if (!startRecordingWithSettings(g_state.settings, error)) {
        failJob("startRecording", error);
        return;
    }
}

void onCapturedFrame() {
    if (!g_state.active || !g_state.started || g_state.reportWritten) return;

    processActions();
    if (!g_state.active || g_state.stopping || g_state.reportWritten) return;

    ++g_state.capturedFrames;
    evaluateEndCondition();
}

void onGameUpdate(float) {
    if (!g_state.active || g_state.reportWritten) return;

    if (g_state.soakPending) {
        auto const pending = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - g_state.soakPendingSince
        ).count();
        // The recorder stays Finalizing until its completion callback returns
        // to the main thread. Give it a moment before starting the next take.
        if (pending < 0.2 || Recorder::get().isBusy()) return;

        g_state.soakPending = false;
        auto* playLayer = PlayLayer::get();
        if (!playLayer) {
            failJob("startRecording", "PlayLayer is not ready for the next soak cycle");
            return;
        }
        // Clear the death flag before resetting so the level restart is not
        // mistaken for a death discard.
        resetCaptureState();
        playLayer->resetLevelFromStart();
        g_state.stopping = false;
        g_state.started = false;
        std::string error;
        if (!startRecordingWithSettings(g_state.settings, error)) {
            if (error == "recorder is busy") {
                g_state.soakPending = true;
                g_state.soakPendingSince = std::chrono::steady_clock::now();
                return;
            }
            failJob("startRecording", error);
        }
        return;
    }

    if (g_state.stopping && g_state.job.probeStartWhileFinalizing && !g_state.overlapProbeDone) {
        if (Recorder::get().isBusy()) {
            std::string probeError;
            auto started = startRecordingWithSettings(g_state.settings, probeError);
            g_state.overlapProbeDone = true;
            g_state.overlapProbeRejected = !started;
            g_state.overlapProbeError = probeError;
            geode::log::info("PLAYTEST overlap_probe started={} error={}", started, probeError);
            if (started) {
                // Unexpected: stop the accidental recording so cleanup can proceed.
                stopRecordingForPlaytest(true);
            }
        }
    }
    if (!g_state.started || g_state.stopping) return;
    if (g_state.job.timeoutSeconds <= 0.0) return;
    auto elapsed = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - g_state.startedSteady
    ).count();
    if (elapsed <= g_state.job.timeoutSeconds) return;

    // This is a safety valve, not scripted input: actions and completion are
    // still scheduled in game time. A stalled game must still produce a report.
    g_state.timedOut = true;
    requestStop("harnessTimeout");
}

void onRecordingStarted() {
    if (!g_state.active || g_state.started) return;
    g_state.started = true;
    g_state.startedSteady = std::chrono::steady_clock::now();
    g_state.capturedFrames = 0;
    g_state.nextAction = 0;
    if (g_state.job.soakCycles > 0) ++g_state.soakStartedCycles;
    geode::log::info("PLAYTEST recording_started path={} cycle={}", g_state.outputPath,
                     g_state.soakStartedCycles);
}

void onLevelComplete() {
    if (!g_state.active) return;
    g_state.completed = true;
    auto const fps = std::max<uint32_t>(1, g_state.settings.fps);
    auto const extra = static_cast<uint64_t>(
        std::llround(g_state.settings.endscreenSeconds * static_cast<double>(fps)));
    g_state.completeStopFrame = std::max<uint64_t>(g_state.capturedFrames, 1) + extra;
    if (g_state.job.endMode == EndMode::RecorderStop &&
        g_state.job.musicStopAfterSeconds > 0.0) {
        auto const musicFrames = static_cast<uint64_t>(std::llround(
            g_state.job.musicStopAfterSeconds * static_cast<double>(fps)));
        g_state.musicStopFrame = g_state.capturedFrames + musicFrames;
        g_state.musicStopped = false;
        geode::log::info("PLAYTEST music_stop_scheduled frame={}", g_state.musicStopFrame);
    }
    geode::log::info("PLAYTEST level_complete frame={} stopFrame={}", g_state.capturedFrames,
                     g_state.completeStopFrame);
}

void onPlayerDeath() {
    if (!g_state.active || g_state.stopping || g_state.reportWritten) return;
    if (g_state.job.endMode != EndMode::OnDeath) return;
    if (!g_state.deathObserved) {
        g_state.deathObserved = true;
        geode::log::info("PLAYTEST death frame={}", g_state.capturedFrames);
    }
}

void onRespawn(bool discarded) {
    if (!g_state.active || g_state.stopping || g_state.reportWritten) return;
    if (discarded) {
        ++g_state.discards;
        ++g_state.deathsSeen;
    }
    if (g_state.job.endMode != EndMode::OnDeath || !g_state.deathObserved ||
        g_state.deathStopFrame > 0) {
        return;
    }
    // `resetLevel` performs the automatic discard for a death. Arming the stop
    // here guarantees the final recording contains only the respawned attempt.
    if (!discarded) return;
    if (g_state.deathsSeen < g_state.job.deathCount) return;
    g_state.deathStopFrame = g_state.capturedFrames + g_state.job.deathDelayFrames;
    geode::log::info("PLAYTEST respawn frame={} stopFrame={} discards={}", g_state.capturedFrames,
                     g_state.deathStopFrame, g_state.discards);
}

void onQuit() {
    if (!g_state.active || g_state.reportWritten) return;
    if (g_state.stopping || g_state.completed) {
        // A completed level also leaves the PlayLayer when the player exits.
        // Let the recorder's completion callback write the final report.
        return;
    }
    // Quitting discards the take, so the requested output path is not a real
    // artifact.
    g_state.outputPath.clear();
    finish(true, "quit", "onQuit");
}

void onRecordingComplete(bool ok, std::string const& message, std::string const& path) {
    if (!g_state.active || g_state.reportWritten) return;
    if (!g_state.started) {
        failJob("startRecording", message.empty() ? "recording did not start" : message);
        return;
    }
    if (!path.empty()) g_state.outputPath = path;
    if (g_state.timedOut) {
        finish(false, "timeout", "harnessTimeout", "harness timeout elapsed");
        return;
    }
    if (!ok) {
        finish(false, "failed", g_state.reason.empty() ? "recordingFailed" : g_state.reason, message);
        return;
    }
    if (g_state.job.soakCycles > 0) {
        if (!path.empty()) g_state.soakOutputs.push_back(path);
        if (g_state.soakStartedCycles < g_state.job.soakCycles) {
            geode::log::info("PLAYTEST soak_cycle_done cycle={} path={}",
                             g_state.soakStartedCycles, path);
            g_state.soakPending = true;
            g_state.soakPendingSince = std::chrono::steady_clock::now();
            g_state.stopping = false;
            g_state.started = false;
            g_state.outputPath.clear();
            return;
        }
        if (!g_state.soakOutputs.empty()) g_state.outputPath = g_state.soakOutputs.back();
        finish(true, "completed", "soakComplete");
        return;
    }
    if (g_state.outcome.empty()) {
        g_state.outcome = g_state.completed ? "completed" : "stopped";
    }
    finish(true, g_state.outcome, g_state.reason.empty() ? "recordingComplete" : g_state.reason);
}

void onRecorderError(std::string const& error) {
    if (!g_state.active || g_state.reportWritten) return;
    g_state.stopping = true;
    finish(false, "error", "recorderError", error);
}

void onRecordButtonProbe(float x, float y, float width, float height,
                         float screenWidth, float screenHeight) {
    if (!g_state.active || g_state.reportWritten) return;
    g_state.recordButtonSeen = true;
    g_state.buttonX = x;
    g_state.buttonY = y;
    g_state.buttonWidth = width;
    g_state.buttonHeight = height;
    g_state.screenWidth = screenWidth;
    g_state.screenHeight = screenHeight;
}

void onLevelInfoControlProbe(int tag, float left, float bottom, float right, float top) {
    if (!g_state.active || g_state.reportWritten) return;
    g_state.levelInfoControls.push_back({tag, left, bottom, right, top});
}

void onNotification(std::string const& text, std::string const& icon) {
    if (!g_state.active || g_state.reportWritten) return;
    g_state.notifications.emplace_back(text, icon);
}

bool consumeAutoRecordButtonRequest() {
    if (!g_state.active || !g_state.viaRecordButton || g_state.recordButtonRequestConsumed ||
        g_state.reportWritten) return false;
    g_state.recordButtonRequestConsumed = true;
    return true;
}

bool ownsRecordButtonStart() {
    return g_state.active && g_state.viaRecordButton && !g_state.reportWritten;
}

} // namespace vaapi_recorder::playtest

#endif
