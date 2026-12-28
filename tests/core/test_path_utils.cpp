#include <catch2/catch_all.hpp>

#include <core/path_utils.hpp>

#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>

using namespace usd_vk;

namespace {

void setProcessEnv(const char* name, const char* value) {
#if defined(_WIN32)
    (void)_putenv_s(name, value ? value : "");
#else
    if (value != nullptr) {
        (void)setenv(name, value, 1);
    } else {
        (void)unsetenv(name);
    }
#endif
}

struct ScopedEnvVar {
    std::string key;
    std::optional<std::string> previous;

    explicit ScopedEnvVar(std::string envName, const char* newValue)
        : key(std::move(envName)), previous(getEnvVar(key.c_str())) {
        setProcessEnv(key.c_str(), newValue);
    }

    ~ScopedEnvVar() { setProcessEnv(key.c_str(), previous ? previous->c_str() : nullptr); }

    ScopedEnvVar(const ScopedEnvVar&) = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;
};

} // namespace

TEST_CASE("PathUtils: getEnvVar handles null, empty, unset, empty-value, and populated variables", "[core][path]") {
    SECTION("Null and empty names return std::nullopt") {
        REQUIRE_FALSE(getEnvVar(nullptr).has_value());
        REQUIRE_FALSE(getEnvVar("").has_value());
    }

    SECTION("Unset variable returns std::nullopt") {
        constexpr const char* kMissingVar = "USD_VK_TEST_DEFINITELY_UNSET_ENV_VAR_9821";
        ScopedEnvVar guard(kMissingVar, nullptr);
        REQUIRE_FALSE(getEnvVar(kMissingVar).has_value());
    }

    SECTION("Empty value returns std::nullopt") {
        constexpr const char* kEmptyVar = "USD_VK_TEST_EMPTY_ENV_VAR_9821";
        ScopedEnvVar guard(kEmptyVar, "");
        REQUIRE_FALSE(getEnvVar(kEmptyVar).has_value());
    }

    SECTION("Populated variable returns exact value including Windows drive-letter colons") {
        constexpr const char* kPopulatedVar = "USD_VK_TEST_POPULATED_ENV_VAR_9821";
        ScopedEnvVar guard(kPopulatedVar, "D:/assets/libraries;C:/other/path");
        const auto val = getEnvVar(kPopulatedVar);
        REQUIRE(val.has_value());
        REQUIRE(*val == "D:/assets/libraries;C:/other/path");
    }
}

TEST_CASE("PathUtils: getExecutablePath, getExecutableDirectory, and toLowerAscii", "[core][path]") {
    const auto exePath = getExecutablePath();
    const auto exeDir = getExecutableDirectory();
    REQUIRE_FALSE(exePath.empty());
    REQUIRE(std::filesystem::exists(exePath));
    REQUIRE(exeDir == exePath.parent_path());

    REQUIRE(toLowerAscii("OpenUSD_26.11.1/ALab.USDA") == "openusd_26.11.1/alab.usda");
    REQUIRE(toLowerAscii("").empty());
}
