#include <catch2/catch_all.hpp>
#include <core/path_utils.hpp>
#include <core/timer.hpp>

#include <chrono>
#include <cstdio>
#include <thread>
#include <type_traits>
#include <vector>

using Catch::Approx;
using namespace usd_vk;

TEST_CASE("Timer: Default construction starts near zero", "[core][timer]") {
    Timer timer;
    const double sec = timer.elapsed();
    const double ms  = timer.elapsedMs();

    REQUIRE(sec >= 0.0);
    REQUIRE(sec < 1.0);
    REQUIRE(ms >= 0.0);
    REQUIRE(ms < 1000.0);
}

TEST_CASE("Timer: start() and stop() freeze and resume cleanly", "[core][timer]") {
    Timer timer;
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    timer.stop();

    const double frozenSec = timer.elapsed();
    const double frozenMs  = timer.elapsedMs();
    REQUIRE(frozenSec >= 0.010);
    REQUIRE(frozenSec < 2.0);
    REQUIRE(frozenMs == Approx(frozenSec * 1000.0).margin(1e-6));

    // Calling stop() while already stopped must not overwrite m_end
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    timer.stop();
    REQUIRE(timer.elapsed() == frozenSec);
    REQUIRE(timer.elapsedMs() == frozenMs);

    // Calling start() restarts timing from zero
    timer.start();
    const double immediatelyAfterStart = timer.elapsed();
    REQUIRE(immediatelyAfterStart >= 0.0);
    REQUIRE(immediatelyAfterStart < frozenSec);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    REQUIRE(timer.elapsed() > immediatelyAfterStart);
}

TEST_CASE("Timer: Reset and restart clear elapsed time", "[core][timer]") {
    Timer timer;

    SECTION("Reset clears accumulated elapsed time") {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const double beforeReset = timer.elapsed();
        REQUIRE(beforeReset >= 0.015);

        timer.reset();
        const double afterReset = timer.elapsed();
        REQUIRE(afterReset >= 0.0);
        REQUIRE(afterReset < beforeReset);
        REQUIRE(afterReset < 1.0);
    }

    SECTION("Restart resets running timer cleanly") {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const double beforeRestart = timer.elapsed();
        timer.restart();
        const double afterRestart = timer.elapsed();
        REQUIRE(afterRestart >= 0.0);
        REQUIRE(afterRestart < beforeRestart);
        REQUIRE(afterRestart < 1.0);
    }
}

TEST_CASE("Timer: Elapsed time in seconds and milliseconds", "[core][timer]") {
    Timer timer;

    SECTION("Elapsed increases cumulatively over time") {
        const double t1 = timer.elapsed();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const double t2 = timer.elapsed();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const double t3 = timer.elapsed();

        REQUIRE(t2 > t1);
        REQUIRE(t3 > t2);
        REQUIRE((t2 - t1) >= 0.015);
        REQUIRE((t3 - t1) >= 0.030);
        REQUIRE((t3 - t1) < 2.0);
    }

    SECTION("ElapsedMs scales elapsed() by 1000x") {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        timer.stop();
        const double sec = timer.elapsed();
        const double ms  = timer.elapsedMs();
        REQUIRE(ms >= 15.0);
        REQUIRE(ms < 2000.0);
        REQUIRE(ms == Approx(sec * 1000.0).margin(1e-6));
    }
}

TEST_CASE("Timer: Sub-millisecond and millisecond precision", "[core][timer]") {
    Timer timer;

    SECTION("Measures millisecond step with strictly positive delta") {
        const double t1 = timer.elapsed();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        const double t2 = timer.elapsed();
        REQUIRE(t2 > t1);
        REQUIRE((t2 - t1) < 1.0);
    }

    SECTION("Measures sub-millisecond busy-wait with strictly positive delta") {
        const double t1 = timer.elapsed();
        const auto targetEnd = std::chrono::steady_clock::now() + std::chrono::microseconds(250);
        while (std::chrono::steady_clock::now() < targetEnd) {
            // spin for sub-millisecond precision without scheduler overshoot
        }
        const double t2 = timer.elapsed();
        REQUIRE(t2 > t1);
        REQUIRE((t2 - t1) >= 0.00020);
        REQUIRE((t2 - t1) < 1.0);
    }
}

TEST_CASE("Timer: ScopedTimer output reference, named constructor, and non-copyability", "[core][timer]") {
    static_assert(!std::is_copy_constructible_v<ScopedTimer>);
    static_assert(!std::is_copy_assignable_v<ScopedTimer>);
    static_assert(!std::is_move_constructible_v<ScopedTimer>);
    static_assert(!std::is_move_assignable_v<ScopedTimer>);

    SECTION("ScopedTimer(double&) writes positive elapsed seconds on scope exit") {
        double elapsed = -1.0;
        {
            ScopedTimer st(elapsed);
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        REQUIRE(elapsed >= 0.010);
        REQUIRE(elapsed < 2.0);
    }

    SECTION("ScopedTimer(const char*) runs cleanly and handles nullptr safely") {
        Timer wall;
        {
            ScopedTimer named("ScopedTimerUnitTest");
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        {
            ScopedTimer nullNamed(static_cast<const char*>(nullptr));
        }
        REQUIRE(wall.elapsed() >= 0.003);
        REQUIRE(wall.elapsed() < 2.0);
    }
}

TEST_CASE("Timer: Multiple independent timers and monotonic high-frequency reads", "[core][timer]") {
    SECTION("Resetting timer1 does not affect timer2") {
        Timer timer1;
        Timer timer2;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));

        timer1.reset();
        const double t1 = timer1.elapsed();
        const double t2 = timer2.elapsed();
        REQUIRE(t2 >= 0.015);
        REQUIRE(t1 < t2);
        REQUIRE(t1 < 1.0);
    }

    SECTION("Rapid sequential intervals remain strictly monotonic") {
        Timer timer;
        std::vector<double> measurements;
        measurements.reserve(8);
        for (int i = 0; i < 8; ++i) {
            measurements.push_back(timer.elapsed());
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        for (size_t i = 1; i < measurements.size(); ++i) {
            REQUIRE(measurements[i] > measurements[i - 1]);
        }
        REQUIRE(measurements.back() < 2.0);
    }
}

TEST_CASE("PathUtils: Executable path discovery and ASCII lowercasing", "[core][path_utils]") {
    const auto exePath = getExecutablePath();
    const auto exeDir = getExecutableDirectory();
    REQUIRE_FALSE(exePath.empty());
    REQUIRE_FALSE(exeDir.empty());
    REQUIRE(exePath.parent_path() == exeDir);
    REQUIRE(std::filesystem::exists(exePath));

    REQUIRE(toLowerAscii("USD_Vulkan_Engine.USDA") == "usd_vulkan_engine.usda");
    REQUIRE(toLowerAscii("<UDIM>_1001.EXR") == "<udim>_1001.exr");
    REQUIRE(toLowerAscii("").empty());
}
