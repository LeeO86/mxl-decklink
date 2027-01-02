// SPDX-License-Identifier: MIT
// Input channel: DeckLink capture → MXL flows (SPECIFICATION.md §2.3, §3.6,
// §3.8).
#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "channel/state.hpp"
#include "channel/supervisor_watch.hpp"
#include "config/config.hpp"
#include "decklink/device.hpp"
#include "mxlbridge/ancwriter.hpp"
#include "mxlbridge/audiowriter.hpp"
#include "mxlbridge/domain.hpp"
#include "mxlbridge/videowriter.hpp"
#include "ops/metrics.hpp"
#include "util/frameclock.hpp"
#include "util/heartbeat.hpp"
#include "util/taiclock.hpp"

namespace mxldl::channel
{
    class InputChannel
    {
    public:
        InputChannel(config::Config const& globalCfg, config::ChannelConfig const& chCfg, dl::ISubDevice& subDevice, mxlbridge::Domain& domain,
            ops::Registry& metrics, std::string cardIdLabel);
        ~InputChannel();

        InputChannel(InputChannel const&) = delete;
        InputChannel& operator=(InputChannel const&) = delete;

        void start();
        void stop();

        [[nodiscard]] Status const& status() const
        {
            return _status;
        }

        [[nodiscard]] config::ChannelConfig const& channelConfig() const
        {
            return _cfg;
        }

        /// Switches the channel's MXL senders to the active flags of `cfg`
        /// (IS-05 master_enable) while it runs. Only the writers of the
        /// changed ones are opened or released, by the supervisor thread:
        /// the capture and the other flows go on.
        void setSenders(config::ChannelConfig const& cfg);

        /// Housekeeping poll (§2.5): updates signal-lock gauge and performs
        /// the hardware-clock rolling recalibration (§3.5).
        void housekeeping();

        /// Fired after an auto-format change mints replacement MXL flow ids
        /// (§3.8) so an NMOS node can update IS-04/IS-05. Called on the
        /// channel supervisor thread.
        struct RuntimeFlows
        {
            std::string videoId;
            std::vector<std::pair<int, std::string>> audioIds;
            std::optional<std::string> ancId;
            config::VideoMode mode{};
        };
        void setRuntimeFlowsHandler(std::function<void(int channelIndex, RuntimeFlows const&)> handler);

    private:
        struct AudioFlowWriter
        {
            config::AudioFlowConfig cfg;
            util::Uuid flowId;
            std::unique_ptr<mxlbridge::AudioWriter> writer; // null while its sender is off
        };

        /// Which senders are on (master_enable).
        struct Senders
        {
            bool video = true;
            std::vector<bool> audio; // as ChannelConfig::audioFlows
            bool anc = true;
        };

        void supervisorLoop();
        bool bringUp();
        void tearDownStreaming();
        void handleFrame(dl::VideoFrameView const& video, dl::AudioPacketView const* audio);
        /// An audio packet that the card delivered without a picture (§3.6).
        void handleAudioOnly(dl::AudioPacketView const* audio);
        /// Writes a packet that ends at _nextAudioEndIndex to every flow.
        void writeAudioPacket(dl::AudioPacketView const& audio);
        void countSlip(std::int64_t slip, std::uint64_t tai);
        /// Moves the audio when it has been off `wanted`, where it ends for its
        /// picture, for a second; with a picture that was dropped at once.
        void keepAudioWithPicture(std::uint64_t wanted, mxlRational const& frameRate, std::size_t packetSamples, bool pictureDropped);
        void writeSilence(std::uint64_t endIndex, std::size_t samples);
        void handleFormatChange(dl::FormatChange const& fc);
        void performFormatChange();
        std::uint64_t frameTimestampTai(dl::VideoFrameView const& video);
        void createWriters(config::VideoMode const& mode, util::Uuid const& videoId, std::vector<util::Uuid> const& audioIds,
            std::optional<util::Uuid> const& ancId);
        void destroyWriters();
        /// Opens the writers of the senders that are on and releases the
        /// others (supervisor thread). Making and removing the files of a
        /// large flow takes several frames, so it is done without
        /// _writerMutex. Returns the last error; the other senders go on.
        std::optional<std::string> syncWriters();
        void followSenders();
        std::unique_ptr<mxlbridge::VideoWriter> openVideoWriter() const;
        std::unique_ptr<mxlbridge::AudioWriter> openAudioWriter(AudioFlowWriter const& flow) const;
        std::unique_ptr<mxlbridge::AncWriter> openAncWriter() const;
        void prepareFlow(util::Uuid const& id) const;

