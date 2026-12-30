// SPDX-License-Identifier: MIT
// Output channel: MXL flows → DeckLink scheduled playback (SPECIFICATION.md
// §2.4).
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include "channel/reopen_schedule.hpp"
#include "channel/state.hpp"
#include "channel/supervisor_watch.hpp"
#include "config/config.hpp"
#include "decklink/device.hpp"
#include "mxlbridge/audioreader.hpp"
#include "mxlbridge/domain.hpp"
#include "mxlbridge/flowsync.hpp"
#include "mxlbridge/videoreader.hpp"
#include "ops/metrics.hpp"
#include "util/heartbeat.hpp"

namespace mxldl::channel
{
    class OutputChannel
    {
    public:
        OutputChannel(config::Config const& globalCfg, config::ChannelConfig const& chCfg, dl::ISubDevice& subDevice, mxlbridge::Domain& domain,
            ops::Registry& metrics, std::string cardIdLabel);
        ~OutputChannel();

        OutputChannel(OutputChannel const&) = delete;
        OutputChannel& operator=(OutputChannel const&) = delete;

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

        void housekeeping();

    private:
        struct AudioFlowReader
        {
            config::AudioFlowConfig cfg;
            std::unique_ptr<mxlbridge::AudioReader> reader; // null when flow UUID is nil
            /// The writer re-created the flow: the reader is out of the sync
            /// group and not read until the supervisor re-opened it.
            bool flowInvalid = false;
            /// The source stopped writing (§2.4 source stall): the reader is
            /// out of the sync group and read without waiting; its DeckLink
            /// channels play silence until samples come again.
            bool stalled = false;
            std::uint64_t stallHead = 0; // head index when the stall began
            std::uint64_t resumeNs = 0; // steady ns when the last stall ended
            std::uint64_t lastHead = 0; // head index last seen
            std::uint64_t headChangeNs = 0; // steady ns when lastHead last changed
            std::uint64_t writeStep = 0; // samples the source writes at a time (as seen); 0 = not seen yet
            // Audio that comes too late for the history plays `behind`
            // samples after its picture (§2.4 lip sync); 0 = in sync.
            std::uint64_t behind = 0;
            bool late = false; // the last read: a live flow had not written the block
            bool behindLogged = false;
            // Highest values of this window and the one before, in samples:
            // the newest sample behind the newest picture, and the block to
            // play ahead of the newest sample.
            std::uint64_t windowStartNs = 0;
            std::uint64_t lagPeak = 0;
            std::uint64_t lastLagPeak = 0;
            std::uint64_t needPeak = 0;
            ops::Gauge* behindGauge = nullptr; // null when flow UUID is nil
            mxlFlowConfigInfo config{}; // at bring-up
            std::uint64_t silentSamples = 0; // of silence played since the last block that was read
            ops::Counter* missingSamples = nullptr; // null when flow UUID is nil
        };

        /// Why a frame was repeated instead of read (§2.4); a label of
        /// mxl_decklink_frames_repeated_total.
        enum class RepeatReason
        {
            SourceStall, // the source stopped writing; the flow is still there
            SourceLate, // the source writes, but its grain came too late for the card
            FlowReopen, // the flow was re-created; its reader is being re-opened
            SourceInvalid, // the source marked the grain invalid (a gap grain)
            ReadError, // another read error
        };

        void supervisorLoop();
        bool bringUp();
        /// Why the source flow cannot be played in the output's video mode
        /// (frame rate or size); nullopt when it can.
        [[nodiscard]] std::optional<std::string> formatMismatch() const;
        /// True as soon as one of the newest grains can be shown (or there is
        /// none yet); false when they stay invalid.
        [[nodiscard]] bool waitForShowableGrain();
        void tearDownStreaming();
        void onFrameCompleted(std::uint64_t frameId, dl::CompletionResult result);
        /// Counts what a flow did not give for the block that is played now:
        /// silence, and samples the read position jumped over (the silence
        /// played for them before is not counted twice).
        static void countMissing(AudioFlowReader& flow, std::uint64_t skipped, std::size_t blockSamples, bool read);
        /// Reads grain `grainIndex` (waiting at most `waitNs`) and schedules
        /// it, or repeats the last frame.
        bool scheduleGrain(std::uint64_t grainIndex, std::uint64_t waitNs);
        /// Reads the audio block of frame `frame` into the scratch, silent
        /// where there is none. False when a live flow has not written it
        /// within `waitNs`.
        bool readAudio(std::uint64_t frame, std::uint64_t waitNs);
        /// Hands that block to the card with the frame scheduled now.
        void scheduleAudio(std::uint64_t frame);

