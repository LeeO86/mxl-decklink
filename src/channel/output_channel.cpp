// SPDX-License-Identifier: MIT
#include "output_channel.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>

#include <mxl/time.h>
#include <sys/stat.h>

#include "mxlbridge/domainscan.hpp"
#include "util/audioconv.hpp"
#include "util/logging.hpp"
#include "util/taiclock.hpp"
#include "util/threading.hpp"
#include "util/v210.hpp"

namespace mxldl::channel
{
    namespace
    {
        constexpr std::uint64_t kBackoffMs[] = {500, 1000, 2000, 5000, 10000};

        std::uint64_t backoffForAttempt(std::size_t attempt)
        {
            constexpr std::size_t n = sizeof(kBackoffMs) / sizeof(kBackoffMs[0]);
            return kBackoffMs[attempt < n ? attempt : n - 1];
        }

        // §3.7: longest wait between two bring-ups when only the source is
        // missing (the card is fine).
        constexpr std::uint64_t kSourceRetryMaxMs = 1000;

        // §2.4: late/dropped rate above this threshold within the window
        // triggers a preroll reset.
        constexpr std::uint64_t kLateWindowNs = 10'000'000'000ULL;
        constexpr std::uint64_t kLateThreshold = 25;

        // §2.4: a read in the completion callback leaves the card at least
        // this much (or a quarter frame) before the frame is due.
        constexpr std::uint64_t kScheduleMarginNs = 8'000'000ULL;
        // A completion call that comes within this of the previous callback's
        // return was queued behind it.
        constexpr std::uint64_t kHeldUpNs = 1'000'000ULL;

        // §2.4: a source stall longer than this marks the channel degraded
        // (as a flow missing for that long does, reopen_schedule.hpp).
        constexpr std::uint64_t kStallDegradedNs = 1'000'000'000ULL;
        // A stall is logged once it lasted this long (shorter ones are only
        // counted in mxl_decklink_source_stalls_total).
        constexpr std::uint64_t kStallLogNs = 200'000'000ULL;
        // A source is stalled when a read finds nothing and its head has not
        // moved for this many frame periods, timed across calls: a live
        // writer that writes a frame's worth at a time moves it every period.
        constexpr std::uint64_t kStallPeriods = 2;
        // An audio writer moves its head by its block; a larger step (200 ms)
        // is a source that came back, not its block.
        constexpr std::uint64_t kMaxWriteStep = 9600;
        // How long an audio flow that plays late is watched before it goes
        // back into sync.
        constexpr std::uint64_t kAudioWindowNs = 2'000'000'000ULL;
        // §2.4: a read more than this many grains (plus the read offset)
        // behind the source's newest grain skips ahead to it.
        constexpr std::uint64_t kCatchUpGrains = 2;
        // ... for this long in a row (a burst after an output-side delay
        // reads behind the head for a few frames only).
        constexpr std::uint64_t kCatchUpAfterNs = 1'000'000'000ULL;
        // §2.4: a source late for this long marks the channel degraded.
        constexpr std::uint64_t kLateDegradedNs = 1'000'000'000ULL;
        // A preroll waits this long for the first grain of a flow that has
        // none yet (an idle mirror the route woke up), in state init; it
        // logs preroll_no_grain_yet once after kFirstGrainNoteNs.
        constexpr std::uint64_t kFirstGrainGiveUpNs = 10'000'000'000ULL;
        constexpr std::uint64_t kFirstGrainNoteNs = 1'000'000'000ULL;
        // A late run is logged once it has this many frames in a row.
        constexpr std::uint64_t kLateRunLog = 3;
        // Late repeats less than this apart belong to one run (a source
        // late every other frame is one run, not many short ones).
        constexpr std::uint64_t kLateRunGapNs = 1'000'000'000ULL;
        // Summed-up events (stall ends, catch-ups, read errors, lost frames)
        // are logged at most this often.
        constexpr std::uint64_t kEventLogIntervalNs = 1'000'000'000ULL;
        // _lastReadError for a grain its writer marked invalid.
        constexpr int kInvalidGrain = -1;

        std::string readErrorText(int status)
        {
            if (status == kInvalidGrain)
            {
                return "grain marked invalid by its writer";
            }
            if (status == MXL_ERR_OUT_OF_RANGE_TOO_LATE)
            {
                return "grain older than the flow's history (read position skipped ahead)";
            }
            if (status == MXL_ERR_OUT_OF_RANGE_TOO_EARLY)
            {
                return "grain older than the newest one but never written (gap)";
            }
            return "mxl status " + std::to_string(status);
        }

        std::uint64_t steadyNowNs()
        {
            return static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
        }

        bool sameRate(mxlRational const& a, mxlRational const& b)
        {
            return a.numerator == b.numerator && a.denominator == b.denominator;
        }

        // A re-created flow is re-opened in place only when the channel can
        // keep its playback session; otherwise the channel restarts.
        bool sameVideoFormat(mxlFlowConfigInfo const& a, mxlFlowConfigInfo const& b)
        {
            return a.common.format == b.common.format && sameRate(a.common.grainRate, b.common.grainRate) &&
                   a.discrete.sliceSizes[0] == b.discrete.sliceSizes[0];
        }

        bool sameAudioFormat(mxlFlowConfigInfo const& a, mxlFlowConfigInfo const& b)
        {
            return a.common.format == b.common.format && sameRate(a.common.grainRate, b.common.grainRate) &&
                   a.continuous.channelCount == b.continuous.channelCount;
        }
    }

    OutputChannel::OutputChannel(config::Config const& globalCfg, config::ChannelConfig const& chCfg, dl::ISubDevice& subDevice,
        mxlbridge::Domain& domain, ops::Registry& metrics, std::string cardIdLabel)
        : _globalCfg(globalCfg)
        , _cfg(chCfg)
        , _subDevice(subDevice)
        , _domain(domain)
        , _cardIdLabel(std::move(cardIdLabel))
        , _videoCallbackHeartbeat("video callback of channel " + std::to_string(chCfg.index))
    {
        _status.setActiveVideoFlowId(_cfg.videoFlowId.toString());
        _status.flowsReady.store(true);

        ops::Labels const labels = {
            {"card_id", _cardIdLabel},
            {"channel_index", std::to_string(_cfg.index)},
            {"channel_label", _cfg.label},
            {"direction", "output"},
            {"subdevice_index", std::to_string(_cfg.subdeviceIndex)},
        };
        _framesTotal = &metrics.counter("mxl_decklink_frames_total", "Frames processed", labels);
        _framesDropped = &metrics.counter("mxl_decklink_frames_dropped_total", "Frames dropped", labels);
        auto const withLabel = [&labels](char const* name, char const* value) {
            auto out = labels;
            out.emplace_back(name, value);
            return out;
        };
        char const* const repeatedHelp = "Output frames that repeated the last frame because no new grain could be read";
        _repeatedSourceStall = &metrics.counter("mxl_decklink_frames_repeated_total", repeatedHelp, withLabel("reason", "source_stall"));
        _repeatedSourceLate = &metrics.counter("mxl_decklink_frames_repeated_total", repeatedHelp, withLabel("reason", "source_late"));
        _repeatedFlowReopen = &metrics.counter("mxl_decklink_frames_repeated_total", repeatedHelp, withLabel("reason", "flow_reopen"));
        _repeatedSourceInvalid = &metrics.counter("mxl_decklink_frames_repeated_total", repeatedHelp, withLabel("reason", "source_invalid"));
        _repeatedReadError = &metrics.counter("mxl_decklink_frames_repeated_total", repeatedHelp, withLabel("reason", "read_error"));
        char const* const stallsHelp = "Output source stalls: an MXL flow stopped getting new grains or samples";
        _stallsVideo = &metrics.counter("mxl_decklink_source_stalls_total", stallsHelp, withLabel("essence", "video"));
        _stallsAudio = &metrics.counter("mxl_decklink_source_stalls_total", stallsHelp, withLabel("essence", "audio"));
        for (std::size_t i = 0; _cfg.audioEnable && i < _cfg.audioFlows.size(); ++i)
        {
            _missingSamples.push_back(&metrics.counter("mxl_decklink_input_missing_samples_total",
                "Output: samples per channel that an audio flow did not give in time (played as silence or skipped)",
                withLabel("input", ("audio" + std::to_string(_cfg.audioFlows[i].index)).c_str())));
            _audioBehind.push_back(&metrics.gauge("mxl_decklink_audio_behind_picture_samples",
                "Output: an audio flow that comes too late for the history plays this many samples after its picture (0 = in sync)",
                withLabel("input", ("audio" + std::to_string(_cfg.audioFlows[i].index)).c_str())));
        }
        _audioNotTaken = &metrics.counter("mxl_decklink_audio_samples_not_taken_total", "Output: samples per channel that the card did not take", labels);
        _framesLate = &metrics.counter("mxl_decklink_frames_late_total", "Frames displayed late", labels);
        _reconnectTotal = &metrics.counter("mxl_decklink_reconnect_total", "Channel reconnect attempts", labels);
        _flowReopens = &metrics.counter("mxl_decklink_flow_reopens_total", "MXL flows re-created by their writer; the reader was re-opened", labels);
        _stateGauge = &metrics.gauge("mxl_decklink_channel_state", "Channel state (0=init 1=healthy 2=degraded 3=failed)", labels);
        _realtimeActive = &metrics.gauge("mxl_decklink_realtime_active", "The channel's supervisor thread runs with real-time scheduling (0/1)", labels);
        _bufferedVideoGauge = &metrics.gauge("mxl_decklink_buffered_video_frames", "Frames buffered in the device", labels);
        _bufferedAudioGauge = &metrics.gauge("mxl_decklink_buffered_audio_samples", "Audio sample frames buffered in the device", labels);
        _readOffsetGauge = &metrics.gauge("mxl_decklink_read_offset_grains", "Output: grains read behind the newest grain (CHx_READ_OFFSET_GRAINS, capped)", labels);
        _readerLagGauge = &metrics.gauge("mxl_decklink_reader_lag_grains", "Reader lag behind the flow head in grains", labels);
    }

    OutputChannel::~OutputChannel()
    {
        stop();
    }

    void OutputChannel::setState(State s)
    {
        auto const prev = _status.state.exchange(s);
        _stateGauge->set(static_cast<double>(static_cast<int>(s)));
        bool const retrying = s == State::Init || s == State::Failed;
        if (prev != s && !(_quietRetry && retrying))
        {
            log::info("channel_state_changed",
                {
                    {"channel_index", _cfg.index},
                    {"channel_label", _cfg.label},
                    {"direction", "output"},
                    {"from", stateName(prev)},
                    {"to", stateName(s)},
                });
        }
    }

    bool OutputChannel::isNewsForLog(std::string const& reason)
    {
        bool const other = reason != _retryReason;
        _retryReason = reason;
        return other || !_quietRetry;
    }

    void OutputChannel::start()
    {
        _running.store(true);
        _supervisor = std::thread([this] {
            util::setThreadName("out-ch" + std::to_string(_cfg.index));
            bool realtime = _globalCfg.rtSched;
            if (realtime)
            {
                if (auto const err = util::setRealtimePriority(_globalCfg.realtimePriority))
                {
                    realtime = false;
                    log::warn("rt_priority_failed", {{"channel_index", _cfg.index}, {"details", *err}});
                }
            }
            _realtimeActive->set(realtime ? 1 : 0);
            if (_globalCfg.cpuPinList)
            {
                if (auto const err = util::pinToCpus(*_globalCfg.cpuPinList))
                {
                    log::warn("cpu_pin_failed", {{"channel_index", _cfg.index}, {"details", *err}});
                }
            }
            supervisorLoop();
        });
    }

    void OutputChannel::stop()
    {
        {
            std::lock_guard const lock{_wakeMutex};
            _running.store(false);
        }
        _wake.notify_all();
        if (_supervisor.joinable())
        {
            _supervisor.join();
        }
        tearDownStreaming();
    }

