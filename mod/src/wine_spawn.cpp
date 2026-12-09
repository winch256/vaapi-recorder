#include "wine_spawn.hpp"

#include <Geode/loader/Log.hpp>

#include <windows.h>

#include <fstream>
#include <sstream>
#include <string>

namespace vaapi_recorder {

namespace {

/// Quotes one argument for /bin/sh. Single quotes preserve spaces and every
/// shell metacharacter; embedded quotes use the standard close/escape/reopen
/// sequence.
std::string shellQuote(std::string const& value) {
    std::string quoted = "'";
    for (char c : value) {
        if (c == '\'') {
            quoted += "'\\''";
        } else {
            quoted.push_back(c);
        }
    }
    quoted.push_back('\'');
    return quoted;
}

void appendArg(std::ostringstream& script, char const* name, std::string const& value) {
    script << ' ' << name << ' ' << shellQuote(value);
}

void appendArg(std::ostringstream& script, char const* name, uint64_t value) {
    script << ' ' << name << ' ' << value;
}

std::string trimTrailingNewlines(std::string value) {
    while (!value.empty() && (value.back() == '\n' || value.back() == '\r')) {
        value.pop_back();
    }
    return value;
}

bool writeFile(std::string const& path, std::string const& contents, std::string& error) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        error = "could not create helper launch script " + path;
        return false;
    }
    out << contents;
    out.close();
    if (!out) {
        error = "could not write helper launch script " + path;
        return false;
    }
    return true;
}

bool readFile(std::string const& path, std::string& contents) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::ostringstream buffer;
    buffer << in.rdbuf();
    contents = buffer.str();
    return true;
}

enum class LaunchOutcome {
    Ok,
    ChmodFailed,
    Failed,
};

/// Writes and starts one launch script. The script chmods the helper before
/// execing it and reports the result through a small status file, so the mod
/// can surface a permission error instead of just timing out on the IPC socket.
LaunchOutcome launchWithHelper(
    LaunchInfo const& info, std::string const& helperPath, std::string& error
) {
    // Wine's `start /unix` cannot pass a program or argument containing spaces,
    // even when quoted. Keep the command line itself space-free and move every
    // user-controlled value into a generated shell script. Both Wine and the
    // helper share the sandbox's /tmp (Z:\tmp from the Windows side).
    const std::string name = "vaapi-recorder-launch-" + std::to_string(info.token) + ".sh";
    const std::string windowsScript = "Z:\\tmp\\" + name;
    const std::string unixScript = "/tmp/" + name;

    const std::string statusName =
        "vaapi-recorder-launch-" + std::to_string(info.token) + ".status";
    const std::string windowsStatus = "Z:\\tmp\\" + statusName;
    const std::string unixStatus = "/tmp/" + statusName;

    std::ostringstream script;
    script << "#!/bin/sh\n";
    script << "rm -f -- " << shellQuote(unixScript) << ' '
           << shellQuote(unixStatus) << "\n";
    script << "helper=" << shellQuote(helperPath) << "\n";
    script << "if ! chmod 0755 -- \"$helper\" 2>/dev/null; then\n";
    script << "    printf 'chmod 0755 failed for %s\\n' \"$helper\" > "
           << shellQuote(unixStatus) << "\n";
    script << "    exit 126\n";
    script << "fi\n";
    script << "printf 'ok\\n' > " << shellQuote(unixStatus) << "\n";
    script << "exec \"$helper\"";
    appendArg(script, "--port", static_cast<uint64_t>(info.port));
    appendArg(script, "--audio-port", static_cast<uint64_t>(info.audioPort));
    appendArg(script, "--token", info.token);
    appendArg(script, "--width", static_cast<uint64_t>(info.width));
    appendArg(script, "--height", static_cast<uint64_t>(info.height));
    appendArg(script, "--fps", static_cast<uint64_t>(info.fps));
    appendArg(script, "--codec", static_cast<uint64_t>(info.codec));
    appendArg(script, "--global-quality", static_cast<uint64_t>(info.quality));
    appendArg(script, "--async-depth", static_cast<uint64_t>(info.asyncDepth));
    appendArg(script, "--b-depth", static_cast<uint64_t>(info.bDepth));
    appendArg(script, "--gop", static_cast<uint64_t>(info.gop));
    appendArg(script, "--tiles", std::to_string(info.tileColumns) + "x" +
                                     std::to_string(info.tileRows));
    appendArg(script, "--tile-groups", static_cast<uint64_t>(info.tileGroups));
    appendArg(script, "--output", info.output);
    appendArg(script, "--ffmpeg", info.ffmpegPath);
    appendArg(script, "--device", info.device);
    if (!info.sessionLog.empty()) appendArg(script, "--log", info.sessionLog);
    if (info.debugTiming) script << " --debug-timing";
    script << '\n';

    if (!writeFile(windowsScript, script.str(), error)) return LaunchOutcome::Failed;

    // /bin/sh and /tmp/... are space-free, so Wine's `start /unix` can launch
    // them; the script handles the actual helper path and arguments.
    std::string commandLine =
        "C:\\windows\\system32\\cmd.exe /c start /unix /bin/sh " + unixScript;
    geode::log::debug("Launching helper via {}: {}", unixScript, script.str());

    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;

    PROCESS_INFORMATION process{};
    BOOL ok = CreateProcessA(
        "C:\\windows\\system32\\cmd.exe",
        commandLine.data(),
        nullptr,
        nullptr,
        FALSE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &startup,
        &process
    );
    if (!ok) {
        error = "CreateProcessA failed: " + std::to_string(GetLastError());
        return LaunchOutcome::Failed;
    }

    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);

    // The script writes the status before exec, so this normally completes in
    // a few milliseconds. On an unexpectedly slow filesystem, continue and let
    // the ordinary IPC connect timeout report the failure.
    std::string status;
    for (int attempt = 0; attempt < 200; ++attempt) {
        if (readFile(windowsStatus, status)) {
            status = trimTrailingNewlines(status);
            if (!status.empty()) break;
        }
        Sleep(10);
    }

    if (status.empty()) {
        geode::log::warn(
            "Helper launch status file did not appear; continuing to wait for the socket"
        );
        return LaunchOutcome::Ok;
    }

    DeleteFileA(windowsStatus.c_str());
    if (status == "ok") return LaunchOutcome::Ok;

    error = status;
    return LaunchOutcome::ChmodFailed;
}

} // namespace

bool spawnHelper(LaunchInfo const& info, std::string& error) {
    std::string primaryError;
    const auto outcome = launchWithHelper(info, info.helperPath, primaryError);
    if (outcome == LaunchOutcome::Ok) return true;

    if (outcome == LaunchOutcome::ChmodFailed &&
        !info.helperFallbackPath.empty() &&
        info.helperFallbackPath != info.helperPath) {
        geode::log::warn(
            "Bundled helper could not be made executable ({}); trying installer-managed {}",
            primaryError, info.helperFallbackPath
        );
        std::string fallbackError;
        if (launchWithHelper(info, info.helperFallbackPath, fallbackError) ==
            LaunchOutcome::Ok) {
            return true;
        }
        error = "helper could not be launched. Bundled: " + primaryError +
            "; installer-managed: " + fallbackError;
        return false;
    }

    error = primaryError.empty() ? "helper could not be launched" : primaryError;
    if (outcome == LaunchOutcome::ChmodFailed) {
        error += ". Set 'Helper Unix Path' to an executable helper or reinstall "
                 "with scripts/install.sh.";
    }
    return false;
}

} // namespace vaapi_recorder
