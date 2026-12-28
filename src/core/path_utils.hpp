#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace usd_vk {

/**
 * @brief Return the absolute path to the currently running executable (Linux/macOS/Windows).
 *        Returns an empty path if the OS query fails.
 */
[[nodiscard]] std::filesystem::path getExecutablePath();

/**
 * @brief Return the parent directory of the currently running executable, or empty on failure.
 */
[[nodiscard]] std::filesystem::path getExecutableDirectory();

/**
 * @brief Return the value of environment variable `name` if set and non-empty (MSVC-safe).
 */
[[nodiscard]] std::optional<std::string> getEnvVar(const char* name);

/**
 * @brief Convert ASCII characters in `input` to lowercase without signed-char UB or sign warnings.
 */
[[nodiscard]] std::string toLowerAscii(std::string_view input);

} // namespace usd_vk
