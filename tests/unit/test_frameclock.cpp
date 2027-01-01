// SPDX-License-Identifier: MIT
// An SDI source that does not run on the host's clock (SPECIFICATION.md §3.5):
// one frame slip when its phase has moved on by a frame, nothing else.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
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
        std::int64_t audioMoved = 0; // change of the distance between a frame and its audio, samples: the largest that lasted for more than a second
        std::int64_t audioAtEnd = 0; // the same at the end
        std::int64_t audioAdded = 0; // samples written minus samples from the card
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
    /// where the nearest index changes.
    struct Faults
    {
        std::set<int> lost; // frames the card does not deliver
        bool audioComesLater = false; // the audio of a lost frame is in the next packet
        std::set<int> late; // frames with a timestamp 13 ms late
        std::set<int> withoutAudio; // the audio comes in the next packet
        std::set<int> audioAlone; // the audio comes in a call of its own before its picture
        std::set<int> onlyAudio; // the same, and the picture never comes
    };

    Result run(std::string const& modeName, double ppm, std::int64_t phaseNs, std::int64_t jitterNs, int seconds, Faults const& faults = {})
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
            std::vector<std::int32_t> const samples(2 * 4004, 1 << 20);
            std::minstd_rand random;
            std::uniform_int_distribution<std::int64_t> jitter(-jitterNs, jitterNs);
            auto const start = ::mxlIndexToTimestamp(&rate, ::mxlGetCurrentIndex(&rate) + 1);
            double const period = 1e9 * rate.denominator / rate.numerator / (1.0 + ppm / 1e6);
            auto const frames = static_cast<int>(static_cast<std::int64_t>(seconds) * rate.numerator / rate.denominator);
            std::set<std::uint64_t> indices;
            std::int64_t firstDistance = 0;
            std::uint64_t firstAudio = 0;
            std::int64_t delivered = 0;
            std::size_t waiting = 0; // samples for the next packet
            std::vector<std::int64_t> distances; // of the last second
            for (int n = 0; n < frames; ++n)
            {
                auto const stamp = static_cast<std::uint32_t>(n);
                auto const block = static_cast<std::size_t>(util::audioSampleIndexOfFrame(rate, stamp + 1U) - util::audioSampleIndexOfFrame(rate, stamp));
                if (faults.lost.contains(n))
                {
                    waiting += faults.audioComesLater ? block : 0;
                    continue;
                }
                std::memcpy(picture.data(), &stamp, sizeof stamp);
                v.hardwareTimestampNs = start + static_cast<std::uint64_t>(phaseNs + std::llround(period / 2) + std::llround(n * period) + jitter(random) + (faults.late.contains(n) ? 13'000'000 : 0));
                dl::AudioPacketView a;
                a.bytes = samples.data();
                a.sampleFrames = block + waiting;
                bool const alone = faults.audioAlone.contains(n) || faults.onlyAudio.contains(n);
                if (alone)
                {
                    dl::VideoFrameView none;
                    none.audioOnly = true;
                    device.callbacks.onFrame(none, &a);
                    delivered += static_cast<std::int64_t>(a.sampleFrames);
                    CHECK(input.status().state.load() == channel::State::Healthy);
                    if (faults.onlyAudio.contains(n))
                    {
                        continue;
                    }
                }
                bool const withAudio = !alone && !faults.withoutAudio.contains(n);
                waiting = withAudio || alone ? 0 : a.sampleFrames;
                device.callbacks.onFrame(v, withAudio ? &a : nullptr);
                if (withAudio)
                {
                    firstAudio = firstAudio == 0 ? audio.headIndex() : firstAudio;
                    delivered += firstDistance == 0 ? 0 : static_cast<std::int64_t>(a.sampleFrames);
                }

                auto const head = video.headIndex();
                mxlbridge::VideoReader::Grain grain;
                REQUIRE(video.getGrain(head, 0, grain) == MXL_STATUS_OK);
                std::uint32_t got = 0;
                std::memcpy(&got, grain.payload, sizeof got);
                if (!indices.insert(head).second)
                {
                    ++result.lost; // two frames for one grain
                    CHECK(got == stamp - 1); // the first one stays: a reader may be reading it
                }
                if (faults.late.contains(n) || !withAudio)
                {
                    continue;
                }
                auto const time = v.hardwareTimestampNs - static_cast<std::uint64_t>(period);
                result.farthest = std::max<std::int64_t>(result.farthest, std::abs(static_cast<std::int64_t>(time - ::mxlIndexToTimestamp(&rate, head))));
                auto const distance = static_cast<std::int64_t>(audio.headIndex() - util::audioSampleIndexOfFrame(rate, head));
                if (firstDistance == 0)
                {
                    firstDistance = distance;
                }
                distances.push_back(std::abs(distance - firstDistance));
                if (distances.size() > static_cast<std::size_t>(rate.numerator / rate.denominator + 2))
                {
                    distances.erase(distances.begin());
                    result.audioMoved = std::max(result.audioMoved, *std::ranges::min_element(distances));
                }
            }
            result.audioAtEnd = distances.back();
            result.audioAdded = static_cast<std::int64_t>(audio.headIndex() - firstAudio) - delivered;
            result.empty = static_cast<int>(*indices.rbegin() - *indices.begin() + 1 - indices.size());
            input.stop();
            result.metrics = metrics.render();
        }
        fs::remove_all(path, ec);
        return result;
    }
}

