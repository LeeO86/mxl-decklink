// SPDX-License-Identifier: MIT
// The grain index of captured frames (SPECIFICATION.md §3.5).
#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>

#include <mxl/time.h>

namespace mxldl::util
{
    /// Counts the frames of a source that does not run exactly on the host's
    /// clock. A frame gets the index of its start: the time it arrived less
    /// one frame period. Each one gets the index after the last one as long
    /// as its start is not too far from it. The nearest index alone would
    /// jump to and fro for some seconds, by the jitter of the timestamps,
    /// each time the source has moved on by a frame.
    class FrameClock
    {
    public:
        struct Step
        {
            std::uint64_t index = 0;
            std::int64_t slip = 0; // indices left out (> 0) or, below 0, taken again
        };

        Step next(mxlRational const& frameRate, std::uint64_t arrivalTai)
        {
            auto const period = 1'000'000'000LL * frameRate.denominator / frameRate.numerator;
            auto const margin = period / 5; // for the jitter: +-2 ms at 50 frames/s
            auto const start = arrivalTai - static_cast<std::uint64_t>(period);
            auto const after = [&](std::uint64_t index) { return static_cast<std::int64_t>(start - ::mxlIndexToTimestamp(&frameRate, index)); };
            // The last index that this start is at most `early` before.
            auto const indexOf = [&](std::int64_t early) { return ::mxlTimestampToIndex(&frameRate, start + static_cast<std::uint64_t>(early - period / 2)); };
            if (!_last)
            {
                // A source in step with the host's clock starts right at an
                // index, a little before it or after it.
                _last = indexOf(period / 20);
                _early = std::max<std::int64_t>(0, margin - after(*_last));
                return {*_last, 0};
            }
            auto const expected = *_last + 1;
            auto const off = after(expected);
            _last = off >= -_early && off <= period + margin ? expected : indexOf(_early);
            return {*_last, static_cast<std::int64_t>(*_last - expected)};
        }

        /// How long before the time of its index a frame may start (ns, at
        /// most a quarter of a frame). Audio that ends that long before the
        /// end of its frame never lies in the future.
        [[nodiscard]] std::int64_t early() const
        {
            return _early;
        }

        /// The next frame starts a new count.
        void reset()
        {
            _last.reset();
        }

    private:
        std::optional<std::uint64_t> _last;
        std::int64_t _early = 0;
    };
}
