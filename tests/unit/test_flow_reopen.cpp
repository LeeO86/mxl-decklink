// SPDX-License-Identifier: MIT
// An output channel re-opens its MXL readers when the writer re-creates a
// flow under the same id (MXL_ERR_FLOW_INVALID), without a channel restart;
// reads video and audio from different domains; and rides out a source stall
// by repeating the last frame and playing silence, without a preroll reset.
#include <algorithm>
#include <cmath>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include <unistd.h>

#include <doctest/doctest.h>
#include <mxl/time.h>

#include "channel/input_channel.hpp"
#include "channel/output_channel.hpp"
#include "channel/reopen_schedule.hpp"
#include "config/videomodes.hpp"
#include "mxlbridge/audioreader.hpp"
#include "mxlbridge/audiowriter.hpp"
#include "mxlbridge/domain.hpp"
#include "mxlbridge/domainscan.hpp"
#include "mxlbridge/videoreader.hpp"
#include "mxlbridge/videowriter.hpp"
#include "ops/metrics.hpp"
#include "util/audioconv.hpp"
#include "util/interlace.hpp"
#include "util/logging.hpp"
#include "util/v210.hpp"

using namespace mxldl;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

TEST_CASE("reopen schedule: at once, then 100 ms, 200 ms, 500 ms and every 1 s while the flow is missing")
{
    constexpr std::uint64_t ms = 1'000'000ULL;
    channel::ReopenSchedule s;
    CHECK_FALSE(s.pending());
    CHECK_FALSE(s.due(0));

    s.flowInvalid(1000 * ms);
    CHECK(s.pending());
    CHECK(s.due(1000 * ms));

    s.openFailed(1000 * ms);
    CHECK_FALSE(s.due(1099 * ms));
    CHECK(s.due(1100 * ms));
    s.openFailed(1100 * ms);
    CHECK(s.due(1300 * ms));
    s.openFailed(1300 * ms);
    CHECK_FALSE(s.due(1799 * ms));
    CHECK(s.due(1800 * ms));
    s.openFailed(1800 * ms);
    CHECK(s.due(2800 * ms));
    s.openFailed(2800 * ms);
    CHECK_FALSE(s.due(3799 * ms));
    CHECK(s.due(3800 * ms));
    CHECK(s.failures() == 5);

    // Degraded once the flow has been missing for 1 s.
    CHECK_FALSE(s.degraded(1999 * ms));
    CHECK(s.degraded(2000 * ms));

    // Another reader of the channel goes invalid meanwhile: due at once, the
    // event keeps its start and its failure count.
    s.flowInvalid(3000 * ms);
    CHECK(s.due(3000 * ms));
    CHECK(s.failures() == 5);
    CHECK(s.pendingForNs(3000 * ms) == 2000 * ms);

    s.clear();
    CHECK_FALSE(s.pending());
    CHECK_FALSE(s.due(10'000 * ms));
    CHECK_FALSE(s.degraded(10'000 * ms));
    CHECK(s.failures() == 0);
}

namespace
{
    constexpr std::uint8_t kGen1 = 0x11;
    // Video sources write the grain index at this byte offset of each frame;
    // stamped audio sources write the 20 ms block number (sample index / 960)
    // modulo kStampModulo, shifted left by 16, into every sample (exact
    // through MXL's float32 samples).
    constexpr std::size_t kStampAt = 8;
    constexpr std::uint64_t kStampModulo = 30000;
    constexpr std::uint8_t kGen2 = 0x22;

    /// What the fake card was asked to play.
    struct Played
    {
        std::mutex mutex;
        std::vector<std::uint8_t> frames; // first byte of every scheduled frame
        std::uint64_t audioBlocks = 0;
        std::uint64_t audioBlocksWithSound = 0;
        std::uint64_t late = 0; // completions reported DisplayedLate
        /// Stamped sources (kStampAt): the grain index of every scheduled
        /// frame, and per audio block the block number paired with the grain
        /// scheduled last (both modulo kStampModulo).
        std::vector<std::int64_t> grains;
        std::vector<std::pair<std::int64_t, std::int64_t>> avPairs;
        std::atomic<int> delayMs{0}; // the card holds the next completion this long
        std::atomic<int> deliveryLatencyUs{0}; // every completion call comes this late (a real card's latency)
        std::atomic<bool> reportStreamTime{true}; // the card reports its playback position
        std::atomic<bool> streamWholeFrames{false}; // ... in whole frames only
        std::atomic<bool> keepBytes{false}; // keep the last scheduled frame's bytes
        std::vector<std::uint8_t> lastBytes;
        std::atomic<int> opens{0}; // how often the card's output was opened
        std::atomic<bool> refuseFrames{false}; // the card takes no frame
        std::uint32_t audioSampleFrames = 0; // of the last audio block
        std::vector<std::uint32_t> audioBlockSizes; // sample frames of every audio block
        double cardSpeed = 1.0; // the card's clock against the host's
        double startPhase = -1.0; // >= 0: the card starts this far into a frame of the TAI grid (0 to 1)
        /// At 50 frames/s, with stamped sources: the stream sample at which
        /// the card shows each frame (by grain) and plays each audio block.
        std::vector<std::pair<std::int64_t, std::int64_t>> shownAt;
        std::vector<std::pair<std::int64_t, std::int64_t>> heardAt;
        std::atomic<std::uint32_t> takeAudio{0xffffffff}; // the card takes at most this many samples of a block
        /// A cable from this output to an input: each frame at its end, with
        /// the sound that played during it.
        std::function<void(std::vector<std::uint8_t> const&, std::vector<std::int32_t> const&)> cable;
        std::uint64_t cutBlocks = 0; // audio scheduled after its time: the card can not play all of it
        std::uint64_t audioGaps = 0; // holes and overlaps between blocks
        std::atomic<std::int64_t> timeScale{0}; // of the last picture
        std::atomic<std::uint64_t> wrongTimes{0}; // pictures not at their frame

        std::size_t heardCount()
        {
            std::lock_guard const lock{mutex};
            return heardAt.size();
        }

        /// How late the audio blocks from `from` play after their picture:
        /// lowest and highest, in samples.
        std::pair<std::int64_t, std::int64_t> audioLate(std::size_t from)
        {
            std::lock_guard const lock{mutex};
            std::int64_t lowest = 1'000'000;
            std::int64_t highest = -1'000'000;
            for (auto i = from; i < heardAt.size(); ++i)
            {
                std::int64_t nearest = 1'000'000; // a repeated picture is shown twice
                for (auto const& [grain, at] : shownAt)
                {
                    auto const late = heardAt[i].second - at;
                    nearest = grain == heardAt[i].first && std::llabs(late) < std::llabs(nearest) ? late : nearest;
                }
                lowest = std::min(lowest, nearest);
                highest = std::max(highest, nearest);
            }
            return {lowest, highest};
        }

        /// Median of audio block - video grain over the pairs from `from`:
        /// constant while audio and video stay in sync.
        std::int64_t avOffset(std::size_t from)
        {
            std::lock_guard const lock{mutex};
            std::vector<std::int64_t> d;
            for (auto i = from; i < avPairs.size(); ++i)
            {
                d.push_back(avPairs[i].first - avPairs[i].second);
            }
            if (d.empty())
            {
                return 1'000'000;
            }
            std::sort(d.begin(), d.end());
            return d[d.size() / 2];
        }

        std::size_t pairCount()
        {
            std::lock_guard const lock{mutex};
            return avPairs.size();
        }

        /// Largest step between consecutive scheduled grains from `from` (1 =
        /// none skipped; a repeat is 0).
        std::int64_t largestGrainStep(std::size_t from)
        {
            std::lock_guard const lock{mutex};
            std::int64_t step = 0;
            for (auto i = std::max<std::size_t>(from, 1); i < grains.size(); ++i)
            {
                step = std::max(step, grains[i] - grains[i - 1]);
            }
            return step;
        }

        std::size_t grainCount()
        {
            std::lock_guard const lock{mutex};
            return grains.size();
        }

        std::uint64_t lateFrames()
        {
            std::lock_guard const lock{mutex};
            return late;
        }

        std::uint64_t blocks()
        {
            std::lock_guard const lock{mutex};
            return audioBlocks;
        }

        std::size_t frameCount()
        {
            std::lock_guard const lock{mutex};
            return frames.size();
        }

        std::size_t countSince(std::size_t from, std::uint8_t value)
        {
            std::lock_guard const lock{mutex};
            std::size_t n = 0;
            for (auto i = from; i < frames.size(); ++i)
            {
                n += frames[i] == value ? 1 : 0;
            }
            return n;
        }

        /// Audio blocks since pair `from` whose first sample is `value`.
        std::size_t audioSince(std::size_t from, std::int32_t value)
        {
            std::lock_guard const lock{mutex};
            std::size_t n = 0;
            for (auto i = from; i < avPairs.size(); ++i)
            {
                n += avPairs[i].first == value >> 16 ? 1 : 0;
            }
            return n;
        }

        std::uint64_t silentBlocks()
        {
            std::lock_guard const lock{mutex};
            return audioBlocks - audioBlocksWithSound;
        }

        std::uint64_t soundBlocks()
        {
            std::lock_guard const lock{mutex};
            return audioBlocksWithSound;
        }
    };

    /// Completes one scheduled frame per frame period. Like a DeckLink output, frame n (ids from 1) is shown
    /// n - 1 periods after the start: a frame scheduled after that (the
    /// callbacks held it up) completes DisplayedLate. Audio plays at its
    /// stream time; what comes after that time is lost.
    class FakePlayback final : public dl::IPlaybackSession
    {
    public:
        explicit FakePlayback(std::shared_ptr<Played> played)
            : _played(std::move(played))
        {}

        ~FakePlayback() override
        {
            stopPlayback();
        }

        std::optional<std::string> enable(Params const& params, dl::PlaybackCallbacks callbacks) override
        {
            _params = params;
            _callbacks = std::move(callbacks);
            return std::nullopt;
        }

        std::optional<std::uint64_t> scheduleFrame(std::uint8_t const* bytes, std::size_t size, std::int64_t time, std::int64_t duration, std::int64_t scale) override
        {
            _played->timeScale = scale;
            _played->wrongTimes += time == static_cast<std::int64_t>(_nextId - 1) * duration && duration * _params.mode.rateNumerator == scale * _params.mode.rateDenominator ? 0 : 1;
            if (_played->refuseFrames)
            {
                return std::nullopt;
            }
            std::lock_guard const lock{_played->mutex};
            _played->frames.push_back(size > 0 ? bytes[0] : 0);
            if (_played->keepBytes)
            {
                _played->lastBytes.assign(bytes, bytes + size);
            }
            if (size >= kStampAt + sizeof(std::uint64_t))
            {
                std::uint64_t index = 0;
                std::memcpy(&index, bytes + kStampAt, sizeof index);
                _played->grains.push_back(static_cast<std::int64_t>(index % kStampModulo));
                _played->shownAt.emplace_back(_played->grains.back(), static_cast<std::int64_t>(_nextId - 1) * 960);
            }
            auto const id = _nextId++;
            if (_played->cable)
            {
                _onCable[id].assign(bytes, bytes + size);
            }
            bool late = false;
            if (_running)
            {
                late = std::chrono::steady_clock::now() > _start + _period * static_cast<std::int64_t>(id - 1);
            }
            _queue.emplace_back(id, late);
            return id;
        }

        std::optional<std::string> scheduleAudio(void const* pcm, std::uint32_t sampleFrames, std::int64_t streamSample, std::uint32_t& taken) override
        {
            taken = std::min(sampleFrames, _played->takeAudio.load());
            auto const n = static_cast<std::size_t>(sampleFrames) * static_cast<std::size_t>(_params.audioChannelCount);
            auto const* samples = static_cast<std::int32_t const*>(pcm);
            bool sound = false;
            for (std::size_t i = 0; i < n && !sound; ++i)
            {
                sound = samples[i] != 0;
            }
            std::lock_guard const lock{_played->mutex};
            if (_params.audioContinuous)
            {
                // Joins what is in the buffer; a buffer that ran dry starts again now.
                streamSample = std::max(_audioEnd, _running ? static_cast<std::int64_t>(streamSeconds() * 48000.0) : 0);
            }
            if (_played->cable)
            {
                _sound.resize(std::max(_sound.size(), static_cast<std::size_t>(streamSample) * 2 + n));
                std::copy_n(samples, n, _sound.begin() + streamSample * 2);
            }
            ++_played->audioBlocks;
            _played->audioSampleFrames = sampleFrames;
            _played->audioBlockSizes.push_back(sampleFrames);
            _played->audioGaps += streamSample == _audioEnd ? 0 : 1;
            _audioEnd = streamSample + sampleFrames;
            _played->cutBlocks += _running && streamSample < static_cast<std::int64_t>(streamSeconds() * 48000.0) ? 1 : 0;
            if (sound)
            {
                _played->heardAt.emplace_back(samples[0] >> 16, streamSample);
            }
            _played->audioBlocksWithSound += sound ? 1 : 0;
            if (sound && !_played->grains.empty())
            {
                // A stamped source writes the block number into each sample.
                _played->avPairs.emplace_back(static_cast<std::int64_t>(samples[0] >> 16), _played->grains.back());
            }
            return std::nullopt;
        }

        std::optional<std::string> beginAudioPreroll() override
        {
            return std::nullopt;
        }

        std::optional<std::string> endAudioPreroll() override
        {
            return std::nullopt;
        }

        std::optional<std::string> startPlayback(std::int64_t, std::int64_t) override
        {
            auto const period = std::chrono::nanoseconds(static_cast<std::int64_t>(1e9 * _params.mode.rateDenominator / _params.mode.rateNumerator / _played->cardSpeed));
            if (_played->startPhase >= 0)
            {
                mxlRational const rate{_params.mode.rateNumerator, _params.mode.rateDenominator};
                auto const now = ::mxlGetTime();
                auto at = ::mxlIndexToTimestamp(&rate, ::mxlTimestampToIndex(&rate, now)) + static_cast<std::uint64_t>(_played->startPhase * static_cast<double>(period.count()));
                while (at < now)
                {
                    at += static_cast<std::uint64_t>(period.count());
                }
                std::this_thread::sleep_for(std::chrono::nanoseconds(at - now));
            }
            {
                std::lock_guard const lock{_played->mutex};
                _period = period;
                _start = std::chrono::steady_clock::now();
                _running = true;
            }
            _ticker = std::thread([this, period] {
                auto next = _start + period;
                while (_running)
                {
                    std::this_thread::sleep_until(next);
                    next += period;
                    std::optional<std::uint64_t> id;
                    auto result = dl::CompletionResult::Completed;
                    {
                        std::lock_guard const lock{_played->mutex};
                        if (!_queue.empty())
                        {
                            id = _queue.front().first;
                            if (_queue.front().second)
                            {
                                result = dl::CompletionResult::DisplayedLate;
                                ++_played->late;
                            }
                            _queue.pop_front();
                        }
                    }
                    if (auto const latency = _played->deliveryLatencyUs.load(); latency > 0)
                    {
                        std::this_thread::sleep_for(std::chrono::microseconds(latency));
                    }
                    if (auto const delay = _played->delayMs.exchange(0); delay > 0)
                    {
                        // Output-side trouble: the card's calls come late,
                        // then in a burst (sleep_until is already past).
                        std::this_thread::sleep_for(std::chrono::milliseconds(delay));
                    }
                    if (id && _running)
                    {
                        _callbacks.onFrameCompleted(*id, result);
                    }
                    if (id && _running)
                    {
                        sendOverCable(*id);
                    }
                }
            });
            return std::nullopt;
        }

        void stopPlayback() override
        {
            _running = false;
            if (_ticker.joinable())
            {
                _ticker.join();
            }
        }

        void disable() override {}

        std::uint32_t bufferedVideoFrames() override
        {
            std::lock_guard const lock{_played->mutex};
            return static_cast<std::uint32_t>(_queue.size());
        }

        std::uint32_t bufferedAudioFrames() override
        {
            std::lock_guard const lock{_played->mutex};
            auto const left = _audioEnd - (_running ? static_cast<std::int64_t>(streamSeconds() * 48000.0) : 0);
            return left > 0 ? static_cast<std::uint32_t>(left) : 0;
        }

        bool referenceLocked() override
        {
            return true;
        }

        std::optional<std::uint64_t> streamTimeNs() override
        {
            if (!_running || !_played->reportStreamTime)
            {
                return std::nullopt;
            }
            auto const t = static_cast<std::uint64_t>(streamSeconds() * 1e9);
            auto const period = static_cast<std::uint64_t>(static_cast<double>(_period.count()) * _played->cardSpeed);
            return _played->streamWholeFrames && period > 0 ? t / period * period : t;
        }

        std::optional<std::uint64_t> outputClockNs() override
        {
            return static_cast<std::uint64_t>(streamSeconds() * 1e9);
        }

    private:
        void sendOverCable(std::uint64_t id)
        {
            std::vector<std::uint8_t> picture;
            std::vector<std::int32_t> sound;
            decltype(_played->cable) cable;
            {
                std::lock_guard const lock{_played->mutex};
                cable = _played->cable;
                if (!cable || !_onCable.contains(id))
                {
                    return;
                }
                picture = std::move(_onCable[id]);
                _onCable.erase(id);
                auto const sampleAt = [&](std::uint64_t frame) {
                    return static_cast<std::size_t>(frame * 48000 * static_cast<std::uint64_t>(_params.mode.rateDenominator) / static_cast<std::uint64_t>(_params.mode.rateNumerator));
                };
                _sound.resize(std::max(_sound.size(), sampleAt(id) * 2));
                sound.assign(_sound.begin() + static_cast<std::ptrdiff_t>(sampleAt(id - 1) * 2), _sound.begin() + static_cast<std::ptrdiff_t>(sampleAt(id) * 2));
            }
            cable(picture, sound);
        }

        std::map<std::uint64_t, std::vector<std::uint8_t>> _onCable; // frames by id
        std::vector<std::int32_t> _sound; // the whole stream, two channels

        [[nodiscard]] double streamSeconds() const
        {
            return std::chrono::duration<double>(std::chrono::steady_clock::now() - _start).count() * _played->cardSpeed;
        }

        std::int64_t _audioEnd = 0;
        std::shared_ptr<Played> _played;
        Params _params;
        dl::PlaybackCallbacks _callbacks;
        std::deque<std::pair<std::uint64_t, bool>> _queue; // id, scheduled late
        std::chrono::steady_clock::time_point _start;
        std::chrono::nanoseconds _period{0};
        std::uint64_t _nextId = 1;
        std::atomic<bool> _running{false};
        std::thread _ticker;
    };

    class FakeSubDevice final : public dl::ISubDevice
    {
    public:
        explicit FakeSubDevice(std::shared_ptr<Played> played)
            : _played(std::move(played))
        {
            _info.displayName = "fake output";
            _info.supportsPlayback = true;
        }

        [[nodiscard]] dl::SubDeviceInfo const& info() const override
        {
            return _info;
        }

        [[nodiscard]] bool supportsMode(config::VideoMode const&, config::Direction) override
        {
            return true;
        }

        dl::SubDeviceStatus status() override
        {
            dl::SubDeviceStatus st;
            st.sdiOutput = sdi;
            return st;
        }

        dl::SdiLevelResult setSdiOutputLevel(config::SdiLevel level, config::VideoMode const& mode) override
        {
            levelCalls.push_back(level);
            dl::SdiLevelResult r;
            if (level == config::SdiLevel::Driver)
            {
                return r;
            }
            if (level == config::SdiLevel::A && !sdi.supportsSmpteLevelA.value_or(false))
            {
                r.fallback = true;
                r.details = "the card does not support SMPTE Level A output";
                return r;
            }
            sdi.smpteLevelA = level == config::SdiLevel::A;
            r.applied = true;
            if (level == config::SdiLevel::A && mode.height <= 1080 && sdi.linkConfiguration != "single")
            {
                if (refuseSingleLink)
                {
                    r.partial = true;
                    r.details = "SetInt(bmdDeckLinkConfigSDIOutputLinkConfiguration) refused";
                }
                else
                {
                    sdi.linkConfiguration = "single";
                    r.linkChanged = true;
                }
            }
            return r;
        }

        void releaseSdiOutputLevel() override
        {
            ++releases;
        }

        bool refuseSingleLink = false;
        int releases = 0;

        dl::SdiOutputConfig sdi; // what the fake card reports
        std::vector<config::SdiLevel> levelCalls;

        std::unique_ptr<dl::ICaptureSession> openCapture() override
        {
            return nullptr;
        }

        std::unique_ptr<dl::IPlaybackSession> openPlayback() override
        {
            ++_played->opens;
            return std::make_unique<FakePlayback>(_played);
        }

    private:
        std::shared_ptr<Played> _played;
        dl::SubDeviceInfo _info;
    };

    /// Runs `step` every few milliseconds on its own thread until destroyed.
    class Pump
    {
    public:
        explicit Pump(std::function<void()> step)
            : _thread([this, step = std::move(step)] {
                while (!_stop)
                {
                    step();
                    std::this_thread::sleep_for(2ms);
                }
            })
        {}

        ~Pump()
        {
            _stop = true;
            _thread.join();
        }

    private:
        std::atomic<bool> _stop{false};
        std::thread _thread;
    };

    /// A video writer that commits the grain of the current TAI time, every
    /// byte set to `fill`.
    class VideoSource
    {
    public:
        /// `invalidFirst`: the first grains it writes are marked invalid.
        VideoSource(mxlbridge::Domain& domain, mxlbridge::VideoFlowParams const& p, std::uint8_t fill, bool startPaused = false, int invalidFirst = 0)
            : paused(startPaused)
            , _invalidLeft(invalidFirst)
            , _writer(domain, p, 1)
            , _frame(_writer.grainPayloadSize() > 0 ? _writer.grainPayloadSize() : 1, fill)
            , _pump([this] {
                if (paused)
                {
                    return; // the flow stays, no new grains: a source stall
                }
                if (auto const step = stepMs.load(); step > 0)
                {
                    // A source slower than real time: the next grain every
                    // `step` ms, whatever the time says.
                    auto const t = std::chrono::steady_clock::now();
                    if (t >= _nextStep)
                    {
                        _nextStep = t + std::chrono::milliseconds(step);
                        put(_last + 1);
                    }
                    return;
                }
                auto const rate = _writer.grainRate();
                // `offset` grains behind the current time; a larger offset
                // writes nothing until the time has caught up with it.
                auto const index = ::mxlGetCurrentIndex(&rate) - offset.load();
                if (index > _last)
                {
                    put(index);
                }
            })
        {}

        std::atomic<bool> paused{false};
        std::atomic<std::uint64_t> offset{0}; // source latency in grains
        std::atomic<int> stepMs{0}; // > 0: one grain every stepMs, slower than real time
        /// The newest grain has only half its slices until the next one is
        /// written (a writer that commits slice by slice).
        std::atomic<bool> partialNewest{false};
        std::atomic<int> invalidNext{0}; // the next grains written are marked invalid

    private:
        void put(std::uint64_t index)
        {
            if (_frame.size() >= kStampAt + sizeof index)
            {
                std::memcpy(_frame.data() + kStampAt, &index, sizeof index);
            }
            if (_invalidLeft > 0 || invalidNext > 0)
            {
                if (_invalidLeft > 0)
                {
                    --_invalidLeft;
                }
                else
                {
                    --invalidNext;
                }
                (void)_writer.writeInvalid(index);
            }
            else if (partialNewest)
            {
                if (_last != 0 && _lastPartial)
                {
                    std::memcpy(_frame.data() + kStampAt, &_last, sizeof _last);
                    (void)_writer.writeFrame(_last, _frame.data(), _frame.size());
                    std::memcpy(_frame.data() + kStampAt, &index, sizeof index);
                }
                (void)_writer.writePartial(index, _frame.data(), _frame.size(), 1);
                _lastPartial = true;
            }
            else
            {
                (void)_writer.writeFrame(index, _frame.data(), _frame.size());
                _lastPartial = false;
            }
            _last = index;
        }

        int _invalidLeft = 0;
        bool _lastPartial = false;
        mxlbridge::VideoWriter _writer;
        std::vector<std::uint8_t> _frame;
        std::uint64_t _last = 0;
        std::chrono::steady_clock::time_point _nextStep{};
        Pump _pump; // last: stops before the writer goes
    };

    /// An interlaced video writer (util/interlace.hpp): frame k of the
    /// current TAI time as field grains 2k and 2k + 1. Byte c of frame line r
    /// is the low byte of r * 7 + c; line 0 carries k at kStampAt.
    class InterlacedSource
    {
    public:
        InterlacedSource(mxlbridge::Domain& domain, mxlbridge::VideoFlowParams const& p)
            : _writer(domain, p, 1)
            , _rate{p.rateNumerator, p.rateDenominator}
            , _bff(p.bottomFieldFirst)
            , _height(p.height)
            , _lineBytes(util::v210RowBytes(p.width))
            , _pump([this] {
                auto const k = ::mxlGetCurrentIndex(&_rate);
                if (k <= _last)
                {
                    return;
                }
                std::memcpy(_frame.data() + kStampAt, &k, sizeof k);
                auto const first = util::fieldParity(2 * k, _bff);
                (void)_writer.writeField(2 * k, _frame.data(), _lineBytes, _height, first);
                (void)_writer.writeField(2 * k + 1, _frame.data(), _lineBytes, _height, first ^ 1U);
                _last = k;
            })
        {}

        /// The frame without its stamp.
        static std::uint8_t expected(std::uint32_t row, std::size_t column)
        {
            return static_cast<std::uint8_t>(row * 7 + column);
        }

    private:
        static std::vector<std::uint8_t> pattern(std::size_t lineBytes, std::uint32_t height)
        {
            std::vector<std::uint8_t> frame(lineBytes * height);
            for (std::uint32_t r = 0; r < height; ++r)
            {
                for (std::size_t c = 0; c < lineBytes; ++c)
                {
                    frame[r * lineBytes + c] = expected(r, c);
                }
            }
            return frame;
        }

        mxlbridge::VideoWriter _writer;
        mxlRational _rate;
        bool _bff;
        std::uint32_t _height;
        std::size_t _lineBytes;
        std::vector<std::uint8_t> _frame = pattern(_lineBytes, _height);
        std::uint64_t _last = 0;
        Pump _pump; // last: stops before the writer goes
    };

    /// AudioSource value that stamps each sample with its block number.
    constexpr std::int32_t kStamped = -1;

    /// An audio writer that commits every sample up to the current TAI time
    /// less `lag` samples; with `block`, only whole blocks of that size.
    class AudioSource
    {
    public:
        std::atomic<std::uint64_t> lag; // samples; changed while it runs: a jump

        AudioSource(mxlbridge::Domain& domain, mxlbridge::AudioFlowParams const& p, std::int32_t value, std::uint64_t block = 0, std::uint64_t startLag = 0)
            : lag(startLag)
            , _block(block)
            , _writer(domain, p, 1)
            , _value(value)
            , _pump([this] {
                if (paused)
                {
                    _last = 0; // resumes at the current time, like a restarted origin
                    return;
                }
                auto const rate = _writer.sampleRate();
                auto const now = ::mxlGetCurrentIndex(&rate) - lag;
                if (_last == 0)
                {
                    _last = now - 4800;
                }
                while (_last + std::max<std::uint64_t>(_block, 1) <= now)
                {
                    auto const count = _block != 0 ? _block : std::min<std::uint64_t>(now - _last, 480);
                    _pcm.assign(static_cast<std::size_t>(count) * 2, _value);
                    if (_value == kStamped)
                    {
                        for (std::uint64_t i = 0; i < count; ++i)
                        {
                            auto const stamp = static_cast<std::int32_t>(((_last + i) / 960 % kStampModulo) << 16 | 0x100); // never 0: that is silence
                            _pcm[2 * i] = stamp;
                            _pcm[2 * i + 1] = stamp;
                        }
                    }
                    int const map[] = {0, 1};
                    (void)_writer.writeSamples(_last + count, _pcm.data(), static_cast<std::size_t>(count), 2, map, config::AudioSampleType::Int32);
                    _last += count;
                    std::this_thread::sleep_for(std::chrono::microseconds(blockGapUs));
                }
            })
        {}

        std::atomic<bool> paused{false};
        std::atomic<int> blockGapUs{0}; // pause after each block, also when it writes several to catch up

    private:
        std::uint64_t _block;
        mxlbridge::AudioWriter _writer;
        std::int32_t _value;
        std::uint64_t _last = 0;
        std::vector<std::int32_t> _pcm;
        Pump _pump;
    };

    struct Rig
    {
        fs::path path;
        std::unique_ptr<mxlbridge::Domain> domain;
        config::Config global;
        config::ChannelConfig ch;
        ops::Registry metrics;
        std::shared_ptr<Played> played = std::make_shared<Played>();
        std::unique_ptr<FakeSubDevice> sub = std::make_unique<FakeSubDevice>(played);
        mxlbridge::VideoFlowParams video;
        mxlbridge::AudioFlowParams audio;

        /// tmpfs when there is one (as in production): a domain on a disk
        /// can stall a read for writeback and make the timing checks flaky.
        static fs::path root()
        {
            std::error_code ec;
            return fs::is_directory("/dev/shm", ec) ? fs::path("/dev/shm") : fs::temp_directory_path();
        }

        explicit Rig(char const* name)
            : path(root() / (std::string("mxldl-reopen-") + name + "-" + std::to_string(::getpid())))
        {
            fs::remove_all(path);
            domain = std::make_unique<mxlbridge::Domain>(path.string());

            auto const mode = *config::lookupVideoMode("HD720p50");
            video.id = *util::parseUuid("5d1f0c55-3a0e-4f0b-8f4d-1c2a3b4c5d01");
            video.label = "reopen-video";
            video.groupHint = "reopen:Video";
            video.width = mode.width;
            video.height = mode.height;
            video.rateNumerator = mode.rateNumerator;
            video.rateDenominator = mode.rateDenominator;

            audio.id = *util::parseUuid("5d1f0c55-3a0e-4f0b-8f4d-1c2a3b4c5d02");
            audio.label = "reopen-audio";
            audio.groupHint = "reopen:Audio";
            audio.channelCount = 2;

            ch.index = 0;
            ch.label = "ch0";
            ch.direction = config::Direction::Output;
            ch.videoModeName = mode.name;
            ch.videoMode = mode;
            ch.videoFlowId = video.id;
            ch.audioEnable = false;
            ch.audioChannelCount = 2;
            ch.audioSampleType = config::AudioSampleType::Int32;
        }

        void withAudio()
        {
            ch.audioEnable = true;
            config::AudioFlowConfig af;
            af.index = 1;
            af.flowId = audio.id;
            af.channelCount = 2;
            af.deckLinkChannels = {0, 1};
            ch.audioFlows = {af};
        }

        ~Rig()
        {
            domain.reset();
            std::error_code ec;
            fs::remove_all(path, ec);
        }

        double reopens()
        {
            return metrics.counter("mxl_decklink_flow_reopens_total", "", labels()).value();
        }

        double reconnects()
        {
            return metrics.counter("mxl_decklink_reconnect_total", "", labels()).value();
        }

        double counter(char const* name, char const* label = nullptr, char const* value = nullptr)
        {
            auto l = labels();
            if (label != nullptr)
            {
                l.emplace_back(label, value);
            }
            return metrics.counter(name, "", l).value();
        }

        ops::Labels labels() const
        {
            return {
                {"card_id", "test"},
                {"channel_index", "0"},
                {"channel_label", "ch0"},
                {"direction", "output"},
                {"subdevice_index", "0"},
            };
        }
    };

    /// Collects the log lines written while it lives.
    class LogCapture
    {
    public:
        LogCapture()
        {
            log::setSink([this](std::string const& line) {
                std::lock_guard const lock{_mutex};
                _lines.push_back(line);
            });
        }

        ~LogCapture()
        {
            log::setSink({});
        }

        /// Lines of event `name`.
        std::vector<std::string> of(std::string const& name)
        {
            std::lock_guard const lock{_mutex};
            std::vector<std::string> out;
            for (auto const& line : _lines)
            {
                if (line.find("\"event\":\"" + name + "\"") != std::string::npos)
                {
                    out.push_back(line);
                }
            }
            return out;
        }

    private:
        std::mutex _mutex;
        std::vector<std::string> _lines;
    };

    bool waitUntil(std::function<bool()> const& done, std::chrono::milliseconds limit)
    {
        auto const until = std::chrono::steady_clock::now() + limit;
        while (std::chrono::steady_clock::now() < until)
        {
            if (done())
            {
                return true;
            }
            std::this_thread::sleep_for(10ms);
        }
        return done();
    }
}

TEST_CASE("output channel re-opens a re-created video flow and keeps playing")
{
    Rig rig("video");
    auto source = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
    std::this_thread::sleep_for(200ms);

    channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
    out.start();
    REQUIRE(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 3s));
    REQUIRE(waitUntil([&] { return rig.played->countSince(0, kGen1) >= 10; }, 2s));

    // The writer goes; the flow stays missing for longer than 1 s, then comes
    // back under the same id with a new data file.
    source.reset();
    auto const gapStart = rig.played->frameCount();
    std::this_thread::sleep_for(1500ms);
    // SDI never stops: the last frame is repeated while the flow is missing.
    CHECK(rig.played->frameCount() - gapStart >= 50);
    CHECK(out.status().state.load() == channel::State::Degraded);
    CHECK(rig.reopens() == 1.0);

    auto const before = rig.played->frameCount();
    source = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen2);
    CHECK(waitUntil([&] { return rig.played->countSince(before, kGen2) >= 10; }, 3s));
    CHECK(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 1s));

    // One event, one count; no channel restart and no preroll reset.
    CHECK(rig.reopens() == 1.0);
    CHECK(rig.reconnects() == 0.0);
    CHECK(out.status().reconnects.load() == 0);

    out.stop();
    source.reset();
}

TEST_CASE("a source that was missing for 9 s plays within 3 s of its return")
{
    // The pause between two bring-ups grew to 5 and then 10 s, also when only
    // the source was missing (the output started before its source).
    Rig rig("return");
    channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
    LogCapture logs;
    out.start();
    std::this_thread::sleep_for(9s);
    CHECK(rig.played->frameCount() == 0);
    // Tried every second, but logged once, and again after a minute.
    CHECK(out.status().reconnects.load() >= 6);
    CHECK(logs.of("output_channel_bringup_exception").size() == 1);
    CHECK(logs.of("channel_bringup_failed").size() == 1);
    CHECK(logs.of("channel_state_changed").size() <= 2);
    auto const source = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
    CHECK(waitUntil([&] { return rig.played->countSince(0, kGen1) >= 10; }, 3s));
    CHECK(out.status().state.load() == channel::State::Healthy);
    CHECK(logs.of("channel_state_changed").back().find("\"to\":\"healthy\"") != std::string::npos);
    out.stop();
}

TEST_CASE("two directories with one domain id: the output goes on with the one where the flow is written")
{
    Rig rig("double");
    rig.withAudio();
    fs::path const root = rig.path.string() + "-root";
    fs::remove_all(root);
    std::string const id = "11111111-1111-4111-8111-111111111111";
    struct Side
    {
        std::string path;
        std::unique_ptr<mxlbridge::Domain> domain;
        std::unique_ptr<VideoSource> video;
        std::unique_ptr<AudioSource> audio;
    };
    Side sides[2];
    for (int i = 0; i < 2; ++i)
    {
        sides[i].path = (root / (i == 0 ? "origin" : "mirror")).string();
        CHECK(mxlbridge::adoptOutputDomain({sides[i].path, id, std::nullopt}) == id);
        sides[i].domain = std::make_unique<mxlbridge::Domain>(sides[i].path);
    }
    std::uint8_t fill = 0x30;
    auto const create = [&](Side& s) {
        s.video.reset();
        s.audio.reset();
        ++fill;
        s.video = std::make_unique<VideoSource>(*s.domain, rig.video, fill);
        s.audio = std::make_unique<AudioSource>(*s.domain, rig.audio, fill << 16);
    };
    auto const plays = [&](std::string const& name) {
        CAPTURE(name);
        auto const from = std::chrono::steady_clock::now();
        auto const frames = rig.played->frameCount();
        auto const pairs = rig.played->pairCount();
        CHECK(waitUntil([&] { return rig.played->countSince(frames, fill) >= 10; }, 4s));
        CHECK(waitUntil([&] { return rig.played->audioSince(pairs, fill << 16) >= 10; }, 1s));
        MESSAGE(name << ": 10 new frames and blocks after "
                     << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - from).count() << " ms");
    };

    rig.global.domainScanPath = root.string();
    rig.ch.readerDomainPath = sides[0].path;
    rig.ch.readerDomainId = id;
    rig.ch.audioFlows[0].readerDomainPath = sides[0].path;
    rig.ch.audioFlows[0].readerDomainId = id;
    create(sides[0]);
    std::this_thread::sleep_for(200ms);
    channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
    out.start();
    plays("start");

    // The flow files stay, nothing is written any more: like a killed writer.
    auto const kill = [](Side& s) {
        s.video->paused = true;
        s.audio->paused = true;
    };
    for (auto const& [from, to] : {std::pair{0, 1}, std::pair{1, 0}})
    {
        auto const reopens = rig.reopens();
        kill(sides[from]);
        create(sides[to]);
        plays(from == 0 ? "origin dead, mirror live" : "mirror dead, origin live");
        CHECK(rig.reopens() == reopens + 2);
    }
    // Dead files in both: nothing to switch to, no swapping back and forth.
    kill(sides[0]);
    std::this_thread::sleep_for(700ms); // the newest grain is no longer young
    auto const reopens = rig.reopens();
    std::this_thread::sleep_for(3s);
    CHECK(rig.reopens() == reopens);
    CHECK(out.status().state.load() == channel::State::Degraded);
    // The flow is gone from the directory, not only dead.
    sides[0].video.reset();
    sides[0].audio.reset();
    create(sides[1]);
    plays("origin deleted, mirror live");
    CHECK(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 1s));
    CHECK(rig.reconnects() == 0.0);
    out.stop();

    // A start while the directory of the route holds only the dead flow.
    create(sides[0]);
    std::this_thread::sleep_for(100ms);
    kill(sides[0]);
    create(sides[1]);
    channel::OutputChannel second(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
    second.start();
    plays("start on the dead one");
    second.stop();
    for (auto& s : sides)
    {
        s.video.reset();
        s.audio.reset();
        s.domain.reset();
    }
    fs::remove_all(root);
}

