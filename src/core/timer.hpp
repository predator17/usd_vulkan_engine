#pragma once

#include <chrono>
#include <string>

namespace usd_vk {

class Timer {
public:
    Timer();
    void start();
    void stop();
    void reset();
    void restart();

    double elapsed() const;
    double elapsedMs() const;

private:
    std::chrono::steady_clock::time_point m_start;
    std::chrono::steady_clock::time_point m_end;
    bool m_running = false;
};

class ScopedTimer {
public:
    explicit ScopedTimer(const char* name);
    explicit ScopedTimer(double& output);
    ~ScopedTimer();

    ScopedTimer(const ScopedTimer&) = delete;
    ScopedTimer& operator=(const ScopedTimer&) = delete;
    ScopedTimer(ScopedTimer&&) = delete;
    ScopedTimer& operator=(ScopedTimer&&) = delete;

private:
    const char* m_name = nullptr;
    double* m_output = nullptr;
    Timer m_timer;
};

} // namespace usd_vk
