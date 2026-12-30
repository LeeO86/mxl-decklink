// SPDX-License-Identifier: MIT
#include <doctest/doctest.h>

#include <algorithm>
#include <cstdlib>
#include <string>

#include "util/logging.hpp"
#include "util/taiclock.hpp"

using namespace mxldl;
using namespace mxldl::util;

TEST_CASE("hardware clock calibration translates timestamps (§3.5)")
{
    HardwareClockCalibrator cal;
    CHECK_FALSE(cal.isCalibrated());
    CHECK(cal.needsRecalibration(0));

    // Hardware clock is TAI shifted by -1000 ns.
    std::uint64_t const tai = 1'000'000'000'000ULL;
    std::uint64_t const hw = tai - 1000;
    auto const applied = cal.calibrate(hw, tai);
    REQUIRE(applied.has_value());
    CHECK(*applied == 1000);
    CHECK(cal.isCalibrated());
    CHECK(cal.toTai(hw) == tai);
    CHECK(cal.toTai(hw + 500) == tai + 500);
}

TEST_CASE("recalibration below the 1 ms gate is applied")
{
    HardwareClockCalibrator cal;
    std::uint64_t const tai = 1'000'000'000'000ULL;
    cal.calibrate(tai, tai); // offset 0
    // 0.5 ms drift: applied.
    auto const delta = cal.calibrate(tai + 1'000'000, tai + 1'500'000);
    REQUIRE(delta.has_value());
    CHECK(*delta == 500'000);
    CHECK(cal.toTai(tai + 2'000'000) == tai + 2'500'000);
}

TEST_CASE("recalibration above the gate is rejected with the old offset kept (§3.5)")
{
    HardwareClockCalibrator cal;
    std::uint64_t const tai = 1'000'000'000'000ULL;
    cal.calibrate(tai, tai); // offset 0
    // 5 ms jump: rejected.
    auto const delta = cal.calibrate(tai, tai + 5'000'000);
    CHECK_FALSE(delta.has_value());
    CHECK(cal.toTai(tai) == tai); // old offset still in force
}

TEST_CASE("a repeated delta above the gate in the same direction is applied")
{
    HardwareClockCalibrator cal;
    std::uint64_t const tai = 1'000'000'000'000ULL;
    cal.calibrate(tai, tai); // offset 0
    // Free-running card clock: 5 ms per interval in the same direction.
    CHECK_FALSE(cal.calibrate(tai, tai + 5'000'000).has_value());
    auto const stepped = cal.calibrate(tai, tai + 10'000'000);
    REQUIRE(stepped.has_value());
    CHECK(*stepped == 10'000'000);
    CHECK(cal.toTai(tai) == tai + 10'000'000);
    // A jump back the other way is a new glitch: rejected again.
    CHECK_FALSE(cal.calibrate(tai, tai + 4'000'000).has_value());
    CHECK(cal.toTai(tai) == tai + 10'000'000);
}

TEST_CASE("rolling recalibration interval (§3.5: 60 s)")
{
    HardwareClockCalibrator cal(60'000'000'000ULL, 1'000'000ULL);
    std::uint64_t const tai = 1'000'000'000'000ULL;
    cal.calibrate(tai, tai);
    CHECK_FALSE(cal.needsRecalibration(tai + 59'000'000'000ULL));
    CHECK(cal.needsRecalibration(tai + 61'000'000'000ULL));
}

TEST_CASE("taiNowNs advances monotonically")
{
    auto const a = taiNowNs();
    auto const b = taiNowNs();
    CHECK(b >= a);
    CHECK(a > 1'500'000'000ULL * 1'000'000'000ULL); // after ~2017 in TAI
}

TEST_CASE("a card clock that runs off by 16.7 or 54 ppm: no step above 0.3 ms, nothing rejected, the rate is measured")
{
    std::string lines;
    log::setSink([&](std::string const& line) { lines += line + "\n"; });
    for (double const ppm : {16.7, -16.7, 54.0, -54.0})
    {
        CAPTURE(ppm);
        HardwareClockCalibrator cal;
        std::uint64_t const start = 1'000'000'000'000ULL;
        std::int64_t worst = 0;
        // An hour; the housekeeping looks every second.
        for (std::uint64_t t = 0; t < 3'600'000'000'000ULL; t += 1'000'000'000ULL)
        {
            std::uint64_t const tai = start + t;
            auto const hw = 5'000ULL + t - static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<double>(t) * ppm / 1e6));
            if (cal.isCalibrated())
            {
                worst = std::max(worst, std::abs(static_cast<std::int64_t>(cal.toTai(hw) - tai)));
            }
            if (cal.needsRecalibration(tai))
            {
                cal.calibrate(hw, tai);
            }
        }
        CHECK(worst <= 300'000);
        CHECK(cal.driftPpm() == doctest::Approx(ppm).epsilon(0.01));
    }
    log::setSink({});
    CHECK(lines.empty());
}

TEST_CASE("the host's clock is set by 100 ms: followed at the second reading, 5 s later")
{
    for (std::int64_t const step : {100'000'000LL, -100'000'000LL})
    {
        HardwareClockCalibrator cal;
        std::uint64_t const start = 1'000'000'000'000ULL;
        cal.calibrate(start, start);
        std::uint64_t const hw = start + 5'000'000'000ULL;
        auto const tai = hw + static_cast<std::uint64_t>(step);
        CHECK(cal.needsRecalibration(tai + 200'000'000ULL));
        CHECK_FALSE(cal.calibrate(hw, tai).has_value());
        CHECK_FALSE(cal.needsRecalibration(tai + 4'900'000'000ULL));
        CHECK(cal.needsRecalibration(tai + 5'000'000'000ULL));
        CHECK(cal.calibrate(hw + 5'000'000'000ULL, tai + 5'000'000'000ULL).has_value());
        CHECK(cal.toTai(hw + 5'000'000'000ULL) == tai + 5'000'000'000ULL);
        // The step is no drift.
        for (std::uint64_t t = 10; t <= 80; t += 5)
        {
            cal.calibrate(hw + t * 1'000'000'000ULL, tai + t * 1'000'000'000ULL);
            CHECK(cal.driftPpm() == 0.0);
        }
    }
}

TEST_CASE("the recalibration log lines name the channel")
{
    std::string lines;
    log::setSink([&](std::string const& line) { lines += line + "\n"; });
    HardwareClockCalibrator cal;
    std::uint64_t const tai = 1'000'000'000'000ULL;
    cal.calibrate(tai, tai, 3);
    cal.calibrate(tai, tai + 5'000'000, 3);
    CHECK(lines.find("hw_clock_recalibration_rejected") != std::string::npos);
    CHECK(lines.find("\"channel_index\":3") != std::string::npos);
    lines.clear();
    cal.calibrate(tai, tai + 10'000'000, 3);
    log::setSink({});
    CHECK(lines.find("hw_clock_recalibration_stepped") != std::string::npos);
    CHECK(lines.find("\"channel_index\":3") != std::string::npos);
}
