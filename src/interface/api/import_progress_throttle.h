#pragma once

#include <chrono>
#include <mutex>
#include <string>
#include <string_view>

namespace kforge::api
{
class ImportProgressThrottle
{
public:
    using Clock = std::chrono::steady_clock;

    bool should_publish(std::string_view phase, int completed, int total, bool importing,
                        Clock::time_point now = Clock::now())
    {
        std::lock_guard lock(mutex_);
        if (importing && phase == last_phase_ && !(total > 0 && completed == total)
            && now - last_publish_ < std::chrono::milliseconds(100))
            return false;
        last_phase_ = phase;
        last_publish_ = now;
        return true;
    }

private:
    std::mutex mutex_;
    std::string last_phase_;
    Clock::time_point last_publish_{};
};
}