        config::Config const& _globalCfg;
        config::ChannelConfig _cfg;
        dl::ISubDevice& _subDevice;
        mxlbridge::Domain& _domain;
        std::string _cardIdLabel;

        Status _status;
        std::unique_ptr<dl::ICaptureSession> _capture;

        // The hot path holds _writerMutex while it writes a frame. Everybody
        // else only exchanges pointers under it, so it never waits for files.
        std::mutex _writerMutex;
        /// Held while waiting for _writerMutex: a capture callback that takes
        /// longer than a frame period would lock _writerMutex again at once,
        /// and the supervisor would not get it for seconds.
        std::mutex _writerQueue;
        [[nodiscard]] std::unique_lock<std::mutex> lockWriters()
        {
            std::lock_guard const turn{_writerQueue};
            return std::unique_lock{_writerMutex};
        }
        std::unique_ptr<mxlbridge::VideoWriter> _videoWriter;
        std::vector<AudioFlowWriter> _audioFlows;
        std::unique_ptr<mxlbridge::AncWriter> _ancWriter;
        /// False before the bring-up and during a format change: frames are
        /// not counted or written then.
        std::atomic<bool> _writersValid{false};
        // The flow ids and the mode of the writers (supervisor thread only);
        // a format change replaces them.
        util::Uuid _videoFlowId;
        std::optional<util::Uuid> _ancFlowId;

        std::mutex _sendersMutex;
        Senders _senders;
        bool _sendersChanged = false;
        std::chrono::steady_clock::time_point _writerRetryAt{}; // supervisor thread only; 0 = nothing to retry

        config::VideoMode _currentMode{};
        util::HardwareClockCalibrator _hwCalibrator;
        std::atomic<bool> _useHardwareTimestamps{false};

        // Index of the frames (§3.5); capture callback only.
        util::FrameClock _frameClock;
        /// False: the next frame starts a new count, of its audio too.
        std::atomic<bool> _timelineValid{false};
        ops::Counter* _slipsDropped = nullptr;
        ops::Counter* _slipsSkipped = nullptr;

        // Audio index continuity (§3.4).
        std::uint64_t _nextAudioEndIndex = 0;
        bool _audioIndexValid = false;
        int _audioOffFrames = 0; // frames in a row with another distance
        std::size_t _audioSurplus = 0; // samples still to be left out

        std::uint64_t _slipLogTai = 0; // last input_frame_slip line; 0 = none
        std::uint64_t _slipsNotLogged = 0;
        std::uint64_t _audioOnlyLogTai = 0; // last input_audio_without_picture line; 0 = none
        std::uint64_t _audioOnlyNotLogged = 0;

        // Conversion scratch (8-bit expansion, §3.3).
        std::vector<std::uint8_t> _conversionBuffer;

        // Signal-loss handling (§3.6).
        std::atomic<std::uint64_t> _signalLossSinceTai{0};

        // Format change (§3.8).
        std::mutex _formatChangeMutex;
        std::optional<dl::FormatChange> _pendingFormatChange;
        int _formatChangeCounter = 0;

        std::function<void(int, RuntimeFlows const&)> _runtimeFlows;
        std::thread _supervisor;
        SupervisorWatch _supervisorWatch;
        util::Heartbeat _callbackHeartbeat;
        std::atomic<bool> _running{false};
        std::atomic<bool> _streamingUp{false};

        // Metrics (§7.3).
        ops::Counter* _framesTotal = nullptr;
        ops::Counter* _framesDropped = nullptr;
        ops::Counter* _signalLostTotal = nullptr;
        ops::Counter* _audioOnlyTotal = nullptr;
        ops::Counter* _formatChangesTotal = nullptr;
        ops::Counter* _reconnectTotal = nullptr;
        ops::Counter* _grainsCommitted = nullptr;
        ops::Counter* _grainsWrittenBytes = nullptr;
        ops::Gauge* _stateGauge = nullptr;
        ops::Gauge* _realtimeActive = nullptr;
        ops::Gauge* _signalLockGauge = nullptr;
        ops::Gauge* _hwClockDrift = nullptr;
        ops::Gauge* _headIndexGauge = nullptr;
        ops::Gauge* _flowWriterActive = nullptr;
        ops::Gauge* _videoSenderEnabled = nullptr;
        std::vector<ops::Gauge*> _audioSenderEnabled; // as ChannelConfig::audioFlows
        ops::Gauge* _ancSenderEnabled = nullptr;
        ops::Histogram* _commitLatency = nullptr;
        ops::Histogram* _callbackDuration = nullptr;

        void setState(State s);
    };
}