TEST_CASE("video and audio come back within 3 s, whatever happened to the source")
{
    Rig rig("matrix");
    rig.withAudio();
    auto const path = rig.path.string() + "-source"; // a domain of its own, so that it can go away
    auto const mirror = rig.path.string() + "-new";
    fs::remove_all(path);
    fs::remove_all(mirror);
    auto domain = std::make_unique<mxlbridge::Domain>(path);
    rig.ch.readerDomainPath = path;
    rig.ch.audioFlows[0].readerDomainPath = path;

    constexpr std::int32_t kSound[] = {0x10000000, 0x20000000};
    std::unique_ptr<mxlbridge::Domain> newDomain;
    std::unique_ptr<VideoSource> video;
    std::unique_ptr<AudioSource> audio;
    int generation = 0;
    auto const create = [&](mxlbridge::Domain& in) {
        generation ^= 1;
        video = std::make_unique<VideoSource>(in, rig.video, generation == 1 ? kGen1 : kGen2);
        audio = std::make_unique<AudioSource>(in, rig.audio, kSound[generation]);
    };
    auto const destroy = [&] {
        video.reset();
        audio.reset();
    };
    create(*domain);
    std::this_thread::sleep_for(200ms);

    channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
    out.start();
    REQUIRE(waitUntil([&] { return rig.played->countSince(0, kGen1) >= 10 && rig.played->audioSince(0, kSound[1]) >= 10; }, 3s));

    struct Case
    {
        std::string name;
        double reopens; // 0: the flow stayed
        std::function<void()> act;
    };
    std::vector<Case> const cases = {
        {"stalls for 5 s", 0,
            [&] {
                video->paused = true;
                audio->paused = true;
                std::this_thread::sleep_for(5s);
                video->paused = false;
                audio->paused = false;
            }},
        {"gone for 5 s", 2,
            [&] {
                destroy();
                std::this_thread::sleep_for(5s);
                create(*domain);
            }},
        {"replaced at once", 2,
            [&] {
                destroy();
                create(*domain);
            }},
        {"replaced while the newest grain is invalid", 2,
            [&] {
                video->invalidNext = 1000;
                std::this_thread::sleep_for(200ms);
                destroy();
                create(*domain);
            }},
        {"the domain directory gone for 2 s", 2,
            [&] {
                destroy();
                domain.reset();
                fs::remove_all(path);
                std::this_thread::sleep_for(2s);
                domain = std::make_unique<mxlbridge::Domain>(path);
                create(*domain);
            }},
        {"replaced by a rename (a mirror)", 2,
            [&] {
                destroy();
                newDomain = std::make_unique<mxlbridge::Domain>(mirror);
                create(*newDomain);
                for (auto const& id : {rig.video.id, rig.audio.id})
                {
                    fs::rename(fs::path(mirror) / (id.toString() + ".mxl-flow"), fs::path(path) / (id.toString() + ".mxl-flow"));
                }
            }},
    };
    for (auto const& c : cases)
    {
        CAPTURE(c.name);
        auto const reopens = rig.reopens();
        auto const oldGeneration = generation;
        c.act();
        auto const returned = std::chrono::steady_clock::now();
        auto const frames = rig.played->frameCount();
        auto const pairs = rig.played->pairCount();
        auto const grains = out.status().grainsCommitted.load();
        // New pictures and new sound, not the held ones.
        CHECK((c.reopens == 0) == (generation == oldGeneration));
        CHECK(waitUntil([&] { return rig.played->countSince(frames, generation == 1 ? kGen1 : kGen2) >= 10 && out.status().grainsCommitted.load() >= grains + 10; }, 3s));
        auto const videoMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - returned).count();
        CHECK(waitUntil([&] { return rig.played->audioSince(pairs, kSound[generation]) >= 10; }, 3s));
        auto const audioMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - returned).count();
        MESSAGE(c.name << ": 10 new frames after " << videoMs << " ms, 10 blocks of new sound after " << audioMs << " ms");
        CHECK(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 1s));
        CHECK(waitUntil([&] { return rig.reopens() == reopens + c.reopens; }, 1s));
    }
    CHECK(rig.reconnects() == 0.0);
    out.stop();
    destroy();
    domain.reset();
    newDomain.reset();
    std::error_code ec;
    fs::remove_all(path, ec);
    fs::remove_all(mirror, ec);
}

