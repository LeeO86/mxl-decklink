// SPDX-License-Identifier: MIT
// An SDI source that does not run on the host's clock (SPECIFICATION.md §3.5):
// one frame slip when its phase has moved on by a frame, nothing else.
#include <cmath>
#include <cstring>
#include <filesystem>
#include <memory>
#include <random>
#include <set>
#include <thread>
#include <vector>

#include <unistd.h>

#include <doctest/doctest.h>
#include <mxl/time.h>

#include "channel/input_channel.hpp"
#include "config/videomodes.hpp"
#include "mxlbridge/audioreader.hpp"
#include "mxlbridge/domain.hpp"
#include "mxlbridge/videoreader.hpp"
#include "ops/metrics.hpp"
#include "util/audioconv.hpp"
#include "util/frameclock.hpp"
#include "util/v210.hpp"

using namespace mxldl;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace
{
    /// An input whose frames come from the test, with the time the test says.
    class HandDevice final : public dl::ISubDevice
    {
    public:
        struct Capture final : dl::ICaptureSession
        {
            explicit Capture(HandDevice& device)
                : device(device)
            {}
            std::optional<std::string> enable(Params const&, dl::CaptureCallbacks callbacks) override
            {
                device.callbacks = std::move(callbacks);
                return std::nullopt;
            }
            std::optional<std::string> start() override
            {
                return std::nullopt;
            }
            void stop() override {}
            void resetStreams() override {}
            std::optional<std::string> changeMode(config::VideoMode const&) override
            {
                return std::nullopt;
            }
            void disable() override {}
            bool signalLocked() override
            {
                return true;
            }
            std::optional<std::uint64_t> hardwareClockNowNs() override
            {
                return ::mxlGetTime();
            }
            HandDevice& device;
        };

        dl::SubDeviceInfo const& info() const override
        {
            return _info;
        }
        bool supportsMode(config::VideoMode const&, config::Direction) override
        {
            return true;
        }
        dl::SubDeviceStatus status() override
        {
            return {};
        }
        std::unique_ptr<dl::ICaptureSession> openCapture() override
        {
            return std::make_unique<Capture>(*this);
        }
        std::unique_ptr<dl::IPlaybackSession> openPlayback() override
        {
            return nullptr;
        }
        dl::CaptureCallbacks callbacks;

    private:
        dl::SubDeviceInfo _info;
    };

    struct Result
    {
        int lost = 0; // frames that no grain has
        int empty = 0; // grains without a frame
        std::int64_t audioMoved = 0; // largest change of the distance between a frame and its audio, samples
        std::int64_t farthest = 0; // of a frame's time from its grain's, ns
        std::string metrics;
        int slips(std::string const& kind) const
        {
            auto const at = metrics.find("kind=\"" + kind + "\"");
            return at == std::string::npos ? -1 : std::stoi(metrics.substr(metrics.find("} ", at) + 2));
        }
    };

    /// Runs an input for `seconds` of the source's time, as fast as possible.
    /// The first frame arrives `phaseNs` after the middle between two grains,
    /// where MXL's nearest index changes.
    Result run(std::string const& modeName, double ppm, std::int64_t phaseNs, std::int64_t jitterNs, int seconds, std::set<int> const& lostByCard = {})
    {
        std::error_code ec;
        auto const path = (fs::is_directory("/dev/shm", ec) ? fs::path("/dev/shm") : fs::temp_directory_path()) / ("mxldl-frameclock-" + std::to_string(::getpid()));
        auto const mode = *config::lookupVideoMode(modeName);
        mxlRational const rate{mode.rateNumerator, mode.rateDenominator};
        Result result;
        {
            mxlbridge::Domain domain(path.string());
            HandDevice device;
            ops::Registry metrics;
            config::Config global;
            global.domainPath = path.string();
            config::ChannelConfig ch;
            ch.label = "in";
            ch.groupHint = "in";
            ch.videoModeName = modeName;
            ch.videoMode = mode;
            ch.audioChannelCount = 2;
            ch.videoFlowId = *util::parseUuid("7a0c2e11-1c1d-4a55-9a6e-0b1c2d3e6f01");
            ch.audioFlows.resize(1);
            ch.audioFlows[0].flowId = *util::parseUuid("7a0c2e11-1c1d-4a55-9a6e-0b1c2d3e6f11");
            ch.audioFlows[0].deckLinkChannels = {0, 1};
            channel::InputChannel input(global, ch, device, domain, metrics, "test");
            input.start();
            for (int i = 0; i < 500 && input.status().state.load() != channel::State::Healthy; ++i)
            {
                std::this_thread::sleep_for(10ms);
            }
            REQUIRE(input.status().state.load() == channel::State::Healthy);
            mxlbridge::VideoReader video(domain, ch.videoFlowId.toString());
            mxlbridge::AudioReader audio(domain, ch.audioFlows[0].flowId.toString());

            dl::VideoFrameView v;
            v.width = mode.width;
            v.height = mode.height;
            v.rowBytes = util::v210RowBytes(v.width);
            v.hasHardwareTimestamp = true;
            std::vector<std::uint8_t> picture(v.rowBytes * v.height, 0x55);
            v.bytes = picture.data();
            std::vector<std::int32_t> const samples(2 * 2002, 0);
            std::minstd_rand random;
            std::uniform_int_distribution<std::int64_t> jitter(-jitterNs, jitterNs);
            auto const start = ::mxlIndexToTimestamp(&rate, ::mxlGetCurrentIndex(&rate) + 1);
            double const period = 1e9 * rate.denominator / rate.numerator / (1.0 + ppm / 1e6);
            auto const frames = static_cast<int>(static_cast<std::int64_t>(seconds) * rate.numerator / rate.denominator);
            std::set<std::uint64_t> indices;
            std::int64_t firstDistance = 0;
            for (int n = 0; n < frames; ++n)
            {
                if (lostByCard.contains(n))
                {
                    continue;
                }
                auto const stamp = static_cast<std::uint32_t>(n);
                std::memcpy(picture.data(), &stamp, sizeof stamp);
                v.hardwareTimestampNs = start + static_cast<std::uint64_t>(phaseNs + std::llround(period / 2) + std::llround(n * period) + jitter(random));
                dl::AudioPacketView a;
                a.bytes = samples.data();
                a.sampleFrames = static_cast<std::size_t>(util::audioSampleIndexOfFrame(rate, stamp + 1U) - util::audioSampleIndexOfFrame(rate, stamp));
                device.callbacks.onFrame(v, &a);

                auto const head = video.headIndex();
                mxlbridge::VideoReader::Grain grain;
                REQUIRE(video.getGrain(head, 0, grain) == MXL_STATUS_OK);
                std::uint32_t got = 0;
                std::memcpy(&got, grain.payload, sizeof got);
                if (!indices.insert(head).second)
                {
                    ++result.lost; // two frames for one grain
                    CHECK(got == stamp - 1); // the first one stays: a reader may be reading it
                    continue;
                }
                auto const time = v.hardwareTimestampNs - (mode.interlaced ? static_cast<std::uint64_t>(period) : 0);
                result.farthest = std::max<std::int64_t>(result.farthest, std::abs(static_cast<std::int64_t>(time - ::mxlIndexToTimestamp(&rate, head))));
                auto const distance = static_cast<std::int64_t>(audio.headIndex() - util::audioSampleIndexOfFrame(rate, head));
                if (firstDistance == 0)
                {
                    firstDistance = distance;
                }
                result.audioMoved = std::max<std::int64_t>(result.audioMoved, std::abs(distance - firstDistance));
            }
            result.empty = static_cast<int>(*indices.rbegin() - *indices.begin() + 1 - indices.size());
            input.stop();
            result.metrics = metrics.render();
        }
        fs::remove_all(path, ec);
        return result;
    }
}

