#include <catch2/catch_all.hpp>

#include <core/logger.hpp>
#include <spdlog/sinks/ostream_sink.h>

#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace usd_vk;

namespace {

struct ScopedLoggerReset {
    ScopedLoggerReset() {
        Logger::shutdown();
        Logger::setLevel(spdlog::level::info);
    }
    ~ScopedLoggerReset() {
        Logger::shutdown();
        Logger::setLevel(spdlog::level::info);
    }
};

struct ScopedLogCapture {
    std::ostringstream stream;
    std::shared_ptr<spdlog::sinks::ostream_sink_mt> sink;

    ScopedLogCapture() {
        sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(stream);
        sink->set_pattern("[%l] %v");
        REQUIRE(Logger::get() != nullptr);
        Logger::get()->sinks().push_back(sink);
    }

    ~ScopedLogCapture() {
        if (auto logger = Logger::get()) {
            std::erase(logger->sinks(), sink);
        }
    }

    ScopedLogCapture(const ScopedLogCapture&) = delete;
    ScopedLogCapture& operator=(const ScopedLogCapture&) = delete;

    [[nodiscard]] std::string str() const {
        return stream.str();
    }
};

} // namespace

TEST_CASE("Logger: Lifecycle init, idempotent double-init, and shutdown/re-init", "[core][logger]") {
    ScopedLoggerReset guard;

    SECTION("Starts uninitialized after shutdown and logging is a safe no-op") {
        REQUIRE_FALSE(Logger::isInitialized());
        REQUIRE(Logger::get() == nullptr);
        REQUIRE(spdlog::get("usd_vk") == nullptr);

        REQUIRE_NOTHROW(Logger::trace("uninitialized trace"));
        REQUIRE_NOTHROW(Logger::debug("uninitialized debug"));
        REQUIRE_NOTHROW(Logger::info("uninitialized info"));
        REQUIRE_NOTHROW(Logger::warn("uninitialized warn {}", 123));
        REQUIRE_NOTHROW(Logger::error("uninitialized error {}", "safe"));
        REQUIRE_NOTHROW(Logger::critical("uninitialized critical {}", true));
        REQUIRE_NOTHROW(Logger::info(static_cast<const char*>(nullptr)));
    }

    SECTION("Init registers usd_vk logger once and second init is idempotent") {
        Logger::init();
        REQUIRE(Logger::isInitialized());
        REQUIRE(Logger::get() != nullptr);

        auto firstPtr = Logger::get();
        REQUIRE(spdlog::get("usd_vk") == firstPtr);

        // Calling init() again must not throw or recreate the logger
        REQUIRE_NOTHROW(Logger::init());
        REQUIRE(Logger::get() == firstPtr);
    }

    SECTION("Shutdown drops usd_vk from spdlog registry so re-init succeeds cleanly") {
        Logger::init();
        REQUIRE(Logger::isInitialized());
        REQUIRE(spdlog::get("usd_vk") != nullptr);

        Logger::shutdown();
        REQUIRE_FALSE(Logger::isInitialized());
        REQUIRE(Logger::get() == nullptr);
        REQUIRE(spdlog::get("usd_vk") == nullptr);

        // Re-initialization after shutdown must succeed without double-register errors
        Logger::init();
        REQUIRE(Logger::isInitialized());
        REQUIRE(Logger::get() != nullptr);
        REQUIRE(spdlog::get("usd_vk") == Logger::get());
    }
}

TEST_CASE("Logger: Level filtering works end-to-end", "[core][logger]") {
    ScopedLoggerReset guard;

    Logger::init();
    ScopedLogCapture captured;

    SECTION("Warn level suppresses trace/debug/info and emits warn/error/critical") {
        Logger::setLevel(spdlog::level::warn);
        REQUIRE(Logger::getLevel() == spdlog::level::warn);

        Logger::trace("hidden_trace");
        Logger::debug("hidden_debug");
        Logger::info("hidden_info");
        Logger::warn("visible_warn");
        Logger::error("visible_error");
        Logger::critical("visible_critical");

        const std::string out = captured.str();
        REQUIRE(out.find("hidden_trace") == std::string::npos);
        REQUIRE(out.find("hidden_debug") == std::string::npos);
        REQUIRE(out.find("hidden_info") == std::string::npos);
        REQUIRE(out.find("visible_warn") != std::string::npos);
        REQUIRE(out.find("visible_error") != std::string::npos);
        REQUIRE(out.find("visible_critical") != std::string::npos);
    }

    SECTION("Trace level emits all six severity levels") {
        Logger::setLevel(spdlog::level::trace);
        REQUIRE(Logger::getLevel() == spdlog::level::trace);

        Logger::trace("msg_trace");
        Logger::debug("msg_debug");
        Logger::info("msg_info");
        Logger::warn("msg_warn");
        Logger::error("msg_error");
        Logger::critical("msg_critical");

        const std::string out = captured.str();
        REQUIRE(out.find("msg_trace") != std::string::npos);
        REQUIRE(out.find("msg_debug") != std::string::npos);
        REQUIRE(out.find("msg_info") != std::string::npos);
        REQUIRE(out.find("msg_warn") != std::string::npos);
        REQUIRE(out.find("msg_error") != std::string::npos);
        REQUIRE(out.find("msg_critical") != std::string::npos);
    }
}

TEST_CASE("Logger: Variadic fmt::format_string logging under C++23", "[core][logger]") {
    ScopedLoggerReset guard;

    Logger::init();
    Logger::setLevel(spdlog::level::trace);
    ScopedLogCapture captured;

    SECTION("All formatted overloads compile and emit expected values") {
        Logger::trace("trace={} hex={:#x}", 1, 255);
        Logger::debug("debug={:.2f}", 3.14159);
        Logger::info("info={} name={}", 42, "openpbr");
        Logger::warn("warn={} flag={}", -7, true);
        Logger::error("error={} count={}", "bad_stage", 0);
        Logger::critical("critical={} code={}", "oom", 99);

        const std::string out = captured.str();
        REQUIRE(out.find("trace=1 hex=0xff") != std::string::npos);
        REQUIRE(out.find("debug=3.14") != std::string::npos);
        REQUIRE(out.find("info=42 name=openpbr") != std::string::npos);
        REQUIRE(out.find("warn=-7 flag=true") != std::string::npos);
        REQUIRE(out.find("error=bad_stage count=0") != std::string::npos);
        REQUIRE(out.find("critical=oom code=99") != std::string::npos);
    }

    SECTION("Plain strings with literal braces and UTF-8 log safely without format errors") {
        const std::string dynamicMsg = "literal braces {not_a_placeholder}";
        Logger::info(dynamicMsg);
        Logger::info("UTF-8: Hello 世界");

        const std::string out = captured.str();
        REQUIRE(out.find("literal braces {not_a_placeholder}") != std::string::npos);
        REQUIRE(out.find("UTF-8: Hello 世界") != std::string::npos);
    }
}