TEST_CASE("a source replaced by one with another rate or frame size is refused with the reason, and the right one plays again")
{
    Rig rig("format");
    LogCapture logs;
    auto source = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
    std::this_thread::sleep_for(200ms);
    channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
    out.start();
    REQUIRE(waitUntil([&] { return rig.played->countSince(0, kGen1) >= 10; }, 3s));

    std::size_t refused = 0;
    for (bool const rate : {true, false})
    {
        CAPTURE(rate);
        auto other = rig.video;
        if (rate)
        {
            other.rateNumerator = 25;
        }
        else
        {
            other.width = 1920;
            other.height = 1080;
        }
        source.reset();
        source = std::make_unique<VideoSource>(*rig.domain, other, kGen2);
        CHECK(waitUntil([&] { return logs.of("output_format_mismatch").size() > refused; }, 3s));
        CHECK(waitUntil([&] { return out.status().state.load() == channel::State::Failed; }, 1s));
        CHECK(rig.played->countSince(0, kGen2) == 0); // never on the output

        source.reset();
        auto const before = rig.played->frameCount();
        source = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
        CHECK(waitUntil([&] { return rig.played->countSince(before, kGen1) >= 10; }, 3s));
        CHECK(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 1s));
        refused = logs.of("output_format_mismatch").size();
    }
    out.stop();
}

