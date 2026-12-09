#pragma once

#include <Geode/Result.hpp>

#include <optional>
#include <string>
#include <string_view>

namespace vaapi_recorder {

/// Convert a path as seen by the Windows mod (or an already-Unix path) into an
/// absolute path inside the Bottles/Wine sandbox.
///
/// Supported inputs:
/// - `Z:\foo` / `Z:/foo` -> `/foo`
/// - `C:\foo` / `C:/foo` -> `<WINEPREFIX>/drive_c/foo`
/// - Other absolute Windows drive paths are handed to Wine's
///   `wine_get_unix_file_name` when available.
/// - Existing Unix paths (`/foo`) have `\` normalized to `/`.
///
/// Returns an error string instead of throwing. Relative paths and paths whose
/// Wine prefix cannot be determined are rejected.
geode::Result<std::string> toSandboxPath(std::string_view path);

/// Read a value written by `scripts/install.sh` into
/// `geode/config/<mod-id>/install-defaults.json`. Returns `nullopt` when the
/// file or key is missing.
std::optional<std::string> installDefault(std::string_view key);

/// Verify that `unixPath` exists and is a regular file. `label` is used in the
/// returned error message for a clear notification.
geode::Result<std::string> requireSandboxFile(
    std::string const& unixPath, std::string_view label
);

/// Create `unixPath` if needed and verify that it is a directory.
geode::Result<std::string> requireSandboxDirectory(
    std::string const& unixPath, std::string_view label
);

} // namespace vaapi_recorder
