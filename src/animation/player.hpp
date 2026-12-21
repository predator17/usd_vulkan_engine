#pragma once

namespace usd_vk {

/**
 * @brief Timecode-aware animation playback controller for OpenUSD scenes.
 *
 * Manages play/pause/stop, playback speed (including reverse), looping, frame stepping,
 * seeking, and exact timecode <-> seconds conversions.
 */
class AnimationPlayer {
public:
    AnimationPlayer() = default;
    AnimationPlayer(double startTimeCode, double endTimeCode, double timeCodesPerSecond = 24.0);

    // Configuration
    void setTimeCodeRange(double startTimeCode, double endTimeCode, double timeCodesPerSecond = 24.0);
    void setTimeCodesPerSecond(double timeCodesPerSecond);

    // Playback controls
    void play();
    void pause();
    void stop();
    void togglePlayback();

    void setLooping(bool loop) { m_loop = loop; }
    bool isLooping() const { return m_loop; }

    void setSpeed(double speed);
    double getSpeed() const { return m_speed; }

    bool isPlaying() const { return m_playing; }
    bool isPaused() const { return !m_playing; }
    bool hasAnimation() const { return m_endTimeCode > m_startTimeCode; }

    // Seeking & stepping
    void seekTimeCode(double timeCode);
    void seekSeconds(double seconds);
    void seekNormalized(double t);
    void stepFrames(int deltaFrames);

    /**
     * @brief Advance playback clock by deltaSeconds (no-op when paused or static).
     * @return Current timecode after update.
     */
    double update(double deltaSeconds);

    // Queries
    double getStartTimeCode() const { return m_startTimeCode; }
    double getEndTimeCode() const { return m_endTimeCode; }
    double getTimeCodesPerSecond() const { return m_timeCodesPerSecond; }

    double getStartTimeSeconds() const { return timeCodeToSeconds(m_startTimeCode); }
    double getEndTimeSeconds() const { return timeCodeToSeconds(m_endTimeCode); }
    double getDurationSeconds() const;

    double getCurrentTimeCode() const { return m_currentTimeCode; }
    double getCurrentTimeSeconds() const { return timeCodeToSeconds(m_currentTimeCode); }
    double getNormalizedProgress() const;

    double timeCodeToSeconds(double timeCode) const;
    double secondsToTimeCode(double seconds) const;

private:
    double m_startTimeCode = 0.0;
    double m_endTimeCode = 0.0;
    double m_timeCodesPerSecond = 24.0;
    double m_currentTimeCode = 0.0;
    double m_speed = 1.0;
    bool m_playing = false;
    bool m_loop = true;
};

} // namespace usd_vk