TEST_CASE("a source with only invalid grains, and a card that takes no frames, do not switch the output on and off every second")
{
    Rig rig("onlyinvalid");
    auto source = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
    source->invalidNext = 1'000'000;
    std::this_thread::sleep_for(300ms);
    channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
    out.start();
    std::this_thread::sleep_for(6s);
    CHECK(rig.played->opens == 0);
    CHECK(rig.played->frameCount() == 0);
    source->invalidNext = 0;
    CHECK(waitUntil([&] { return rig.played->countSince(0, kGen1) >= 10; }, 3s));
    CHECK(rig.played->opens == 1);
    out.stop();

    // A fault of the card: the usual back-off (0.5, 1, 2, 5 s), not once a second.
    rig.played->refuseFrames = true;
    rig.played->opens = 0;
    channel::OutputChannel faulty(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
    faulty.start();
    std::this_thread::sleep_for(8s);
    CHECK(rig.played->opens >= 2);
    CHECK(rig.played->opens <= 5);
    faulty.stop();
}

TEST_CASE("output channel re-opens a re-created audio flow of its sync group")
{
    Rig rig("audio");
    rig.withAudio();
    auto video = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
    auto audio = std::make_unique<AudioSource>(*rig.domain, rig.audio, 0x10000000);
    std::this_thread::sleep_for(200ms);

    channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
    out.start();
    REQUIRE(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 3s));
    REQUIRE(waitUntil([&] { return rig.played->soundBlocks() >= 10; }, 2s));

    // Re-create the audio flow at once (the usual writer restart).
    audio.reset();
    audio = std::make_unique<AudioSource>(*rig.domain, rig.audio, 0x10000000);
    CHECK(waitUntil([&] { return rig.reopens() == 1.0; }, 2s));
    auto const sound = rig.played->soundBlocks();
    auto const grains = out.status().grainsCommitted.load();
    CHECK(waitUntil([&] { return rig.played->soundBlocks() >= sound + 10; }, 2s));
    // Video went on from the live flow, not from repeated frames (sound and
    // grains are counted on different callbacks: allow for one tick).
    CHECK(waitUntil([&] { return out.status().grainsCommitted.load() >= grains + 10; }, 1s));

    CHECK(rig.reopens() == 1.0);
    CHECK(rig.reconnects() == 0.0);
    CHECK(out.status().state.load() == channel::State::Healthy);

    out.stop();
    audio.reset();
    video.reset();
}

TEST_CASE("output channel reads video and audio from different domains and re-opens both")
{
    // Platform productions route the video and the audio of one output from
    // different functions, so from different MXL domains. 1.0.4 opened all
    // readers of an output on one instance of one domain: the audio flow was
    // not found (status 2) and every bring-up failed.
    Rig rig("mixed");
    rig.withAudio();
    auto const pathA = rig.path.string() + "-video-domain";
    auto const pathB = rig.path.string() + "-audio-domain";
    fs::remove_all(pathA);
    fs::remove_all(pathB);
    auto domainA = std::make_unique<mxlbridge::Domain>(pathA);
    auto domainB = std::make_unique<mxlbridge::Domain>(pathB);
    rig.ch.readerDomainPath = pathA;
    rig.ch.audioFlows[0].readerDomainPath = pathB;

    auto video = std::make_unique<VideoSource>(*domainA, rig.video, kGen1);
    auto audio = std::make_unique<AudioSource>(*domainB, rig.audio, 0x10000000);
    std::this_thread::sleep_for(200ms);

    {
        channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
        out.start();
        REQUIRE(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 3s));
        REQUIRE(waitUntil([&] { return rig.played->countSince(0, kGen1) >= 10 && rig.played->soundBlocks() >= 10; }, 2s));
        CHECK(rig.reconnects() == 0.0);

        // Both writers restart (their flows are re-created in their own domains).
        video.reset();
        audio.reset();
        auto const before = rig.played->frameCount();
        video = std::make_unique<VideoSource>(*domainA, rig.video, kGen2);
        audio = std::make_unique<AudioSource>(*domainB, rig.audio, 0x10000000);
        CHECK(waitUntil([&] { return rig.reopens() == 2.0; }, 3s));
        CHECK(waitUntil([&] { return rig.played->countSince(before, kGen2) >= 10; }, 3s));
        auto const sound = rig.played->soundBlocks();
        CHECK(waitUntil([&] { return rig.played->soundBlocks() >= sound + 10; }, 2s));
        CHECK(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 2s));
        CHECK(rig.reconnects() == 0.0);
        CHECK(out.status().reconnects.load() == 0);
        out.stop();
    }

    // The output never created a directory for a domain it only reads.
    auto const pathC = rig.path.string() + "-not-there";
    rig.ch.readerDomainPath = pathC;
    {
        channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
        out.start();
        std::this_thread::sleep_for(300ms);
        CHECK(out.status().state.load() != channel::State::Healthy);
        out.stop();
    }
    CHECK_FALSE(fs::exists(pathC));

    video.reset();
    audio.reset();
    domainA.reset();
    domainB.reset();
    std::error_code ec;
    fs::remove_all(pathA, ec);
    fs::remove_all(pathB, ec);
}

TEST_CASE("a source stall repeats the last frame and plays silence without a preroll reset")
{
    // A fabrics mirror whose origin restarts: the flow stays, no new grains
    // for a few seconds. 1.0.4 waited CHx_READER_TIMEOUT_MS in every DeckLink
    // callback (sync group, grain, audio), the card ran out of frames and
    // reported them late, and 25 late frames in 10 s reset the channel.
    Rig rig("stall");
    rig.withAudio();
    // A real card calls back a few ms after a frame completed.
    rig.played->deliveryLatencyUs = 4000;
    auto video = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
    auto audio = std::make_unique<AudioSource>(*rig.domain, rig.audio, 0x10000000);
    std::this_thread::sleep_for(200ms);

    channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
    out.start();
    REQUIRE(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 3s));
    REQUIRE(waitUntil([&] { return rig.played->soundBlocks() >= 10; }, 2s));

    auto const missing = [&] { return rig.counter("mxl_decklink_input_missing_samples_total", "input", "audio1"); };
    auto const silent = [&] { return static_cast<double>(rig.played->blocks() - rig.played->soundBlocks()) * 960.0; };
    auto const missingBefore = missing();
    auto const silentBefore = silent();

    video->paused = true;
    audio->paused = true;
    auto const frames = rig.played->frameCount();
    auto const blocks = rig.played->blocks();
    std::this_thread::sleep_for(1500ms);
    CHECK(out.status().state.load() == channel::State::Degraded);
    auto const soundAtStall = rig.played->soundBlocks();
    std::this_thread::sleep_for(1000ms);

    // 2.5 s at 50 Hz: about 125 frames and audio blocks, all on time.
    CHECK(rig.played->frameCount() - frames >= 100);
    CHECK(rig.played->blocks() - blocks >= 100);
    CHECK(rig.played->soundBlocks() == soundAtStall); // silence
    CHECK(rig.played->countSince(frames, kGen1) == rig.played->frameCount() - frames); // the last frame
    CHECK(rig.counter("mxl_decklink_frames_repeated_total", "reason", "source_stall") >= 100.0);
    CHECK(rig.counter("mxl_decklink_source_stalls_total", "essence", "video") == 1.0);
    CHECK(rig.counter("mxl_decklink_source_stalls_total", "essence", "audio") == 1.0);

    auto const grains = out.status().grainsCommitted.load();
    auto const sound = rig.played->soundBlocks();
    video->paused = false;
    audio->paused = false;
    CHECK(waitUntil([&] { return out.status().grainsCommitted.load() >= grains + 10; }, 2s));
    CHECK(waitUntil([&] { return rig.played->soundBlocks() >= sound + 10; }, 2s));
    CHECK(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 1s));

    // The silence is counted once, not again when the read position jumps to
    // the source's new data.
    CHECK(missing() - missingBefore >= 100 * 960.0);
    CHECK(missing() - missingBefore == doctest::Approx(silent() - silentBefore).epsilon(0.05));
    auto const afterStall = missing();
    std::this_thread::sleep_for(300ms);
    CHECK(missing() == afterStall);

    // No output-side trouble: nothing late (a busy test host may delay a
    // frame or two) or dropped, no preroll reset, and the stall is not a
    // re-created flow.
    CHECK(rig.played->lateFrames() == 0);
    CHECK(rig.counter("mxl_decklink_frames_late_total") == 0.0);
    CHECK(rig.counter("mxl_decklink_frames_dropped_total") == 0.0);
    CHECK(out.status().framesDropped.load() == 0);
    CHECK(out.status().framesRepeated.load() >= 100);
    CHECK(rig.reconnects() == 0.0);
    CHECK(out.status().reconnects.load() == 0);
    CHECK(rig.reopens() == 0.0);

    out.stop();
    audio.reset();
    video.reset();
}

TEST_CASE("a source whose latency grows keeps playing: the read position slips behind it, audio in sync")
{
    // A mirror back from an origin restart with more buffering, or a card a
    // few ppm fast: the grains come ever later. A read position that stayed
    // ahead would repeat the last frame for good (the card is never late, so
    // no preroll reset re-aligns), with the channel healthy.
    Rig rig("late");
    rig.withAudio();
    auto video = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
    auto audio = std::make_unique<AudioSource>(*rig.domain, rig.audio, kStamped);
    std::this_thread::sleep_for(200ms);

    channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
    out.start();
    REQUIRE(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 3s));
    REQUIRE(waitUntil([&] { return rig.played->pairCount() >= 20; }, 2s));
    std::this_thread::sleep_for(300ms);
    auto const inSync = rig.played->avOffset(rig.played->pairCount() - 15);
    INFO("audio block - video grain at start: " << inSync);

    // One grain later every 300 ms, up to 4 grains (80 ms, beyond the 35 ms
    // the card lets a read wait).
    for (std::uint64_t offset = 1; offset <= 4; ++offset)
    {
        video->offset = offset;
        std::this_thread::sleep_for(300ms);
    }
    std::this_thread::sleep_for(300ms);
    auto const grains = out.status().grainsCommitted.load();
    auto const repeats = out.status().framesRepeated.load();
    auto const pairs = rig.played->pairCount();
    std::this_thread::sleep_for(1000ms);
    CHECK(out.status().grainsCommitted.load() - grains >= 40); // live frames, not a frozen one
    CHECK(out.status().framesRepeated.load() - repeats <= 2);
    CHECK(rig.counter("mxl_decklink_frames_repeated_total", "reason", "source_late") <= 16.0);
    CHECK(out.status().state.load() == channel::State::Healthy);
    // Each slip repeated an audio block too: audio is as far behind the
    // video grain as before.
    CHECK(rig.played->avOffset(pairs) == inSync);

    // The latency shrinks again: after a second behind, the read position
    // catches up with the source instead of lagging 4 grains behind it, and
    // audio skips as many blocks.
    video->offset = 0;
    std::this_thread::sleep_for(1500ms);
    out.housekeeping();
    CHECK(rig.metrics.gauge("mxl_decklink_reader_lag_grains", "", rig.labels()).value() <= 3.0);
    auto const after = out.status().grainsCommitted.load();
    auto const pairsAfter = rig.played->pairCount();
    std::this_thread::sleep_for(500ms);
    CHECK(out.status().grainsCommitted.load() - after >= 20);
    CHECK(rig.played->avOffset(pairsAfter) == inSync);

    CHECK(rig.played->lateFrames() <= 2);
    CHECK(rig.counter("mxl_decklink_frames_dropped_total") == 0.0);
    CHECK(rig.reconnects() == 0.0);
    out.stop();
    audio.reset();
    video.reset();
}

