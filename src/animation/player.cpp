#include "player.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace usd_vk {

AnimationPlayer::AnimationPlayer(double startTimeCode,
                                 double endTimeCode,
                                 double timeCodesPerSecond) {
    setTimeCodeRange(startTimeCode, endTimeCode, timeCodesPerSecond);
}

void AnimationPlayer::setTimeCodeRange(double startTimeCode,
                                       double endTimeCode,
                                       double timeCodesPerSecond) {
    if (!std::isfinite(startTimeCode)) {
        startTimeCode = 0.0;
    }
    if (!std::isfinite(endTimeCode)) {
        endTimeCode = startTimeCode;
    }
    if (endTimeCode < startTimeCode) {
        std::swap(startTimeCode, endTimeCode);
    }
    m_startTimeCode = startTimeCode;
    m_endTimeCode = endTimeCode;
    setTimeCodesPerSecond(timeCodesPerSecond);
    if (!std::isfinite(m_currentTimeCode)) {
        m_currentTimeCode = m_startTimeCode;
    } else {
        m_currentTimeCode = std::clamp(m_currentTimeCode, m_startTimeCode, m_endTimeCode);
    }
}

void AnimationPlayer::setTimeCodesPerSecond(double timeCodesPerSecond) {
    m_timeCodesPerSecond = (std::isfinite(timeCodesPerSecond) && timeCodesPerSecond > 0.0)
                               ? timeCodesPerSecond
                               : 24.0;
}

void AnimationPlayer::play() {
    m_playing = true;
}

void AnimationPlayer::pause() {
    m_playing = false;
}

void AnimationPlayer::stop() {
    m_playing = false;
    m_currentTimeCode = m_startTimeCode;
}

void AnimationPlayer::togglePlayback() {
    m_playing = !m_playing;
}

void AnimationPlayer::setSpeed(double speed) {
    if (!std::isfinite(speed)) {
        return;
    }
    m_speed = std::clamp(speed, -10.0, 10.0);
}

void AnimationPlayer::seekTimeCode(double timeCode) {
    if (!std::isfinite(timeCode)) {
        return;
    }
    m_currentTimeCode = std::clamp(timeCode, m_startTimeCode, m_endTimeCode);
}

void AnimationPlayer::seekSeconds(double seconds) {
    if (!std::isfinite(seconds)) {
        return;
    }
    seekTimeCode(secondsToTimeCode(seconds));
}

void AnimationPlayer::seekNormalized(double t) {
    if (!std::isfinite(t)) {
        return;
    }
    const double clamped = std::clamp(t, 0.0, 1.0);
    m_currentTimeCode = m_startTimeCode + clamped * (m_endTimeCode - m_startTimeCode);
}

void AnimationPlayer::stepFrames(int deltaFrames) {
    if (deltaFrames == 0) {
        return;
    }
    const double target = m_currentTimeCode + static_cast<double>(deltaFrames);
    const double span = m_endTimeCode - m_startTimeCode;
    if (m_loop && span > 0.0 && std::isfinite(span)) {
        double wrapped = std::fmod(target - m_startTimeCode, span);
        if (wrapped < 0.0) {
            wrapped += span;
        }
        m_currentTimeCode = m_startTimeCode + wrapped;
    } else {
        m_currentTimeCode = std::clamp(target, m_startTimeCode, m_endTimeCode);
    }
}

double AnimationPlayer::update(double deltaSeconds) {
    if (!m_playing || !std::isfinite(deltaSeconds) || deltaSeconds <= 0.0 || !hasAnimation()) {
        return m_currentTimeCode;
    }

    const double span = m_endTimeCode - m_startTimeCode;
    if (!std::isfinite(span) || span <= 0.0) {
        return m_currentTimeCode;
    }

    const double step = deltaSeconds * m_timeCodesPerSecond * m_speed;
    if (!std::isfinite(step)) {
        return m_currentTimeCode;
    }

    const double nextTc = m_currentTimeCode + step;
    if (!std::isfinite(nextTc)) {
        return m_currentTimeCode;
    }
    m_currentTimeCode = nextTc;

    if (m_currentTimeCode > m_endTimeCode) {
        if (m_loop) {
            const double offset = std::fmod(m_currentTimeCode - m_startTimeCode, span);
            m_currentTimeCode = m_startTimeCode + offset;
        } else {
            m_currentTimeCode = m_endTimeCode;
            m_playing = false;
        }
    } else if (m_currentTimeCode < m_startTimeCode) {
        if (m_loop) {
            double offset = std::fmod(m_currentTimeCode - m_startTimeCode, span);
            if (offset < 0.0) {
                offset += span;
            }
            m_currentTimeCode = m_startTimeCode + offset;
        } else {
            m_currentTimeCode = m_startTimeCode;
            m_playing = false;
        }
    }

    return m_currentTimeCode;
}

double AnimationPlayer::getDurationSeconds() const {
    return (m_endTimeCode - m_startTimeCode) / m_timeCodesPerSecond;
}

double AnimationPlayer::getNormalizedProgress() const {
    const double span = m_endTimeCode - m_startTimeCode;
    if (span <= 0.0) {
        return 0.0;
    }
    return std::clamp((m_currentTimeCode - m_startTimeCode) / span, 0.0, 1.0);
}

double AnimationPlayer::timeCodeToSeconds(double timeCode) const {
    return timeCode / m_timeCodesPerSecond;
}

double AnimationPlayer::secondsToTimeCode(double seconds) const {
    return seconds * m_timeCodesPerSecond;
}

} // namespace usd_vk
