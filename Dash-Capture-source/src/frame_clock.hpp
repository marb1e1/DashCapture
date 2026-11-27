#pragma once

#include <cstdint>

namespace dash {

inline constexpr int videoTimescale = 90'000; // Divisible by every selectable frame rate.

class FrameClock {
    static constexpr int64_t ticksPerSecond = 10'000'000;
    int fps_;

public:
    explicit FrameClock(int fps) : fps_(fps) {}

    int64_t time(int64_t frame) const { return (frame * ticksPerSecond + fps_ / 2) / fps_; }

    int64_t slot(int64_t elapsed) const {
        auto index = elapsed * fps_ / ticksPerSecond;
        return time(index + 1) <= elapsed ? index + 1 : index;
    }

    int64_t count(int64_t end) const {
        auto index = slot(end);
        return index + (time(index) < end);
    }

    // Keep three frame periods for capture delivery and asynchronous texture readback.
    int64_t committed(int64_t elapsed) const {
        auto index = slot(elapsed);
        return index > 3 ? index - 3 : 0;
    }
};

}
