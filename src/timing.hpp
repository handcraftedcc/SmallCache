#pragma once

#include <smallcache/read_profile.hpp>

namespace smallcache {

class StageTimer {
public:
    explicit StageTimer(ReadProfile::Duration* accumulated)
        : accumulated(accumulated), start(accumulated ? Clock::now() : Clock::time_point{}) {}

    ~StageTimer()
    {
        if (accumulated) *accumulated += Clock::now() - start;
    }

    StageTimer(const StageTimer&) = delete;
    StageTimer& operator=(const StageTimer&) = delete;

private:
    using Clock = std::chrono::steady_clock;
    ReadProfile::Duration* accumulated;
    Clock::time_point start;
};

} // namespace smallcache
