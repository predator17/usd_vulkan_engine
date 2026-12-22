#include <catch2/catch_all.hpp>
#include <animation/player.hpp>

#include <cmath>
#include <limits>

using Catch::Approx;
using usd_vk::AnimationPlayer;

TEST_CASE("AnimationPlayer: Playback, seeking, looping, reverse speed, and stepping", "[core][animation]") {
    AnimationPlayer player(1001.0, 1049.0, 24.0);
    REQUIRE(player.hasAnimation());
    REQUIRE(player.getStartTimeCode() == Approx(1001.0));
    REQUIRE(player.getEndTimeCode() == Approx(1049.0));
    REQUIRE(player.getTimeCodesPerSecond() == Approx(24.0));
    REQUIRE(player.getDurationSeconds() == Approx(2.0));
    REQUIRE(player.getCurrentTimeCode() == Approx(1001.0));
    REQUIRE(player.isPaused());

    SECTION("Forward playback loops cleanly") {
        player.play();
        REQUIRE(player.isPlaying());
        player.update(1.0); // +24 frames -> 1025
        REQUIRE(player.getCurrentTimeCode() == Approx(1025.0));
        REQUIRE(player.getNormalizedProgress() == Approx(0.5));

        player.update(1.5); // +36 frames -> 1061 wraps to 1013
        REQUIRE(player.getCurrentTimeCode() == Approx(1013.0));
    }

    SECTION("Non-looping playback clamps and pauses at end") {
        player.setLooping(false);
        player.play();
        player.update(10.0);
        REQUIRE(player.getCurrentTimeCode() == Approx(1049.0));
        REQUIRE(player.isPaused());
    }

    SECTION("Reverse playback wraps when looping and clamps when non-looping") {
        player.setSpeed(-2.0);
        REQUIRE(player.getSpeed() == Approx(-2.0));
        player.seekTimeCode(1013.0);
        player.play();
        player.update(0.5); // -24 frames -> 989 -> wraps by +48 -> 1037
        REQUIRE(player.getCurrentTimeCode() == Approx(1037.0));

        player.setLooping(false);
        player.update(10.0);
        REQUIRE(player.getCurrentTimeCode() == Approx(1001.0));
        REQUIRE(player.isPaused());
    }

    SECTION("stepFrames(0) is a strict no-op, +/-N wraps and clamps accurately") {
        player.seekTimeCode(1001.0);
        player.stepFrames(0);
        REQUIRE(player.getCurrentTimeCode() == Approx(1001.0));

        player.stepFrames(-1);
        REQUIRE(player.getCurrentTimeCode() == Approx(1048.0));

        player.stepFrames(2);
        REQUIRE(player.getCurrentTimeCode() == Approx(1002.0));

        player.setLooping(false);
        player.stepFrames(-100);
        REQUIRE(player.getCurrentTimeCode() == Approx(1001.0));
        player.stepFrames(+500);
        REQUIRE(player.getCurrentTimeCode() == Approx(1049.0));
    }

    SECTION("stop() pauses and rewinds to startTimeCode") {
        player.seekNormalized(0.75);
        REQUIRE(player.getCurrentTimeCode() == Approx(1037.0));
        player.play();
        player.stop();
        REQUIRE(player.isPaused());
        REQUIRE(player.getCurrentTimeCode() == Approx(1001.0));
    }
}

TEST_CASE("AnimationPlayer: NaN/Inf resilience and reversed range normalization", "[core][animation]") {
    const double nanVal = std::numeric_limits<double>::quiet_NaN();
    const double infVal = std::numeric_limits<double>::infinity();

    AnimationPlayer player;
    player.setTimeCodeRange(50.0, 10.0, -5.0); // Reversed range swaps, invalid TPS -> 24.0
    REQUIRE(player.getStartTimeCode() == Approx(10.0));
    REQUIRE(player.getEndTimeCode() == Approx(50.0));
    REQUIRE(player.getTimeCodesPerSecond() == Approx(24.0));

    player.seekTimeCode(25.0);
    player.setSpeed(nanVal);
    REQUIRE(player.getSpeed() == Approx(1.0));
    player.setSpeed(100.0);
    REQUIRE(player.getSpeed() == Approx(10.0));
    player.setSpeed(-100.0);
    REQUIRE(player.getSpeed() == Approx(-10.0));
    player.setSpeed(1.0);

    player.seekTimeCode(nanVal);
    player.seekTimeCode(infVal);
    player.seekSeconds(nanVal);
    player.seekNormalized(nanVal);
    REQUIRE(player.getCurrentTimeCode() == Approx(25.0));

    player.play();
    REQUIRE(player.update(nanVal) == Approx(25.0));
    REQUIRE(player.update(infVal) == Approx(25.0));
    REQUIRE(player.update(-1.0) == Approx(25.0));
    REQUIRE(std::isfinite(player.getCurrentTimeCode()));

    // Non-finite range inputs fall back cleanly to finite defaults
    player.setTimeCodeRange(nanVal, infVal, nanVal);
    REQUIRE(std::isfinite(player.getStartTimeCode()));
    REQUIRE(std::isfinite(player.getEndTimeCode()));
    REQUIRE(player.getTimeCodesPerSecond() == Approx(24.0));
}