    void OutputChannel::supervisorLoop()
    {
        std::size_t attempt = 0;
        std::uint64_t lastRetryLogNs = 0;
        while (_running.load())
        {
            if (!_cfg.videoMxlActive)
            {
                // IS-05 master_enable is false: hold the sub-device idle until
                // a later activation restarts this channel.
                setState(State::Init);
                while (_running.load())
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                }
                return;
            }

            if (_supervisorWatch.moved())
            {
                log::info("channel_supervisor_goes_on", {{"channel_index", _cfg.index}, {"channel_label", _cfg.label}});
                updateRunningState();
            }
            followLiveFlows();
            if (!_streamingUp.load())
            {
                if (attempt > 0)
                {
                    _reconnectTotal->inc();
                    _status.reconnects.fetch_add(1);
                }
                // Looked for every second, logged once and then once a minute,
                // or when the reason is another one.
                _quietRetry = attempt > 0 && _sourceUnavailable && steadyNowNs() - lastRetryLogNs < 60'000'000'000ULL;
                if (!_quietRetry)
                {
                    lastRetryLogNs = steadyNowNs();
                }
                if (bringUp())
                {
                    attempt = 0;
                    _quietRetry = false;
                    _retryReason.clear();
                }
                else
                {
                    setState(State::Failed);
                    auto waitMs = backoffForAttempt(attempt++);
                    if (_sourceUnavailable)
                    {
                        // Only the source is missing: look for it often
                        // enough to play within 3 s of its return.
                        waitMs = std::min(waitMs, kSourceRetryMaxMs);
                    }
                    if (!_quietRetry)
                    {
                        log::warn("channel_bringup_failed",
                            {
                                {"channel_index", _cfg.index},
                                {"channel_label", _cfg.label},
                                {"retry_in_ms", waitMs},
                            });
                    }
                    for (std::uint64_t waited = 0; waited < waitMs && _running.load(); waited += 50)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    }
                    continue;
                }
            }

            if (_resetRequested.exchange(false))
            {
                log::warn("preroll_reset", {{"channel_index", _cfg.index}, {"channel_label", _cfg.label}});
                tearDownStreaming();
                continue;
            }

