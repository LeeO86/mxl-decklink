// SPDX-License-Identifier: MIT
#include "taiclock.hpp"

#include <cmath>
#include <ctime>

#include "logging.hpp"

namespace mxldl::util
{
    std::uint64_t taiNowNs()
    {
        timespec ts{};
        ::clock_gettime(CLOCK_TAI, &ts);
        return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ULL + static_cast<std::uint64_t>(ts.tv_nsec);
    }

    int hostTaiOffset()
    {
        timespec tai{};
        timespec utc{};
        ::clock_gettime(CLOCK_TAI, &tai);
        ::clock_gettime(CLOCK_REALTIME, &utc);
        return static_cast<int>(std::lround(static_cast<double>(tai.tv_sec - utc.tv_sec) + static_cast<double>(tai.tv_nsec - utc.tv_nsec) / 1e9));
    }

    HardwareClockCalibrator::HardwareClockCalibrator(std::uint64_t recalibrationIntervalNs, std::uint64_t maxStepNs)
        : _recalibrationIntervalNs(recalibrationIntervalNs)
        , _maxStepNs(maxStepNs)
    {}

    std::optional<std::int64_t> HardwareClockCalibrator::calibrate(std::uint64_t hardwareNowNs, std::uint64_t taiNow, int channelIndex)
    {
        std::lock_guard const lock{_mutex};
        auto const newOffset = static_cast<std::int64_t>(taiNow) - static_cast<std::int64_t>(hardwareNowNs);
        if (_calibrated)
        {
            auto const delta = newOffset - _offsetNs;
            auto const magnitude = static_cast<std::uint64_t>(delta < 0 ? -delta : delta);
            // A second delta above the gate in the same direction is steady drift
            // (card clock not locked to PTP), not a glitch: step to it. Rejecting
            // it forever lets the timestamps run away (seen: 315 s after 6 weeks).
            bool const drifting = _rejectedDeltaNs != 0 && (_rejectedDeltaNs < 0) == (delta < 0);
            if (magnitude > _maxStepNs && !drifting)
            {
                // §3.5: deltas above the gate indicate drift/discontinuity on
                // non-genlocked systems; warn instead of stepping timestamps.
                log::warn("hw_clock_recalibration_rejected",
                    {
                        {"channel_index", channelIndex},
                        {"delta_ns", delta},
                        {"max_step_ns", _maxStepNs},
                    });
                _rejectedDeltaNs = delta;
                _lastCalibrationTai = taiNow;
                return std::nullopt;
            }
            if (magnitude > _maxStepNs)
            {
                log::warn("hw_clock_recalibration_stepped",
                    {
                        {"channel_index", channelIndex},
                        {"delta_ns", delta},
                        {"max_step_ns", _maxStepNs},
                    });
                // The step is no drift: measure anew from here.
                _driftOffsetNs = newOffset;
                _driftSinceTai = taiNow;
            }
            _rejectedDeltaNs = 0;
            _offsetNs = newOffset;
            _lastCalibrationTai = taiNow;
            if (auto const elapsed = static_cast<std::int64_t>(taiNow - _driftSinceTai); elapsed < 0 || elapsed >= 60'000'000'000LL)
            {
                if (elapsed > 0)
                {
                    _driftPpm = static_cast<double>(newOffset - _driftOffsetNs) / static_cast<double>(elapsed) * 1e6;
                }
                _driftOffsetNs = newOffset;
                _driftSinceTai = taiNow;
            }
            return delta;
        }
        _offsetNs = newOffset;
        _calibrated = true;
        _lastCalibrationTai = taiNow;
        _driftOffsetNs = newOffset;
        _driftSinceTai = taiNow;
        return newOffset;
    }

    bool HardwareClockCalibrator::isCalibrated() const
    {
        std::lock_guard const lock{_mutex};
        return _calibrated;
    }

    bool HardwareClockCalibrator::needsRecalibration(std::uint64_t taiNow) const
    {
        std::lock_guard const lock{_mutex};
        if (!_calibrated)
        {
            return true;
        }
        return taiNow - _lastCalibrationTai >= _recalibrationIntervalNs;
    }

    double HardwareClockCalibrator::driftPpm() const
    {
        std::lock_guard const lock{_mutex};
        return _driftPpm;
    }

    std::uint64_t HardwareClockCalibrator::toTai(std::uint64_t hardwareTimestampNs) const
    {
        std::lock_guard const lock{_mutex};
        return static_cast<std::uint64_t>(static_cast<std::int64_t>(hardwareTimestampNs) + _offsetNs);
    }
}
