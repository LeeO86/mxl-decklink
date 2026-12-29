// SPDX-License-Identifier: MIT
// The grain index of captured frames (SPECIFICATION.md §3.5).
#pragma once

#include <cstdint>
#include <cstdlib>
#include <optional>

#include <mxl/time.h>

namespace mxldl::util
{
    /// Counts the frames of a source that does not run exactly on the host's
    /// clock. Each frame gets the index after the last one as long as its time
    /// is within half a frame, plus a margin, of that index. The nearest index
    /// alone would jump to and fro for some seconds, by the jitter of the
    /// timestamps, each time the source has moved on by a frame.
    class FrameClock
    {
    public:
        struct Step
        {
            std::uint64_t index = 0;
            std::int64_t slip = 0; // indices left out (> 0) or, below 0, taken again
        };

        Step next(mxlRational const& frameRate, std::uint64_t tai)
        {
            auto const nearest = ::mxlTimestampToIndex(&frameRate, tai);
            if (!_last)
            {
                _last = nearest;
                return {nearest, 0};
            }
            auto const expected = *_last + 1;
            auto const period = 1'000'000'000LL * frameRate.denominator / frameRate.numerator;
            auto const off = static_cast<std::int64_t>(tai - ::mxlIndexToTimestamp(&frameRate, expected));
            _last = std::abs(off) <= period / 2 + period / kMarginPart ? expected : nearest;
            return {*_last, static_cast<std::int64_t>(*_last - expected)};
        }

        /// The next frame starts a new count.
        void reset()
        {
            _last.reset();
        }

    private:
        static constexpr std::int64_t kMarginPart = 10; // of a frame: 2 ms at 50 frames/s

        std::optional<std::uint64_t> _last;
    };
}
