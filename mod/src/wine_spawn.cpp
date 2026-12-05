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

} // namespace

bool spawnHelper(LaunchInfo const& info, std::string& error) {
    // Wine's `start /unix` cannot pass a program or argument containing spaces,
    // even when quoted. Keep the command line itself space-free and move every
    // user-controlled value into a generated shell script. Both Wine and the
    // helper share the sandbox's /tmp (Z:\tmp from the Windows side).
    const std::string name = "vaapi-recorder-launch-" + std::to_string(info.token) + ".sh";
    const std::string windowsScript = "Z:\\tmp\\" + name;
    const std::string unixScript = "/tmp/" + name;

    std::ostringstream script;
    script << "#!/bin/sh\n";
    script << "rm -f -- " << shellQuote(unixScript) << "\n";
    script << "exec " << shellQuote(info.helperPath);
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

    {
        std::ofstream out(windowsScript, std::ios::binary | std::ios::trunc);
        if (!out) {
            error = "could not create helper launch script " + windowsScript;
            return false;
        }
        out << script.str();
        out.close();
        if (!out) {
            error = "could not write helper launch script " + windowsScript;
            return false;
        }
    }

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
        return false;
    }

    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

} // namespace vaapi_recorder