            reopenInvalidReaders();
            if (_streamingUp.load() && !_streamProbed)
            {
                probeStreamTime();
            }
            superviseStalls();
            waitForWork(std::chrono::milliseconds(100));
        }
    }

    void OutputChannel::probeStreamTime()
    {
        // Once per bring-up: how fine the card's playback clock is
        // (GetScheduledStreamTime). Sampled for 1.5 frames on the supervisor
        // thread, which owns _playback.
        _streamProbed = true;
        if (!_playback)
        {
            return;
        }
        std::vector<std::uint64_t> values;
        auto const until = steadyNowNs() + _periodNs * 3 / 2;
        while (steadyNowNs() < until)
        {
            if (auto const t = _playback->streamTimeNs())
            {
                if (values.empty() || values.back() != *t)
                {
                    values.push_back(*t);
                }
            }
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
        if (values.empty())
        {
            log::info("stream_time_granularity",
                {{"channel_index", _cfg.index}, {"channel_label", _cfg.label}, {"granularity", "unknown"}, {"details", "the card reports no playback position; the read deadline is estimated from the completion calls"}});
            return;
        }
        std::uint64_t step = 0;
        for (std::size_t i = 1; i < values.size(); ++i)
        {
            if (values[i] > values[i - 1])
            {
                auto const d = values[i] - values[i - 1];
                step = step == 0 ? d : std::min(step, d);
            }
        }
        // Whole frames: at most a couple of distinct values in 1.5 frames,
        // a frame apart.
        bool const whole = values.size() <= 3 && (step == 0 || step * 10 >= _periodNs * 9);
        _streamWholeFrames.store(whole);
        log::info("stream_time_granularity",
            {
                {"channel_index", _cfg.index},
                {"channel_label", _cfg.label},
                {"granularity", whole ? "whole_frames" : "sub_frame"},
                {"step_us", step / 1000},
                {"distinct_values", static_cast<std::uint64_t>(values.size())},
                {"frame_us", _periodNs / 1000},
                {"margin_us", _scheduleMarginNs / 1000},
            });
    }

    void OutputChannel::waitForWork(std::chrono::milliseconds timeout)
    {
        std::unique_lock lock{_wakeMutex};
        _wake.wait_for(lock, timeout, [this] {
            return _reopenRequested.load() || !_running.load();
        });
    }

    bool OutputChannel::bringUp()
    {
        setState(State::Init);
        _sourceUnavailable = false;
        _videoFlowInvalid = false;
        _reopenRequested.store(false);
        _reopen.clear();
        _reopenDegraded = false;
        _videoStalled = false;
        {
            // A new session never repeats the previous one's picture.
            std::lock_guard const lock{_scheduleMutex};
            _lastFrame.clear();
        }
        _videoLastHead = 0;
        _videoHeadChangeNs = 0;
        _streamProbed = false;
        _streamWholeFrames.store(false);
        _lateDegraded = false;
        _behindSinceNs = 0;
        _lateRunCount.store(0);
        _lateLastNs.store(0);
        _lateSinceNs.store(0);
        _stallSinceNs.store(0);
        _stallDegraded = false;
        _stallLogged = false;
        try
        {
            _mode = *_cfg.videoMode;
            _status.setActiveModeName(_mode.name);

            if (!_subDevice.supportsMode(_mode, config::Direction::Output))
            {
                log::error("video_mode_not_supported", {{"channel_index", _cfg.index}, {"video_mode", _mode.name}});
                return false;
            }

            // §2.4: reader handles first; producers may not be up yet — the
            // supervisor retries with backoff (§3.7).
            if (_cfg.videoFlowId.isNil())
            {
                log::warn("output_video_unassigned",
                    {
                        {"channel_index", _cfg.index},
                        {"details", "MXL_VIDEO_FLOW_ID is the nil UUID — assign a flow before the channel can start"},
                    });
                return false;
            }
            _sourceUnavailable = true; // until the readers are open
            _videoReader = std::make_unique<mxlbridge::VideoReader>(readerDomain(readerPath(_cfg.readerDomainPath, _cfg.readerDomainId, _cfg.videoFlowId)), _cfg.videoFlowId.toString());
            _videoRate = _videoReader->grainRate();
            _videoConfig = _videoReader->configInfo();
            if (auto const details = formatMismatch())
            {
                if (isNewsForLog(*details))
                {
                    log::error("output_format_mismatch",
                        {
                            {"channel_index", _cfg.index},
                            {"channel_label", _cfg.label},
                            {"video_mode", _mode.name},
                            {"flow_id", _cfg.videoFlowId.toString()},
                            {"details", *details},
                        });
                }
                tearDownStreaming();
                return false;
            }
            _audioFlows.clear();
            if (_cfg.audioEnable)
            {
                _audioFlows.reserve(_cfg.audioFlows.size());
                for (auto const& afCfg : _cfg.audioFlows)
                {
                    AudioFlowReader slot;
                    slot.cfg = afCfg;
                    if (!afCfg.flowId.isNil() && afCfg.mxlActive)
                    {
                        slot.reader = std::make_unique<mxlbridge::AudioReader>(readerDomain(readerPath(afCfg.readerDomainPath, afCfg.readerDomainId, afCfg.flowId)), afCfg.flowId.toString());
                        slot.config = slot.reader->configInfo();
                        slot.missingSamples = _missingSamples[_audioFlows.size()];
                        slot.behindGauge = _audioBehind[_audioFlows.size()];
                        slot.behindGauge->set(0);
                    }
                    // Nil UUID = unassigned: mapped DeckLink channels stay silent.
                    _audioFlows.push_back(std::move(slot));
                }
            }

            // The group gets its own instance of the video's domain, so
            // other channels releasing readers never walk it (flowsync.hpp).
            // It takes readers of any instance, so audio from another domain
            // joins it too.
            _sync = std::make_unique<mxlbridge::FlowSyncGroup>(readerDomain(readerPath(_cfg.readerDomainPath, _cfg.readerDomainId, _cfg.videoFlowId)).path());
            _sync->addReader(_videoReader->handle());
            for (auto const& af : _audioFlows)
            {
                if (af.reader)
                {
                    _sync->addReader(af.reader->handle());
                }
            }

            // A source that has only invalid grains must not switch the card's
            // output on and off at every try.
            if (!waitForShowableGrain())
            {
                if (isNewsForLog("no valid grain"))
                {
                    log::warn("source_has_no_valid_grain",
                        {{"channel_index", _cfg.index}, {"channel_label", _cfg.label}, {"flow_id", _cfg.videoFlowId.toString()}});
                }
                tearDownStreaming();
                return false;
            }

            _sourceUnavailable = false; // from here on a failure waits longer: the output is enabled
            _playback = _subDevice.openPlayback();
            if (!_playback)
            {
                log::error("open_playback_failed", {{"channel_index", _cfg.index}});
                tearDownStreaming();
                return false;
            }

            dl::IPlaybackSession::Params params;
            params.mode = _mode;
            params.pixelFormat = _cfg.pixelFormat;
            params.audioEnable = _cfg.audioEnable;
            params.audioChannelCount = _cfg.audioChannelCount;
            params.audioSampleType = _cfg.audioSampleType;
            {
                char const* const wanted = std::getenv("MXL_DECKLINK_TEST_AUDIO");
                std::string const variant = wanted != nullptr && *wanted != '\0' ? wanted : "0";
                bool const known = variant == "0" || variant == "A" || variant == "C" || variant == "D";
                _audioTest = variant == "A" ? AudioTest::Cut
                    : variant == "C"        ? AudioTest::Continuous
                    : variant == "D"        ? AudioTest::Scale
                                            : AudioTest::Now;
                _timeFactor = _audioTest == AudioTest::Scale ? 1 : 1000;
                params.audioContinuous = _audioTest == AudioTest::Continuous;
                if (!known)
                {
                    log::error("audio_test_unknown", {{"channel_index", _cfg.index}, {"value", variant}, {"details", "MXL_DECKLINK_TEST_AUDIO is 0, A, C or D; runs as 0"}});
                }
                log::info("audio_test",
                    {
                        {"channel_index", _cfg.index},
                        {"channel_label", _cfg.label},
                        {"variant", known ? variant : "0"},
                        {"card_audio", !_cfg.audioEnable ? "off" : params.audioContinuous ? "continuous" : "time-stamped"},
                        {"blocks_cut_by", _audioTest == AudioTest::Cut || _audioTest == AudioTest::Continuous ? "stream" : "TAI"},
                        {"video_time_scale", _mode.rateNumerator * _timeFactor},
                        {"preroll_grains", _cfg.outputPrerollGrains},
                        {"video_mode", _mode.name},
                    });
            }

            dl::PlaybackCallbacks callbacks;
            callbacks.onFrameCompleted = [this](std::uint64_t id, dl::CompletionResult r) {
                onFrameCompleted(id, r);
            };
            callbacks.onPlaybackStopped = [this] {
                _playing.store(false);
            };

            // CHx_SDI_LEVEL before the output is enabled (§7.1).
            {
                auto const level = _subDevice.setSdiOutputLevel(_cfg.sdiLevel, _mode);
                if (level.partial)
                {
                    log::warn("sdi_level_partial",
                        {
                            {"channel_index", _cfg.index},
                            {"channel_label", _cfg.label},
                            {"requested", config::sdiLevelName(_cfg.sdiLevel)},
                            {"details", level.details},
                        });
                }
                else if (level.fallback)
                {
                    log::warn("sdi_level_not_set",
                        {
                            {"channel_index", _cfg.index},
                            {"channel_label", _cfg.label},
                            {"requested", config::sdiLevelName(_cfg.sdiLevel)},
                            {"details", level.details},
                        });
                }
                else if (level.applied)
                {
                    log::info("sdi_level_set",
                        {
                            {"channel_index", _cfg.index},
                            {"channel_label", _cfg.label},
                            {"requested", config::sdiLevelName(_cfg.sdiLevel)},
                            {"link_set_to_single", level.linkChanged},
                            {"details", level.details},
                        });
                }
            }

            if (auto const err = _playback->enable(params, std::move(callbacks)))
            {
                log::error("playback_enable_failed", {{"channel_index", _cfg.index}, {"details", *err}});
                tearDownStreaming();
                return false;
            }

            // How the card signals the SDI output, read back after
            // CHx_SDI_LEVEL (the effective values).
            {
                auto sdi = _subDevice.status().sdiOutput;
                sdi.requestedLevel = config::sdiLevelName(_cfg.sdiLevel);
                log::info("audio_test_clock",
                    {
                        {"channel_index", _cfg.index},
                        {"channel_label", _cfg.label},
                        {"reference", _playback->referenceStatus()},
                        {"clock_adjustment_ppm", sdi.clockAdjustPpm ? std::to_string(*sdi.clockAdjustPpm) : std::string("unknown")},
                    });
                _status.setSdiOutput(sdi);
                log::info("sdi_output_config",
                    {
                        {"channel_index", _cfg.index},
                        {"channel_label", _cfg.label},
                        {"video_mode", _mode.name},
                        {"smpte_level", dl::smpteLevelName(sdi)},
                        {"supports_smpte_level_a", sdi.supportsSmpteLevelA ? (*sdi.supportsSmpteLevelA ? "true" : "false") : "unknown"},
                        {"output_1080p_as_psf", sdi.output1080pAsPsF ? (*sdi.output1080pAsPsF ? "true" : "false") : "unknown"},
                        {"link_configuration", sdi.linkConfiguration.value_or("unknown")},
                        {"requested_level", *sdi.requestedLevel},
                    });
            }

            // §2.4: when a frame completes, the card still holds
            // CHx_OUTPUT_PREROLL_GRAINS - 1 frames. A read in that callback
            // waits at most that long, less a margin, or the card would show
            // the next frame late; a source later than that repeats the last
            // frame (reason source_late) instead.
            {
                auto const periodNs = 1'000'000'000ULL * static_cast<std::uint64_t>(_mode.rateDenominator) / static_cast<std::uint64_t>(_mode.rateNumerator);
                _periodNs = periodNs;
                auto const marginNs = std::max<std::uint64_t>(kScheduleMarginNs, periodNs / 3);
                _scheduleMarginNs = marginNs;
                auto const ahead = static_cast<std::uint64_t>(_cfg.outputPrerollGrains > 1 ? _cfg.outputPrerollGrains - 1 : 0) * periodNs;
                _frameWaitNs = std::min<std::uint64_t>(ahead > marginNs ? ahead - marginNs : 0, static_cast<std::uint64_t>(_cfg.readerTimeoutMs) * 1'000'000ULL);
            }

            auto const rate = _videoRate;
            _maxSamplesPerFrame = util::maxAudioSamplesPerFrame(rate);
            // Scratch for the largest block, so a callback never allocates.
            _audioScratchInt32.reserve(_maxSamplesPerFrame * static_cast<std::size_t>(_cfg.audioChannelCount));
            _audioScratchInt16.reserve(_maxSamplesPerFrame * static_cast<std::size_t>(_cfg.audioChannelCount));

            // §2.4 preroll: wait for data, then schedule
            // CHx_OUTPUT_PREROLL_GRAINS frames before starting playback.
            // CHx_READ_OFFSET_GRAINS: that many grains further behind (§2.4).
            auto const currentIndex = ::mxlGetCurrentIndex(&rate);
            std::uint64_t const preroll = static_cast<std::uint64_t>(_cfg.outputPrerollGrains);
            capReadOffset(preroll);
            std::uint64_t const behind = preroll + static_cast<std::uint64_t>(_readOffset);
            std::uint64_t start = currentIndex > behind ? currentIndex - behind : 0;
            // A mirrored source arrives a grain or two late, and a mirror
            // created by this route has no history yet: start no later than
            // its newest grain allows (the preroll grains end at head -
            // offset).
            auto sourceHead = _videoReader->headIndex();
            if (sourceHead == 0)
            {
                // The flow exists but has no grain yet (an idle mirror the
                // route just woke up; its replication can take seconds):
                // wait for the first one in state init, instead of guessing
                // a position and failing the bring-up. Only after
                // kFirstGrainGiveUpNs does the bring-up fail (and retry).
                auto const waitStart = steadyNowNs();
                bool noted = false;
                while (sourceHead == 0 && _running.load() && steadyNowNs() - waitStart < kFirstGrainGiveUpNs)
                {
                    if (!noted && steadyNowNs() - waitStart >= kFirstGrainNoteNs)
                    {
                        noted = true;
                        log::info("preroll_no_grain_yet",
                            {
                                {"channel_index", _cfg.index},
                                {"channel_label", _cfg.label},
                                {"waited_ms", kFirstGrainNoteNs / 1'000'000ULL},
                                {"details", "the source flow has no grain yet (an idle mirror?); waiting for its first grain"},
                            });
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    sourceHead = _videoReader->headIndex();
                }
                auto const waitedMs = (steadyNowNs() - waitStart) / 1'000'000ULL;
                if (sourceHead == 0)
                {
                    if (_running.load())
                    {
                        log::warn("preroll_no_grain",
                            {
                                {"channel_index", _cfg.index},
                                {"channel_label", _cfg.label},
                                {"waited_ms", waitedMs},
                                {"details", "no grain from the source flow; the bring-up fails and retries"},
                            });
                    }
                    tearDownStreaming();
                    return false;
                }
                if (noted)
                {
                    log::info("preroll_first_grain", {{"channel_index", _cfg.index}, {"channel_label", _cfg.label}, {"waited_ms", waitedMs}});
                }
                // Let the source write the preroll's grains and the read
                // offset past its first one (first + offset + preroll), so
                // the preroll starts at a grain the source has, shows only
                // grains it has, and the offset is there from the start
                // instead of building up through late repeats (slips).
                auto const first = sourceHead;
                auto const need = first + static_cast<std::uint64_t>(_readOffset) + preroll;
                auto const offsetUntil = steadyNowNs() + (need - first + 3) * _periodNs;
                while (sourceHead < need && _running.load() && steadyNowNs() < offsetUntil)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    sourceHead = _videoReader->headIndex();
                }
                auto const now = ::mxlGetCurrentIndex(&rate);
                start = now > behind ? now - behind : 0;
            }
            if (sourceHead != 0 && sourceHead + 1 < start + behind)
            {
                start = sourceHead + 1 > behind ? sourceHead + 1 - behind : 0;
            }
            {
                std::lock_guard const lock{_scheduleMutex};
                _nextGrainIndex = start;
                _scheduledFrames = 0;
                _lastCompletionNs = 0;
                _lastCallbackEndNs = 0;
                _readDeadlineNs = 0;
                _recentLateOrDropped = 0;
                _recentWindowStart = util::taiNowNs();
                _audioPlayedEnd = 0;
                _audioGrain = 0;
                _audioStreamEnd = 0;
                _audioScheduleFailed = false;
                _audioCorrect = 0;
                _audioTestSinceNs = 0;
                _offWindow = {};
                _offAtStart.reset();
            }

            // Grains the source does not have (older than a new mirror, or a
            // gap) are passed over at once; one it has not written yet is
            // waited for. Only when nothing can be shown within the
            // deadline does the bring-up fail (and retry).
            auto const timeoutNs = static_cast<std::uint64_t>(_cfg.readerTimeoutMs) * 1'000'000ULL;
            auto const prerollDeadline = steadyNowNs() + timeoutNs + (preroll + 3) * _periodNs;
            if (_cfg.audioEnable && !_audioFlows.empty())
            {
                if (auto const err = _playback->beginAudioPreroll())
                {
                    log::warn("audio_preroll_failed", {{"channel_index", _cfg.index}, {"details", *err}});
                }
            }
            for (std::uint64_t scheduled = 0; scheduled < preroll;)
            {
                std::uint64_t idx = 0;
                {
                    std::lock_guard const lock{_scheduleMutex};
                    idx = _nextGrainIndex++;
                }
                auto const head = _videoReader ? _videoReader->headIndex() : 0;
                auto const now = steadyNowNs();
                auto const left = prerollDeadline > now ? prerollDeadline - now : 0;
                if (scheduleGrain(idx, idx < head ? 0 : std::min(timeoutNs, left)))
                {
                    ++scheduled;
                    continue;
                }
                if (steadyNowNs() >= prerollDeadline)
                {
                    log::warn("preroll_grain_unavailable",
                        {
                            {"channel_index", _cfg.index},
                            {"grain_index", idx},
                            {"head_index", head},
                            {"read_offset_grains", _readOffset},
                        });
                    tearDownStreaming();
                    return false;
                }
                if (idx >= head)
                {
                    // Not written yet: read it again (a stalled reader does
                    // not wait in the read: do not spin).
                    {
                        std::lock_guard const lock{_scheduleMutex};
                        _nextGrainIndex = idx;
                    }
                    if (steadyNowNs() - now < 1'000'000ULL)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    }
                }
            }

            if (_cfg.audioEnable && !_audioFlows.empty())
            {
                _playback->endAudioPreroll();
            }

            if (auto const err = _playback->startPlayback(0, _mode.rateNumerator * _timeFactor))
            {
                log::error("playback_start_failed", {{"channel_index", _cfg.index}, {"details", *err}});
                tearDownStreaming();
                return false;
            }

            _playing.store(true);
            _streamingUp.store(true);
            setState(State::Healthy);
            log::info("output_channel_started",
                {
                    {"channel_index", _cfg.index},
                    {"channel_label", _cfg.label},
                    {"video_mode", _mode.name},
                    {"flow_id", _cfg.videoFlowId.toString()},
                    {"preroll_grains", _cfg.outputPrerollGrains},
                    {"sync_group", true},
                    {"interlaced", _videoReader->interlaced()},
                });
            return true;
        }
        catch (std::exception const& e)
        {
            if (isNewsForLog(e.what()) || !_sourceUnavailable)
            {
                log::warn("output_channel_bringup_exception", {{"channel_index", _cfg.index}, {"details", e.what()}});
            }
            tearDownStreaming();
            return false;
        }
    }

    bool OutputChannel::waitForShowableGrain()
    {
        auto const until = steadyNowNs() + static_cast<std::uint64_t>(_cfg.readerTimeoutMs) * 1'000'000ULL + 200'000'000ULL;
        auto const depth = static_cast<std::uint64_t>(_cfg.outputPrerollGrains) + 1;
        do
        {
            auto const head = _videoReader->headIndex();
            if (head == 0)
            {
                return true; // no grain yet: the preroll waits for the first one
            }
            for (std::uint64_t i = 0; i < depth && i < head; ++i)
            {
                mxlbridge::VideoReader::Grain grain{};
                if (_videoReader->getGrain(head - i, 0, grain) == MXL_STATUS_OK && (grain.info.flags & MXL_GRAIN_FLAG_INVALID) == 0)
                {
                    return true;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        } while (_running.load() && steadyNowNs() < until);
        return false;
    }

    std::optional<std::string> OutputChannel::formatMismatch() const
    {
        auto const rate = _videoRate;
        if (rate.numerator * _mode.rateDenominator != rate.denominator * _mode.rateNumerator)
        {
            return "the flow has " + std::to_string(rate.numerator) + "/" + std::to_string(rate.denominator) + " frames/s, the output mode " +
                   std::to_string(_mode.rateNumerator) + "/" + std::to_string(_mode.rateDenominator);
        }
        auto const height = _videoReader->frameHeight();
        bool const heightOk = height == 0 || height == _mode.height || (height == 480 && _mode.height == 486); // 480-line NTSC
        if (_videoConfig.discrete.sliceSizes[0] != util::v210RowBytes(_mode.width) || !heightOk)
        {
            return "the flow has another frame size than the output mode (" + std::to_string(_mode.width) + "x" + std::to_string(_mode.height) + ")";
        }
        return std::nullopt;
    }

    void OutputChannel::tearDownStreaming()
    {
        _streamingUp.store(false);
        _playing.store(false);
        if (_playback)
        {
            _playback->stopPlayback();
            _playback->disable();
        }
        // The SDK does not promise that no completion callback is
        // still running after the stop: wait for one in flight, then take
        // what it uses. Later callbacks see _playing false or no readers.
        std::unique_ptr<mxlbridge::FlowSyncGroup> sync;
        std::unique_ptr<dl::IPlaybackSession> playback;
        std::unique_ptr<mxlbridge::VideoReader> videoReader;
        std::vector<AudioFlowReader> audioFlows;
        {
            auto const lock = lockCallbacks();
            sync = std::move(_sync);
            playback = std::move(_playback);
            videoReader = std::move(_videoReader);
            _videoFlowInvalid = false;
            audioFlows.swap(_audioFlows);
        }
        // Freed outside the lock: releasing the SDK objects may wait for a
        // callback, and a callback waits for the lock. The group goes before
        // the readers it holds.
        sync.reset();
        playback.reset();
        videoReader.reset();
        audioFlows.clear();
        _subDevice.releaseSdiOutputLevel();
    }

    bool OutputChannel::scheduleGrain(std::uint64_t grainIndex, std::uint64_t waitNs)
    {
        mxlbridge::VideoReader::Grain grain;
        mxlStatus status = MXL_ERR_UNKNOWN;
        // While the supervisor re-opens a re-created video flow there is no
        // reader to read: the last frame is repeated below.
        auto reason = RepeatReason::FlowReopen;
        // Change of the read position after this frame: -1 reads the same
        // grain again (source late), > 0 skips ahead (far behind the source).
        std::int64_t adjust = 0;
        auto shown = grainIndex; // the frame whose audio goes with this one
        auto const readUntil = steadyNowNs() + waitNs;
        if (_videoReader && !_videoFlowInvalid)
        {
            auto const timeoutNs = waitNs;
            // A stalled source is not waited for: each wait would hold this
            // DeckLink callback for CHx_READER_TIMEOUT_MS, the card would run
            // out of frames and report them late (§2.4 source stall).
            std::uint64_t grainTimeoutNs = _videoStalled ? 0 : timeoutNs;
            // Heads before the wait: when each source last wrote is timed
            // across calls (kStallPeriods).
            auto const beforeNs = steadyNowNs();
            noteHead(_videoReader->headIndex(), beforeNs, _videoLastHead, _videoHeadChangeNs);
            for (auto& af : _audioFlows)
            {
                if (af.reader && !af.flowInvalid && !af.stalled)
                {
                    noteAudio(af, beforeNs);
                }
            }
            if (_sync)
            {
                // Interlaced: the time of the frame's second field.
                auto const timestamp = _videoReader->syncTimestamp(grainIndex);
                if (timestamp != std::numeric_limits<std::uint64_t>::max())
                {
                    // One wait covers the video grain and the audio sample at
                    // the same TAI time. Stalled readers are out of the
                    // group, so it does not wait for them (an empty group
                    // returns at once).
                    auto const waited = _sync->waitFor(timestamp, timeoutNs);
                    if (waited == MXL_STATUS_OK)
                    {
                        grainTimeoutNs = 0;
                    }
                    else if (waited == MXL_ERR_FLOW_INVALID)
                    {
                        // A reader of the group has a re-created flow; MXL
                        // says so only after the wait timed out. Find it and
                        // take it out of the group so later waits do not
                        // block on it.
                        findInvalidReaders();
                        grainTimeoutNs = 0;
                    }
                    else
                    {
                        // The wait used this frame's time: no second wait for
                        // the grain.
                        if (waited == MXL_ERR_OUT_OF_RANGE_TOO_EARLY || waited == MXL_ERR_TIMEOUT)
                        {
                            markStalledAudio();
                        }
                        grainTimeoutNs = 0;
                    }
                }
            }
            if (!_videoFlowInvalid)
            {
                status = _videoReader->getGrain(grainIndex, grainTimeoutNs, grain);
                if (status == MXL_ERR_FLOW_INVALID)
                {
                    markVideoFlowInvalid();
                }
                else
                {
                    auto const now = steadyNowNs();
                    auto const head = _videoReader->headIndex();
                    noteHead(head, now, _videoLastHead, _videoHeadChangeNs);
                    if ((status == MXL_ERR_OUT_OF_RANGE_TOO_EARLY || status == MXL_ERR_TIMEOUT) && grainIndex < head)
                    {
                        // The head moved past this grain after the read gave
                        // up: it may have been committed just now. Look once
                        // more before calling it a gap.
                        status = _videoReader->getGrain(grainIndex, 0, grain);
                    }
                    if (status == MXL_STATUS_OK)
                    {
                        // When the grain is marked invalid: its writer says
                        // there is no picture for it (a gap grain).
                        reason = RepeatReason::SourceInvalid;
                        bool const wasStalled = _videoStalled;
                        setVideoStalled(false);
                        _lateSinceNs.store(0);
                        bool const invalid = grain.payload == nullptr || (grain.info.flags & MXL_GRAIN_FLAG_INVALID) != 0;
                        auto const offset = static_cast<std::uint64_t>(_readOffset);
                        if (invalid && (wasStalled || head > grainIndex + offset + 1))
                        {
                            // A gap the source marked invalid after it
                            // jumped ahead (it resumed at the current time):
                            // show its newest grain instead.
                            adjust = resumeAt(grainIndex, readableHead(head), grain, status);
                            shown += static_cast<std::uint64_t>(adjust);
                        }
                        else
                        {
                            adjust = catchUp(grainIndex, readableHead(head), false);
                        }
                    }
                    else if (status == MXL_ERR_OUT_OF_RANGE_TOO_EARLY || status == MXL_ERR_TIMEOUT)
                    {
                        if (_videoStalled)
                        {
                            reason = RepeatReason::SourceStall;
                            if (head != _videoStallHead)
                            {
                                // The source writes again: wait for the next
                                // grain as usual. A source that resumed ahead
                                // of the read position (a restarted origin
                                // writes the current time) left a gap of
                                // grains it never wrote: go to its newest
                                // grain and show it now, instead of reading
                                // the gap (invalid grains, repeats).
                                setVideoStalled(false);
                                adjust = resumeAt(grainIndex, readableHead(head), grain, status);
                                shown += static_cast<std::uint64_t>(adjust);
                            }
                        }
                        else if (grainIndex < head)
                        {
                            // Older than the newest grain but not readable:
                            // the source never wrote it (a gap, or before a
                            // new mirror's first grain). Waiting cannot help.
                            reason = RepeatReason::ReadError;
                        }
                        else if (now - _videoHeadChangeNs >= kStallPeriods * _periodNs)
                        {
                            // No new grain for two frame periods: the source
                            // stopped.
                            reason = RepeatReason::SourceStall;
                            setVideoStalled(true);
                        }
                        else
                        {
                            // The source writes, but its grain comes later
                            // than the card can wait for: repeat this frame
                            // and read the same grain next time, so the read
                            // position slips behind the source's new latency
                            // instead of staying ahead of it for good.
                            reason = RepeatReason::SourceLate;
                            adjust = -1;
                            if (_playing.load())
                            {
                                noteLate(now);
                                std::uint64_t expected = 0;
                                _lateSinceNs.compare_exchange_strong(expected, now);
                            }
                        }
                    }
                    else
                    {
                        reason = RepeatReason::ReadError;
                        if (status == MXL_ERR_OUT_OF_RANGE_TOO_LATE)
                        {
                            // Fell out of the ring (the card ran slower than
                            // the source for long, or the source came back
                            // far ahead): skip to the source and show its
                            // grain now instead of repeating this frame.
                            adjust = resumeAt(grainIndex, readableHead(head), grain, status);
                            shown += static_cast<std::uint64_t>(adjust);
                            if (status == MXL_STATUS_OK)
                            {
                                setVideoStalled(false);
                            }
                            else if (adjust == 0)
                            {
                                // The newest grain is not complete yet (a
                                // writer that commits slice by slice): move
                                // the read position anyway, or every later
                                // read would fall out of the history too.
                                adjust = catchUp(grainIndex, readableHead(head), true);
                            }
                        }
                    }
                }
            }
        }

        bool const picture = status == MXL_STATUS_OK && grain.payload != nullptr && (grain.info.flags & MXL_GRAIN_FLAG_INVALID) == 0;
        if (!_audioFlows.empty() && (picture || !_lastFrame.empty()))
        {
            if (adjust < 0)
            {
                --shown; // the last picture again, and its audio
            }
            // The preroll may wait: the card does not play yet.
            auto const now = steadyNowNs();
            auto const wait = _playing.load() ? (readUntil > now ? readUntil - now : 0) : kStallPeriods * _periodNs;
            if (!readAudio(shown, wait) && _playing.load())
            {
                if (_videoReader && _videoReader->headIndex() > shown + _audioMaxLag)
                {
                    // The history has no older picture to wait with: the
                    // audio plays late from now on, instead of not at all.
                    for (std::size_t slot = 0; slot < _audioFlows.size(); ++slot)
                    {
                        auto const nowNs = steadyNowNs();
                        if (_audioFlows[slot].late && audioWriting(_audioFlows[slot], nowNs) && !audioCatchingUp(_audioFlows[slot], nowNs))
                        {
                            setAudioBehind(slot, reachableBehind(_audioFlows[slot], util::audioSampleIndexOfFrame(_videoRate, shown + 1)));
                        }
                    }
                    (void)readAudio(shown, 0);
                }
                else if (adjust == 0 || shown > grainIndex)
                {
                    // The picture is there, its audio comes later than the card
                    // can wait for: repeat the last frame, as for a late picture,
                    // so the read position slips behind the audio too. Also when
                    // the read just jumped to this picture (`shown`).
                    if (status == MXL_STATUS_OK)
                    {
                        status = MXL_ERR_OUT_OF_RANGE_TOO_EARLY;
                        reason = RepeatReason::SourceLate;
                        noteLate(steadyNowNs());
                    }
                    --adjust;
                    --shown;
                    (void)readAudio(shown, 0);
                }
            }
        }

        std::uint8_t const* bytes = nullptr;
        std::size_t size = 0;
        bool repeated = false;

        std::lock_guard const lock{_scheduleMutex};
        if (adjust < 0 && _nextGrainIndex > grainIndex)
        {
            _nextGrainIndex = grainIndex;
        }
        else if (adjust > 0)
        {
            _nextGrainIndex += static_cast<std::uint64_t>(adjust);
        }
        if (status == MXL_STATUS_OK && grain.payload != nullptr && (grain.info.flags & MXL_GRAIN_FLAG_INVALID) == 0)
        {
            bytes = grain.payload;
            size = grain.info.grainSize;
            _lastFrame.assign(bytes, bytes + size);
            if (auto const full = static_cast<std::size_t>(util::v210RowBytes(_mode.width)) * _mode.height; size < full)
            {
                // 480 lines on an NTSC output (486): black below the picture.
                static constexpr std::uint32_t kBlack[4] = {0x20010200, 0x04080040, 0x20010200, 0x04080040};
                _lastFrame.resize(full);
                for (auto at = size; at + sizeof kBlack <= full; at += sizeof kBlack)
                {
                    std::memcpy(_lastFrame.data() + at, kBlack, sizeof kBlack);
                }
                bytes = _lastFrame.data();
                size = full;
            }
        }
        else if (!_lastFrame.empty())
        {
            // A stalled source, an invalid grain, or a re-created flow being
            // re-opened: repeat the previous frame so the output stays
            // continuous. Counted by reason in frames_repeated_total, not as
            // a drop, and never towards the late/drop preroll reset, which
            // counts DeckLink completions only (§2.4).
            bytes = _lastFrame.data();
            size = _lastFrame.size();
            repeated = true;
        }
        else
        {
            return false;
        }

        auto const displayTime = static_cast<std::int64_t>(_scheduledFrames) * _mode.rateDenominator * _timeFactor;
        auto const frameId = _playback->scheduleFrame(bytes, size, displayTime, _mode.rateDenominator * _timeFactor, _mode.rateNumerator * _timeFactor);
        if (!frameId)
        {
            return false;
        }
        if (!_audioFlows.empty())
        {
            scheduleAudio(shown);
        }
        ++_scheduledFrames;
        _framesTotal->inc();
        _status.framesTotal.fetch_add(1);
        if (repeated)
        {
            switch (reason)
            {
                case RepeatReason::SourceStall: _repeatedSourceStall->inc(); break;
                case RepeatReason::SourceLate: _repeatedSourceLate->inc(); break;
                case RepeatReason::FlowReopen: _repeatedFlowReopen->inc(); break;
                case RepeatReason::SourceInvalid:
                    _repeatedSourceInvalid->inc();
                    _invalidGrains.fetch_add(1);
                    break;
                case RepeatReason::ReadError:
                    _repeatedReadError->inc();
                    _readErrors.fetch_add(1);
                    _lastReadError.store(status == MXL_STATUS_OK ? kInvalidGrain : static_cast<int>(status));
                    break;
            }
            _status.framesRepeated.fetch_add(1);
        }
        else
        {
            _status.lastFrameTaiNs.store(util::taiNowNs());
            _status.grainsCommitted.fetch_add(1);
        }
        return true;
    }

    void OutputChannel::onFrameCompleted(std::uint64_t /*frameId*/, dl::CompletionResult result)
    {
        auto const deliveredNs = steadyNowNs(); // before the lock: when the card called
        auto const callbackLock = lockCallbacks();
        util::Heartbeat::Running const running{_videoCallbackHeartbeat};
        if (!_playing.load())
        {
            return;
        }

        if (result == dl::CompletionResult::DisplayedLate || result == dl::CompletionResult::Dropped)
        {
            if (result == dl::CompletionResult::DisplayedLate)
            {
                _framesLate->inc();
                _cardLate.fetch_add(1);
            }
            else
            {
                _framesDropped->inc();
                _status.framesDropped.fetch_add(1);
                _cardDropped.fetch_add(1);
            }
            // Preroll reset when the late/drop rate exceeds the threshold.
            auto const now = util::taiNowNs();
            {
                std::lock_guard const lock{_scheduleMutex};
                if (now - _recentWindowStart > kLateWindowNs)
                {
                    _recentWindowStart = now;
                    _recentLateOrDropped = 0;
                }
                if (++_recentLateOrDropped >= kLateThreshold)
                {
                    _resetRequested.store(true);
                    return;
                }
            }
        }

        std::uint64_t idx = 0;
        {
            std::lock_guard const lock{_scheduleMutex};
            idx = _nextGrainIndex++;
        }
        // When did this frame complete? The call time, when the call came
        // while no completion callback ran. A call that came right as the
        // previous callback returned was held up by it (it waited for a late
        // or stalled source): then one frame after the previous completion.
        // The read waits at most until that time plus _frameWaitNs, so waits
        // in consecutive callbacks do not add up beyond what the card holds.
        auto const periodNs = 1'000'000'000ULL * static_cast<std::uint64_t>(_mode.rateDenominator) / static_cast<std::uint64_t>(_mode.rateNumerator);
        auto completedNs = deliveredNs;
        if (_lastCompletionNs != 0 && deliveredNs <= _lastCallbackEndNs + kHeldUpNs)
        {
            completedNs = std::min<std::uint64_t>(deliveredNs, _lastCompletionNs + periodNs);
        }
        _lastCompletionNs = completedNs;
        _readDeadlineNs = completedNs + _frameWaitNs;
        if (auto const stream = _playback ? _playback->streamTimeNs() : std::nullopt)
        {
            // Exact, from the card's own clock: the frame scheduled now is
            // shown at _scheduledFrames frame durations. Whatever held the
            // calls up (a delivery delay, queued callbacks, clock drift),
            // reads end that margin before it.
            std::uint64_t shownAt = 0;
            {
                std::lock_guard const lock{_scheduleMutex};
                shownAt = _scheduledFrames * 1'000'000'000ULL * static_cast<std::uint64_t>(_mode.rateDenominator) /
                          static_cast<std::uint64_t>(_mode.rateNumerator);
            }
            auto const now = steadyNowNs();
            auto const slack = shownAt > *stream + _scheduleMarginNs ? shownAt - *stream - _scheduleMarginNs : 0;
            auto const fromStream = now + std::min(slack, _frameWaitNs);
            // A clock that steps in whole frames lags the real position by up
            // to a frame: then the earlier of both estimates.
            _readDeadlineNs = _streamWholeFrames.load() ? std::min(fromStream, _readDeadlineNs) : fromStream;
        }
        if (!scheduleGrain(idx, readBudgetNs()))
        {
            _framesDropped->inc();
            _status.framesDropped.fetch_add(1);
            _notScheduled.fetch_add(1);
        }
        _lastCallbackEndNs = steadyNowNs();
    }

    std::uint64_t OutputChannel::readBudgetNs() const
    {
        if (_readDeadlineNs == 0)
        {
            return _frameWaitNs; // no frame completed yet
        }
        auto const now = steadyNowNs();
        return _readDeadlineNs > now ? std::min(_readDeadlineNs - now, _frameWaitNs) : 0;
    }

    void OutputChannel::countMissing(AudioFlowReader& flow, std::uint64_t skipped, std::size_t blockSamples, bool read)
    {
        if (flow.missingSamples == nullptr)
        {
            return;
        }
        auto const known = std::min(skipped, flow.silentSamples);
        flow.silentSamples -= known;
        auto missing = skipped - known;
        if (read)
        {
            flow.silentSamples = 0;
        }
        else
        {
            flow.silentSamples += blockSamples;
            missing += blockSamples;
        }
        if (missing > 0)
        {
            flow.missingSamples->inc(static_cast<double>(missing));
        }
    }

    void OutputChannel::noteAudio(AudioFlowReader& flow, std::uint64_t nowNs) const
    {
        auto const head = flow.reader->headIndex();
        if (flow.headChangeNs != 0 && head > flow.lastHead && head - flow.lastHead <= kMaxWriteStep)
        {
            // A continuous writer moves by about a frame between two looks,
            // one that writes large blocks by its block.
            flow.writeStep = std::max(head - flow.lastHead, flow.writeStep - flow.writeStep / 8);
        }
        noteHead(head, nowNs, flow.lastHead, flow.headChangeNs);
        if (_videoReader && !_videoStalled && !_videoFlowInvalid && audioWriting(flow, nowNs) && !audioCatchingUp(flow, nowNs))
        {
            auto const picture = util::audioSampleIndexOfFrame(_videoRate, _videoReader->headIndex());
            flow.lagPeak = std::max(flow.lagPeak, picture > head ? picture - head : 0);
        }
    }

    bool OutputChannel::audioWriting(AudioFlowReader const& flow, std::uint64_t nowNs) const
    {
        auto const pauseNs = std::max(_periodNs, std::uint64_t{flow.writeStep * 1'000'000ULL / 48ULL});
        return flow.writeStep != 0 && nowNs - flow.headChangeNs < pauseNs + pauseNs / 2;
    }

    bool OutputChannel::audioCatchingUp(AudioFlowReader const& flow, std::uint64_t nowNs) const
    {
        return nowNs - flow.resumeNs < _periodNs;
    }

    bool OutputChannel::audioStopped(AudioFlowReader const& flow, std::uint64_t nowNs) const
    {
        auto const pauseNs = std::uint64_t{flow.writeStep * 1'000'000ULL / 48ULL};
        return nowNs - flow.headChangeNs >= std::max<std::uint64_t>(kStallPeriods * _periodNs, pauseNs + pauseNs / 2);
    }

    std::uint64_t OutputChannel::reachableBehind(AudioFlowReader const& flow, std::uint64_t blockEnd) const
    {
        auto const head = flow.reader->headIndex();
        return wholeFramesBehind(blockEnd > head ? blockEnd - head : 0);
    }

    std::uint64_t OutputChannel::wholeFramesBehind(std::uint64_t need) const
    {
        // Half a frame in reserve: with none, jitter alone moves a source
        // that is late by about whole frames one frame further later on.
        return (need + _maxSamplesPerFrame / 2 + _maxSamplesPerFrame - 1) / _maxSamplesPerFrame * _maxSamplesPerFrame;
    }

    void OutputChannel::setAudioBehind(std::size_t slot, std::uint64_t samples)
    {
        auto const handle = _audioFlows[slot].reader->handle();
        auto const before = _audioFlows[slot].behind;
        for (auto& af : _audioFlows)
        {
            if (af.reader && !af.flowInvalid && af.reader->handle() == handle)
            {
                af.behind = samples;
                af.windowStartNs = 0;
                if (af.behindGauge != nullptr)
                {
                    af.behindGauge->set(static_cast<double>(samples));
                }
                if (samples == 0 && af.behindLogged)
                {
                    af.behindLogged = false;
                    log::info("audio_in_sync_again", {{"channel_index", _cfg.index}, {"channel_label", _cfg.label}, {"audio_flow_index", af.cfg.index}});
                }
            }
        }
        // A flow that plays late does not hold the wait for the picture.
        if (!_audioFlows[slot].stalled && (before == 0) != (samples == 0))
        {
            setAudioInGroup(handle, samples == 0);
        }
    }

    void OutputChannel::checkAudioBehind(std::size_t slot, std::uint64_t nowNs)
    {
        auto& af = _audioFlows[slot];
        if (af.windowStartNs == 0)
        {
            af.windowStartNs = nowNs;
            af.lagPeak = af.lastLagPeak = af.needPeak = 0;
        }
        if (nowNs - af.windowStartNs < kAudioWindowNs)
        {
            return;
        }
        // In sync the picture waits for audio up to _audioMaxLag frames
        // late. Back only when it is half a frame better than that, or a
        // source at the limit would switch to and fro. At a limit of one
        // frame that would be half a frame, but a source in time is up to
        // half a frame behind its picture itself (MXL's current grain starts
        // half a frame early), and one block it writes: 7/8 of a frame lets
        // 10 ms blocks at 30 frames/s come back.
        auto const frame = static_cast<std::uint64_t>(_maxSamplesPerFrame);
        auto const inTime = _audioMaxLag * frame > frame ? _audioMaxLag * frame - frame / 2 : frame - frame / 8;
        if (af.behind != 0 && audioWriting(af, nowNs) && !_videoStalled)
        {
            if (af.lagPeak <= inTime)
            {
                setAudioBehind(slot, 0);
            }
            else if (auto const need = wholeFramesBehind(af.needPeak); af.behind > need + 2 * frame)
            {
                setAudioBehind(slot, need); // the source comes earlier than before, still too late
            }
            else if (!af.behindLogged && af.lastLagPeak != 0) // two windows: more than a moment
            {
                af.behindLogged = true;
                log::warn("audio_too_late",
                    {
                        {"channel_index", _cfg.index},
                        {"channel_label", _cfg.label},
                        {"audio_flow_index", af.cfg.index},
                        {"behind_picture_samples", af.behind},
                        {"longest_wait_frames", _audioMaxLag},
                        {"details", "the audio comes too long after its picture for the flows' history; it plays late by that much"},
                    });
            }
        }
        af.windowStartNs = nowNs;
        af.lastLagPeak = af.lagPeak;
        af.lagPeak = 0;
        af.needPeak = 0;
    }

    std::uint64_t OutputChannel::readableHead(std::uint64_t videoHead) const
    {
        std::uint64_t lag = 0;
        for (auto const& af : _audioFlows)
        {
            if (af.reader && !af.flowInvalid && !af.stalled && af.behind == 0)
            {
                auto const samples = std::max(af.lagPeak, af.lastLagPeak);
                lag = std::max(lag, (samples + _maxSamplesPerFrame - 1) / _maxSamplesPerFrame);
            }
        }
        lag = std::min(lag, _audioMaxLag);
        return videoHead > lag ? videoHead - lag : 0;
    }

    bool OutputChannel::readAudio(std::uint64_t frame, std::uint64_t waitNs)
    {
        auto const block = audioBlock(frame);
        auto const blockEnd = block.end;
        auto const blockSamples = static_cast<std::size_t>(block.samples);
        auto const deckChannels = static_cast<std::size_t>(_cfg.audioChannelCount);
        auto const sampleCount = blockSamples * deckChannels;
        auto const until = steadyNowNs() + waitNs;

        void* pcm = nullptr;
        if (_cfg.audioSampleType == config::AudioSampleType::Int32)
        {
            _audioScratchInt32.assign(sampleCount, 0);
            pcm = _audioScratchInt32.data();
        }
        else
        {
            _audioScratchInt16.assign(sampleCount, 0);
            pcm = _audioScratchInt16.data();
        }

        _audioRead.assign(_audioFlows.size(), false);
        bool late = false;
        for (std::size_t slot = 0; slot < _audioFlows.size(); ++slot)
        {
            auto& af = _audioFlows[slot];
            if (!af.reader || af.flowInvalid)
            {
                continue; // nil UUID, or a re-created flow being re-opened: silent
            }
            // A stalled flow is read without waiting, so it cannot hold the
            // DeckLink callback (§2.4 source stall); its channels stay silent.
            auto const before = steadyNowNs();
            noteAudio(af, before);
            checkAudioBehind(slot, before);
            // Far too late already: waiting can not help.
            if (af.behind == 0 && !af.stalled && _videoReader && !_videoStalled && audioWriting(af, before) &&
                af.lagPeak > (_audioMaxLag + 1) * _maxSamplesPerFrame)
            {
                setAudioBehind(slot, reachableBehind(af, blockEnd));
            }
            af.late = false;
            auto const timeoutNs = af.stalled || af.behind != 0 || before >= until ? 0 : until - before;
            auto const read = [&](std::uint64_t waitFor) {
                return af.reader->readSamples(blockEnd - af.behind, blockSamples, waitFor, pcm, deckChannels, af.cfg.deckLinkChannels, _cfg.audioSampleType);
            };
            auto status = read(timeoutNs);
            auto const now = steadyNowNs();
            if (status != MXL_ERR_FLOW_INVALID)
            {
                noteAudio(af, now);
            }
            if (af.behind != 0 && audioWriting(af, now) &&
                (status == MXL_ERR_OUT_OF_RANGE_TOO_EARLY || status == MXL_ERR_TIMEOUT || status == MXL_ERR_OUT_OF_RANGE_TOO_LATE))
            {
                // Later than so far, or the source jumped: follow it.
                setAudioBehind(slot, reachableBehind(af, blockEnd));
                status = read(0);
            }
            if (status == MXL_ERR_FLOW_INVALID)
            {
                markAudioFlowInvalid(slot);
                continue;
            }
            _audioRead[slot] = status == MXL_STATUS_OK;
            auto const head = af.reader->headIndex();
            af.needPeak = std::max(af.needPeak, blockEnd > head ? blockEnd - head : 0);
            bool const missing = status == MXL_ERR_OUT_OF_RANGE_TOO_EARLY || status == MXL_ERR_TIMEOUT;
            if (af.stalled)
            {
                // The stall ends when the source writes again.
                if (head != af.stallHead)
                {
                    setAudioStalled(slot, false);
                    af.late = missing;
                }
            }
            else if (missing && audioStopped(af, now))
            {
                setAudioStalled(slot, true);
            }
            else if (missing)
            {
                af.late = true; // the source writes; this block is ahead of it
            }
            late = late || af.late;
        }
        return !late;
    }

    OutputChannel::AudioBlock OutputChannel::audioBlock(std::uint64_t frame) const
    {
        // On the TAI sample grid: 1920 samples at 25 frames/s, 1602/1601 at 29.97.
        auto const start = util::audioSampleIndexOfFrame(_videoRate, frame);
        auto const end = util::audioSampleIndexOfFrame(_videoRate, frame + 1);
        auto const streamStart = [this](std::uint64_t streamFrame) {
            return static_cast<std::int64_t>(streamFrame * 48000ULL * static_cast<std::uint64_t>(_mode.rateDenominator) / static_cast<std::uint64_t>(_mode.rateNumerator));
        };
        bool const next = frame == _audioGrain + 1;
        if (_audioTest == AudioTest::Cut || _audioTest == AudioTest::Continuous)
        {
            // Starts and ends with its frame on the card. The source is read
            // on without a hole; after a repeat or a skip from the frame's
            // place in TAI, one sample early at 1001 rates, so that a block of
            // the other length never ends after the source's frame.
            auto const at = streamStart(_scheduledFrames);
            auto const samples = static_cast<std::uint64_t>(streamStart(_scheduledFrames + 1) - at);
            auto const from = next ? _audioPlayedEnd : start - (_mode.rateDenominator == 1 ? 0 : 1);
            return {from + samples, samples, at};
        }
        // The block of the next grain joins the last one without a gap (their
        // sizes change at 29.97 and 59.94). After a repeat or a skip the time
        // comes from the frame again.
        return {end, end - start, next ? _audioStreamEnd : std::max(_audioStreamEnd, streamStart(_scheduledFrames))};
    }

    void OutputChannel::giveAudio(void const* pcm, std::uint64_t samples, std::int64_t at)
    {
        std::uint32_t taken = 0;
        auto const err = _playback->scheduleAudio(pcm, static_cast<std::uint32_t>(samples), at, taken);
        if (taken < samples)
        {
            _audioNotTaken->inc(static_cast<double>(samples - taken));
        }
        if (err && !_audioScheduleFailed)
        {
            _audioScheduleFailed = true;
            log::warn("audio_schedule_failed", {{"channel_index", _cfg.index}, {"channel_label", _cfg.label}, {"details", *err}});
        }
    }

    void OutputChannel::Range::add(std::int64_t v)
    {
        low = count == 0 ? v : std::min(low, v);
        high = count == 0 ? v : std::max(high, v);
        sum += v;
        ++count;
    }

    void OutputChannel::checkAudioTest()
    {
        std::lock_guard const lock{_scheduleMutex};
        if (!_playing.load())
        {
            return;
        }
        auto const now = steadyNowNs();
        if (_audioTestSinceNs == 0)
        {
            _audioTestSinceNs = now;
            _audioTestNotTaken = _audioNotTaken->value();
            _testAudio = _testVideo = _testAhead = _testOff = {};
            _testStartStream = _playback->streamTimeNs();
            _testStartOutput = _playback->outputClockNs();
            _testStartTai = util::taiNowNs();
        }
        auto const buffered = static_cast<std::int64_t>(_playback->bufferedAudioFrames());
        _testAudio.add(buffered);
        _testVideo.add(_playback->bufferedVideoFrames());
        if (auto const stream = _playback->streamTimeNs(); stream && _audioStreamEnd != 0)
        {
            // The end of our audio against the stream time, and how much more
            // than that the card holds.
            auto const ahead = _audioStreamEnd - static_cast<std::int64_t>(*stream * 48 / 1'000'000);
            _testAhead.add(ahead);
            _testOff.add(buffered - ahead);
            _offWindow.add(buffered - ahead);
        }
        if (_audioTest == AudioTest::Continuous && _offWindow.count >= 10)
        {
            // The first seconds give what is normal for this card. More in the
            // buffer than that: the card ran dry and all sound is late since.
            // Less: samples got lost.
            auto const off = _offWindow.sum / _offWindow.count;
            auto const frame = static_cast<std::int64_t>(_maxSamplesPerFrame);
            bool const steady = _offWindow.high - _offWindow.low < 3 * frame; // else it changed within these seconds: look again
            _offWindow = {};
            if (steady && !_offAtStart)
            {
                _offAtStart = off;
            }
            else if (steady && std::llabs(off - *_offAtStart) > frame)
            {
                _audioCorrect = off - *_offAtStart;
                log::warn("audio_test_corrected", {{"channel_index", _cfg.index}, {"channel_label", _cfg.label}, {"late_samples", _audioCorrect}});
            }
        }
        if (now - _audioTestSinceNs < 60'000'000'000ULL)
        {
            return;
        }
        // How much faster than TAI a clock ran in this minute.
        auto const streamEnd = _playback->streamTimeNs();
        auto const outputEnd = _playback->outputClockNs();
        auto const tai = static_cast<double>(util::taiNowNs() - _testStartTai);
        auto const ppm = [tai](std::optional<std::uint64_t> from, std::optional<std::uint64_t> to) {
            return from && to ? std::to_string((static_cast<double>(*to - *from) / tai - 1) * 1e6) : std::string("unknown");
        };
        log::info("audio_test_minute",
            {
                {"reference", _playback->referenceStatus()},
                {"stream_faster_than_tai_ppm", ppm(_testStartStream, streamEnd)},
                {"output_clock_faster_than_tai_ppm", ppm(_testStartOutput, outputEnd)},
                {"channel_index", _cfg.index},
                {"channel_label", _cfg.label},
                {"buffered_audio_min", _testAudio.low},
                {"buffered_audio_max", _testAudio.high},
                {"buffered_video_min", _testVideo.low},
                {"buffered_video_max", _testVideo.high},
                {"audio_not_taken", static_cast<std::int64_t>(_audioNotTaken->value() - _audioTestNotTaken)},
                {"audio_end_after_stream_min", _testAhead.low},
                {"audio_end_after_stream_max", _testAhead.high},
                {"buffered_more_than_that_min", _testOff.low},
                {"buffered_more_than_that_max", _testOff.high},
                {"dropped_total", static_cast<std::int64_t>(_cardDropped.load())},
                {"late_total", static_cast<std::int64_t>(_cardLate.load())},
            });
        _audioTestSinceNs = 0;
    }

    void OutputChannel::scheduleAudio(std::uint64_t frame)
    {
        auto const [blockEnd, blockSamples, at] = audioBlock(frame);
        auto const* pcm = _cfg.audioSampleType == config::AudioSampleType::Int32 ? reinterpret_cast<std::uint8_t const*>(_audioScratchInt32.data())
                                                                                 : reinterpret_cast<std::uint8_t const*>(_audioScratchInt16.data());
        auto const frameBytes = static_cast<std::uint64_t>(_cfg.audioChannelCount) * (_cfg.audioSampleType == config::AudioSampleType::Int32 ? 4 : 2);
        std::uint64_t leaveOut = 0;
        if (_audioCorrect > 0)
        {
            leaveOut = std::min(blockSamples, static_cast<std::uint64_t>(_audioCorrect));
            _audioCorrect -= static_cast<std::int64_t>(leaveOut);
        }
        else if (_audioCorrect < 0)
        {
            std::vector<std::uint8_t> const silence(static_cast<std::uint64_t>(-_audioCorrect) * frameBytes);
            giveAudio(silence.data(), static_cast<std::uint64_t>(-_audioCorrect), at);
            _audioCorrect = 0;
        }
        if (leaveOut < blockSamples)
        {
            giveAudio(pcm + leaveOut * frameBytes, blockSamples - leaveOut, at);
        }
        _audioGrain = frame;
        _audioStreamEnd = at + static_cast<std::int64_t>(blockSamples);

        auto const blockStart = blockEnd - blockSamples;
        auto const skipped = _audioPlayedEnd != 0 && blockStart > _audioPlayedEnd ? blockStart - _audioPlayedEnd : 0;
        for (std::size_t slot = 0; slot < _audioFlows.size(); ++slot)
        {
            countMissing(_audioFlows[slot], skipped, blockSamples, _audioRead[slot]);
        }
        _audioPlayedEnd = blockEnd;
    }

    mxlbridge::Domain& OutputChannel::readerDomain(std::string const& legDomainPath)
    {
        // Always a private instance, also for this function's own domain:
        // re-opening a re-created flow needs the last reference to the stale
        // reader on the instance to go (see _readerDomains). One instance per
        // domain: a reader opens a flow of its instance's domain only.
        auto const& path = legDomainPath.empty() ? _domain.path() : legDomainPath;
        for (auto const& d : _readerDomains)
        {
            if (d->path() == path)
            {
                return *d;
            }
        }
        // Another function's domain is opened, never created: a restored
        // route waits until that function made it (§7.7).
        auto const missing = path == _domain.path() ? mxlbridge::Domain::Missing::Create : mxlbridge::Domain::Missing::Fail;
        _readerDomains.push_back(std::make_unique<mxlbridge::Domain>(path, missing));
        return *_readerDomains.back();
    }

    std::string OutputChannel::readerPath(std::string const& legDomainPath, std::string const& domainId, util::Uuid const& flowId) const
    {
        auto const it = _foundPaths.find({domainId, flowId.toString()});
        if (it != _foundPaths.end())
        {
            return it->second;
        }
        return legDomainPath.empty() ? _domain.path() : legDomainPath;
    }

    void OutputChannel::followLiveFlows()
    {
        struct Wanted
        {
            std::string domainId;
            util::Uuid flowId;
            std::string path;
        };
        std::vector<Wanted> wanted; // the flows without a signal
        auto const want = [&](std::string const& path, std::string const& domainId, util::Uuid const& flowId) {
            if (!domainId.empty() && !flowId.isNil())
            {
                wanted.push_back({domainId, flowId, readerPath(path, domainId, flowId)});
            }
        };
        if (_streamingUp.load())
        {
            // The callback lock only with a reason: a callback could wait for it.
            if (_sourceTrouble.exchange(false))
            {
                auto const lock = lockCallbacks();
                if (_videoStalled || _videoFlowInvalid)
                {
                    _sourceTrouble.store(true);
                    want(_cfg.readerDomainPath, _cfg.readerDomainId, _cfg.videoFlowId);
                }
                for (auto const& af : _audioFlows)
                {
                    if (af.stalled || af.flowInvalid)
                    {
                        _sourceTrouble.store(true);
                        want(af.cfg.readerDomainPath, af.cfg.readerDomainId, af.cfg.flowId);
                    }
                }
            }
        }
        else if (_sourceUnavailable)
        {
            want(_cfg.readerDomainPath, _cfg.readerDomainId, _cfg.videoFlowId);
            for (auto const& af : _cfg.audioFlows)
            {
                if (_cfg.audioEnable && af.mxlActive)
                {
                    want(af.readerDomainPath, af.readerDomainId, af.flowId);
                }
            }
        }
        auto const now = steadyNowNs();
        bool const look = !wanted.empty() && now >= _nextLookNs;
        if (look || wanted.empty())
        {
            _nextLookNs = now + 1'000'000'000ULL;
        }
        if (!look)
        {
            return;
        }

        auto const domains = mxlbridge::scanDomains(_globalCfg.domainScanPath);
        for (auto const& w : wanted)
        {
            auto const flowId = w.flowId.toString();
            std::string live;
            for (auto const& d : domains)
            {
                // The directory read now wins.
                if (d.id == w.domainId && live != w.path && mxlbridge::flowIsLive(d.path, flowId))
                {
                    live = d.path;
                }
            }
            if (live.empty() || live == w.path)
            {
                continue;
            }
            _foundPaths[{w.domainId, flowId}] = live;
            log::info("mxl_flow_found_in_other_directory",
                {
                    {"channel_index", _cfg.index},
                    {"channel_label", _cfg.label},
                    {"flow_id", flowId},
                    {"domain_id", w.domainId},
                    {"from", w.path},
                    {"to", live},
                });
            auto const lock = lockCallbacks();
            if (_cfg.videoFlowId == w.flowId)
            {
                markVideoFlowInvalid();
            }
            for (std::size_t slot = 0; slot < _audioFlows.size(); ++slot)
            {
                if (_audioFlows[slot].cfg.flowId == w.flowId)
                {
                    markAudioFlowInvalid(slot);
                }
            }
        }
    }

    void OutputChannel::requestReopen()
    {
        {
            std::lock_guard const lock{_wakeMutex};
            _reopenRequested.store(true);
        }
        _wake.notify_one();
    }

    void OutputChannel::markVideoFlowInvalid()
    {
        if (_videoFlowInvalid || !_videoReader)
        {
            return;
        }
        _videoFlowInvalid = true;
        _sourceTrouble.store(true);
        if (_sync)
        {
            _sync->removeReader(_videoReader->handle());
        }
        // The re-open takes over from a stall (repeats count as flow_reopen).
        _videoStalled = false;
        updateStallClock();
        requestReopen();
    }

    void OutputChannel::markAudioFlowInvalid(std::size_t slot)
    {
        // Slots that read the same flow share one MXL reader: all of them go,
        // or the re-open would get the stale reader back.
        auto const flowId = _audioFlows[slot].cfg.flowId;
        bool marked = false;
        for (auto& af : _audioFlows)
        {
            if (af.reader && !af.flowInvalid && af.cfg.flowId == flowId)
            {
                af.flowInvalid = true;
                af.behind = af.writeStep = af.headChangeNs = af.windowStartNs = 0; // the new flow may come in time
                if (af.behindGauge != nullptr)
                {
                    af.behindGauge->set(0);
                }
                _sourceTrouble.store(true);
                af.stalled = false;
                if (_sync)
                {
                    _sync->removeReader(af.reader->handle());
                }
                marked = true;
            }
        }
        if (marked)
        {
            updateStallClock();
            requestReopen();
        }
    }

    void OutputChannel::findInvalidReaders()
    {
        if (_videoReader && !_videoFlowInvalid && _videoReader->flowInvalid())
        {
            markVideoFlowInvalid();
        }
        for (std::size_t slot = 0; slot < _audioFlows.size(); ++slot)
        {
            auto const& af = _audioFlows[slot];
            if (af.reader && !af.flowInvalid && af.reader->flowInvalid())
            {
                markAudioFlowInvalid(slot);
            }
        }
    }

    std::uint64_t OutputChannel::dataFileInode(std::string const& domainPath, util::Uuid const& flowId) const
    {
        auto const file = domainPath + "/" + flowId.toString() + ".mxl-flow/data";
        struct stat st{};
        return ::stat(file.c_str(), &st) == 0 ? st.st_ino : 0;
    }

    bool OutputChannel::mayReopen(std::uint64_t inode, std::uint64_t nowNs) const
    {
        auto const last = _reopenedFiles.find(inode);
        return last == _reopenedFiles.end() || nowNs >= last->second + 2'000'000'000ULL;
    }

    void OutputChannel::reopenInvalidReaders()
    {
        auto const now = steadyNowNs();
        if (_reopenRequested.exchange(false))
        {
            _reopen.flowInvalid(now);
        }
        if (!_reopen.pending())
        {
            return;
        }
        if (!_streamingUp.load())
        {
            // A restart opens every reader anyway.
            _reopen.clear();
            return;
        }
        if (!_reopen.due(now))
        {
            if (!_reopenDegraded && _reopen.degraded(now))
            {
                _reopenDegraded = true;
                updateRunningState();
            }
            return;
        }

        // Take the invalid readers out; the callbacks already took them out
        // of the sync group and no longer read them.
        std::unique_ptr<mxlbridge::VideoReader> oldVideo;
        std::vector<std::unique_ptr<mxlbridge::AudioReader>> oldAudio;
        bool wantVideo = false;
        std::vector<std::size_t> wantAudio;
        std::vector<std::size_t> newAudioEvents;
        {
            auto const lock = lockCallbacks();
            if (_videoFlowInvalid)
            {
                wantVideo = true;
                oldVideo = std::move(_videoReader);
            }
            for (std::size_t slot = 0; slot < _audioFlows.size(); ++slot)
            {
                auto& af = _audioFlows[slot];
                if (af.flowInvalid)
                {
                    wantAudio.push_back(slot);
                    if (af.reader)
                    {
                        newAudioEvents.push_back(slot);
                        oldAudio.push_back(std::move(af.reader));
                    }
                }
            }
        }

        // A reader still held here is a new event: log and count it once per
        // flow (slots sharing a flow share the event).
        auto const announce = [this](char const* essence, util::Uuid const& flowId) {
            _flowReopens->inc();
            log::info("mxl_flow_recreated",
                {
                    {"channel_index", _cfg.index},
                    {"channel_label", _cfg.label},
                    {"essence", essence},
                    {"flow_id", flowId.toString()},
                    {"details", "the flow was re-created, or found in another directory with this domain id; re-opening the reader"},
                });
        };
        if (oldVideo)
        {
            announce("video", _cfg.videoFlowId);
        }
        std::vector<util::Uuid> announced;
        for (auto const slot : newAudioEvents)
        {
            auto const& id = _audioFlows[slot].cfg.flowId;
            bool seen = false;
            for (auto const& a : announced)
            {
                seen = seen || a == id;
            }
            if (!seen)
            {
                announced.push_back(id);
                announce("audio", id);
            }
        }

        // Release first: the instance hands out its cached reader of a flow id
        // as long as it holds one.
        oldVideo.reset();
        oldAudio.clear();

        std::string error;
        bool formatChanged = false;
        std::unique_ptr<mxlbridge::VideoReader> newVideo;
        std::vector<std::pair<std::size_t, std::unique_ptr<mxlbridge::AudioReader>>> newAudio;
        std::vector<std::uint64_t> opened; // data files
        if (wantVideo)
        {
            try
            {
                auto const path = readerPath(_cfg.readerDomainPath, _cfg.readerDomainId, _cfg.videoFlowId);
                auto const inode = dataFileInode(path, _cfg.videoFlowId);
                if (!mayReopen(inode, now))
                {
                    throw std::runtime_error("the data file of the video flow is still the one MXL reported as invalid");
                }
                newVideo = std::make_unique<mxlbridge::VideoReader>(readerDomain(path), _cfg.videoFlowId.toString());
                // The frame rate also tells progressive from interlaced
                // (the same grain rate in MXL).
                opened.push_back(inode);
                formatChanged = formatChanged || !sameVideoFormat(newVideo->configInfo(), _videoConfig) || !sameRate(newVideo->grainRate(), _videoRate);
            }
            catch (std::exception const& e)
            {
                error = e.what();
            }
        }
        for (auto const slot : wantAudio)
        {
            auto const& af = _audioFlows[slot];
            try
            {
                auto const path = readerPath(af.cfg.readerDomainPath, af.cfg.readerDomainId, af.cfg.flowId);
                auto const inode = dataFileInode(path, af.cfg.flowId);
                if (!mayReopen(inode, now))
                {
                    throw std::runtime_error("the data file of an audio flow is still the one MXL reported as invalid");
                }
                auto reader = std::make_unique<mxlbridge::AudioReader>(readerDomain(path), af.cfg.flowId.toString());
                formatChanged = formatChanged || !sameAudioFormat(reader->configInfo(), af.config);
                newAudio.emplace_back(slot, std::move(reader));
                opened.push_back(inode);
            }
            catch (std::exception const& e)
            {
                error = e.what();
            }
        }

        std::erase_if(_reopenedFiles, [now](auto const& e) { return now >= e.second + 2'000'000'000ULL; });
        for (auto const inode : opened)
        {
            _reopenedFiles[inode] = now;
        }

        if (formatChanged)
        {
            // Another format under the same id: restart the channel, which
            // opens every reader and the playback session again.
            log::warn("mxl_flow_recreated_format_changed", {{"channel_index", _cfg.index}, {"channel_label", _cfg.label}});
            _reopen.clear();
            _resetRequested.store(true);
            return;
        }

        try
        {
            auto const lock = lockCallbacks();
            if (newVideo)
            {
                _videoReader = std::move(newVideo);
                _videoFlowInvalid = false;
                if (_sync)
                {
                    _sync->addReader(_videoReader->handle());
                }
            }
            for (auto& [slot, reader] : newAudio)
            {
                auto& af = _audioFlows[slot];
                af.reader = std::move(reader);
                af.flowInvalid = false;
                af.stalled = false;
                if (_sync)
                {
                    _sync->addReader(af.reader->handle());
                }
            }
        }
        catch (std::exception const& e)
        {
            log::warn("mxl_flow_reopen_failed", {{"channel_index", _cfg.index}, {"channel_label", _cfg.label}, {"details", e.what()}});
            _reopen.clear();
            _resetRequested.store(true);
            return;
        }

        if (!error.empty())
        {
            // The flow is gone or not re-created yet: try again shortly.
            if (_reopen.failures() == 0)
            {
                log::warn("mxl_flow_reopen_failed",
                    {
                        {"channel_index", _cfg.index},
                        {"channel_label", _cfg.label},
                        {"retry_in_ms", ReopenSchedule::retryDelayNs(0) / 1'000'000ULL},
                        {"details", error},
                    });
            }
            _reopen.openFailed(now);
            if (!_reopenDegraded && _reopen.degraded(now))
            {
                _reopenDegraded = true;
                updateRunningState();
            }
            return;
        }

        log::info("mxl_flow_reopened",
            {
                {"channel_index", _cfg.index},
                {"channel_label", _cfg.label},
                {"attempts", _reopen.failures() + 1},
                {"after_ms", _reopen.pendingForNs(steadyNowNs()) / 1'000'000ULL},
            });
        _reopen.clear();
        if (_reopenDegraded)
        {
            _reopenDegraded = false;
            updateRunningState();
        }
    }

    void OutputChannel::updateRunningState()
    {
        if (!_streamingUp.load())
        {
            return;
        }
        setState(_supervisorWatch.found() || _reopenDegraded || _stallDegraded || _lateDegraded ? State::Degraded : State::Healthy);
    }

    void OutputChannel::setVideoStalled(bool stalled)
    {
        if (_videoStalled == stalled || !_videoReader)
        {
            return;
        }
        _videoStalled = stalled;
        _sourceTrouble.store(true);
        _videoStallHead = stalled ? _videoReader->headIndex() : 0;
        if (_sync)
        {
            try
            {
                if (stalled)
                {
                    _sync->removeReader(_videoReader->handle());
                }
                else
                {
                    _sync->addReader(_videoReader->handle());
                }
            }
            catch (std::exception const& e)
            {
                log::warn("sync_group_add_failed", {{"channel_index", _cfg.index}, {"essence", "video"}, {"details", e.what()}});
            }
        }
        if (stalled)
        {
            _stallsVideo->inc();
        }
        updateStallClock();
    }

    void OutputChannel::setAudioStalled(std::size_t slot, bool stalled)
    {
        auto const& reader = _audioFlows[slot].reader;
        if (!reader || _audioFlows[slot].stalled == stalled)
        {
            return;
        }
        // Slots that read the same flow share one MXL reader (and one group
        // entry): they stall and resume together.
        auto const handle = reader->handle();
        auto const head = stalled ? reader->headIndex() : 0;
        if (stalled && _audioFlows[slot].behind != 0 && !_audioFlows[slot].behindLogged)
        {
            setAudioBehind(slot, 0); // it was not late, it was about to stop
        }
        for (auto& af : _audioFlows)
        {
            if (af.reader && !af.flowInvalid && af.reader->handle() == handle)
            {
                af.stalled = stalled;
                _sourceTrouble.store(true);
                af.stallHead = head;
                af.windowStartNs = 0; // what was measured around the stop does not count
                af.resumeNs = stalled ? 0 : steadyNowNs();
            }
        }
        if (_audioFlows[slot].behind == 0) // one that plays late is not in the group
        {
            setAudioInGroup(handle, !stalled);
        }
        if (stalled)
        {
            _stallsAudio->inc();
        }
        updateStallClock();
    }

    void OutputChannel::setAudioInGroup(mxlFlowReader reader, bool in)
    {
        if (!_sync)
        {
            return;
        }
        try
        {
            if (in)
            {
                _sync->addReader(reader);
            }
            else
            {
                _sync->removeReader(reader);
            }
        }
        catch (std::exception const& e)
        {
            log::warn("sync_group_add_failed", {{"channel_index", _cfg.index}, {"essence", "audio"}, {"details", e.what()}});
        }
    }

    void OutputChannel::markStalledAudio()
    {
        // Video decides on its own grain read. An audio flow that wrote
        // nothing for two frame periods stopped, even when it still has the
        // sample at this frame's time (the audio read trails the video):
        // out of the group, or every later wait would block on it, and read
        // without waiting, or its own read would hold the callbacks. A live
        // flow taken for stalled loses nothing: a read without waiting still
        // gets the samples that are there, and the next write ends the stall.
        auto const now = steadyNowNs();
        for (std::size_t slot = 0; slot < _audioFlows.size(); ++slot)
        {
            auto& af = _audioFlows[slot];
            if (af.reader && !af.flowInvalid && !af.stalled)
            {
                noteAudio(af, now);
                if (audioStopped(af, now))
                {
                    setAudioStalled(slot, true);
                }
            }
        }
    }

    void OutputChannel::updateStallClock()
    {
        bool any = _videoStalled;
        for (auto const& af : _audioFlows)
        {
            any = any || (af.stalled && af.reader && !af.flowInvalid);
        }
        auto const since = _stallSinceNs.load();
        if (any && since == 0)
        {
            _stallRepeatsAtStart.store(static_cast<std::uint64_t>(_repeatedSourceStall->value()));
            _stallSinceNs.store(steadyNowNs());
        }
        else if (!any && since != 0)
        {
            _lastStallNs.store(steadyNowNs() - since);
            _endedStallRepeats.fetch_add(static_cast<std::uint64_t>(_repeatedSourceStall->value()) - _stallRepeatsAtStart.load());
            _stallsEnded.fetch_add(1);
            _stallSinceNs.store(0);
        }
    }

    void OutputChannel::superviseStalls()
    {
        auto const since = _stallSinceNs.load();
        auto const now = steadyNowNs();
        auto const due = [now](std::uint64_t last) {
            return last == 0 || now - last >= kEventLogIntervalNs;
        };

        // Every stall is logged: one that lasts 200 ms when it starts, all
        // of them when they end (at most one line a second, summed up).
        if (since != 0 && !_stallLogged && now - since >= kStallLogNs)
        {
            log::warn("source_stall",
                {
                    {"channel_index", _cfg.index},
                    {"channel_label", _cfg.label},
                    {"details", "an MXL flow gets no new grains or samples: video repeats the last frame, stalled audio is silent"},
                });
            _stallLogged = true;
        }
        auto const ended = _stallsEnded.load();
        if (ended != _stallsEndedLogged && (_stallLogged || due(_stallEndLogNs)))
        {
            auto const repeats = _endedStallRepeats.load();
            log::info("source_stall_ended",
                {
                    {"channel_index", _cfg.index},
                    {"channel_label", _cfg.label},
                    {"stalls", ended - _stallsEndedLogged},
                    {"duration_ms", _lastStallNs.load() / 1'000'000ULL}, // the last one
                    {"frames_repeated", repeats - _endedStallRepeatsLogged},
                });
            _stallsEndedLogged = ended;
            _endedStallRepeatsLogged = repeats;
            _stallEndLogNs = now;
            _stallLogged = false;
        }
        bool const degraded = since != 0 && now - since >= kStallDegradedNs;
        if (degraded != _stallDegraded)
        {
            _stallDegraded = degraded;
            updateRunningState();
        }

        // A run of late grains (late repeats less than 1 s apart): logged
        // when it has kLateRunLog repeats and when it ends, with the frames
        // repeated (each one slipped the read position by a grain). One that
        // lasts 1 s marks the channel degraded.
        auto const runId = _lateRunId.load();
        auto const runCount = _lateRunCount.load();
        auto const lastLate = _lateLastNs.load();
        if (runId != _lateRunStartLogged && runCount >= kLateRunLog)
        {
            log::warn("source_late",
                {
                    {"channel_index", _cfg.index},
                    {"channel_label", _cfg.label},
                    {"late_frames", runCount},
                    {"action", "slip: each late frame is repeated and the same grain read again next frame"},
                });
            _lateRunStartLogged = runId;
        }
        bool const runOver = lastLate != 0 && now > lastLate && now - lastLate >= kLateRunGapNs;
        if (_lateRunStartLogged != _lateRunEndLogged && (runId != _lateRunStartLogged || runOver))
        {
            auto const total = runId == _lateRunStartLogged ? runCount : _prevLateRunCount.load();
            log::info("source_late_ended",
                {
                    {"channel_index", _cfg.index},
                    {"channel_label", _cfg.label},
                    {"frames_repeated", total},
                    {"read_position_slipped_grains", total},
                });
            _lateRunEndLogged = _lateRunStartLogged;
        }
        // Degraded only while no grain came in time for 1 s: a jittery source
        // late now and then stays healthy (and in /readyz).
        auto const lateSince = _lateSinceNs.load();
        bool const late = lateSince != 0 && now > lateSince && now - lateSince >= kLateDegradedNs;
        if (late != _lateDegraded)
        {
            _lateDegraded = late;
            updateRunningState();
        }

        // Catch-ups, read errors and frames the card lost: summed up, at most
        // one line a second each.
        auto const catchUps = _catchUps.load();
        if (catchUps != _catchUpsLogged && due(_catchUpLogNs))
        {
            auto const grains = _catchUpGrains.load();
            log::info("read_position_caught_up",
                {
                    {"channel_index", _cfg.index},
                    {"channel_label", _cfg.label},
                    {"catch_ups", catchUps - _catchUpsLogged},
                    {"skipped_grains", grains - _catchUpGrainsLogged},
                    {"reason", _lastCatchUpOutOfRing.load() ? "source_jumped_ahead" : "behind_the_source"},
                });
            _catchUpsLogged = catchUps;
            _catchUpGrainsLogged = grains;
            _catchUpLogNs = now;
        }
        auto const invalid = _invalidGrains.load();
        if (invalid != _invalidGrainsLogged && due(_invalidLogNs))
        {
            log::info("source_invalid_grain",
                {
                    {"channel_index", _cfg.index},
                    {"channel_label", _cfg.label},
                    {"frames_repeated", invalid - _invalidGrainsLogged},
                    {"details", "the source marked grains invalid (no picture for them, e.g. a gap after a freeze): the last frame is repeated"},
                });
            _invalidGrainsLogged = invalid;
            _invalidLogNs = now;
        }
        auto const readErrors = _readErrors.load();
        if (readErrors != _readErrorsLogged && due(_readErrorLogNs))
        {
            auto const last = _lastReadError.load();
            log::warn("grain_read_error",
                {
                    {"channel_index", _cfg.index},
                    {"channel_label", _cfg.label},
                    {"frames_repeated", readErrors - _readErrorsLogged},
                    {"last", readErrorText(last)},
                });
            _readErrorsLogged = readErrors;
            _readErrorLogNs = now;
        }
        auto const late2 = _cardLate.load();
        auto const dropped = _cardDropped.load();
        auto const notScheduled = _notScheduled.load();
        if ((late2 != _cardLateLogged || dropped != _cardDroppedLogged || notScheduled != _notScheduledLogged) && due(_cardLogNs))
        {
            log::warn("output_frames_lost",
                {
                    {"channel_index", _cfg.index},
                    {"channel_label", _cfg.label},
                    {"displayed_late", late2 - _cardLateLogged},
                    {"dropped_by_card", dropped - _cardDroppedLogged},
                    {"not_scheduled", notScheduled - _notScheduledLogged},
                    {"details", "output-side: the card showed frames late or dropped them, or a frame could not be scheduled"},
                });
            _cardLateLogged = late2;
            _cardDroppedLogged = dropped;
            _notScheduledLogged = notScheduled;
            _cardLogNs = now;
        }
    }

    std::int64_t OutputChannel::resumeAt(std::uint64_t grainIndex, std::uint64_t head, mxlbridge::VideoReader::Grain& grain, mxlStatus& status)
    {
        auto const offset = static_cast<std::uint64_t>(_readOffset);
        if (head < offset || head - offset <= grainIndex)
        {
            return 0;
        }
        auto const target = head - offset;
        mxlbridge::VideoReader::Grain newest;
        auto const read = _videoReader->getGrain(target, 0, newest);
        if (read != MXL_STATUS_OK || newest.payload == nullptr || (newest.info.flags & MXL_GRAIN_FLAG_INVALID) != 0)
        {
            return 0; // keep the read position; the next frame reads on
        }
        grain = newest;
        _lateSinceNs.store(0);
        status = read;
        auto const skip = target - grainIndex;
        _catchUpGrains.fetch_add(skip);
        _lastCatchUpOutOfRing.store(true);
        _catchUps.fetch_add(1);
        return static_cast<std::int64_t>(skip);
    }

    void OutputChannel::noteLate(std::uint64_t nowNs)
    {
        auto const last = _lateLastNs.load();
        if (last == 0 || nowNs - last > kLateRunGapNs)
        {
            _prevLateRunCount.store(_lateRunCount.load());
            _lateRunCount.store(0);
            _lateRunStartNs.store(nowNs);
            _lateRunId.fetch_add(1);
        }
        _lateRunCount.fetch_add(1);
        _lateLastNs.store(nowNs);
    }

    void OutputChannel::capReadOffset(std::uint64_t preroll)
    {
        // The read position at start is preroll + offset grains behind the
        // newest grain. MXL keeps grainCount - 2 grains readable for video
        // (PosixDiscreteFlowReader minIndex) and bufferLength / 2 samples for
        // audio; one grain / one frame of samples stays spare.
        auto const requested = static_cast<std::int64_t>(_cfg.readOffsetGrains);
        std::int64_t readable = 0;
        std::uint32_t grainCount = 0;
        std::uint32_t bufferLength = 0;
        if (_videoReader)
        {
            grainCount = _videoReader->grainCount();
            readable = static_cast<std::int64_t>(grainCount) - 3;
        }
        for (auto const& af : _audioFlows)
        {
            if (af.reader && _maxSamplesPerFrame > 0)
            {
                auto const length = af.reader->bufferLength();
                bufferLength = bufferLength == 0 ? length : std::min(bufferLength, length);
                auto const frames = static_cast<std::int64_t>(length / 2 / _maxSamplesPerFrame);
                readable = std::min(readable, frames - 1);
            }
        }
        auto const cap = std::min(requested, readable - static_cast<std::int64_t>(preroll));
        _readOffset = static_cast<int>(std::max<std::int64_t>(cap, 0));
        // Audio later than its picture holds the read position back, one
        // grain more than the audio's own lag.
        _audioMaxLag = static_cast<std::uint64_t>(std::max<std::int64_t>(readable - 1, 0));
        _status.readOffsetGrains.store(_readOffset);
        _readOffsetGauge->set(static_cast<double>(_readOffset));
        log::info("read_offset_applied",
            {
                {"channel_index", _cfg.index},
                {"channel_label", _cfg.label},
                {"requested", _cfg.readOffsetGrains},
                {"effective", _readOffset},
            });
        if (_readOffset != _cfg.readOffsetGrains)
        {
            log::warn("read_offset_capped",
                {
                    {"channel_index", _cfg.index},
                    {"channel_label", _cfg.label},
                    {"requested", _cfg.readOffsetGrains},
                    {"effective", _readOffset},
                    {"preroll_grains", _cfg.outputPrerollGrains},
                    {"video_grain_count", grainCount},
                    {"audio_buffer_length", bufferLength},
                    {"details", "CHx_READ_OFFSET_GRAINS + CHx_OUTPUT_PREROLL_GRAINS must stay inside the flows' history"},
                });
        }
    }

    void OutputChannel::noteHead(std::uint64_t head, std::uint64_t nowNs, std::uint64_t& lastHead, std::uint64_t& changedNs)
    {
        if (head != lastHead || changedNs == 0)
        {
            lastHead = head;
            changedNs = nowNs;
        }
    }

    std::int64_t OutputChannel::catchUp(std::uint64_t grainIndex, std::uint64_t head, bool now)
    {
        // Normally the newest grain is at most one ahead of the read position
        // plus the read offset. Much further behind for a sustained time (the
        // card ran slower than the source, or the source's latency shrank
        // after slips): skip ahead so the output does not lag ever more or
        // fall out of the ring. A short burst of completions after an
        // output-side delay also reads behind the head for a few frames: it
        // must not skip real grains, hence the time. Out of the ring
        // (`now`) it skips at once. The preroll reads further back on
        // purpose.
        if (!_playing.load())
        {
            return 0;
        }
        auto const offset = static_cast<std::uint64_t>(_readOffset);
        if (head <= grainIndex + offset + kCatchUpGrains)
        {
            _behindSinceNs = 0;
            return 0;
        }
        auto const t = steadyNowNs();
        if (_behindSinceNs == 0)
        {
            _behindSinceNs = t;
        }
        if (!now && t - _behindSinceNs < kCatchUpAfterNs)
        {
            return 0;
        }
        _behindSinceNs = 0;
        auto const skip = head - grainIndex - offset - 1;
        _catchUpGrains.fetch_add(skip);
        _lastCatchUpOutOfRing.store(now);
        _catchUps.fetch_add(1);
        return static_cast<std::int64_t>(skip);
    }

    void OutputChannel::housekeeping()
    {
        bool const known = _supervisorWatch.found();
        if (_supervisorWatch.hangs())
        {
            if (!known)
            {
                log::error("channel_supervisor_hangs",
                    {
                        {"channel_index", _cfg.index},
                        {"channel_label", _cfg.label},
                        {"details", "a call, for example of the driver, does not return: no start, format change or switch until it does"},
                    });
                setState(State::Degraded);
            }
            return;
        }
        if (!_streamingUp.load() || !_playback)
        {
            return;
        }
        _bufferedVideoGauge->set(static_cast<double>(_playback->bufferedVideoFrames()));
        auto const audioBuffered = _playback->bufferedAudioFrames();
        _bufferedAudioGauge->set(static_cast<double>(audioBuffered));
        _status.bufferedVideoFrames.store(_playback->bufferedVideoFrames());
        _status.bufferedAudioFrames.store(audioBuffered);
        _status.signalLocked.store(_playback->referenceLocked());
        checkAudioTest();

        // The supervisor swaps the video reader when its flow is re-created.
        std::uint64_t head = 0;
        {
            auto const lock = lockCallbacks();
            if (!_videoReader || _videoFlowInvalid)
            {
                return;
            }
            head = _videoReader->headIndex();
        }
        std::uint64_t next = 0;
        {
            std::lock_guard const lock{_scheduleMutex};
            next = _nextGrainIndex;
        }
        _readerLagGauge->set(head > next ? static_cast<double>(head - next) : 0.0);
    }
}