TEST_CASE("a burst of completions after an output-side delay skips no grain")
{
    // A loaded host holds the card's calls for 60 ms; they then come in a
    // burst and read behind the newest grain for a few frames. That is no
    // reason to skip ahead: every grain is still shown.
    Rig rig("burst");
    auto video = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
    std::this_thread::sleep_for(200ms);

    channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
    out.start();
    REQUIRE(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 3s));
    REQUIRE(waitUntil([&] { return rig.played->grainCount() >= 10; }, 2s));
    auto const from = rig.played->grainCount();
    for (int i = 0; i < 3; ++i)
    {
        rig.played->delayMs = 60;
        std::this_thread::sleep_for(400ms);
    }
    CHECK(rig.played->grainCount() - from >= 50);
    CHECK(rig.played->largestGrainStep(from) == 1);
    CHECK(out.status().framesRepeated.load() == 0);
    CHECK(rig.reconnects() == 0.0);
    out.stop();
    video.reset();
}

TEST_CASE("CHx_READ_OFFSET_GRAINS reads a lagging source behind its newest grain without repeats")
{
    // A mirrored source arrives 2 grains late (fabrics lag).
    Rig rig("offset");
    auto video = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
    video->offset = 2;
    std::this_thread::sleep_for(200ms);
    rig.ch.readOffsetGrains = 2;

    channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
    out.start();
    REQUIRE(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 3s));
    std::this_thread::sleep_for(1000ms);
    CHECK(out.status().grainsCommitted.load() >= 40);
    CHECK(out.status().framesRepeated.load() == 0);
    CHECK(rig.counter("mxl_decklink_source_stalls_total", "essence", "video") == 0.0);
    out.housekeeping();
    CHECK(rig.metrics.gauge("mxl_decklink_reader_lag_grains", "", rig.labels()).value() <= 3.0);
    out.stop();
    video.reset();
}

TEST_CASE("live audio written in whole frame blocks at the read position is not taken for stalled")
{
    // An audio writer that commits 20 ms blocks, the newest one right where
    // the output reads: its head does not move during one short wait, but it
    // moves every frame period. That is a live source, not a stall.
    Rig rig("blocks");
    rig.withAudio();
    auto video = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
    auto audio = std::make_unique<AudioSource>(*rig.domain, rig.audio, 0x10000000, 960, 2400);
    std::this_thread::sleep_for(200ms);

    channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
    out.start();
    REQUIRE(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 3s));
    REQUIRE(waitUntil([&] { return rig.played->soundBlocks() >= 10; }, 2s));
    auto const blocks = rig.played->blocks();
    auto const sound = rig.played->soundBlocks();
    std::this_thread::sleep_for(1500ms);
    CHECK(rig.played->blocks() - blocks >= 50);
    // Every block played has sound: none became silence.
    CHECK(rig.played->blocks() - blocks == rig.played->soundBlocks() - sound);
    CHECK(rig.counter("mxl_decklink_source_stalls_total", "essence", "audio") == 0.0);
    CHECK(out.status().state.load() == channel::State::Healthy);
    out.stop();
    audio.reset();
    video.reset();
}

TEST_CASE("CHx_READ_OFFSET_GRAINS beyond the flows' history is capped")
{
    // 64 grains behind is far outside a 200 ms history (10 grains at 50p):
    // uncapped, the preroll would read grains that are gone. The output reads
    // as far back as the video and audio rings allow and plays.
    Rig rig("offsetcap");
    rig.withAudio();
    auto video = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
    auto audio = std::make_unique<AudioSource>(*rig.domain, rig.audio, kStamped);
    std::this_thread::sleep_for(300ms);
    rig.ch.readOffsetGrains = 64;

    LogCapture logs;
    channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
    out.start();
    REQUIRE(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 3s));
    // Visible: /api/status, the gauge and the log of every bring-up.
    CHECK(out.status().readOffsetGrains.load() == 4);
    CHECK(rig.metrics.gauge("mxl_decklink_read_offset_grains", "", rig.labels()).value() == 4.0);
    auto const applied = logs.of("read_offset_applied");
    REQUIRE(applied.size() == 1);
    CHECK(applied[0].find("\"requested\":64") != std::string::npos);
    CHECK(applied[0].find("\"effective\":4") != std::string::npos);
    CHECK(logs.of("read_offset_capped").size() == 1);
    auto const grains = out.status().grainsCommitted.load();
    auto const sound = rig.played->soundBlocks();
    std::this_thread::sleep_for(1000ms);
    CHECK(out.status().grainsCommitted.load() - grains >= 40);
    CHECK(rig.played->soundBlocks() - sound >= 40);
    CHECK(out.status().framesRepeated.load() <= 2);
    CHECK(rig.reconnects() == 0.0);
    out.housekeeping();
    auto const lag = rig.metrics.gauge("mxl_decklink_reader_lag_grains", "", rig.labels()).value();
    CHECK(lag >= 2.0); // still behind on purpose, as far as the rings allow
    CHECK(lag <= 9.0);
    out.stop();
    audio.reset();
    video.reset();
}

TEST_CASE("an output comes up at once on a new source that is two grains late (a mirror created by the route)")
{
    // The preroll used to ask for grains the new mirror never had: the
    // bring-up failed (preroll_grain_unavailable) and retried for 1.6 s.
    for (int readOffset : {0, 2})
    {
        CAPTURE(readOffset);
        Rig rig(readOffset == 0 ? "fresh0" : "fresh2");
        rig.withAudio();
        rig.ch.readOffsetGrains = readOffset;
        LogCapture logs;
        auto video = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
        video->offset = 2;
        auto audio = std::make_unique<AudioSource>(*rig.domain, rig.audio, 0x10000000);
        std::this_thread::sleep_for(5ms);

        channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
        auto const started = std::chrono::steady_clock::now();
        out.start();
        REQUIRE(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 3s));
        CHECK(std::chrono::steady_clock::now() - started < 400ms);
        CHECK(logs.of("preroll_grain_unavailable").empty());
        CHECK(logs.of("channel_bringup_failed").empty());
        CHECK(rig.reconnects() == 0.0);
        CHECK(out.status().readOffsetGrains.load() == readOffset);
        auto const grains = out.status().grainsCommitted.load();
        std::this_thread::sleep_for(500ms);
        CHECK(out.status().grainsCommitted.load() - grains >= 20);
        CHECK(rig.played->soundBlocks() >= 20);
        out.stop();
        audio.reset();
        video.reset();
    }
}

TEST_CASE("short stalls, late runs and catch-ups are logged")
{
    Rig rig("logs");
    LogCapture logs;
    auto video = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
    std::this_thread::sleep_for(200ms);
    channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
    out.start();
    REQUIRE(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 3s));
    REQUIRE(waitUntil([&] { return out.status().grainsCommitted.load() >= 10; }, 2s));

    // A 150 ms stall: below the 200 ms of the source_stall warning, but its
    // end is logged with the frames it repeated.
    video->paused = true;
    std::this_thread::sleep_for(150ms);
    video->paused = false;
    REQUIRE(waitUntil([&] { return !logs.of("source_stall_ended").empty(); }, 2s));
    auto const ended = logs.of("source_stall_ended")[0];
    CHECK(ended.find("\"stalls\":1") != std::string::npos);
    CHECK(ended.find("\"frames_repeated\":0") == std::string::npos);
    CHECK(rig.counter("mxl_decklink_frames_repeated_total", "reason", "source_stall") >= 3.0);

    // A source slower than real time (one grain every 30 ms) is late frame
    // after frame: the run is logged when it starts and when it ends.
    video->stepMs = 30;
    REQUIRE(waitUntil([&] { return !logs.of("source_late").empty(); }, 2s));
    CHECK(logs.of("source_late")[0].find("slip") != std::string::npos);
    std::this_thread::sleep_for(400ms);
    // Back to real time, ahead of the slipped read position: the run ends,
    // and a second later the read position catches up.
    video->stepMs = 0;
    REQUIRE(waitUntil([&] { return !logs.of("source_late_ended").empty(); }, 2s));
    REQUIRE(waitUntil([&] { return !logs.of("read_position_caught_up").empty(); }, 3s));
    CHECK(logs.of("read_position_caught_up")[0].find("skipped_grains") != std::string::npos);
    // After the stall and after the jump the output went straight to the
    // source's newest grain: no gap grain was read, nothing shown late.
    CHECK(logs.of("grain_read_error").empty());
    CHECK(rig.counter("mxl_decklink_frames_repeated_total", "reason", "read_error") == 0.0);
    CHECK(logs.of("output_frames_lost").empty());
    CHECK(rig.played->lateFrames() <= 1);
    CHECK(rig.reconnects() == 0.0);
    out.stop();
    video.reset();
}

TEST_CASE("audio starts with the frame the preroll shows: a new mirror without grains, invalid first grains")
{
    // The preroll may jump to the source's newest grain (a mirror the route
    // created, whose first grain lands during the preroll) or pass over
    // grains its writer marked invalid. The audio must start at the grain
    // shown, not where the preroll began.
    for (int scenario = 0; scenario < 2; ++scenario)
    {
        CAPTURE(scenario);
        Rig rig(scenario == 0 ? "prerollsync0" : "prerollsync1");
        rig.withAudio();
        auto audio = std::make_unique<AudioSource>(*rig.domain, rig.audio, kStamped);
        std::unique_ptr<VideoSource> video;
        if (scenario == 0)
        {
            video = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1, true); // no grain yet
        }
        else
        {
            video = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1, false, 3);
            std::this_thread::sleep_for(30ms);
        }
        channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
        out.start();
        if (scenario == 0)
        {
            std::this_thread::sleep_for(80ms);
            video->paused = false; // the first grain lands during the preroll
        }
        REQUIRE(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 3s));
        REQUIRE(waitUntil([&] { return rig.played->pairCount() >= 30; }, 3s));
        CHECK(rig.played->avOffset(5) == 0); // each block with its own picture
        out.stop();
        audio.reset();
        video.reset();
    }
}

TEST_CASE("audio plays with its picture, whatever the card's clock does and after the callbacks were held up")
{
    // Up to 1.0.8 the audio was only appended to what the card still had, 50
    // times a second by the card's audio callback: a frame late from the
    // start, and later for good each time the card ran out of audio. 2 % off
    // for 6 s is as far as 20 ppm in 1.7 hours.
    for (double const speed : {1.0, 1.02, 0.98})
    {
        CAPTURE(speed);
        Rig rig("avclock");
        rig.withAudio();
        rig.played->cardSpeed = speed;
        auto video = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
        auto audio = std::make_unique<AudioSource>(*rig.domain, rig.audio, kStamped);
        std::this_thread::sleep_for(200ms);

        channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
        out.start();
        REQUIRE(waitUntil([&] { return rig.played->heardCount() >= 20; }, 4s));
        std::this_thread::sleep_for(3s);
        CHECK(rig.played->cutBlocks == 0);
        rig.played->delayMs = 80; // the card runs out of pictures and audio
        std::this_thread::sleep_for(1s);
        auto const cut = rig.played->cutBlocks;
        auto const heard = rig.played->heardCount();
        std::this_thread::sleep_for(2s);
        CHECK(rig.played->cutBlocks == cut); // on time again
        CHECK(rig.played->heardCount() - heard >= 90);
        out.stop();

        auto const [lowest, highest] = rig.played->audioLate(0);
        CHECK(lowest >= -480);
        CHECK(highest <= 480);
        CHECK(rig.reconnects() == 0.0);
        audio.reset();
        video.reset();
    }
}

namespace
{
    /// An output in `modeName` with a stamped picture and audio that comes
    /// `lagMs` later, in blocks of `block` samples (0: as it comes).
    struct LateAudio
    {
        Rig rig{"avlag"};
        config::VideoMode mode;
        std::unique_ptr<VideoSource> video;
        std::unique_ptr<InterlacedSource> fields;
        std::unique_ptr<AudioSource> audio;
        std::unique_ptr<channel::OutputChannel> out;