        // TEST ONLY (1080p59.94 fault): MXL_DECKLINK_TEST_AUDIO selects how the
        // audio goes to the card.
        enum class AudioTest
        {
            Now, // "0": as the release, blocks cut by TAI, time-stamped
            Cut, // "A": blocks cut by the stream, floor(S * 800.8), time-stamped
            Continuous, // "C": as A, without times; checked against the card's buffer
            Scale, // "D": as "0", picture and start in the mode's own time scale (60000, not 60000000)
        };
        struct AudioBlock
        {
            std::uint64_t end; // TAI sample index after the block
            std::uint64_t samples;
            std::int64_t at; // stream sample
        };
        /// The block of frame `frame` when it is the next one on the card.
        [[nodiscard]] AudioBlock audioBlock(std::uint64_t frame) const;
        /// Schedules PCM and counts what the card did not take.
        void giveAudio(void const* pcm, std::uint64_t samples, std::int64_t at);
        /// Each second: the card's buffers against the stream time, a log line
        /// each minute, and what "C" has to correct.
        void checkAudioTest();
        struct Range
        {
            std::int64_t low = 0;
            std::int64_t high = 0;
            std::int64_t sum = 0;
            std::int64_t count = 0;
            void add(std::int64_t v);
        };
        AudioTest _audioTest = AudioTest::Now;
        std::int64_t _timeFactor = 1000; // picture times are in 1/(rate numerator * this)
        // Under _scheduleMutex; set back at bring-up.
        std::int64_t _audioCorrect = 0; // samples to leave out (> 0) or silence to add (< 0)
        std::uint64_t _audioTestSinceNs = 0;
        double _audioTestNotTaken = 0;
        Range _testAudio, _testVideo, _testAhead, _testOff;
        // The card's clocks when the minute began, against TAI (ns).
        std::uint64_t _testStartTai = 0;
        std::optional<std::uint64_t> _testStartStream, _testStartOutput;
        Range _offWindow; // "C": the last seconds
        std::optional<std::int64_t> _offAtStart; // "C": the first window
        /// Notes the newest sample of a flow, how much it writes at a time
        /// and how far it is behind the picture.
        void noteAudio(AudioFlowReader& flow, std::uint64_t nowNs) const;
        /// The flow wrote lately, for how it writes: its lag counts.
        [[nodiscard]] bool audioWriting(AudioFlowReader const& flow, std::uint64_t nowNs) const;
        /// The first frame after a stall: the source may still be writing, block
        /// by block, what it held back. That does not make it late.
        [[nodiscard]] bool audioCatchingUp(AudioFlowReader const& flow, std::uint64_t nowNs) const;
        /// No new sample for longer than the source's own pauses.
        [[nodiscard]] bool audioStopped(AudioFlowReader const& flow, std::uint64_t nowNs) const;
        /// Takes a reader into the sync group or out of it.
        void setAudioInGroup(mxlFlowReader reader, bool in);
        /// Every 2 s, for a flow that plays late: back into sync when it
        /// comes in time again, or closer when it comes earlier.
        void checkAudioBehind(std::size_t slot, std::uint64_t nowNs);
        /// Plays the flow of `slot` (and slots with the same flow) `samples`
        /// after its picture; 0 = in sync.
        void setAudioBehind(std::size_t slot, std::uint64_t samples);
        /// The distance at which the flow has the block that ends at
        /// `blockEnd`, see wholeFramesBehind().
        [[nodiscard]] std::uint64_t reachableBehind(AudioFlowReader const& flow, std::uint64_t blockEnd) const;
        /// `need` samples plus half a frame in reserve, in whole frames.
        [[nodiscard]] std::uint64_t wholeFramesBehind(std::uint64_t need) const;
        /// `videoHead`, less the frames that the audio flows in sync are
        /// behind it.
        [[nodiscard]] std::uint64_t readableHead(std::uint64_t videoHead) const;
        /// How long a read may still wait (_callbackMutex held).
        [[nodiscard]] std::uint64_t readBudgetNs() const;
        void prerollResetRequested();