TEST_CASE("a source 5.6 ppm off the host clock loses no frame while its phase passes the one where the first index changes")
{
    for (double const ppm : {5.6, -5.6, 0.0})
    {
        for (std::string const mode : {"HD720p50", "NTSC"})
        {
            CAPTURE(ppm);
            CAPTURE(mode);
            // The start 1/20 of a frame before an index, and 100 us from
            // that, 18 s at 5.6 ppm; without a drift right on it.
            auto const edge = (mode == "NTSC" ? 33'366'667 : 20'000'000) * 9 / 20;
            auto const r = run(mode, ppm, edge + (ppm > 0 ? 100'000 : ppm < 0 ? -100'000 : 0), 40'000, 40);
            MESSAGE(mode << " " << ppm << " ppm: lost " << r.lost << ", empty " << r.empty << ", audio moved by " << r.audioMoved << " samples");
            CHECK(r.lost == 0);
            CHECK(r.empty == 0);
            CHECK(r.audioMoved <= 1);
            CHECK(r.audioAdded == 0);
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
            // 1 ms: the clock calibration of the input is late by as much when
            // the host interrupts it, and all times move with it.
            CHECK(static_cast<double>(r.farthest) <= period * 1.2 + 1e6);
        }
    }
}

TEST_CASE("frames that the card loses leave their grains empty, and the audio ends up with its picture")
{
    for (bool const later : {false, true})
    {
        CAPTURE(later);
        auto const r = run("HD720p50", 0, 5'000'000, 40'000, 20, {.lost = {100, 500, 501}, .audioComesLater = later});
        CHECK(r.lost == 0);
        CHECK(r.empty == 3);
        CHECK(r.slips("skipped") == 2);
        CHECK(r.slips("dropped") == 0);
        CHECK(r.audioMoved == 0);
        CHECK(r.audioAtEnd == 0);
        CHECK(r.audioAdded == (later ? 0 : 3 * 960)); // silence only for audio that never came
    }
}

TEST_CASE("one frame that the card loses leaves one grain empty, at every phase of the source")
{
    for (std::string const modeName : {"HD720p50", "HD1080p25", "HD720p5994", "HD1080i50", "NTSC"})
    {
        auto const mode = *config::lookupVideoMode(modeName);
        auto const period = 1'000'000'000LL * mode.rateDenominator / mode.rateNumerator;
        for (int phase = 0; phase < 20; ++phase)
        {
            bool const later = phase % 2 == 1;
            CAPTURE(modeName);
            CAPTURE(phase); // the start of the frames, in twentieths of a frame after an index
            auto const r = run(modeName, 0, period * (phase - 10) / 20, 40'000, 4, {.lost = {40}, .audioComesLater = later});
            CHECK(r.lost == 0);
            CHECK(r.empty == 1);
            CHECK(r.slips("skipped") == 1);
            CHECK(r.slips("dropped") == 0);
            CHECK(r.audioAtEnd <= 4); // the cadence of 29.97 and 59.94
        }
    }
}

TEST_CASE("frame clock: a lost frame is noticed with 2 ms of jitter, and when the timestamp before it was late")
{
    for (mxlRational const rate : {mxlRational{50, 1}, mxlRational{25, 1}, mxlRational{60000, 1001}})
    {
        auto const period = 1'000'000'000LL * rate.denominator / rate.numerator;
        for (std::int64_t const lateNs : {std::int64_t{0}, std::int64_t{period / 2}})
        {
            CAPTURE(rate.numerator);
            CAPTURE(lateNs);
            int wrong = 0;
            for (int phase = 0; phase < 400; ++phase)
            {
                util::FrameClock clock;
                std::minstd_rand random(static_cast<unsigned>(phase + 1));
                std::uniform_int_distribution<std::int64_t> jitter(-2'000'000, 2'000'000);
                std::uint64_t before = 0;
                std::uint64_t after = 0;
                for (int n = 0; n < 200; ++n)
                {
                    if (n == 100)
                    {
                        continue; // lost
                    }
                    auto const time = ::mxlIndexToTimestamp(&rate, 90'000'000'000ULL + static_cast<std::uint64_t>(n)) + static_cast<std::uint64_t>(period * phase / 400 + jitter(random));
                    auto const index = clock.next(rate, time + (n == 99 ? static_cast<std::uint64_t>(lateNs) : 0)).index;
                    before = n == 98 ? index : before;
                    after = n == 110 ? index : after;
                }
                wrong += after - before == 12 ? 0 : 1;
            }
            CHECK(wrong == 0);
        }
    }
}

TEST_CASE("frame clock: one late timestamp, also the first one, leaves the index right two frames later")
{
    for (mxlRational const rate : {mxlRational{50, 1}, mxlRational{25, 1}, mxlRational{60000, 1001}})
    {
        auto const period = 1'000'000'000LL * rate.denominator / rate.numerator;
        for (int const lateFrame : {0, 1, 100})
        {
            for (int late = 1; late < 40; ++late) // twentieths of a frame
            {
                if (lateFrame == 0 && late >= 20)
                {
                    continue; // nothing says yet that it is late: a source with another phase
                }
                CAPTURE(rate.numerator);
                CAPTURE(lateFrame);
                CAPTURE(late);
                int wrong = 0;
                for (int phase = 0; phase < 200; ++phase)
                {
                    util::FrameClock clock;
                    util::FrameClock onTime;
                    std::minstd_rand random(static_cast<unsigned>(phase + 1));
                    std::uniform_int_distribution<std::int64_t> jitter(-20'000, 20'000);
                    // From 0 after an index to 1/20 before the next one, where
                    // a first frame gets that next one.
                    auto const start = period * phase * 19 / 20 / 200 + 30'000;
                    bool off = false;
                    for (int n = 0; n < 300; ++n)
                    {
                        auto const time = ::mxlIndexToTimestamp(&rate, 90'000'000'000ULL + static_cast<std::uint64_t>(n)) + static_cast<std::uint64_t>(start + jitter(random));
                        auto const right = onTime.next(rate, time).index;
                        auto const index = clock.next(rate, time + (n == lateFrame ? static_cast<std::uint64_t>(period * late / 20) : 0)).index;
                        off = off || (n >= lateFrame + 2 && index != right);
                    }
                    // A late first frame can get the next index and keep it:
                    // the others then start at most the margin before theirs.
                    wrong += off && !(lateFrame == 0 && clock.early() > 0) ? 1 : 0;
                }
                CHECK(wrong == 0);
            }
        }
    }
}

TEST_CASE("frame clock: the host's clock is set back: the index waits, it never goes back")
{
    mxlRational const rate{50, 1};
    for (std::int64_t const back : {1'000'000LL, 30'000'000LL, 105'000'000LL, 900'000'000LL})
    {
        for (int phase = 0; phase < 20; ++phase)
        {
            CAPTURE(back);
            CAPTURE(phase);
            util::FrameClock clock;
            std::uint64_t last = 0;
            int dropped = 0;
            for (std::uint64_t n = 0; n < 400; ++n)
            {
                auto time = ::mxlIndexToTimestamp(&rate, 90'000'000'000ULL + n) + static_cast<std::uint64_t>(phase) * 1'000'000ULL;
                time -= n >= 100 ? static_cast<std::uint64_t>(back) : 0;
                auto const step = clock.next(rate, time);
                CHECK(step.index >= last);
                CHECK(step.slip >= -1);
                dropped += step.slip == -1 ? 1 : 0;
                last = step.index;
            }
            CHECK(dropped <= back / 20'000'000 + 1);
            // Right again: it is where a new count would be, or one beside it.
            util::FrameClock fresh;
            auto const time = ::mxlIndexToTimestamp(&rate, 90'000'000'400ULL) + static_cast<std::uint64_t>(phase) * 1'000'000ULL - static_cast<std::uint64_t>(back);
            auto const index = clock.next(rate, time).index;
            auto const right = fresh.next(rate, time).index;
            CHECK(index + 1 >= right);
            CHECK(index <= right + 1);
        }
    }
}

TEST_CASE("one late timestamp costs a picture, but no audio")
{
    auto const r = run("HD720p50", 0, 5'000'000, 40'000, 10, {.late = {100, 300}});
    CHECK(r.lost == 2);
    CHECK(r.empty == 2);
    CHECK(r.audioAtEnd == 0);
    CHECK(r.audioAdded == 0);
}

TEST_CASE("audio that the card delivers without a picture is no signal loss and is not lost")
{
    auto const r = run("HD720p50", 0, 5'000'000, 40'000, 10, {.audioAlone = {100, 101, 200}, .onlyAudio = {300}});
    CHECK(r.lost == 0);
    CHECK(r.empty == 1); // only the picture that never came
    CHECK(r.audioMoved == 0);
    CHECK(r.audioAtEnd == 0);
    CHECK(r.audioAdded == 0);
    CHECK(r.metrics.find("mxl_decklink_input_audio_without_picture_total{") != std::string::npos);
    auto const value = [&](std::string const& name) {
        return std::stoi(r.metrics.substr(r.metrics.find("} ", r.metrics.find(name + "{")) + 2));
    };
    CHECK(value("mxl_decklink_input_audio_without_picture_total") == 4);
    CHECK(value("mxl_decklink_signal_lost_total") == 0);
}

TEST_CASE("a slip at a frame without an audio packet moves the audio too")
{
    auto const r = run("HD720p50", 0, 5'000'000, 40'000, 10, {.lost = {100}, .withoutAudio = {101}});
    CHECK(r.empty == 1);
    CHECK(r.audioMoved == 0);
    CHECK(r.audioAtEnd == 0);
    CHECK(r.audioAdded == 960);
}

TEST_CASE("frame clock: at every phase of the start, with 20 us or 2 ms of jitter, only the drift makes a slip")
{
    // 60 min: 20 ms of drift at 5.6 ppm, 137 ms at 38 ppm.
    for (mxlRational const rate : {mxlRational{50, 1}, mxlRational{60000, 1001}})
    {
    auto const period = 1e9 * rate.denominator / rate.numerator;
    int const frames = 3600 * 50;
    for (double const ppm : {5.6, -5.6, 38.0, -38.0, 0.0})
    {
        for (std::int64_t const jitterNs : {20'000, 2'000'000})
        {
            CAPTURE(ppm);
            CAPTURE(rate.numerator);
            CAPTURE(jitterNs);
            int back = 0; // slips against the drift
            int most = 0;
            std::int64_t ahead = -20'000'000; // of the audio's end from the arrival
            for (int phase = 0; phase < 80; ++phase)
            {
                util::FrameClock clock;
                std::minstd_rand random(static_cast<unsigned>(phase + 1));
                std::uniform_int_distribution<std::int64_t> jitter(-jitterNs, jitterNs);
                auto const start = ::mxlIndexToTimestamp(&rate, 90'000'000'000ULL) + static_cast<std::uint64_t>(std::llround(phase * period / 80));
                int slips = 0;
                for (int n = 0; n < frames; ++n)
                {
                    auto const arrival = start + static_cast<std::uint64_t>(std::llround(n * period / (1 + ppm / 1e6)) + jitter(random));
                    auto const step = clock.next(rate, arrival);
                    back += step.slip != 0 && (ppm == 0 || (step.slip > 0) != (ppm < 0)) ? 1 : 0;
                    slips += static_cast<int>(std::abs(step.slip));
                    ahead = std::max(ahead, static_cast<std::int64_t>(::mxlIndexToTimestamp(&rate, step.index + 1) - arrival) - clock.early());
                }
                most = std::max(most, slips);
            }
            CHECK(back == 0);
            CHECK(most <= static_cast<int>(std::ceil(std::abs(ppm) * frames / 1e6)));
            CHECK(ahead <= 0);
        }
    }
    }
}

TEST_CASE("an input 38 ppm off the host clock loses one frame per slip, also with 2 ms of jitter")
{
    for (double const ppm : {38.0, -38.0})
    {
        for (std::int64_t const jitterNs : {20'000, 2'000'000})
        {
            CAPTURE(ppm);
            CAPTURE(jitterNs);
            // 5.7 ms of drift, through the limit where a frame slips.
            auto const r = run("HD720p50", ppm, ppm > 0 ? -5'500'000 : 8'500'000, jitterNs, 150);
            MESSAGE(ppm << " ppm, jitter " << jitterNs << " ns: lost " << r.lost << ", empty " << r.empty);
            CHECK((ppm > 0 ? r.lost : r.empty) == 1);
            CHECK((ppm > 0 ? r.empty : r.lost) == 0);
            CHECK(r.audioMoved <= 1);
        }
    }
}

TEST_CASE("frame clock: hours of drift with jitter slip once per frame, a clock that is set goes on at once")
{
    mxlRational const rate{50, 1};
    for (double const ppm : {5.6, -5.6})
    {
        util::FrameClock clock;
        std::minstd_rand random;
        std::uniform_int_distribution<std::int64_t> jitter(-500'000, 500'000);
        auto const start = ::mxlIndexToTimestamp(&rate, 90'000'000'000ULL) + 5'000'000;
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
    auto const at = [&](std::uint64_t index) { return clock.next(rate, ::mxlIndexToTimestamp(&rate, index + 1)); }; // when it arrived
    CHECK(at(1000).slip == 0);
    CHECK(at(1001).slip == 0);
    CHECK(at(1102).slip == 100);
    CHECK(at(1003).index == 1003); // set back by more than a second
    CHECK(at(1004).slip == 0);
}

TEST_CASE("an input's audio and ANC stay with their picture at every phase, and no audio lies in the future")
{
    for (std::string const modeName : {"HD720p50", "HD1080p25", "HD720p5994", "HD1080i50"})
    {
        auto const mode = *config::lookupVideoMode(modeName);
        mxlRational const rate{mode.rateNumerator, mode.rateDenominator};
        mxlRational const audioRate{48000, 1};
        auto const period = 1'000'000'000LL * rate.denominator / rate.numerator;
        std::error_code ec;
        auto const path = (fs::is_directory("/dev/shm", ec) ? fs::path("/dev/shm") : fs::temp_directory_path()) / ("mxldl-framestart-" + modeName + "-" + std::to_string(::getpid()));
        {
            mxlbridge::Domain domain(path.string());
            HandDevice device;
            ops::Registry metrics;
            config::Config global;
            global.domainPath = path.string();
            config::ChannelConfig ch;
            ch.label = ch.groupHint = "in";
            ch.videoModeName = modeName;
            ch.videoMode = mode;
            ch.audioChannelCount = 2;
            ch.videoFlowId = *util::parseUuid("7a0c2e11-1c1d-4a55-9a6e-0b1c2d3e7f01");
            ch.ancEnable = true;
            ch.ancFlowId = *util::parseUuid("7a0c2e11-1c1d-4a55-9a6e-0b1c2d3e7f21");
            ch.audioFlows.resize(1);
            ch.audioFlows[0].flowId = *util::parseUuid("7a0c2e11-1c1d-4a55-9a6e-0b1c2d3e7f11");
            ch.audioFlows[0].deckLinkChannels = {0, 1};
            channel::InputChannel input(global, ch, device, domain, metrics, "test");
            std::mutex mutex;
            std::optional<channel::InputChannel::RuntimeFlows> replaced;
            input.setRuntimeFlowsHandler([&](int, channel::InputChannel::RuntimeFlows const& flows) {
                std::lock_guard const lock{mutex};
                replaced = flows;
            });
            input.start();
            auto const waitFor = [&](auto const& done) {
                for (int i = 0; i < 1000 && !done(); ++i)
                {
                    std::this_thread::sleep_for(10ms);
                }
                return done();
            };
            REQUIRE(waitFor([&] { return input.status().state.load() == channel::State::Healthy; }));

            auto video = std::make_unique<mxlbridge::VideoReader>(domain, ch.videoFlowId.toString());
            auto audio = std::make_unique<mxlbridge::AudioReader>(domain, ch.audioFlows[0].flowId.toString());
            auto anc = std::make_unique<mxlbridge::VideoReader>(domain, ch.ancFlowId->toString());

            dl::VideoFrameView v;
            v.width = mode.width;
            v.height = mode.height;
            v.rowBytes = util::v210RowBytes(v.width);
            v.hasHardwareTimestamp = true;
            v.ancPackets.resize(1);
            v.ancPackets[0].lineNumber = 9;
            v.ancPackets[0].userData = {1};
            std::vector<std::uint8_t> const picture(v.rowBytes * v.height, 0x55);
            v.bytes = picture.data();
            std::vector<std::int32_t> const samples(2 * 2002, 1 << 20);
            auto arrival = ::mxlIndexToTimestamp(&rate, ::mxlGetCurrentIndex(&rate) + 100);
            std::uint64_t n = 0;
            auto const send = [&](bool signal = true) {
                arrival += static_cast<std::uint64_t>(period);
                v.hardwareTimestampNs = arrival;
                v.hasNoInputSource = !signal;
                dl::AudioPacketView a;
                a.bytes = samples.data();
                a.sampleFrames = static_cast<std::size_t>(util::audioSampleIndexOfFrame(rate, n + 1) - util::audioSampleIndexOfFrame(rate, n));
                ++n;
                device.callbacks.onFrame(v, signal ? &a : nullptr);
            };
            std::int64_t lowest = 1'000'000;
            std::int64_t highest = -1'000'000;
            std::int64_t ahead = -1'000'000;
            int ancOff = 0;
            int notItsStart = 0;
            auto const ancFrame = [&] { return anc->headIndex() / (mode.interlaced ? 2 : 1); }; // two fields a frame
            auto const look = [&] {
                auto const frame = video->headIndex();
                auto const end = static_cast<std::int64_t>(audio->headIndex());
                auto const off = end - static_cast<std::int64_t>(util::audioSampleIndexOfFrame(rate, frame + 1));
                lowest = std::min(lowest, off);
                highest = std::max(highest, off);
                ahead = std::max(ahead, end - static_cast<std::int64_t>(::mxlTimestampToIndex(&audioRate, arrival)));
                ancOff += ancFrame() == frame ? 0 : 1;
                // The index of the frame's start, or the one before.
                auto const start = static_cast<std::int64_t>(arrival - static_cast<std::uint64_t>(period) - ::mxlIndexToTimestamp(&rate, frame));
                notItsStart += start >= -period / 4 - 1'000'000 && start <= period * 12 / 10 + 1'000'000 ? 0 : 1;
            };
            auto const steady = [&](int frames) {
                for (int i = 0; i < frames; ++i)
                {
                    send();
                    look();
                }
            };
            auto const second = static_cast<int>(rate.numerator / rate.denominator) + 2;
            for (int phase = 0; phase < 20; ++phase)
            {
                // The signal comes back a twentieth of a frame later each time.
                send(false);
                arrival += static_cast<std::uint64_t>(period / 20);
                steady(5);
            }
            // Frames get lost, then the source slips one frame each way: in
            // the second after it the audio may be behind, not ahead.
            for (auto const jump : {2 * period, -period / 2, -period / 2, period / 2, period / 2, period / 2})
            {
                arrival += static_cast<std::uint64_t>(jump);
                for (int i = 0; i < second; ++i)
                {
                    send();
                    auto const end = static_cast<std::int64_t>(audio->headIndex());
                    ahead = std::max(ahead, end - static_cast<std::int64_t>(::mxlTimestampToIndex(&audioRate, arrival)));
                    ancOff += ancFrame() == video->headIndex() ? 0 : 1;
                }
                steady(5);
            }
            // Another format, and the flows that come with it.
            device.callbacks.onFormatChanged({mode, true});
            REQUIRE(waitFor([&] {
                std::lock_guard const lock{mutex};
                return replaced.has_value() && input.status().state.load() == channel::State::Healthy;
            }));
            video = std::make_unique<mxlbridge::VideoReader>(domain, replaced->videoId);
            audio = std::make_unique<mxlbridge::AudioReader>(domain, replaced->audioIds[0].second);
            anc = std::make_unique<mxlbridge::VideoReader>(domain, replaced->ancId.value());
            arrival += 6'000'000'000ULL + static_cast<std::uint64_t>(period / 3);
            steady(5);
            input.stop();

            CAPTURE(modeName);
            MESSAGE(modeName << ": audio " << lowest << " to " << highest << " samples after its picture, " << ahead << " ahead of its arrival");
            CHECK(lowest >= -480);
            CHECK(highest <= 1); // the cadence of 59.94
            CHECK(ahead <= 1);
            CHECK(ancOff == 0);
            CHECK(notItsStart == 0);
        }
        fs::remove_all(path, ec);
    }
}
