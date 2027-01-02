// SPDX-License-Identifier: MIT
// The grain index of captured frames (SPECIFICATION.md §3.5).
#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <utility>

#include <mxl/time.h>

namespace mxldl::util
{
    /// Counts the frames of a source that does not run exactly on the host's
    /// clock. A frame gets the index of its start: the time it arrived less
    /// one frame period. Each one gets the index after the last one as long
    /// as its start is not too far from it. The nearest index alone would
    /// jump to and fro for some seconds, by the jitter of the timestamps,
    /// each time the source has moved on by a frame.
    /// A frame that comes a frame later than this source's frames usually do
    /// follows a lost one, whose index stays empty.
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
            auto const margin = std::max(period / 5, 4'000'000LL); // for a jitter of +-2 ms
            auto const start = arrivalTai - static_cast<std::uint64_t>(period);
            auto const after = [&](std::uint64_t index) { return static_cast<std::int64_t>(start - ::mxlIndexToTimestamp(&frameRate, index)); };
            // The last index that this start is at most `early` before.
            auto const indexOf = [&](std::int64_t early) { return ::mxlTimestampToIndex(&frameRate, start + static_cast<std::uint64_t>(early - period / 2)); };
            if (!_last)
            {
                // A source in step with the host's clock starts right at an
                // index, a little before it or after it.
                _last = indexOf(period / 20);
                _usual = after(*_last);
                _early = std::max<std::int64_t>(0, margin - _usual);
                _first = true;
                return {*_last, 0};
            }
            auto const expected = *_last + 1;
            // 0.7 of a frame: less than that is a late timestamp.
            auto unusual = after(expected) - _usual;
            if (std::exchange(_first, false) && unusual <= -period * 7 / 10 && after(expected) >= -_early)
            {
                // No timestamp comes early: that of the first frame was late.
                _usual = after(expected);
                unusual = 0;
            }
            auto const lost = (unusual + (unusual < 0 ? -period : period) * 3 / 10) / period;
            auto index = expected + static_cast<std::uint64_t>(lost);
            if (auto const off = after(index); off < -_early || off > period + margin)
            {
                auto const slipped = indexOf(_early);
                if (lost <= 0) // else it was a late timestamp, and the source did not slip
                {
                    _usual -= static_cast<std::int64_t>(slipped - index) * period;
                }
                index = slipped;
            }
            if (index < *_last && *_last - index <= static_cast<std::uint64_t>(1'000'000'000LL / period))
            {
                // The host's clock was set back: this picture goes, until the
                // time is there again. More than a second is not waited for.
                return {*_last, -1};
            }
            _usual += (after(index) - _usual) / 16; // follows the drift, not the jitter
            _last = index;
            return {*_last, static_cast<std::int64_t>(*_last - expected)};
        }

        /// How long before the time of its index a frame may start (ns, at
        /// most 0.3 of a frame). Audio that ends that long before the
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
        bool _first = false; // the last frame was the first one
        std::int64_t _early = 0;
        std::int64_t _usual = 0; // how long after its index a frame starts, on average (ns)
    };
}
