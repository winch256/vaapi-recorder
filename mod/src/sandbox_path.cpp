#include "sandbox_path.hpp"

#include <Geode/loader/Log.hpp>
#include <Geode/loader/Mod.hpp>
#include <Geode/utils/file.hpp>
#include <Geode/utils/string.hpp>

#include <asp/fs/fs.hpp>
#include <asp/fs/Path.hpp>

#include <windows.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <string>

namespace vaapi_recorder {

namespace {

std::string trim(std::string_view value) {
    size_t begin = 0;
    while (begin < value.size() &&
           std::isspace(static_cast<unsigned char>(value[begin]))) {
        ++begin;
    }
    size_t end = value.size();
    while (end > begin &&
           std::isspace(static_cast<unsigned char>(value[end - 1]))) {
        --end;
    }
    return std::string(value.substr(begin, end - begin));
}

/// Replace `\` with `/`, collapse repeated separators, and drop a trailing
/// separator (except for the filesystem root).
std::string normalizeSlashes(std::string value) {
    std::string result;
    result.reserve(value.size());
    bool previousSlash = false;
    for (char c : value) {
        const char out = c == '\\' ? '/' : c;
        if (out == '/') {
            if (previousSlash) continue;
            previousSlash = true;
        } else {
            previousSlash = false;
        }
        result.push_back(out);
    }
    if (result.size() > 1 && result.back() == '/') result.pop_back();
    return result;
}

/// Wine exports this helper from kernel32 (see winbase.h). It is not present on
/// real Windows, so resolve it dynamically and fall back to prefix-based
/// conversion.
using WineGetUnixFileName = char* (__cdecl*)(wchar_t const*);

WineGetUnixFileName wineGetUnixFileName() {
    static auto function = []() -> WineGetUnixFileName {
        HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
        if (!kernel32) return nullptr;
        return reinterpret_cast<WineGetUnixFileName>(
            GetProcAddress(kernel32, "wine_get_unix_file_name")
        );
    }();
    return function;
}

std::optional<std::string> wineUnixPath(std::wstring const& path) {
    const auto function = wineGetUnixFileName();
    if (!function) return std::nullopt;

    char* raw = function(path.c_str());
    if (!raw) return std::nullopt;

    std::string result(raw);
    HeapFree(GetProcessHeap(), 0, raw);
    return result;
}

std::optional<std::string> modulePath() {
    // Resolve the module that owns this code (the mod DLL) rather than the
    // process executable, so the derived prefix is always the one the mod is
    // actually loaded from.
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&modulePath),
            &module
        )) {
        return std::nullopt;
    }

    std::array<wchar_t, 32768> buffer{};
    const DWORD length = GetModuleFileNameW(
        module, buffer.data(), static_cast<DWORD>(buffer.size())
    );
    if (length == 0 || length >= buffer.size()) return std::nullopt;

    auto utf8 = geode::utils::string::wideToUtf8(
        std::wstring_view(buffer.data(), length)
    );
    if (utf8.empty()) return std::nullopt;
    return utf8;
}

std::optional<std::string> prefixFromModulePath() {
    auto module = modulePath();
    if (!module) return std::nullopt;

    // Long paths can arrive with the extended-length prefix. It is not part of
    // the host path and would corrupt the derived prefix.
    if (module->starts_with("\\\\?\\")) module->erase(0, 4);

    // Under Wine this turns the DOS path into the real host path. On real
    // Windows the function is absent, so also handle paths that already
    // contain a drive_c component.
    if (auto unix = wineUnixPath(geode::utils::string::utf8ToWide(*module))) {
        auto lower = *unix;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        if (auto pos = lower.find("/drive_c/"); pos != std::string::npos) {
            return unix->substr(0, pos);
        }
        return std::nullopt;
    }

    auto lower = *module;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    if (auto pos = lower.find("\\drive_c\\"); pos != std::string::npos) {
        return module->substr(0, pos);
    }
    if (auto pos = lower.find("/drive_c/"); pos != std::string::npos) {
        return module->substr(0, pos);
    }
    return std::nullopt;
}

std::optional<std::string> currentWinePrefix() {
    auto sanitize = [](std::string prefix) -> std::optional<std::string> {
        prefix = normalizeSlashes(std::move(prefix));
        if (prefix.empty() || prefix.front() != '/') return std::nullopt;
        return prefix;
    };

    if (const char* env = std::getenv("WINEPREFIX"); env && *env) {
        if (auto prefix = sanitize(env)) return prefix;
    }
    if (auto derived = prefixFromModulePath()) {
        if (auto prefix = sanitize(*derived)) return prefix;
    }
    if (auto seeded = installDefault("winePrefix"); seeded && !seeded->empty()) {
        if (auto prefix = sanitize(*seeded)) return prefix;
    }
    return std::nullopt;
}

std::string toDosPath(std::string_view unixPath) {
    std::string result = "Z:";
    result.reserve(unixPath.size() + 2);
    for (char c : unixPath) {
        result.push_back(c == '/' ? '\\' : c);
    }
    return result;
}

} // namespace

