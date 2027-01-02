// SPDX-License-Identifier: MIT
#include "input_channel.hpp"

#include <algorithm>
#include <chrono>
#include <stdexcept>

#include <mxl/time.h>

#include "mxlbridge/domainscan.hpp"
#include "util/audioconv.hpp"
#include "util/interlace.hpp"
#include "util/logging.hpp"
#include "util/threading.hpp"
#include "util/v210.hpp"

namespace mxldl::channel
{
    namespace
    {
        // §3.7: 500 ms → 1 s → 2 s → 5 s → 10 s, then constant 10 s.
        constexpr std::uint64_t kBackoffMs[] = {500, 1000, 2000, 5000, 10000};

        std::uint64_t backoffForAttempt(std::size_t attempt)
        {
            constexpr std::size_t n = sizeof(kBackoffMs) / sizeof(kBackoffMs[0]);
            return kBackoffMs[attempt < n ? attempt : n - 1];
        }

        // 100 ms, in samples: audio that is further from its picture moves at
        // once, and without silence for the gap.
        constexpr std::uint64_t kMaxAudioGap = 4800;

        // §3.8: grace period so readers can consume the last valid grain.
        constexpr auto kFormatChangeGrace = std::chrono::seconds(5);

        config::VideoMode autoStartMode()
        {
            // Auto-detect channels start with a common HD mode; the card
            // reports the real signal via VideoInputFormatChanged.
            return *config::lookupVideoMode("HD1080p50");
        }
    }

    InputChannel::InputChannel(config::Config const& globalCfg, config::ChannelConfig const& chCfg, dl::ISubDevice& subDevice,
        mxlbridge::Domain& domain, ops::Registry& metrics, std::string cardIdLabel)
        : _globalCfg(globalCfg)
        , _cfg(chCfg)
        , _subDevice(subDevice)
        , _domain(domain)
        , _cardIdLabel(std::move(cardIdLabel))
        , _callbackHeartbeat("capture callback of channel " + std::to_string(chCfg.index))
    {
        _useHardwareTimestamps.store(globalCfg.timestampSource == config::TimestampSourceCfg::Hardware);
        _status.setActiveVideoFlowId(_cfg.videoFlowId.toString());

        ops::Labels const labels = {
            {"card_id", _cardIdLabel},
            {"channel_index", std::to_string(_cfg.index)},
            {"channel_label", _cfg.label},
            {"direction", "input"},
            {"subdevice_index", std::to_string(_cfg.subdeviceIndex)},
        };
        _framesTotal = &metrics.counter("mxl_decklink_frames_total", "Frames processed", labels);
        _framesDropped = &metrics.counter("mxl_decklink_frames_dropped_total", "Frames dropped", labels);
        _signalLostTotal = &metrics.counter("mxl_decklink_signal_lost_total", "Signal loss events", labels);
        _audioOnlyTotal = &metrics.counter("mxl_decklink_input_audio_without_picture_total",
            "Audio packets the card delivered without a picture (no signal loss)", labels);
        _formatChangesTotal = &metrics.counter("mxl_decklink_format_changes_total", "Input format changes", labels);
        _reconnectTotal = &metrics.counter("mxl_decklink_reconnect_total", "Channel reconnect attempts", labels);
        _grainsCommitted = &metrics.counter("mxl_decklink_grains_committed_total", "MXL grains committed", labels);
        _grainsWrittenBytes = &metrics.counter("mxl_decklink_grains_written_bytes_total", "Bytes written into MXL grains", labels);
        _stateGauge = &metrics.gauge("mxl_decklink_channel_state", "Channel state (0=init 1=healthy 2=degraded 3=failed)", labels);
        _realtimeActive = &metrics.gauge("mxl_decklink_realtime_active", "The channel's supervisor thread runs with real-time scheduling (0/1)", labels);
        _signalLockGauge = &metrics.gauge("mxl_decklink_signal_lock", "Input signal lock (0/1)", labels);
        _hwClockDrift = &metrics.gauge("mxl_decklink_hw_clock_drift_ppm",
            "How much faster CLOCK_TAI runs than the card's reference clock, over the last minute (0 = not measured yet, or host timestamps)", labels);
        _headIndexGauge = &metrics.gauge("mxl_decklink_ringbuffer_head_index", "Last committed grain index", labels);
        _flowWriterActive = &metrics.gauge("mxl_decklink_flow_writer_active", "Flow writer active (0/1)", labels);
        _commitLatency = &metrics.histogram("mxl_decklink_grain_commit_latency_seconds", "Grain open→commit latency", ops::Registry::latencyBuckets(),
            labels);
        _callbackDuration =
            &metrics.histogram("mxl_decklink_callback_duration_seconds", "DeckLink callback duration", ops::Registry::latencyBuckets(), labels);

        auto const slips = [&](std::string const& kind) {
            auto slipLabels = labels;
            slipLabels.emplace_back("kind", kind);
            return &metrics.counter("mxl_decklink_input_frame_slips_total",
                "Times the frame count moved against the host clock: a frame dropped or grains skipped", slipLabels);
        };
        _slipsDropped = slips("dropped");
        _slipsSkipped = slips("skipped");
        auto const senderGauge = [&](std::string const& sender) {
            auto senderLabels = labels;
            senderLabels.emplace_back("sender", sender);
            return &metrics.gauge("mxl_decklink_sender_enabled", "The MXL sender is on (IS-05 master_enable, 0/1)", senderLabels);
        };
        _videoSenderEnabled = senderGauge("video");
        for (std::size_t i = 0; _cfg.audioEnable && i < _cfg.audioFlows.size(); ++i)
        {
            _audioSenderEnabled.push_back(senderGauge("audio" + std::to_string(_cfg.audioFlows[i].index)));
        }
        if (_cfg.ancEnable)
        {
            _ancSenderEnabled = senderGauge("anc");
        }
        setSenders(_cfg);
    }