        // MXL_ERR_FLOW_INVALID handling (§2.4). The mark* and find* calls run
        // with _callbackMutex held (or before playback starts); they take the
        // reader out of the sync group and wake the supervisor.
        void markVideoFlowInvalid();
        void markAudioFlowInvalid(std::size_t slot);
        void findInvalidReaders();
        void requestReopen();
        /// Supervisor thread: release the invalid readers and open them again
        /// for the same flow ids.
        void reopenInvalidReaders();
        /// 0 when there is no file.
        [[nodiscard]] std::uint64_t dataFileInode(std::string const& domainPath, util::Uuid const& flowId) const;
        /// False for a data file that was re-opened less than 2 s ago: MXL
        /// reports a file that another tool copied, and nobody writes, as
        /// re-created at every read.
        [[nodiscard]] bool mayReopen(std::uint64_t inode, std::uint64_t nowNs) const;
        /// Supervisor thread: after 1 s without a signal, and then every
        /// second, looks for the flow in the other directories with the same
        /// domain id (an origin and its mirror) and goes on with the one where
        /// it is written now (§2.4).
        void followLiveFlows();
        void waitForWork(std::chrono::milliseconds timeout);
        /// Supervisor: logs once per bring-up how the card's playback clock
        /// steps (stream_time_granularity).
        void probeStreamTime();

        // Source stalls (§2.4). Called with _callbackMutex held.
        void setVideoStalled(bool stalled);
        void setAudioStalled(std::size_t slot, bool stalled);
        /// After a sync-group wait timed out: the audio readers whose source
        /// wrote nothing during the wait are stalled.
        void markStalledAudio();
        void updateStallClock();
        /// A late repeat: counts it into the current run of late grains.
        void noteLate(std::uint64_t nowNs);
        /// Records when a reader's head index last changed.
        static void noteHead(std::uint64_t head, std::uint64_t nowNs, std::uint64_t& lastHead, std::uint64_t& changedNs);
        /// Grains to skip ahead after reading `grainIndex` with the source's
        /// newest grain at `head` (0 = none; §2.4 read position).
        /// `now`: out of the ring, skip at once (else only after it lasted).
        [[nodiscard]] std::int64_t catchUp(std::uint64_t grainIndex, std::uint64_t head, bool now);
        /// Bring-up: CHx_READ_OFFSET_GRAINS within the flows' history.
        void capReadOffset(std::uint64_t preroll);
        /// The source jumped ahead of the read position (it resumed after a
        /// stall, or the read fell out of its history): read its newest grain
        /// (less the read offset) into `grain`/`status` and return the grains
        /// skipped; 0 when there is nothing newer to read.
        [[nodiscard]] std::int64_t resumeAt(std::uint64_t grainIndex, std::uint64_t head, mxlbridge::VideoReader::Grain& grain, mxlStatus& status);
        /// Supervisor thread: logs stall start/end and keeps the channel
        /// `degraded` while a stall lasts longer than 1 s.
        void superviseStalls();
        /// Supervisor thread: healthy or degraded from the re-open and stall
        /// conditions.
        void updateRunningState();

        /// The channel's MXL instance of one domain directory (empty = this
        /// function's domain), created on first use and kept for the life of
        /// the channel.
        [[nodiscard]] mxlbridge::Domain& readerDomain(std::string const& legDomainPath);
        /// The directory a leg is read from: the one of its activation, or
        /// the one followLiveFlows() found since.
        [[nodiscard]] std::string readerPath(std::string const& legDomainPath, std::string const& domainId, util::Uuid const& flowId) const;

        config::Config const& _globalCfg;
        config::ChannelConfig _cfg;
        dl::ISubDevice& _subDevice;
        mxlbridge::Domain& _domain;
        /// The channel's own MXL instances for its readers, one per domain
        /// directory its receivers read (video and audio may come from
        /// different domains). MXL keeps one reader per flow id and instance
        /// and hands it out again while any holder keeps it, so a stale reader
        /// shared with another channel could not be re-opened. Never shrinks
        /// while the channel lives: readers refer to their instance.
        std::vector<std::unique_ptr<mxlbridge::Domain>> _readerDomains;
        std::string _cardIdLabel;

        Status _status;
        std::unique_ptr<dl::IPlaybackSession> _playback;
        std::unique_ptr<mxlbridge::VideoReader> _videoReader;
        /// See AudioFlowReader::flowInvalid; _videoReader may then be null.
        bool _videoFlowInvalid = false;
        mxlRational _videoRate{};
        mxlFlowConfigInfo _videoConfig{}; // at bring-up
        std::vector<AudioFlowReader> _audioFlows;
        /// Released before the readers: the group holds raw reader handles.
        std::unique_ptr<mxlbridge::FlowSyncGroup> _sync;