std::optional<std::string> installDefault(std::string_view key) {
    if (!geode::Mod::get()) return std::nullopt;

    auto path = geode::Mod::get()->getConfigDir(false) / "install-defaults.json";
    if (!asp::fs::exists(path)) return std::nullopt;

    auto json = geode::utils::file::readJson(path);
    if (json.isErr()) {
        geode::log::warn(
            "Could not read {}: {}", path.string(), json.unwrapErr()
        );
        return std::nullopt;
    }

    auto value = json.unwrap();
    const std::string keyString(key);
    if (!value.isObject() || !value.contains(keyString)) return std::nullopt;

    auto text = value[keyString].asString();
    if (text.isErr()) return std::nullopt;
    auto result = text.unwrap();
    if (result.empty()) return std::nullopt;
    return result;
}

geode::Result<std::string> toSandboxPath(std::string_view path) {
    std::string input = trim(path);

    // Accept a path pasted with surrounding quotes.
    if (input.size() >= 2 && input.front() == '"' && input.back() == '"') {
        input = input.substr(1, input.size() - 2);
    }

    // Strip the extended-length path prefix. `\\?\UNC\...` still isn't
    // meaningful in the sandbox, so leave that for the error below.
    if (input.starts_with("\\\\?\\")) {
        input.erase(0, 4);
        if (input.starts_with("UNC\\")) {
            return geode::Err(
                "network (UNC) paths are not supported; use a Z: path or a Unix path"
            );
        }
    }

    if (input.empty()) {
        return geode::Err(std::string("path is empty"));
    }

    if (input.size() >= 2 && input[1] == ':' &&
        std::isalpha(static_cast<unsigned char>(input[0]))) {
        const char drive = static_cast<char>(
            std::tolower(static_cast<unsigned char>(input[0]))
        );
        std::string_view rest = std::string_view(input).substr(2);
        if (rest.empty() || (rest.front() != '\\' && rest.front() != '/')) {
            return geode::Err(
                "Windows drive paths must be absolute, for example C:\\folder"
            );
        }

        std::string tail = normalizeSlashes(std::string(rest));
        if (tail.empty()) tail = "/";

        if (drive == 'z') {
            return geode::Ok(tail);
        }

        if (drive == 'c') {
            if (auto prefix = currentWinePrefix()) {
                return geode::Ok(normalizeSlashes(*prefix + "/drive_c" + tail));
            }
            if (auto unix = wineUnixPath(geode::utils::string::utf8ToWide(input))) {
                return geode::Ok(normalizeSlashes(*unix));
            }
            return geode::Err(
                "cannot convert a C: path because WINEPREFIX is not set and the "
                "Wine prefix could not be derived from the game path"
            );
        }

        // Other drives live under the prefix's dosdevices directory. Let Wine
        // resolve the exact path when possible.
        if (auto unix = wineUnixPath(geode::utils::string::utf8ToWide(input))) {
            return geode::Ok(normalizeSlashes(*unix));
        }
        return geode::Err(
            std::string("unsupported Windows drive '") + drive +
            ":' (use a Z: path or a path on the C: drive)"
        );
    }

    if (input.starts_with("//") || input.starts_with("\\\\")) {
        return geode::Err(
            "network (UNC) paths are not supported; use a Z: path or a Unix path"
        );
    }

    // `asp::fs::Path` stores Windows paths with `\` separators, including Unix
    // paths that were flattened by makePreferred(). Treat a single leading
    // separator as an already-Unix sandbox path.
    if (input.front() == '/' || input.front() == '\\') {
        return geode::Ok(normalizeSlashes(input));
    }

    return geode::Err(
        "path must be absolute: use Z:\\..., C:\\..., or a Linux path starting with /"
    );
}

geode::Result<std::string> requireSandboxFile(
    std::string const& unixPath, std::string_view label
) {
    if (unixPath.empty() || unixPath.front() != '/') {
        return geode::Err(
            std::string(label) + " path is not an absolute sandbox path: " + unixPath
        );
    }

    asp::fs::Path dosPath{toDosPath(unixPath)};
    auto meta = asp::fs::metadata(dosPath);
    if (meta.isErr()) {
        return geode::Err(
            std::string(label) + " not found at " + unixPath + ": " +
            meta.unwrapErr().toString()
        );
    }
    if (!meta.unwrap().isFile()) {
        return geode::Err(
            std::string(label) + " is not a regular file: " + unixPath
        );
    }
    return geode::Ok(unixPath);
}

geode::Result<std::string> requireSandboxDirectory(
    std::string const& unixPath, std::string_view label
) {
    if (unixPath.empty() || unixPath.front() != '/') {
        return geode::Err(
            std::string(label) + " path is not an absolute sandbox path: " + unixPath
        );
    }

    asp::fs::Path dosPath{toDosPath(unixPath)};
    if (asp::fs::exists(dosPath)) {
        auto meta = asp::fs::metadata(dosPath);
        if (meta.isErr()) {
            return geode::Err(
                std::string(label) + " could not be inspected at " + unixPath +
                ": " + meta.unwrapErr().toString()
            );
        }
        if (!meta.unwrap().isDir()) {
            return geode::Err(
                std::string(label) + " is not a directory: " + unixPath
            );
        }
        return geode::Ok(unixPath);
    }

    auto created = asp::fs::createDirAll(dosPath);
    if (created.isErr()) {
        return geode::Err(
            std::string(label) + " could not be created at " + unixPath + ": " +
            created.unwrapErr().toString()
        );
    }
    return geode::Ok(unixPath);
}

} // namespace vaapi_recorder