    InputChannel::~InputChannel()
    {
        stop();
    }

    void InputChannel::setState(State s)
    {
        auto const prev = _status.state.exchange(s);
        _stateGauge->set(static_cast<double>(static_cast<int>(s)));
        if (prev != s)
        {
            log::info("channel_state_changed",
                {
                    {"channel_index", _cfg.index},
                    {"channel_label", _cfg.label},
                    {"direction", "input"},
                    {"from", stateName(prev)},
                    {"to", stateName(s)},
                });
        }
    }

    void InputChannel::start()
    {
        _running.store(true);
        _supervisor = std::thread([this] {
            util::setThreadName("in-ch" + std::to_string(_cfg.index));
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

    void InputChannel::stop()
    {
        _running.store(false);
        if (_supervisor.joinable())
        {
            _supervisor.join();
        }
        tearDownStreaming();
    }

    void InputChannel::supervisorLoop()
    {
        std::size_t attempt = 0;
        while (_running.load())
        {
            if (_supervisorWatch.moved())
            {
                log::info("channel_supervisor_goes_on", {{"channel_index", _cfg.index}, {"channel_label", _cfg.label}});
            }
            if (!_streamingUp.load())
            {
                if (attempt > 0)
                {
                    _reconnectTotal->inc();
                    _status.reconnects.fetch_add(1);
                }
                if (bringUp())
                {
                    attempt = 0;
                }
                else
                {
                    setState(State::Failed);
                    auto const waitMs = backoffForAttempt(attempt++);
                    log::warn("channel_bringup_failed",
                        {
                            {"channel_index", _cfg.index},
                            {"channel_label", _cfg.label},
                            {"retry_in_ms", waitMs},
                        });
                    for (std::uint64_t waited = 0; waited < waitMs && _running.load(); waited += 50)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    }
                    continue;
                }
            }

            // Pending auto-detect format change (§3.8) — executed here so the
            // SDK callback stays non-blocking.
            bool havePending = false;
            {
                std::lock_guard const lock{_formatChangeMutex};
                havePending = _pendingFormatChange.has_value();
            }
            if (havePending)
            {
                performFormatChange();
            }
            if (_streamingUp.load())
            {
                followSenders();
            }

            // §3.6: reset cycle after prolonged signal loss.
            auto const lossSince = _signalLossSinceTai.load();
            if (lossSince != 0)
            {
                auto const now = util::taiNowNs();
                if (now - lossSince > static_cast<std::uint64_t>(_globalCfg.signalLossTimeoutS) * 1'000'000'000ULL)
                {
                    log::warn("signal_loss_stream_reset",
                        {
                            {"channel_index", _cfg.index},
                            {"channel_label", _cfg.label},
                            {"timeout_s", _globalCfg.signalLossTimeoutS},
                        });
                    _capture->resetStreams();
                    _signalLossSinceTai.store(util::taiNowNs());
                }
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    bool InputChannel::bringUp()
    {
        setState(State::Init);
        try
        {
            _currentMode = _cfg.isAutoMode() ? autoStartMode() : *_cfg.videoMode;
            _status.setActiveModeName(_currentMode.name);

            // §3.10 step 5: verify the mode (explicit modes only; §3.2).
            if (!_cfg.isAutoMode() && !_subDevice.supportsMode(_currentMode, config::Direction::Input))
            {
                log::error("video_mode_not_supported",
                    {
                        {"channel_index", _cfg.index},
                        {"video_mode", _currentMode.name},
                    });
                return false;
            }

            // §3.10 step 6: MXL writers before DeckLink enable.
            std::vector<util::Uuid> audioIds;
            audioIds.reserve(_cfg.audioFlows.size());
            for (auto const& af : _cfg.audioFlows)
            {
                audioIds.push_back(af.flowId);
            }
            createWriters(_currentMode, _cfg.videoFlowId, audioIds, _cfg.ancFlowId);

            // §3.10 steps 7–9.
            _capture = _subDevice.openCapture();
            if (!_capture)
            {
                log::error("open_capture_failed", {{"channel_index", _cfg.index}});
                destroyWriters();
                return false;
            }

            dl::ICaptureSession::Params params;
            params.mode = _currentMode;
            params.enableFormatDetection = _cfg.isAutoMode();
            params.pixelFormat = _cfg.pixelFormat;
            params.audioEnable = _cfg.audioEnable;
            params.audioChannelCount = _cfg.audioChannelCount;
            params.audioSampleType = _cfg.audioSampleType;
            params.collectAncPackets = _cfg.ancEnable;

            dl::CaptureCallbacks callbacks;
            callbacks.onFrame = [this](dl::VideoFrameView const& v, dl::AudioPacketView const* a) {
                handleFrame(v, a);
            };
            callbacks.onFormatChanged = [this](dl::FormatChange const& fc) {
                handleFormatChange(fc);
            };

            if (auto const err = _capture->enable(params, std::move(callbacks)))
            {
                log::error("capture_enable_failed", {{"channel_index", _cfg.index}, {"details", *err}});
                _capture.reset();
                destroyWriters();
                return false;
            }

            // §3.5: initial hardware-clock calibration.
            if (_useHardwareTimestamps.load())
            {
                if (auto const hwNow = _capture->hardwareClockNowNs())
                {
                    _hwCalibrator.calibrate(*hwNow, util::taiNowNs(), _cfg.index);
                }
                else
                {
                    log::warn("hardware_timestamp_unavailable",
                        {
                            {"channel_index", _cfg.index},
                            {"details", "falling back to host CLOCK_TAI timestamps"},
                        });
                    _useHardwareTimestamps.store(false);
                }
            }

            _timelineValid.store(false);
            if (auto const err = _capture->start())
            {
                log::error("capture_start_failed", {{"channel_index", _cfg.index}, {"details", *err}});
                _capture->disable();
                _capture.reset();
                destroyWriters();
                return false;
            }

            _streamingUp.store(true);
            _status.flowsReady.store(true);
            setState(State::Healthy);
            log::info("input_channel_started",
                {
                    {"channel_index", _cfg.index},
                    {"channel_label", _cfg.label},
                    {"video_mode", _currentMode.name},
                    {"flow_id", _status.activeVideoFlowId()},
                });
            return true;
        }
        catch (std::exception const& e)
        {
            log::error("input_channel_bringup_exception", {{"channel_index", _cfg.index}, {"details", e.what()}});
            _capture.reset();
            destroyWriters();
            return false;
        }
    }

    void InputChannel::tearDownStreaming()
    {
        _streamingUp.store(false);
        if (_capture)
        {
            _capture->stop();
            _capture->disable();
            _capture.reset();
        }
        destroyWriters();
    }

    void InputChannel::createWriters(config::VideoMode const& mode, util::Uuid const& videoId, std::vector<util::Uuid> const& audioIds,
        std::optional<util::Uuid> const& ancId)
    {
        _currentMode = mode;
        _videoFlowId = videoId;
        _ancFlowId = ancId;
        std::vector<AudioFlowWriter> audioFlows;
        for (std::size_t i = 0; _cfg.audioEnable && i < _cfg.audioFlows.size(); ++i)
        {
            audioFlows.push_back({_cfg.audioFlows[i], audioIds[i], nullptr});
        }
        {
            auto const lock = lockWriters();
            _audioFlows.swap(audioFlows);
        }
        if (auto const err = syncWriters())
        {
            throw std::runtime_error(*err);
        }
        _writersValid.store(true);
    }

    void InputChannel::prepareFlow(util::Uuid const& id) const
    {
        mxlbridge::prepareOwnFlow({_globalCfg.domainPath,
                                      _globalCfg.outputDomainId.empty() ? std::nullopt : std::optional<std::string>(_globalCfg.outputDomainId),
                                      _globalCfg.historyDurationNs},
            id.toString());
    }

    std::unique_ptr<mxlbridge::VideoWriter> InputChannel::openVideoWriter() const
    {
        prepareFlow(_videoFlowId);
        auto const& mode = _currentMode;
        mxlbridge::VideoFlowParams vp;
        vp.id = _videoFlowId;
        vp.label = _cfg.videoFlowLabel.empty() ? _cardIdLabel + "-ch" + std::to_string(_cfg.index) + "-video" : _cfg.videoFlowLabel;
        vp.description = "mxl-decklink input channel " + std::to_string(_cfg.index) + " video";
        vp.groupHint = _cfg.groupHint + ":Video";
        vp.sourceId = _cfg.sourceId;
        vp.deviceId = _cfg.deviceId;
        vp.width = mode.width;
        vp.height = mode.height;
        vp.rateNumerator = mode.rateNumerator;
        vp.rateDenominator = mode.rateDenominator;
        vp.interlaced = mode.interlaced;
        vp.bottomFieldFirst = mode.bottomFieldFirst;
        vp.withAlpha = _cfg.pixelFormat == config::PixelFormat::YUVA10;
        auto writer = std::make_unique<mxlbridge::VideoWriter>(_domain, vp, _cfg.commitBatchHintVideo);

        // §4.2 deviation note (IMPLEMENTATION_PLAN.md §3): the actual ring
        // depth is governed by the domain history duration.
        if (static_cast<int>(writer->actualGrainCount()) != _cfg.effectiveGrainCount())
        {
            log::warn("grain_count_differs",
                {
                    {"channel_index", _cfg.index},
                    {"requested", _cfg.effectiveGrainCount()},
                    {"actual", writer->actualGrainCount()},
                    {"details", "ring depth is set by the domain history duration (options.json)"},
                });
        }
        return writer;
    }

    std::unique_ptr<mxlbridge::AudioWriter> InputChannel::openAudioWriter(AudioFlowWriter const& flow) const
    {
        prepareFlow(flow.flowId);
        auto const& afCfg = flow.cfg;
        mxlbridge::AudioFlowParams ap;
        ap.id = flow.flowId;
        ap.label = afCfg.label.empty() ? _cardIdLabel + "-ch" + std::to_string(_cfg.index) + "-audio" + std::to_string(afCfg.index + 1) : afCfg.label;
        ap.description = "mxl-decklink input channel " + std::to_string(_cfg.index) + " audio flow " + std::to_string(afCfg.index);
        ap.groupHint = _cfg.groupHint + ":" + config::audioRole(_cfg, afCfg.index);
        ap.sourceId = _cfg.sourceId;
        ap.deviceId = _cfg.deviceId;
        ap.channelCount = static_cast<std::uint32_t>(afCfg.channelCount);
        // One DeckLink packet, a frame's worth of samples, is one commit.
        return std::make_unique<mxlbridge::AudioWriter>(_domain, ap,
            std::max(_cfg.commitBatchHintAudio,
                static_cast<int>(util::maxAudioSamplesPerFrame({_currentMode.rateNumerator, _currentMode.rateDenominator}))));
    }

    std::unique_ptr<mxlbridge::AncWriter> InputChannel::openAncWriter() const
    {
        prepareFlow(*_ancFlowId);
        auto const& mode = _currentMode;
        mxlbridge::AncFlowParams np;
        np.id = *_ancFlowId;
        np.label = _cardIdLabel + "-ch" + std::to_string(_cfg.index) + "-anc";
        np.description = "mxl-decklink input channel " + std::to_string(_cfg.index) + " ancillary data";
        np.groupHint = _cfg.groupHint + ":ANC";
        np.sourceId = _cfg.sourceId;
        np.deviceId = _cfg.deviceId;
        // Interlaced: one ANC grain per field, at the field rate (shared
        // convention, util/interlace.hpp).
        np.rateNumerator = mode.interlaced ? 2 * mode.rateNumerator : mode.rateNumerator;
        np.rateDenominator = mode.rateDenominator;
        return std::make_unique<mxlbridge::AncWriter>(_domain, np);
    }

    std::optional<std::string> InputChannel::syncWriters()
    {
        Senders wanted;
        {
            std::lock_guard const lock{_sendersMutex};
            wanted = _senders;
            _sendersChanged = false;
        }
        std::optional<std::string> error;
        bool any = false;
        auto const follow = [&](auto& writer, bool on, auto const& open) {
            if (on != static_cast<bool>(writer))
            {
                try
                {
                    auto other = on ? open() : nullptr;
                    auto const lock = lockWriters();
                    writer.swap(other);
                    // `other`, the former writer, is released after the lock.
                }
                catch (std::exception const& e)
                {
                    error = e.what();
                }
            }
            any = any || writer;
        };
        follow(_videoWriter, wanted.video && !_videoFlowId.isNil(), [this] { return openVideoWriter(); });
        for (std::size_t i = 0; i < _audioFlows.size(); ++i)
        {
            auto& flow = _audioFlows[i];
            follow(flow.writer, wanted.audio[i] && !flow.flowId.isNil(), [&] { return openAudioWriter(flow); });
        }
        follow(_ancWriter, _cfg.ancEnable && wanted.anc && _ancFlowId && !_ancFlowId->isNil(), [this] { return openAncWriter(); });
        _flowWriterActive->set(any ? 1 : 0);
        return error;
    }

    void InputChannel::setSenders(config::ChannelConfig const& cfg)
    {
        std::lock_guard const lock{_sendersMutex};
        _senders.video = cfg.videoMxlActive;
        _senders.anc = cfg.ancMxlActive;
        _senders.audio.clear();
        for (auto const& af : cfg.audioFlows)
        {
            _senders.audio.push_back(af.mxlActive);
        }
        _sendersChanged = true;
        _videoSenderEnabled->set(_senders.video ? 1 : 0);
        for (std::size_t i = 0; i < _audioSenderEnabled.size(); ++i)
        {
            _audioSenderEnabled[i]->set(_senders.audio[i] ? 1 : 0);
        }
        if (_ancSenderEnabled != nullptr)
        {
            _ancSenderEnabled->set(_senders.anc ? 1 : 0);
        }
    }

    void InputChannel::followSenders()
    {
        bool const retry = _writerRetryAt != std::chrono::steady_clock::time_point{};
        {
            std::lock_guard const lock{_sendersMutex};
            if (!_sendersChanged && (!retry || std::chrono::steady_clock::now() < _writerRetryAt))
            {
                return;
            }
        }
        auto const err = syncWriters();
        if (err && !retry)
        {
            log::error("mxl_sender_open_failed", {{"channel_index", _cfg.index}, {"channel_label", _cfg.label}, {"details", *err + "; tried again every second"}});
        }
        _writerRetryAt = err ? std::chrono::steady_clock::now() + std::chrono::seconds(1) : std::chrono::steady_clock::time_point{};
    }

    void InputChannel::destroyWriters()
    {
        _writersValid.store(false);
        std::unique_ptr<mxlbridge::VideoWriter> video;
        std::vector<AudioFlowWriter> audio;
        std::unique_ptr<mxlbridge::AncWriter> anc;
        {
            auto const lock = lockWriters();
            video.swap(_videoWriter);
            audio.swap(_audioFlows);
            anc.swap(_ancWriter);
        }
        _writerRetryAt = {};
        _flowWriterActive->set(0);
    }

    std::uint64_t InputChannel::frameTimestampTai(dl::VideoFrameView const& video)
    {
        if (_useHardwareTimestamps.load() && video.hasHardwareTimestamp && _hwCalibrator.isCalibrated())
        {
            return _hwCalibrator.toTai(video.hardwareTimestampNs);
        }
        return util::taiNowNs();
    }

    void InputChannel::handleFrame(dl::VideoFrameView const& video, dl::AudioPacketView const* audio)
    {
        auto const callbackStart = util::taiNowNs();

        if (video.audioOnly)
        {
            handleAudioOnly(audio);
            return;
        }

        // §3.6: signal loss → standby, no grain committed (ring gap).
        if (video.hasNoInputSource)
        {
            std::uint64_t expected = 0;
            if (_signalLossSinceTai.compare_exchange_strong(expected, callbackStart))
            {
                _signalLostTotal->inc();
                log::warn("signal_lost", {{"channel_index", _cfg.index}, {"channel_label", _cfg.label}});
                setState(State::Degraded);
            }
            _status.signalLocked.store(false);
            return;
        }
        if (_signalLossSinceTai.exchange(0) != 0)
        {
            log::info("signal_restored", {{"channel_index", _cfg.index}, {"channel_label", _cfg.label}});
            _timelineValid.store(false);
        }
        _status.signalLocked.store(true);
        if (_status.state.load() == State::Degraded && !_supervisorWatch.found())
        {
            setState(State::Healthy);
        }

        if (!_writersValid.load(std::memory_order_acquire))
        {
            return; // format change in progress (§3.8)
        }
        auto const lock = lockWriters(); // held elsewhere only to exchange pointers
        util::Heartbeat::Running const running{_callbackHeartbeat};

        auto const tai = frameTimestampTai(video);
        // Frame k by the time the frame started (util/frameclock.hpp).
        // Interlaced (util/interlace.hpp): its first field goes to grain 2k,
        // the second to 2k + 1.
        bool const fields = _currentMode.interlaced;
        mxlRational const frameRate{_currentMode.rateNumerator, _currentMode.rateDenominator};
        if (!_timelineValid.exchange(true))
        {
            _frameClock.reset();
            _audioIndexValid = false;
        }
        auto const step = _frameClock.next(frameRate, tai);
        if (step.slip != 0)
        {
            countSlip(step.slip, tai);
        }
        // The last index again: its grain and ANC stay, this picture goes.
        bool const dropPicture = step.slip == -1;
        std::uint64_t const grainIndex = fields ? 2 * step.index : step.index; // interlaced: the first field's grain

        if (dropPicture)
        {
            _framesTotal->inc();
            _status.framesTotal.fetch_add(1);
            _framesDropped->inc();
            _status.framesDropped.fetch_add(1);
        }
        else if (!_videoWriter)
        {
            _framesTotal->inc();
            _status.framesTotal.fetch_add(1);
            _status.lastFrameTaiNs.store(tai);
        }
        else
        {
        // Video grain (§2.3): one memcpy for v210; expansion for 8-bit.
        // Interlaced: two field grains, each from every second frame line.
        auto const commitStart = util::taiNowNs();
        mxlStatus status;
        std::uint8_t const* frame = video.bytes;
        std::size_t frameRowBytes = video.rowBytes;
        if (_cfg.pixelFormat == config::PixelFormat::YUV8)
        {
            auto const dstRowBytes = util::v210RowBytes(video.width);
            _conversionBuffer.resize(static_cast<std::size_t>(dstRowBytes) * video.height);
            util::expandUyvyToV210(video.bytes, video.rowBytes, _conversionBuffer.data(), dstRowBytes, video.width, video.height);
            frame = _conversionBuffer.data();
            frameRowBytes = dstRowBytes;
        }
        std::uint64_t grains = 1;
        if (fields)
        {
            grains = 2;
            auto const first = util::fieldParity(grainIndex, _currentMode.bottomFieldFirst);
            status = _videoWriter->writeField(grainIndex, frame, frameRowBytes, video.height, first);
            if (status == MXL_STATUS_OK)
            {
                status = _videoWriter->writeField(grainIndex + 1, frame, frameRowBytes, video.height, first ^ 1U);
            }
        }
        else
        {
            status = _videoWriter->writeFrame(grainIndex, frame, frameRowBytes * video.height);
        }

        if (status == MXL_STATUS_OK)
        {
            auto const commitEnd = util::taiNowNs();
            _commitLatency->observe(static_cast<double>(commitEnd - commitStart) / 1e9);
            _grainsCommitted->inc(static_cast<double>(grains));
            _grainsWrittenBytes->inc(static_cast<double>(grains * _videoWriter->grainPayloadSize()));
            _status.grainsCommitted.fetch_add(grains);
            _status.lastFrameTaiNs.store(tai);
            _headIndexGauge->set(static_cast<double>(grainIndex + grains - 1));
        }
        else
        {
            _framesDropped->inc();
            _status.framesDropped.fetch_add(1);
        }
        _framesTotal->inc();
        _status.framesTotal.fetch_add(1);
        }

        // Audio (§3.4): deinterleave + float conversion into each mapped flow.
        // The index is counted also while every audio sender is off, so a flow
        // that is switched on again goes on at the same position.
        if (audio != nullptr && !_audioFlows.empty())
        {
            // The samples are counted; where they belong comes from the index
            // of their picture (§3.4). One late timestamp changes nothing.
            // Frame k has the samples from its start to that of frame k + 1,
            // less what would lie in the future.
            auto const wanted = util::audioSampleIndexOfFrame(frameRate, step.index + 1) - static_cast<std::uint64_t>((_frameClock.early() * 48 + 999'999) / 1'000'000);
            if (!_audioIndexValid)
            {
                _nextAudioEndIndex = wanted;
                _audioOffFrames = 0;
                _audioSurplus = 0;
                _audioIndexValid = true;
            }
            else
            {
                _nextAudioEndIndex += audio->sampleFrames;
                keepAudioWithPicture(wanted, frameRate, audio->sampleFrames, dropPicture);
            }
            writeAudioPacket(*audio);
        }

        // ANC (§2.3): RFC 8331 grain aligned with the video grain index.
        // Interlaced: each field's packets at its field's grain, RFC 8331 F
        // = field 1 / field 2 (when only one field has packets, the other
        // gets an empty grain; a frame without packets writes none).
        if (!dropPicture && _cfg.ancEnable && _ancWriter && !video.ancPackets.empty())
        {
            auto writeAnc = [this](std::uint64_t index, std::vector<util::AncPacket> const& packets, std::uint8_t field) {
                auto const ancStatus = _ancWriter->writePackets(index, packets, field);
                if (ancStatus != MXL_STATUS_OK)
                {
                    log::debug("anc_write_failed", {{"channel_index", _cfg.index}, {"status", static_cast<int>(ancStatus)}});
                }
            };
            if (fields)
            {
                std::vector<util::AncPacket> perField[2];
                for (auto const& p : video.ancPackets)
                {
                    perField[util::ancLineInSecondField(_currentMode.height, p.lineNumber) ? 1 : 0].push_back(p);
                }
                writeAnc(grainIndex, perField[0], util::kAncField1);
                writeAnc(grainIndex + 1, perField[1], util::kAncField2);
            }
            else
            {
                writeAnc(grainIndex, video.ancPackets, util::kAncFieldProgressive);
            }
        }

        _callbackDuration->observe(static_cast<double>(util::taiNowNs() - callbackStart) / 1e9);
    }

    void InputChannel::writeAudioPacket(dl::AudioPacketView const& audio)
    {
        // Samples that are too many are left out at the start of a packet.
        auto const leftOut = std::min<std::size_t>(_audioSurplus, audio.sampleFrames);
        _audioSurplus -= leftOut;
        _nextAudioEndIndex -= leftOut;
        auto const samples = audio.sampleFrames - leftOut;
        auto const deckChannels = static_cast<std::size_t>(_cfg.audioChannelCount);
        auto const sampleBytes = _cfg.audioSampleType == config::AudioSampleType::Int32 ? sizeof(std::int32_t) : sizeof(std::int16_t);
        auto const* const pcm = static_cast<std::uint8_t const*>(audio.bytes) + leftOut * deckChannels * sampleBytes;
        for (auto& afw : _audioFlows)
        {
            if (!afw.writer || samples == 0)
            {
                continue;
            }
            auto const audioStatus = afw.writer->writeSamples(_nextAudioEndIndex, pcm, samples, deckChannels,
                afw.cfg.deckLinkChannels, _cfg.audioSampleType);
            if (audioStatus != MXL_STATUS_OK)
            {
                log::debug("audio_write_failed",
                    {
                        {"channel_index", _cfg.index},
                        {"audio_flow_index", afw.cfg.index},
                        {"status", static_cast<int>(audioStatus)},
                    });
            }
        }
    }

    void InputChannel::handleAudioOnly(dl::AudioPacketView const* audio)
    {
        _audioOnlyTotal->inc();
        auto const now = util::taiNowNs();
        if (_audioOnlyLogTai != 0 && now >= _audioOnlyLogTai && now - _audioOnlyLogTai < 1'000'000'000ULL)
        {
            ++_audioOnlyNotLogged;
        }
        else
        {
            log::warn("input_audio_without_picture",
                {
                    {"channel_index", _cfg.index},
                    {"channel_label", _cfg.label},
                    {"not_logged_before", _audioOnlyNotLogged},
                    {"details", "the card delivered an audio packet alone: its picture comes later or is lost; the signal is there"},
                });
            _audioOnlyLogTai = now;
            _audioOnlyNotLogged = 0;
        }
        if (audio == nullptr || _signalLossSinceTai.load() != 0 || !_writersValid.load(std::memory_order_acquire))
        {
            return;
        }
        auto const lock = lockWriters();
        util::Heartbeat::Running const running{_callbackHeartbeat};
        // Only a picture starts a count; until then there is no place for it.
        if (_timelineValid.load() && _audioIndexValid && !_audioFlows.empty())
        {
            _nextAudioEndIndex += audio->sampleFrames;
            writeAudioPacket(*audio);
        }
    }

    void InputChannel::countSlip(std::int64_t slip, std::uint64_t tai)
    {
        (slip > 0 ? _slipsSkipped : _slipsDropped)->inc();
        // One line, then at most one a minute: a card that loses frames all
        // the time must not fill the log.
        if (_slipLogTai != 0 && tai >= _slipLogTai && tai - _slipLogTai < 60'000'000'000ULL)
        {
            ++_slipsNotLogged;
            return;
        }
        log::warn("input_frame_slip",
            {
                {"channel_index", _cfg.index},
                {"channel_label", _cfg.label},
                {"frames", slip},
                {"not_logged_before", _slipsNotLogged},
                {"details", slip > 0 ? "the source is slower than the host clock, or frames were lost: grains skipped"
                                     : "the source is faster than the host clock: a frame was dropped"},
            });
        _slipLogTai = tai;
        _slipsNotLogged = 0;
    }

    void InputChannel::keepAudioWithPicture(std::uint64_t wanted, mxlRational const& frameRate, std::size_t packetSamples, bool pictureDropped)
    {
        auto const off = static_cast<std::int64_t>(_nextAudioEndIndex - wanted) - static_cast<std::int64_t>(_audioSurplus);
        auto const distance = static_cast<std::uint64_t>(std::abs(off));
        if (distance <= util::maxAudioSamplesPerFrame(frameRate) / 2)
        {
            _audioOffFrames = 0;
            return;
        }
        // Off for a second: it does not come back by itself (a frame slip, or
        // a picture and its audio were lost). More than 100 ms: at once. So
        // is the audio of a dropped picture: later it would lie in the future.
        if (distance <= kMaxAudioGap && !(pictureDropped && off > 0) && ++_audioOffFrames < frameRate.numerator / frameRate.denominator)
        {
            return;
        }
        log::info("audio_moved_to_picture", {{"channel_index", _cfg.index}, {"samples", -off}});
        _audioOffFrames = 0;
        if (distance > kMaxAudioGap)
        {
            _audioSurplus = 0;
            _nextAudioEndIndex = wanted;
        }
        else if (off > 0)
        {
            _audioSurplus += distance;
        }
        else
        {
            writeSilence(_nextAudioEndIndex - packetSamples + distance, distance);
            _nextAudioEndIndex += distance;
        }
    }

    void InputChannel::writeSilence(std::uint64_t endIndex, std::size_t samples)
    {
        // Without it a reader gets what the ring still holds of the last round.
        auto const deckChannels = static_cast<std::size_t>(_cfg.audioChannelCount);
        std::vector<std::int32_t> const silence(samples * deckChannels, 0);
        for (auto& afw : _audioFlows)
        {
            if (afw.writer)
            {
                (void)afw.writer->writeSamples(endIndex, silence.data(), samples, deckChannels, afw.cfg.deckLinkChannels, config::AudioSampleType::Int32);
            }
        }
    }

    void InputChannel::handleFormatChange(dl::FormatChange const& fc)
    {
        log::info("format_change_detected",
            {
                {"channel_index", _cfg.index},
                {"channel_label", _cfg.label},
                {"new_mode", fc.newMode.name},
            });
        _formatChangesTotal->inc();
        // Grains stop flowing immediately; the supervisor thread executes the
        // flow swap (§3.8) outside the SDK callback.
        _writersValid.store(false, std::memory_order_release);
        std::lock_guard const lock{_formatChangeMutex};
        _pendingFormatChange = fc;
    }

    void InputChannel::performFormatChange()
    {
        dl::FormatChange fc;
        {
            std::lock_guard const lock{_formatChangeMutex};
            if (!_pendingFormatChange)
            {
                return;
            }
            fc = *_pendingFormatChange;
            _pendingFormatChange.reset();
        }

        setState(State::Degraded);

        // §3.2: re-enable sequence on the capture side.
        if (auto const err = _capture->changeMode(fc.newMode))
        {
            log::error("format_change_reenable_failed", {{"channel_index", _cfg.index}, {"details", *err}});
            tearDownStreaming();
            return; // supervisor loop re-runs bringUp with backoff
        }
        _currentMode = fc.newMode;
        _status.setActiveModeName(_currentMode.name);

        // §3.8: release writers, grace period, then a new flow UUID.
        destroyWriters();
        for (auto const until = std::chrono::steady_clock::now() + kFormatChangeGrace; std::chrono::steady_clock::now() < until;)
        {
            if (!_running.load())
            {
                return; // a stop does not wait for the grace period
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        ++_formatChangeCounter;
        auto const signature = fc.newMode.name + "#" + std::to_string(_formatChangeCounter);
        auto const newVideoId = util::deriveUuid(_cfg.videoFlowId, signature);
        std::vector<util::Uuid> newAudioIds;
        newAudioIds.reserve(_cfg.audioFlows.size());
        for (auto const& af : _cfg.audioFlows)
        {
            newAudioIds.push_back(util::deriveUuid(af.flowId, signature));
        }
        auto const newAncId = _cfg.ancFlowId ? std::make_optional(util::deriveUuid(*_cfg.ancFlowId, signature)) : std::nullopt;

        _timelineValid.store(false); // before the callback writes again
        try
        {
            createWriters(fc.newMode, newVideoId, newAudioIds, newAncId);
        }
        catch (std::exception const& e)
        {
            log::error("format_change_writer_recreate_failed", {{"channel_index", _cfg.index}, {"details", e.what()}});
            tearDownStreaming();
            return;
        }

        _status.setActiveVideoFlowId(newVideoId.toString());

        if (_runtimeFlows)
        {
            RuntimeFlows flows;
            flows.videoId = newVideoId.toString();
            flows.mode = fc.newMode;
            flows.audioIds.reserve(newAudioIds.size());
            for (std::size_t i = 0; i < newAudioIds.size() && i < _cfg.audioFlows.size(); ++i)
            {
                flows.audioIds.emplace_back(_cfg.audioFlows[i].index, newAudioIds[i].toString());
            }
            if (newAncId)
            {
                flows.ancId = newAncId->toString();
            }
            _runtimeFlows(_cfg.index, flows);
        }

        // §3.8: the new flow UUID is announced via a structured log event and
        // the mxl_active_video_flow_id info metric (see health.cpp).
        log::info("video_flow_replaced",
            {
                {"channel_index", _cfg.index},
                {"channel_label", _cfg.label},
                {"video_mode", fc.newMode.name},
                {"flow_id", newVideoId.toString()},
                {"previous_flow_id", _cfg.videoFlowId.toString()},
            });
        setState(State::Healthy);
    }

    void InputChannel::setRuntimeFlowsHandler(std::function<void(int, RuntimeFlows const&)> handler)
    {
        _runtimeFlows = std::move(handler);
    }

    void InputChannel::housekeeping()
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
        if (!_streamingUp.load() || !_capture)
        {
            return;
        }
        _signalLockGauge->set(_capture->signalLocked() ? 1.0 : 0.0);

        // §3.5: rolling recalibration every 5 s with a 1 ms gate.
        if (_useHardwareTimestamps.load())
        {
            auto const now = util::taiNowNs();
            if (_hwCalibrator.needsRecalibration(now))
            {
                if (auto const hwNow = _capture->hardwareClockNowNs())
                {
                    _hwCalibrator.calibrate(*hwNow, util::taiNowNs(), _cfg.index);
                    _hwClockDrift->set(_hwCalibrator.driftPpm());
                }
            }
        }
    }
}