        LateAudio(char const* modeName, std::uint64_t lagMs, std::uint64_t block, double cardSpeed = 1.0, double startPhase = -1.0, int prerollMs = 0)
            : mode(*config::lookupVideoMode(modeName))
        {
            rig.video.width = mode.width;
            rig.video.height = mode.height;
            rig.video.rateNumerator = mode.rateNumerator;
            rig.video.rateDenominator = mode.rateDenominator;
            rig.video.interlaced = mode.interlaced;
            rig.video.bottomFieldFirst = mode.bottomFieldFirst;
            rig.ch.videoModeName = mode.name;
            rig.ch.videoMode = mode;
            rig.played->cardSpeed = cardSpeed;
            rig.played->startPhase = startPhase;
            if (prerollMs != 0)
            {
                rig.ch.outputPrerollGrains = static_cast<int>(std::lround(prerollMs * static_cast<double>(mode.rateNumerator) / mode.rateDenominator / 1000));
            }
            rig.withAudio();
            if (mode.interlaced)
            {
                fields = std::make_unique<InterlacedSource>(*rig.domain, rig.video);
            }
            else
            {
                video = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
            }
            audio = std::make_unique<AudioSource>(*rig.domain, rig.audio, kStamped, block, lagMs * 48);
            std::this_thread::sleep_for(300ms);
            out = std::make_unique<channel::OutputChannel>(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
            out->start();
        }

        ~LateAudio()
        {
            out->stop();
        }

        /// Lowest and highest distance of the blocks from pair `from` to
        /// their picture, in blocks of 20 ms (< 0: older than the picture).
        std::pair<std::int64_t, std::int64_t> offsets(std::size_t from)
        {
            mxlRational const rate{mode.rateNumerator, mode.rateDenominator};
            std::lock_guard const lock{rig.played->mutex};
            auto const now = ::mxlGetCurrentIndex(&rate);
            std::pair<std::int64_t, std::int64_t> range{1000, -1000};
            for (auto i = from; i < rig.played->avPairs.size(); ++i)
            {
                auto const [block, grain] = rig.played->avPairs[i];
                auto const full = now - (now - static_cast<std::uint64_t>(grain)) % kStampModulo;
                auto const d = block - static_cast<std::int64_t>(util::audioSampleIndexOfFrame(rate, full) / 960 % kStampModulo);
                range = {std::min(range.first, d), std::max(range.second, d)};
            }
            return range;
        }

        double behind()
        {
            auto labels = rig.labels();
            labels.emplace_back("input", "audio1");
            return rig.metrics.gauge("mxl_decklink_audio_behind_picture_samples", "", labels).value();
        }

        double missing()
        {
            return rig.counter("mxl_decklink_input_missing_samples_total", "input", "audio1");
        }
    };
}

TEST_CASE("audio later than its picture always has sound: in sync as far as the history allows, a fixed time late beyond that")
{
    struct Case
    {
        std::string mode;
        std::uint64_t lagMs;
        std::uint64_t block;
        int inSync; // 1 yes, 0 no, -1 at the limit: either, but one of them
    };
    // 1.0.8 has sound in every one of these. History: 200 ms.
    std::vector<Case> const cases = {
        {"HD720p50", 0, 0, 1},
        {"HD720p50", 60, 0, 1},
        {"HD720p50", 100, 0, 1},
        {"HD720p50", 140, 0, -1},
        {"HD720p50", 180, 0, 0},
        {"HD1080p25", 0, 0, 1},
        {"HD1080p25", 40, 0, -1},
        {"HD1080p25", 60, 0, -1},
        {"HD1080p25", 100, 0, 0},
        {"HD1080i50", 40, 0, -1},
        {"HD1080i50", 60, 0, -1},
        {"HD1080i50", 80, 0, -1},
        {"HD1080i50", 120, 0, 0},
        {"HD720p50", 0, 2048, 1},
        {"HD720p50", 0, 4096, 1},
        {"HD1080p25", 0, 2048, -1},
        {"HD1080p25", 0, 4096, -1},
    };
    for (auto const& c : cases)
    {
        CAPTURE(c.mode);
        CAPTURE(c.lagMs);
        CAPTURE(c.block);
        LogCapture logs;
        LateAudio t(c.mode.c_str(), c.lagMs, c.block);
        REQUIRE(waitUntil([&] { return t.out->status().state.load() == channel::State::Healthy; }, 4s));
        std::this_thread::sleep_for(2500ms);
        auto const blocks = t.rig.played->blocks();
        auto const silent = t.rig.played->silentBlocks();
        auto const pairs = t.rig.played->pairCount();
        auto const missing = t.missing();
        auto const catchUps = logs.of("read_position_caught_up").size();
        auto const repeats = t.out->status().framesRepeated.load();
        auto const behind = t.behind();
        std::this_thread::sleep_for(3s);
        CHECK(t.rig.played->silentBlocks() == silent);
        CHECK(t.rig.played->blocks() - blocks >= 60);
        // A start on a busy host can be some frames too far behind: skipped
        // together with their pictures, once.
        auto const caughtUp = logs.of("read_position_caught_up").size() - catchUps;
        CHECK(caughtUp <= 1);
        CHECK(t.missing() - missing <= static_cast<double>(caughtUp) * 3 * 1920);
        CHECK(t.out->status().framesRepeated.load() - repeats <= 1);
        if (c.inSync < 0 && behind == 0 && t.behind() != 0)
        {
            continue; // at the limit: it went over to late, once (no way back while it is there)
        }
        CHECK(t.behind() == behind);
        // The offset is one value, the one of the metric (stamps: 20 ms).
        auto const [lowest, highest] = t.offsets(pairs);
        CAPTURE(behind);
        CHECK(lowest == -static_cast<std::int64_t>(behind / 960));
        CHECK(highest == lowest);
        if (c.inSync >= 0)
        {
            CHECK((behind == 0) == (c.inSync == 1));
        }
        if (behind != 0) // logged 4 s after the offset is settled
        {
            CHECK(waitUntil([&] { return !logs.of("audio_too_late").empty(); }, 10s));
        }
        CHECK(logs.of("audio_too_late").size() == (behind == 0 ? 0 : 1));
        CHECK(t.rig.played->cutBlocks <= 1);
    }
}

TEST_CASE("audio at the limit does not switch between in sync and late while the card's clock drifts")
{
    // 2 % off for 10 s: the phase between card and source passes a whole
    // frame five times.
    for (double const speed : {1.02, 0.98})
    {
        CAPTURE(speed);
        LateAudio t("HD1080p25", 60, 0, speed);
        REQUIRE(waitUntil([&] { return t.out->status().state.load() == channel::State::Healthy; }, 4s));
        std::this_thread::sleep_for(500ms);
        auto const silent = [&] { return t.rig.played->silentBlocks(); };
        auto const before = silent();
        int changes = 0;
        bool late = t.behind() != 0;
        for (int i = 0; i < 1000; ++i)
        {
            std::this_thread::sleep_for(10ms);
            if (auto const now = t.behind() != 0; now != late)
            {
                ++changes;
                late = now;
            }
        }
        CHECK(changes <= 1);
        CHECK(silent() == before);
    }
}

TEST_CASE("audio that was too late is in sync again once it comes in time")
{
    // The card starts just after the source's next picture (at 0.5): then it
    // always sees the audio as far behind the picture as it gets, half a
    // frame. The source's audio is in time, or 5 ms late.
    for (auto const& [mode, late] : std::vector<std::pair<std::string, std::uint64_t>>{
             {"HD720p50", 0}, {"HD1080p25", 0}, {"HD1080p25", 240}, {"HD1080p2997", 240}, {"HD1080p2398", 240}, {"HD1080i50", 240}})
    {
        CAPTURE(mode);
        CAPTURE(late);
        LogCapture logs;
        LateAudio t(mode.c_str(), 180, 0, 1.0, 0.54);
        REQUIRE(waitUntil([&] { return logs.of("audio_too_late").size() == 1; }, 8s)); // once the distance is settled
        CHECK(t.behind() > 0);
        t.audio->lag = late;
        CHECK(waitUntil([&] { return t.behind() == 0; }, 10s)); // a held-up host needs a window more
        std::this_thread::sleep_for(500ms);
        auto const pairs = t.rig.played->pairCount();
        auto const missing = t.missing();
        std::this_thread::sleep_for(1500ms);
        CHECK(t.offsets(pairs) == std::pair<std::int64_t, std::int64_t>{0, 0});
        CHECK(t.missing() == missing);
        CHECK(logs.of("audio_too_late").size() == 1);
        CHECK(logs.of("audio_in_sync_again").size() == 1);
    }
}

TEST_CASE("audio that only stops is not called too late, and is in sync when it comes back")
{
    for (std::string const mode : {"HD720p50", "HD1080p25"})
    {
        CAPTURE(mode);
        LogCapture logs;
        // 1 % off: it stops at every phase between card and source.
        // Back again it writes the 100 ms it held back block by block, for
        // about 10 ms: a read in between finds only a part.
        LateAudio t(mode.c_str(), 0, 0, 1.01);
        t.audio->blockGapUs = 1000;
        REQUIRE(waitUntil([&] { return t.out->status().state.load() == channel::State::Healthy; }, 4s));
        for (int i = 0; i < 12; ++i)
        {
            CAPTURE(i);
            t.audio->paused = true;
            std::this_thread::sleep_for(400ms);
            t.audio->paused = false;
            std::this_thread::sleep_for(300ms);
            CHECK(t.behind() == 0);
        }
        CHECK(logs.of("audio_too_late").empty());
    }
}

TEST_CASE("the frame after a jump to the source's newest picture has its sound; audio the card does not take is counted")
{
    // Two frames of preroll at 50 frames/s: 12 ms to wait, and the sound of
    // the newest picture needs up to 20 ms.
    Rig rig("jump");
    rig.withAudio();
    rig.ch.outputPrerollGrains = 2;
    auto video = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
    auto audio = std::make_unique<AudioSource>(*rig.domain, rig.audio, kStamped);
    std::this_thread::sleep_for(200ms);
    channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
    out.start();
    REQUIRE(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 3s));
    std::this_thread::sleep_for(500ms);
    auto const silent = [&] { return rig.played->silentBlocks(); };
    auto const before = silent();
    for (int i = 0; i < 6; ++i)
    {
        // The picture stops, the sound goes on.
        video->paused = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(203 + 3 * i));
        video->paused = false;
        std::this_thread::sleep_for(300ms);
    }
    CHECK(silent() == before);

    auto const refused = [&] { return rig.counter("mxl_decklink_audio_samples_not_taken_total"); };
    CHECK(refused() == 0.0);
    rig.played->takeAudio = 100; // of each block
    std::this_thread::sleep_for(500ms);
    CHECK(refused() >= 20 * 860.0);
    out.stop();
    audio.reset();
    video.reset();
}

TEST_CASE("the supervisor gets its turn while every frame waits for its audio")
{
    // Depending on the phase between card and source each callback waits
    // about a frame for the audio and the next one follows at once: they
    // must not keep the supervisor from their lock. Audio later in steps of
    // 5 ms, so one of the phases is that one.
    for (std::uint64_t const lag : {0, 240, 480, 720})
    {
        CAPTURE(lag);
        Rig rig("turn");
        rig.withAudio();
        auto video = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
        auto audio = std::make_unique<AudioSource>(*rig.domain, rig.audio, kStamped, 0, lag);
        std::this_thread::sleep_for(200ms);
        channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
        out.start();
        REQUIRE(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 3s));
        for (int i = 0; i < 2; ++i)
        {
            video->paused = true;
            audio->paused = true;
            CHECK(waitUntil([&] { return out.status().state.load() == channel::State::Degraded; }, 1500ms));
            video->paused = false;
            audio->paused = false;
            CHECK(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 600ms));
        }
        out.stop();
        audio.reset();
        video.reset();
    }
}

TEST_CASE("a new session does not repeat the previous session's picture")
{
    Rig rig("lastframe");
    auto first = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
    std::this_thread::sleep_for(200ms);
    LogCapture logs;
    channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
    out.start();
    REQUIRE(waitUntil([&] { return rig.played->countSince(0, kGen1) >= 10; }, 3s));
    out.stop();

    // The writer goes; a new one creates the flow again but writes nothing
    // yet. The new session has nothing to show: it must not show the old
    // session's last frame, but wait and retry.
    first.reset();
    auto second = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen2, true);
    auto const from = rig.played->frameCount();
    out.start();
    // No grain at all: the preroll waits for the first one, then the
    // bring-up fails and retries.
    REQUIRE(waitUntil([&] { return !logs.of("preroll_no_grain_yet").empty(); }, 3s));
    CHECK(rig.played->countSince(from, kGen1) == 0);
    CHECK(out.status().state.load() != channel::State::Healthy);
    second->paused = false;
    CHECK(waitUntil([&] { return rig.played->countSince(from, kGen2) >= 10; }, 5s));
    CHECK(rig.played->countSince(from, kGen1) == 0);
    out.stop();
    second.reset();
}

TEST_CASE("a read out of the history moves on when the newest grain is still being written")
{
    // A writer that commits slice by slice: its newest grain is never
    // complete. A source that jumps far ahead (after running slower than
    // real time) leaves the read out of the history; reading its newest
    // grain then fails, but the read position must still move on.
    Rig rig("partial");
    auto video = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
    video->partialNewest = true;
    std::this_thread::sleep_for(200ms);
    channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
    out.start();
    REQUIRE(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 3s));
    REQUIRE(waitUntil([&] { return out.status().grainsCommitted.load() >= 20; }, 2s));

    video->stepMs = 30;
    std::this_thread::sleep_for(600ms);
    video->stepMs = 0; // jumps to the current time, 10+ grains ahead
    std::this_thread::sleep_for(300ms);
    auto const grains = out.status().grainsCommitted.load();
    auto const errors = rig.counter("mxl_decklink_frames_repeated_total", "reason", "read_error");
    std::this_thread::sleep_for(1000ms);
    CHECK(out.status().grainsCommitted.load() - grains >= 40);
    CHECK(rig.counter("mxl_decklink_frames_repeated_total", "reason", "read_error") - errors <= 2.0);
    out.stop();
    video.reset();
}

