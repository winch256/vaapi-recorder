#pragma once

// Minimal stand-in for the Geode logging header so the async IPC wrapper can be
// exercised on Linux without linking the full Geode SDK.
#include <fmt/format.h>

#include <cstdio>
#include <utility>

namespace geode::log {

template <typename... Args>
void debug(fmt::format_string<Args...> format, Args&&... args) {
    auto message = fmt::format(format, std::forward<Args>(args)...);
    std::fprintf(stderr, "[ipc-test] %s\n", message.c_str());
}

} // namespace geode::log