TEST_CASE("a source 5.6 ppm off the host clock loses no frame while its phase passes the middle between two grains")
{
    for (double const ppm : {5.6, -5.6, 0.0})
    {
        for (std::string const mode : {"HD720p50", "NTSC"})
        {
            CAPTURE(ppm);
            CAPTURE(mode);
            // 100 us before the middle, 18 s at 5.6 ppm; without a drift right on it.
            auto const r = run(mode, ppm, ppm > 0 ? 100'000 : ppm < 0 ? -100'000 : 0, 40'000, 40);
            MESSAGE(mode << " " << ppm << " ppm: lost " << r.lost << ", empty " << r.empty << ", audio moved by " << r.audioMoved << " samples");
            CHECK(r.lost == 0);
            CHECK(r.empty == 0);
            CHECK(r.audioMoved <= 1);
        }
    }
}

TEST_CASE("a source far off the host clock slips one frame at a time, audio stays with its picture")
{
    for (std::string const mode : {"HD720p50", "HD720p5994", "NTSC"})
    {
        for (double const ppm : {1000.0, -1000.0})
        {
            CAPTURE(mode);
            CAPTURE(ppm);
            // 120 ms in 120 s: 6 to 7 frames at 50 and 59.94, 3 to 4 at 29.97.
            auto const r = run(mode, ppm, 0, 300'000, 120);
            auto const period = 1e9 / (mode == "NTSC" ? 29.97 : mode == "HD720p50" ? 50 : 59.94);
            auto const expected = static_cast<int>(120e6 / period);
            auto const slips = ppm > 0 ? r.lost : r.empty;
            CHECK(slips >= expected - 1);
            CHECK(slips <= expected + 1);
            CHECK((ppm > 0 ? r.empty : r.lost) == 0);
            CHECK(r.slips("dropped") == r.lost);
            CHECK(r.slips("skipped") == r.empty);
            CHECK(r.audioMoved <= 4); // the cadence of 29.97 and 59.94
            CHECK(static_cast<double>(r.farthest) <= period * 0.6 + 2000);
        }
    }
}

TEST_CASE("frames that the card loses leave their grains empty, and the audio goes on with its picture")
{
    auto const r = run("HD720p50", 0, 5'000'000, 40'000, 20, {100, 500, 501});
    CHECK(r.lost == 0);
    CHECK(r.empty == 3);
    CHECK(r.slips("skipped") == 2);
    CHECK(r.slips("dropped") == 0);
    CHECK(r.audioMoved == 0);
}

TEST_CASE("frame clock: hours of drift with jitter slip once per frame, a clock that is set goes on at once")
{
    mxlRational const rate{50, 1};
    for (double const ppm : {5.6, -5.6})
    {
        util::FrameClock clock;
        std::minstd_rand random;
        std::uniform_int_distribution<std::int64_t> jitter(-500'000, 500'000);
        auto const start = ::mxlIndexToTimestamp(&rate, 90'000'000'000ULL);
        int slips = 0;
        int const frames = 10 * 3600 * 50; // 201.6 ms of drift: 10 frames
        for (int n = 0; n < frames; ++n)
        {
            auto const step = clock.next(rate, start + static_cast<std::uint64_t>(std::llround(n * 20e6 / (1 + ppm / 1e6)) + jitter(random)));
            CHECK_UNARY(step.slip == 0 || step.slip == (ppm > 0 ? -1 : 1));
            slips += step.slip != 0 ? 1 : 0;
        }
        CHECK(slips == 10);
    }
    util::FrameClock clock;
    auto const at = [&](std::uint64_t index) { return clock.next(rate, ::mxlIndexToTimestamp(&rate, index)); };
    CHECK(at(1000).slip == 0);
    CHECK(at(1001).slip == 0);
    CHECK(at(1052).slip == 50);
    CHECK(at(1003).index == 1003);
    CHECK(at(1004).slip == 0);
}