TEST_CASE("CHx_SDI_LEVEL is set before the output starts and the effective level is reported")
{
    struct Case
    {
        config::SdiLevel level;
        bool supportsA;
        char const* expectedLevel;
        char const* expectedLink;
        char const* expectedLog;
        bool refuseSingleLink = false;
    };
    // A tested card: Level B, dual link, Level A supported.
    for (auto const& c : {Case{config::SdiLevel::A, true, "A", "single", "sdi_level_set"},
                          Case{config::SdiLevel::B, true, "B", "dual", "sdi_level_set"},
                          Case{config::SdiLevel::Driver, true, "B", "dual", ""},
                          Case{config::SdiLevel::A, false, "B", "dual", "sdi_level_not_set"},
                          Case{config::SdiLevel::A, true, "A", "dual", "sdi_level_partial", true}})
    {
        CAPTURE(config::sdiLevelName(c.level));
        CAPTURE(c.supportsA);
        Rig rig("sdilevel");
        rig.ch.sdiLevel = c.level;
        rig.sub->sdi.smpteLevelA = false;
        rig.sub->sdi.supportsSmpteLevelA = c.supportsA;
        rig.sub->sdi.output1080pAsPsF = false;
        rig.sub->sdi.linkConfiguration = "dual";
        rig.sub->refuseSingleLink = c.refuseSingleLink;
        auto video = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
        std::this_thread::sleep_for(100ms);
        LogCapture logs;
        channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
        out.start();
        REQUIRE(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 3s));
        REQUIRE(rig.sub->levelCalls.size() == 1);
        CHECK(rig.sub->levelCalls[0] == c.level);
        auto const reported = out.status().sdiOutput();
        CHECK(dl::smpteLevelName(reported) == std::string(c.expectedLevel));
        CHECK(reported.linkConfiguration == std::optional<std::string>(c.expectedLink));
        CHECK(reported.requestedLevel == std::optional<std::string>(config::sdiLevelName(c.level)));
        if (*c.expectedLog != 0)
        {
            CHECK(logs.of(c.expectedLog).size() == 1);
        }
        else
        {
            CHECK(logs.of("sdi_level_set").empty());
            CHECK(logs.of("sdi_level_not_set").empty());
        }
        auto const lines = logs.of("sdi_output_config");
        REQUIRE(lines.size() == 1);
        CHECK(lines[0].find(std::string("\"smpte_level\":\"") + c.expectedLevel + "\"") != std::string::npos);
        if (c.refuseSingleLink)
        {
            CHECK(logs.of("sdi_level_partial")[0].find("\"level\":\"warn\"") != std::string::npos);
            CHECK(logs.of("sdi_level_set").empty());
        }
        // The configuration interface is held while the output plays.
        CHECK(rig.sub->releases == 0);
        out.stop();
        CHECK(rig.sub->releases >= 1);
        video.reset();
    }
    dl::SdiOutputConfig json;
    json.smpteLevelA = true;
    json.supportsSmpteLevelA = true;
    json.output1080pAsPsF = false;
    json.linkConfiguration = "single";
    json.requestedLevel = "A";
    CHECK(dl::sdiOutputJson(json) ==
          "{\"smpte_level\":\"A\",\"supports_smpte_level_a\":true,\"output_1080p_as_psf\":false,\"link_configuration\":\"single\",\"requested_level\":\"A\"}");
    CHECK(dl::sdiOutputJson({}) == "{\"smpte_level\":null,\"supports_smpte_level_a\":null,\"output_1080p_as_psf\":null,\"link_configuration\":null}");
}

TEST_CASE("an output comes up on an idle mirror whose first grain arrives 300 ms after the route")
{
    // The mirror flow exists with no grain yet (head index 0). The preroll
    // waits for the first grain instead of failing the bring-up; audio is in
    // sync with the first frame shown.
    for (int readOffset : {0, 2})
    {
        CAPTURE(readOffset);
        Rig rig(readOffset == 0 ? "idle0" : "idle2");
        rig.withAudio();
        rig.ch.readOffsetGrains = readOffset;
        auto audio = std::make_unique<AudioSource>(*rig.domain, rig.audio, kStamped);
        auto video = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1, true);
        std::this_thread::sleep_for(50ms);
        LogCapture logs;
        channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
        out.start();
        std::this_thread::sleep_for(300ms);
        CHECK(out.status().state.load() != channel::State::Failed);
        video->paused = false; // the first grain
        REQUIRE(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 1s));
        CHECK(logs.of("preroll_grain_unavailable").empty());
        CHECK(logs.of("channel_bringup_failed").empty());
        CHECK(rig.reconnects() == 0.0);
        REQUIRE(waitUntil([&] { return rig.played->pairCount() >= 30; }, 3s));
        CHECK(rig.played->avOffset(5) == 0);
        // The offset was in place from the start: no late repeats built it.
        CHECK(rig.counter("mxl_decklink_frames_repeated_total", "reason", "source_late") == 0.0);
        out.housekeeping();
        CHECK(rig.metrics.gauge("mxl_decklink_reader_lag_grains", "", rig.labels()).value() >= static_cast<double>(readOffset));
        out.stop();
        video.reset();
        audio.reset();
    }
}

TEST_CASE("a grain the source marked invalid repeats the frame as source_invalid, not as a read error")
{
    Rig rig("invalid");
    LogCapture logs;
    auto video = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
    std::this_thread::sleep_for(200ms);
    channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
    out.start();
    REQUIRE(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 3s));
    video->invalidNext = 3; // a player's gap grains
    REQUIRE(waitUntil([&] { return rig.counter("mxl_decklink_frames_repeated_total", "reason", "source_invalid") >= 1.0; }, 2s));
    REQUIRE(waitUntil([&] { return !logs.of("source_invalid_grain").empty(); }, 2s));
    CHECK(logs.of("source_invalid_grain")[0].find("\"level\":\"info\"") != std::string::npos);
    CHECK(logs.of("grain_read_error").empty());
    CHECK(rig.counter("mxl_decklink_frames_repeated_total", "reason", "read_error") == 0.0);
    out.stop();
    video.reset();
}

TEST_CASE("each bring-up logs how the card's playback clock steps")
{
    for (bool whole : {false, true})
    {
        CAPTURE(whole);
        Rig rig(whole ? "clockwhole" : "clockfine");
        rig.played->streamWholeFrames = whole;
        auto video = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
        std::this_thread::sleep_for(100ms);
        LogCapture logs;
        channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
        out.start();
        REQUIRE(waitUntil([&] { return !logs.of("stream_time_granularity").empty(); }, 3s));
        auto const line = logs.of("stream_time_granularity")[0];
        CHECK(line.find(whole ? "\"granularity\":\"whole_frames\"" : "\"granularity\":\"sub_frame\"") != std::string::npos);
        // Either way the output plays on time.
        auto const grains = out.status().grainsCommitted.load();
        std::this_thread::sleep_for(500ms);
        CHECK(out.status().grainsCommitted.load() - grains >= 20);
        CHECK(rig.played->lateFrames() == 0);
        out.stop();
        video.reset();
    }
}

TEST_CASE("an idle mirror whose first grain needs 2.5 s: the output waits in init and comes up on that grain")
{
    // A mirror without demand can take seconds to replicate its first grain.
    // That is no failure: no channel_bringup_failed, no failed state.
    Rig rig("idlelong");
    rig.withAudio();
    auto audio = std::make_unique<AudioSource>(*rig.domain, rig.audio, kStamped);
    auto video = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1, true);
    std::this_thread::sleep_for(50ms);
    LogCapture logs;
    channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
    out.start();
    bool sawFailed = false;
    auto const until = std::chrono::steady_clock::now() + 2500ms;
    while (std::chrono::steady_clock::now() < until)
    {
        sawFailed = sawFailed || out.status().state.load() == channel::State::Failed;
        std::this_thread::sleep_for(20ms);
    }
    CHECK_FALSE(sawFailed);
    CHECK(out.status().state.load() == channel::State::Init);
    video->paused = false; // the first grain
    auto const firstGrain = std::chrono::steady_clock::now();
    REQUIRE(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 2s));
    CHECK(std::chrono::steady_clock::now() - firstGrain < 500ms);
    CHECK(logs.of("channel_bringup_failed").empty());
    CHECK(logs.of("preroll_no_grain").empty());
    CHECK(logs.of("preroll_no_grain_yet").size() == 1);
    CHECK(logs.of("preroll_first_grain").size() == 1);
    CHECK(rig.reconnects() == 0.0);
    REQUIRE(waitUntil([&] { return rig.played->pairCount() >= 30; }, 3s));
    CHECK(rig.played->avOffset(5) == 0);
    out.stop();
    video.reset();
    audio.reset();
}

TEST_CASE("an interlaced flow plays as woven frames at the frame rate, with a frame's worth of audio per frame (tff PAL, bff NTSC, also with 480 lines)")
{
    for (int test = 0; test < 3; ++test)
    {
        CAPTURE(test);
        char const* const name = test == 0 ? "PAL" : "NTSC";
        Rig rig(name);
        auto const mode = *config::lookupVideoMode(name);
        std::uint32_t const lines = test == 2 ? 480 : mode.height;
        rig.video.width = mode.width;
        rig.video.height = lines;
        rig.video.rateNumerator = mode.rateNumerator;
        rig.video.rateDenominator = mode.rateDenominator;
        rig.video.interlaced = true;
        rig.video.bottomFieldFirst = mode.bottomFieldFirst;
        rig.ch.videoModeName = mode.name;
        rig.ch.videoMode = mode;
        rig.withAudio();
        rig.played->keepBytes = true;
        InterlacedSource video(*rig.domain, rig.video);
        AudioSource audio(*rig.domain, rig.audio, kStamped);
        std::this_thread::sleep_for(300ms);

        channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
        out.start();
        REQUIRE(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 3s));
        std::this_thread::sleep_for(500ms);
        auto const from = rig.played->grainCount();
        auto const t0 = std::chrono::steady_clock::now();
        std::this_thread::sleep_for(2s);
        auto const seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        auto const scheduled = static_cast<double>(rig.played->grainCount() - from);
        out.stop();

        // One frame (two field grains) per output frame: the frame index
        // goes up by one per frame, at the frame rate.
        CHECK(scheduled / seconds == doctest::Approx(mode.fps()).epsilon(0.15));
        CHECK(rig.played->largestGrainStep(from) == 1);
        CHECK(rig.counter("mxl_decklink_frames_repeated_total", "reason", "source_late") == 0.0);
        // A frame's block on the TAI sample grid: 1920 samples at 25
        // frames/s, 1601 or 1602 at 29.97.
        auto const lo = static_cast<std::uint32_t>(48000 * mode.rateDenominator / mode.rateNumerator);
        auto const last = rig.played->audioSampleFrames;
        CHECK((last == lo || (mode.rateDenominator != 1 && last == lo + 1)));
        CHECK(rig.played->soundBlocks() > 0);

        // The last frame shown: every line back in its place.
        std::lock_guard const lock{rig.played->mutex};
        auto const& frame = rig.played->lastBytes;
        std::size_t const lineBytes = util::v210RowBytes(mode.width);
        REQUIRE(frame.size() == lineBytes * mode.height);
        std::size_t wrong = 0;
        for (std::uint32_t r = 0; r < mode.height; ++r)
        {
            for (std::size_t c = 0; c < lineBytes; ++c)
            {
                if (r == 0 && c >= kStampAt && c < kStampAt + sizeof(std::uint64_t))
                {
                    continue;
                }
                static constexpr std::uint8_t kBlack[] = {0x00, 0x02, 0x01, 0x20, 0x40, 0x00, 0x08, 0x04}; // v210, little endian
                wrong += frame[r * lineBytes + c] != (r < lines ? InterlacedSource::expected(r, c) : kBlack[c % 8]) ? 1 : 0;
            }
        }
        CHECK(wrong == 0);
    }
}

TEST_CASE("an output at 59.94 and 29.97 frames/s plays its audio: blocks on the TAI sample grid, 801/800 and 1602/1601 cadence, in sync")
{
    // Before 1.0.6 the audio read position was frame index x floor(48000 /
    // rate) samples, days behind the TAI sample index at these rates: the
    // output played silence for good.
    for (char const* name : {"HD720p5994", "HD1080p2997"})
    {
        CAPTURE(name);
        Rig rig(name);
        auto const mode = *config::lookupVideoMode(name);
        rig.video.width = mode.width;
        rig.video.height = mode.height;
        rig.video.rateNumerator = mode.rateNumerator;
        rig.video.rateDenominator = mode.rateDenominator;
        rig.ch.videoModeName = mode.name;
        rig.ch.videoMode = mode;
        rig.withAudio();
        auto audio = std::make_unique<AudioSource>(*rig.domain, rig.audio, kStamped);
        auto video = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
        std::this_thread::sleep_for(200ms);

        channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
        out.start();
        REQUIRE(waitUntil([&] { return out.status().state.load() == channel::State::Healthy; }, 3s));
        REQUIRE(waitUntil([&] { return rig.played->pairCount() >= 60; }, 4s));
        out.stop();

        auto const perFrame = 48000.0 * static_cast<double>(mode.rateDenominator) / static_cast<double>(mode.rateNumerator);
        std::lock_guard const lock{rig.played->mutex};
        CHECK(rig.played->audioBlocksWithSound >= 60);
        // Every block is 800/801 resp. 1601/1602 samples, 4004 resp. 8008 per 5.
        auto const lo = static_cast<std::uint32_t>(perFrame);
        auto const& sizes = rig.played->audioBlockSizes;
        REQUIRE(sizes.size() >= 60);
        std::size_t wrongSize = 0;
        for (auto const n : sizes)
        {
            wrongSize += (n == lo || n == lo + 1) ? 0 : 1;
        }
        CHECK(wrongSize == 0);
        std::uint64_t sum = 0;
        for (std::size_t i = sizes.size() - 50; i < sizes.size(); ++i)
        {
            sum += sizes[i];
        }
        CHECK(static_cast<double>(sum) == doctest::Approx(50 * perFrame).epsilon(0.001));
        CHECK(rig.played->audioGaps <= rig.played->late + static_cast<std::uint64_t>(out.status().framesRepeated.load())); // block to block
        // In sync: the first sample's 20 ms block number, in frames, less
        // the frame shown stays the same (within a frame: the stamp has
        // 20 ms steps).
        std::vector<std::int64_t> d;
        for (auto const& [block, grain] : rig.played->avPairs)
        {
            d.push_back(static_cast<std::int64_t>(std::llround(static_cast<double>(block) * 960.0 / perFrame)) - grain);
        }
        auto sorted = d;
        std::sort(sorted.begin(), sorted.end());
        auto const median = sorted[sorted.size() / 2];
        std::size_t off = 0;
        for (auto const x : d)
        {
            off += std::llabs(x - median) <= 1 ? 0 : 1;
        }
        CHECK(off <= d.size() / 10);
        // And each block is that of its own picture: the grain's full index
        // (the stamp is modulo kStampModulo) gives the block it starts in.
        mxlRational const rate{mode.rateNumerator, mode.rateDenominator};
        auto const newest = ::mxlGetCurrentIndex(&rate);
        std::size_t wrongBlock = 0;
        for (auto const& [block, grain] : rig.played->avPairs)
        {
            auto const full = newest - (newest - static_cast<std::uint64_t>(grain)) % kStampModulo;
            auto const starts = util::audioSampleIndexOfFrame(rate, full) / 960 % kStampModulo;
            wrongBlock += starts == static_cast<std::uint64_t>(block) ? 0 : 1;
        }
        CHECK(wrongBlock <= 1);
        audio.reset();
        video.reset();
    }
}

