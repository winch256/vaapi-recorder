#include "wine_spawn.hpp"

#include <Geode/loader/Log.hpp>

#include <windows.h>

#include <sstream>
#include <string>

namespace vaapi_recorder {

bool spawnHelper(LaunchInfo const& info, std::string& error) {
    std::ostringstream args;
    args << " /c start /unix " << info.helperPath
         << " --port " << info.port
         << " --audio-port " << info.audioPort
         << " --token " << info.token
         << " --width " << info.width
         << " --height " << info.height
         << " --fps " << info.fps
         << " --codec " << info.codec
         << " --global-quality " << info.quality
         << " --async-depth " << info.asyncDepth
         << " --b-depth " << info.bDepth
         << " --gop " << info.gop
         << " --tiles " << info.tileColumns << "x" << info.tileRows
         << " --tile-groups " << info.tileGroups
         << " --output " << info.output
         << " --ffmpeg " << info.ffmpegPath
         << " --device " << info.device;
    if (info.debugTiming) args << " --debug-timing";

    std::string commandLine = "C:\\windows\\system32\\cmd.exe" + args.str();
    geode::log::debug("Launching helper: {}", commandLine);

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