        config::VideoMode _mode{};
        std::atomic<bool> _playing{false};
        std::atomic<bool> _resetRequested{false};

        // Scheduling state (completion-driven, §2.4).
        std::mutex _scheduleMutex;
        /// Held by each DeckLink callback for its whole run; teardown takes it
        /// after stopping playback, before it frees the group and readers.
        std::mutex _callbackMutex;
        /// Held while waiting for _callbackMutex: callbacks that wait for
        /// their audio follow each other at once, and the supervisor would
        /// not get the lock for seconds.
        std::mutex _callbackQueue;
        [[nodiscard]] std::unique_lock<std::mutex> lockCallbacks()
        {
            std::lock_guard const turn{_callbackQueue};
            return std::unique_lock{_callbackMutex};
        }
        std::uint64_t _nextGrainIndex = 0;
        std::uint64_t _scheduledFrames = 0;
        std::uint64_t _frameWaitNs = 0; // longest read wait in a completion callback
        std::uint64_t _scheduleMarginNs = 8'000'000ULL; // a frame is scheduled at least this long before it is shown
        bool _streamProbed = false; // supervisor thread only
        std::atomic<bool> _streamWholeFrames{false}; // the playback clock steps in whole frames
        // Read deadline of the completion callbacks (§2.4), _callbackMutex.
        std::uint64_t _lastCompletionNs = 0; // steady ns, estimated
        std::uint64_t _lastCallbackEndNs = 0; // when the previous completion callback returned
        std::uint64_t _readDeadlineNs = 0; // 0 = no frame completed yet
        std::vector<std::uint8_t> _lastFrame; // repeated when no grain can be read
        // Int32-aligned PCM scratch (DeckLink sample type is usually 32-bit;
        // Int16 uses a parallel buffer to avoid misaligned casts).
        std::vector<std::int32_t> _audioScratchInt32;
        std::vector<std::int16_t> _audioScratchInt16;
        // The audio of a frame goes to the card with the frame (scheduleAudio):
        // the block of its grain, at the frame's stream time.
        std::uint64_t _audioGrain = 0; // grain whose block was scheduled last
        std::int64_t _audioStreamEnd = 0; // stream sample after that block
        std::uint64_t _audioMaxLag = 0; // frames: audio further behind its picture is not waited for
        bool _audioScheduleFailed = false; // logged once per bring-up
        std::uint64_t _audioPlayedEnd = 0; // sample index after the block played last; 0 = none yet
        std::vector<bool> _audioRead; // per flow: the block of this frame was read
        std::size_t _maxSamplesPerFrame = 0; // largest block (ceil(48000 / frame rate))

        // Late/drop rate tracking for preroll reset (§2.4).
        std::uint64_t _recentLateOrDropped = 0;
        std::uint64_t _recentWindowStart = 0;

        std::thread _supervisor;
        SupervisorWatch _supervisorWatch;
        util::Heartbeat _videoCallbackHeartbeat;
        std::atomic<bool> _running{false};
        std::atomic<bool> _streamingUp{false};

        // Wakes the supervisor when a reader saw its flow re-created.
        std::mutex _wakeMutex;
        std::condition_variable _wake;
        std::atomic<bool> _reopenRequested{false};
        ReopenSchedule _reopen; // supervisor thread only
        bool _sourceUnavailable = false; // the last bring-up failed because of the source; supervisor thread only
        bool _quietRetry = false; // this try for a source that is still missing is not logged; supervisor thread only
        std::string _retryReason; // why the last try failed; supervisor thread only
        bool _reopenDegraded = false; // supervisor thread only
        std::map<std::uint64_t, std::uint64_t> _reopenedFiles; // inode, steady ns of the last re-open; supervisor thread only

        // followLiveFlows(), supervisor thread only.
        std::atomic<bool> _sourceTrouble{false}; // set by the callbacks: a flow stalls or is invalid
        std::uint64_t _nextLookNs = 0;
        std::map<std::pair<std::string, std::string>, std::string> _foundPaths; // by domain id and flow id