namespace
{
    /// The input at the other end of Played::cable.
    class CableInput final : public dl::ISubDevice
    {
    public:
        struct Capture final : dl::ICaptureSession
        {
            explicit Capture(CableInput& device)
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
                return std::nullopt;
            }
            CableInput& device;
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

    /// How much later the sound of the flows of `in` is than its picture,
    /// against the stamped sources, in samples.
    std::int64_t loopOffset(mxlbridge::Domain& domain, config::ChannelConfig const& in)
    {
        mxlRational const rate{in.videoMode->rateNumerator, in.videoMode->rateDenominator};
        mxlbridge::VideoReader video(domain, in.videoFlowId.toString());
        mxlbridge::AudioReader audio(domain, in.audioFlows[0].flowId.toString());
        auto const frame = video.headIndex() - 1;
        mxlbridge::VideoReader::Grain grain;
        REQUIRE(video.getGrain(frame, 0, grain) == MXL_STATUS_OK);
        std::uint64_t source = 0;
        std::memcpy(&source, grain.payload + kStampAt, sizeof source);
        auto const pictureShift =
            static_cast<std::int64_t>(util::audioSampleIndexOfFrame(rate, frame)) - static_cast<std::int64_t>(util::audioSampleIndexOfFrame(rate, source));
        // The first sample of a source block of 960 samples.
        std::vector<std::int32_t> pcm(2 * 1920);
        auto const end = audio.headIndex();
        REQUIRE(audio.readSamples(end, 1920, 0, pcm.data(), 2, in.audioFlows[0].deckLinkChannels, config::AudioSampleType::Int32) == MXL_STATUS_OK);
        for (std::size_t i = 1; i < 1920; ++i)
        {
            if (pcm[2 * i] != pcm[2 * i - 2])
            {
                auto const at = static_cast<std::int64_t>(end - 1920 + i);
                auto const round = static_cast<std::int64_t>(kStampModulo * 960);
                auto const shift = (at - static_cast<std::int64_t>(pcm[2 * i] >> 16) * 960) % round;
                auto const off = (shift - pictureShift % round + round) % round;
                return off > round / 2 ? off - round : off;
            }
        }
        FAIL("no start of a block");
        return 0;
    }
}

TEST_CASE("from an output over a cable to an input the sound stays with its picture")
{
    for (std::string const modeName : {"HD1080p50", "HD1080p25", "HD1080p5994", "HD1080i50"})
    {
        for (int round = 0; round < 4; ++round)
        {
            CAPTURE(modeName);
            CAPTURE(round);
            // Another phase between the cards and the time in each round.
            std::this_thread::sleep_for(round * 7ms);
            LateAudio t(modeName.c_str(), 0, 0);
            CableInput card;
            auto cfg = t.rig.ch;
            cfg.direction = config::Direction::Input;
            cfg.label = cfg.groupHint = "in";
            cfg.videoFlowId = *util::parseUuid("5d1f0c55-3a0e-4f0b-8f4d-1c2a3b4c5d11");
            cfg.audioFlows[0].flowId = *util::parseUuid("5d1f0c55-3a0e-4f0b-8f4d-1c2a3b4c5d12");
            channel::InputChannel input(t.rig.global, cfg, card, *t.rig.domain, t.rig.metrics, "test");
            input.start();
            REQUIRE(waitUntil([&] { return t.out->status().state.load() == channel::State::Healthy && input.status().state.load() == channel::State::Healthy; }, 4s));
            {
                std::lock_guard const lock{t.rig.played->mutex};
                t.rig.played->cable = [&](std::vector<std::uint8_t> const& picture, std::vector<std::int32_t> const& sound) {
                    dl::VideoFrameView v;
                    v.width = t.mode.width;
                    v.height = t.mode.height;
                    v.rowBytes = util::v210RowBytes(v.width);
                    v.bytes = picture.data();
                    dl::AudioPacketView a;
                    a.bytes = sound.data();
                    a.sampleFrames = sound.size() / 2;
                    card.callbacks.onFrame(v, &a);
                };
            }
            std::this_thread::sleep_for(1500ms);
            auto const offset = loopOffset(*t.rig.domain, cfg);
            t.out->stop();
            input.stop();
            MESSAGE(modeName << ": sound " << offset << " samples after its picture");
            CHECK(std::llabs(offset) <= 480);
        }
    }
}

TEST_CASE("flow files copied by another tool, which nobody writes, are not re-opened at every frame")
{
    Rig rig("copied");
    rig.withAudio();
    auto const flow = rig.path / (rig.video.id.toString() + ".mxl-flow");
    auto const copy = fs::path(rig.path.string() + "-copy");
    fs::remove_all(copy);
    auto video = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen1);
    auto audio = std::make_unique<AudioSource>(*rig.domain, rig.audio, 0x10000000);
    std::this_thread::sleep_for(200ms);
    channel::OutputChannel out(rig.global, rig.ch, *rig.sub, *rig.domain, rig.metrics, "test");
    out.start();
    REQUIRE(waitUntil([&] { return rig.played->countSince(0, kGen1) >= 10; }, 3s));

    fs::copy(flow, copy, fs::copy_options::recursive);
    video.reset();
    fs::remove_all(flow);
    fs::rename(copy, flow);
    std::this_thread::sleep_for(1s);
    auto const reopens = rig.reopens();
    std::this_thread::sleep_for(4s);
    MESSAGE("re-opened " << rig.reopens() - reopens << " times in 4 s");
    CHECK(rig.reopens() - reopens <= 3);

    // A real writer comes back.
    fs::remove_all(flow);
    video = std::make_unique<VideoSource>(*rig.domain, rig.video, kGen2);
    auto const frames = rig.played->frameCount();
    CHECK(waitUntil([&] { return rig.played->countSince(frames, kGen2) >= 10; }, 3s));
    out.stop();
}

namespace
{
    /// Selects the audio test variant for the outputs started in its life.
    struct AudioVariant
    {
        explicit AudioVariant(char const* v)
        {
            ::setenv("MXL_DECKLINK_TEST_AUDIO", v, 1);
        }
        ~AudioVariant()
        {
            ::unsetenv("MXL_DECKLINK_TEST_AUDIO");
        }
    };

    /// Looks at the cable of a LateAudio output: for each frame how many
    /// samples the sound comes after its picture, and samples of silence.
    struct CableCheck
    {
        std::mutex mutex;
        std::vector<std::int64_t> late;
        std::uint64_t silent = 0;
        std::int32_t last = 0; // sample
        std::uint64_t lastGrain = 0;
        int skip = 20; // frames sent before the cable was there have no sound

        explicit CableCheck(LateAudio& t)
        {
            mxlRational const rate{t.mode.rateNumerator, t.mode.rateDenominator};
            std::lock_guard const lock{t.rig.played->mutex};
            t.rig.played->cable = [this, rate](std::vector<std::uint8_t> const& picture, std::vector<std::int32_t> const& sound) {
                std::lock_guard const l{mutex};
                if (skip > 0)
                {
                    --skip;
                    return;
                }
                std::uint64_t grain = 0;
                std::memcpy(&grain, picture.data() + kStampAt, sizeof grain);
                auto const start = static_cast<std::int64_t>(util::audioSampleIndexOfFrame(rate, grain));
                auto const round = static_cast<std::int64_t>(kStampModulo * 960);
                // A skip lands in the middle of a source block: that is no
                // start of one. It is up to a sample beside the frame's start.
                bool found = grain != std::exchange(lastGrain, grain) + 1;
                for (std::size_t i = 0; i < sound.size() / 2; ++i)
                {
                    silent += sound[2 * i] == 0 ? 1 : 0;
                    auto const before = std::exchange(last, sound[2 * i]);
                    if (!found && i + 2 < sound.size() / 2 && before != 0 && last >> 16 == (before >> 16) + 1)
                    {
                        // The first sample of a source block of 960 samples.
                        found = true;
                        auto const off = ((start + static_cast<std::int64_t>(i) - static_cast<std::int64_t>(sound[2 * i] >> 16) * 960) % round + round) % round;
                        late.push_back(off > round / 2 ? off - round : off);
                    }
                }
            };
        }

        /// Lowest and highest from entry `from`.
        std::pair<std::int64_t, std::int64_t> range(std::size_t from = 0)
        {
            std::lock_guard const lock{mutex};
            REQUIRE(late.size() > from + 10);
            auto const [lo, hi] = std::minmax_element(late.begin() + static_cast<std::ptrdiff_t>(from), late.end());
            return {*lo, *hi};
        }
    };
}

TEST_CASE("audio test variants: sound with its picture and without a hole, at each rate, also with more in the card")
{
    struct Case
    {
        char const* variant;
        int prerollMs; // 0 = the default, 3 frames
    };
    for (auto const& c : {Case{"0", 0}, Case{"A", 0}, Case{"C", 0}, Case{"D", 0}, Case{"0", 200}, Case{"C", 200}})
    {
        // The card slower or faster than the source: skips, repeats.
        for (auto const& [mode, speed] : std::vector<std::pair<std::string, double>>{
                 {"HD1080p5994", 0.985}, {"HD1080p5994", 1.01}, {"HD1080p2997", 0.97}, {"HD1080p2997", 1.02}, {"HD1080p50", 0.985}, {"HD1080p25", 1.02}})
        {
            CAPTURE(speed);
            CAPTURE(std::string(c.variant));
            CAPTURE(c.prerollMs);
            CAPTURE(mode);
            AudioVariant const variant(c.variant);
            LogCapture logs;
            LateAudio t(mode.c_str(), 0, 0, speed, -1.0, c.prerollMs);
            CableCheck cable(t);
            REQUIRE(waitUntil([&] { return t.out->status().state.load() == channel::State::Healthy; }, 4s));
            std::this_thread::sleep_for(4s);
            auto const buffered = [&] {
                t.out->housekeeping();
                return t.out->status().bufferedAudioFrames.load();
            }();
            t.out->stop();

            auto const [lo, hi] = cable.range();
            MESSAGE(std::string(c.variant) << " " << c.prerollMs << " " << mode << " " << speed << ": sound " << lo << " to " << hi << " samples after its picture, " << buffered << " in the card, repeats "
                              << t.out->status().framesRepeated.load() << ", skips " << logs.of("read_position_caught_up").size());
            CHECK(lo >= -2);
            CHECK(hi <= 2);
            CHECK(cable.silent == 0);
            CHECK(t.rig.played->cutBlocks <= 1); // a busy host
            CHECK(t.rig.played->wrongTimes == 0);
            CHECK(t.rig.played->timeScale == t.mode.rateNumerator * (c.variant[0] == 'D' ? 1 : 1000));
            // 0 and D: up to one hole of a sample per repeat or skip.
            bool const byStream = c.variant[0] == 'A' || c.variant[0] == 'C';
            CHECK(t.rig.played->audioGaps <= (byStream ? 0 : t.out->status().framesRepeated.load() + logs.of("read_position_caught_up").size()));
            // A fast card uses the reserve up while its frames wait for the source.
            CHECK(buffered >= (c.prerollMs == 0 || speed > 1 ? 0U : 48U * 150U));
            auto const line = logs.of("audio_test");
            REQUIRE(line.size() == 1);
            CHECK(line[0].find(std::string("\"variant\":\"") + c.variant + "\"") != std::string::npos);
            CHECK(logs.of("audio_test_clock").size() == 1);
        }
    }
}

TEST_CASE("audio test variant C: sound that got late in a dry buffer comes back in sync, without a correction in normal play")
{
    for (std::string const mode : {"HD1080p5994", "HD1080p50"})
    {
        CAPTURE(mode);
        AudioVariant const variant("C");
        LogCapture logs;
        LateAudio t(mode.c_str(), 0, 0);
        CableCheck cable(t);
        REQUIRE(waitUntil([&] { return t.out->status().state.load() == channel::State::Healthy; }, 4s));
        auto const seconds = [&](int n) { // the housekeeping's seconds, ten times as fast
            for (int i = 0; i < n; ++i)
            {
                std::this_thread::sleep_for(100ms);
                t.out->housekeeping();
            }
        };
        seconds(25);
        CHECK(logs.of("audio_test_corrected").empty());
        t.rig.played->delayMs = 150; // longer than the card's audio lasts
        std::this_thread::sleep_for(500ms);
        auto const count = [&] {
            std::lock_guard const lock{cable.mutex};
            return cable.late.size();
        };
        auto const dry = count();
        std::this_thread::sleep_for(500ms);
        auto const lateNow = cable.range(dry);
        MESSAGE(mode << ": " << lateNow.first << " to " << lateNow.second << " samples late after the hold-up");
        CHECK(lateNow.first > 960);
        CHECK(waitUntil([&] {
            seconds(1);
            return !logs.of("audio_test_corrected").empty();
        }, 6s));
        std::this_thread::sleep_for(500ms);
        auto const after = count();
        seconds(25);
        auto const [lo, hi] = cable.range(after);
        MESSAGE(mode << ": " << lo << " to " << hi << " after the correction");
        CHECK(std::llabs(lo) <= 200);
        CHECK(std::llabs(hi) <= 200);
        CHECK(logs.of("audio_test_corrected").size() == 1);
        t.out->stop();
    }
}
