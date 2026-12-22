#include "logger.hpp"

#include <cstdio>
#include <mutex>

namespace usd_vk {

namespace {
std::mutex s_loggerMutex;
std::shared_ptr<spdlog::logger> s_logger;
spdlog::level::level_enum s_level = spdlog::level::info;
} // namespace

void Logger::init() {
    std::scoped_lock lock(s_loggerMutex);
    if (s_logger) {
        return;
    }

    try {
        // Reuse an already-registered logger if present; otherwise create via stdout_color_mt
        // (which automatically registers "usd_vk" in spdlog's global registry).
        if (auto existing = spdlog::get("usd_vk")) {
            s_logger = std::move(existing);
        } else {
            s_logger = spdlog::stdout_color_mt("usd_vk");
        }

        s_logger->set_level(s_level);
        s_logger->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] %v");
        spdlog::set_default_logger(s_logger);
        s_logger->info("Logger initialized");
    } catch (const spdlog::spdlog_ex& ex) {
        std::fprintf(stderr, "Log init failed: %s\n", ex.what());
    }
}

void Logger::shutdown() {
    std::scoped_lock lock(s_loggerMutex);
    if (s_logger) {
        s_logger->info("Logger shutting down");
        s_logger->flush();
        s_logger.reset();
    }
    spdlog::drop("usd_vk");
}

bool Logger::isInitialized() {
    std::scoped_lock lock(s_loggerMutex);
    return s_logger != nullptr;
}

std::shared_ptr<spdlog::logger> Logger::get() {
    std::scoped_lock lock(s_loggerMutex);
    return s_logger;
}

void Logger::setLevel(spdlog::level::level_enum level) {
    std::scoped_lock lock(s_loggerMutex);
    s_level = level;
    if (s_logger) {
        s_logger->set_level(level);
    }
}

spdlog::level::level_enum Logger::getLevel() {
    std::scoped_lock lock(s_loggerMutex);
    return s_logger ? s_logger->level() : s_level;
}

} // namespace usd_vk
