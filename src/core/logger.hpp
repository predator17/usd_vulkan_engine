#pragma once

#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace usd_vk {

class Logger {
public:
    static void init();
    static void shutdown();

    static bool isInitialized();
    static std::shared_ptr<spdlog::logger> get();

    static void setLevel(spdlog::level::level_enum level);
    static spdlog::level::level_enum getLevel();

    // Plain message logging (no format parsing; safe with literal braces and null guard)
    static void trace(std::string_view msg) { logMessage(spdlog::level::trace, msg); }
    static void debug(std::string_view msg) { logMessage(spdlog::level::debug, msg); }
    static void info(std::string_view msg) { logMessage(spdlog::level::info, msg); }
    static void warn(std::string_view msg) { logMessage(spdlog::level::warn, msg); }
    static void error(std::string_view msg) { logMessage(spdlog::level::err, msg); }
    static void critical(std::string_view msg) { logMessage(spdlog::level::critical, msg); }

    static void trace(const char* msg) {
        if (msg)
            logMessage(spdlog::level::trace, msg);
    }
    static void debug(const char* msg) {
        if (msg)
            logMessage(spdlog::level::debug, msg);
    }
    static void info(const char* msg) {
        if (msg)
            logMessage(spdlog::level::info, msg);
    }
    static void warn(const char* msg) {
        if (msg)
            logMessage(spdlog::level::warn, msg);
    }
    static void error(const char* msg) {
        if (msg)
            logMessage(spdlog::level::err, msg);
    }
    static void critical(const char* msg) {
        if (msg)
            logMessage(spdlog::level::critical, msg);
    }

    // Compile-time checked formatted logging for spdlog v1.17.0 / {fmt} 12.1.0 under C++23
    template <typename... Args>
        requires(sizeof...(Args) > 0)
    static void trace(fmt::format_string<Args...> fmtStr, Args&&... args) {
        if (auto logger = get()) {
            logger->trace(fmtStr, std::forward<Args>(args)...);
        }
    }

    template <typename... Args>
        requires(sizeof...(Args) > 0)
    static void debug(fmt::format_string<Args...> fmtStr, Args&&... args) {
        if (auto logger = get()) {
            logger->debug(fmtStr, std::forward<Args>(args)...);
        }
    }

    template <typename... Args>
        requires(sizeof...(Args) > 0)
    static void info(fmt::format_string<Args...> fmtStr, Args&&... args) {
        if (auto logger = get()) {
            logger->info(fmtStr, std::forward<Args>(args)...);
        }
    }

    template <typename... Args>
        requires(sizeof...(Args) > 0)
    static void warn(fmt::format_string<Args...> fmtStr, Args&&... args) {
        if (auto logger = get()) {
            logger->warn(fmtStr, std::forward<Args>(args)...);
        }
    }

    template <typename... Args>
        requires(sizeof...(Args) > 0)
    static void error(fmt::format_string<Args...> fmtStr, Args&&... args) {
        if (auto logger = get()) {
            logger->error(fmtStr, std::forward<Args>(args)...);
        }
    }

    template <typename... Args>
        requires(sizeof...(Args) > 0)
    static void critical(fmt::format_string<Args...> fmtStr, Args&&... args) {
        if (auto logger = get()) {
            logger->critical(fmtStr, std::forward<Args>(args)...);
        }
    }

private:
    static void logMessage(spdlog::level::level_enum level, std::string_view msg) {
        if (auto logger = get()) {
            logger->log(level, msg);
        }
    }
};

} // namespace usd_vk
