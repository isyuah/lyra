#pragma once

#include <chrono>

namespace lyra {

class PhaseTimer {
    using Clock = std::chrono::steady_clock;
    double* milliseconds;
    Clock::time_point start;

public:
    explicit PhaseTimer(double* milliseconds)
        : milliseconds(milliseconds), start(milliseconds ? Clock::now() : Clock::time_point{}) {}
    PhaseTimer(const PhaseTimer&) = delete;
    PhaseTimer& operator=(const PhaseTimer&) = delete;
    ~PhaseTimer() { stop(); }

    void stop() {
        if (!milliseconds) return;
        *milliseconds += std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        milliseconds = nullptr;
    }
};

}
