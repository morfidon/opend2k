#pragma once
#include <chrono>

namespace d2k::game {

// Enabled only by the repeatable large-battle benchmark, on its simulation thread.
struct BattleProfile {
    double routeMs = 0, avoidanceMs = 0, targetMs = 0;
    static inline thread_local BattleProfile* active = nullptr;
    class Scope {
        using Clock = std::chrono::steady_clock;
        double* total_;
        Clock::time_point begin_;
    public:
        explicit Scope(double BattleProfile::*field) : total_(active ? &(active->*field) : nullptr) {
            if (total_) begin_ = Clock::now();
        }
        ~Scope() {
            if (total_) *total_ += std::chrono::duration<double, std::milli>(Clock::now() - begin_).count();
        }
    };
};
}