        // Source stalls (§2.4): flags under _callbackMutex, clock atomics for
        // the supervisor.
        bool _videoStalled = false;
        std::uint64_t _videoStallHead = 0; // head index when the stall began
        std::uint64_t _videoLastHead = 0; // head index last seen
        std::uint64_t _videoHeadChangeNs = 0; // steady ns when it last changed
        std::uint64_t _periodNs = 20'000'000ULL; // frame period, set at bring-up
        int _readOffset = 0; // CHx_READ_OFFSET_GRAINS, capped at bring-up
        std::uint64_t _behindSinceNs = 0; // catch-up condition held since (steady ns), _callbackMutex
        bool _lateDegraded = false; // supervisor thread only
        std::atomic<std::uint64_t> _stallRepeatsAtStart{0};
        std::atomic<std::uint64_t> _stallsEnded{0};
        std::atomic<std::uint64_t> _endedStallRepeats{0}; // source_stall repeats of all finished stalls
        std::uint64_t _stallsEndedLogged = 0; // supervisor thread only
        std::uint64_t _endedStallRepeatsLogged = 0; // supervisor thread only
        std::uint64_t _stallEndLogNs = 0; // supervisor thread only

        // Late runs, catch-ups, read errors and lost frames, for the
        // supervisor's log lines (§7.4). Counters written by the callbacks.
        std::atomic<std::uint64_t> _lateRunId{0};
        std::atomic<std::uint64_t> _lateRunCount{0}; // late repeats in the current run
        std::atomic<std::uint64_t> _prevLateRunCount{0};
        std::atomic<std::uint64_t> _lateRunStartNs{0};
        std::atomic<std::uint64_t> _lateSinceNs{0}; // first late repeat since the last grain read in time; 0 = none
        std::atomic<std::uint64_t> _lateLastNs{0}; // steady ns of the last late repeat
        std::atomic<std::uint64_t> _catchUps{0};
        std::atomic<std::uint64_t> _catchUpGrains{0};
        std::atomic<bool> _lastCatchUpOutOfRing{false};
        std::atomic<std::uint64_t> _readErrors{0};
        std::atomic<std::uint64_t> _invalidGrains{0};
        std::uint64_t _invalidGrainsLogged = 0; // supervisor thread only
        std::uint64_t _invalidLogNs = 0;
        std::atomic<int> _lastReadError{0};
        std::atomic<std::uint64_t> _cardLate{0};
        std::atomic<std::uint64_t> _cardDropped{0};
        std::atomic<std::uint64_t> _notScheduled{0};
        std::uint64_t _lateRunStartLogged = 0; // supervisor thread only, as the rest
        std::uint64_t _lateRunEndLogged = 0;
        std::uint64_t _catchUpsLogged = 0;
        std::uint64_t _catchUpGrainsLogged = 0;
        std::uint64_t _catchUpLogNs = 0;
        std::uint64_t _readErrorsLogged = 0;
        std::uint64_t _readErrorLogNs = 0;
        std::uint64_t _cardLateLogged = 0;
        std::uint64_t _cardDroppedLogged = 0;
        std::uint64_t _notScheduledLogged = 0;
        std::uint64_t _cardLogNs = 0;
        std::atomic<std::uint64_t> _stallSinceNs{0}; // steady ns; 0 = no reader stalled
        std::atomic<std::uint64_t> _lastStallNs{0}; // duration of the last finished stall
        bool _stallLogged = false; // supervisor thread only
        bool _stallDegraded = false; // supervisor thread only

        ops::Counter* _framesTotal = nullptr;
        ops::Counter* _framesDropped = nullptr;
        ops::Counter* _framesLate = nullptr;
        ops::Counter* _reconnectTotal = nullptr;
        ops::Counter* _flowReopens = nullptr;
        ops::Counter* _repeatedSourceStall = nullptr;
        ops::Counter* _repeatedSourceLate = nullptr;
        ops::Counter* _repeatedFlowReopen = nullptr;
        ops::Counter* _repeatedSourceInvalid = nullptr;
        ops::Counter* _repeatedReadError = nullptr;
        ops::Counter* _stallsVideo = nullptr;
        ops::Counter* _stallsAudio = nullptr;
        std::vector<ops::Counter*> _missingSamples; // as ChannelConfig::audioFlows
        std::vector<ops::Gauge*> _audioBehind; // the same
        ops::Counter* _audioNotTaken = nullptr;
        ops::Gauge* _stateGauge = nullptr;
        ops::Gauge* _realtimeActive = nullptr;
        ops::Gauge* _bufferedVideoGauge = nullptr;
        ops::Gauge* _bufferedAudioGauge = nullptr;
        ops::Gauge* _readerLagGauge = nullptr;
        ops::Gauge* _readOffsetGauge = nullptr;

        void setState(State s);
        /// True when a failed try for a missing source is worth a log line.
        bool isNewsForLog(std::string const& reason);
    };
}
