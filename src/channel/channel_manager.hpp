// SPDX-License-Identifier: MIT
// Owns all channels of the card; aggregates state for health (SPECIFICATION.md
// §3.7, §7.2) and applies runtime per-channel reconfiguration (§7.5.3).
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <variant>
#include <vector>

#include "channel/input_channel.hpp"
#include "channel/output_channel.hpp"
#include "config/config.hpp"
#include "decklink/device.hpp"
#include "mxlbridge/domain.hpp"
#include "ops/metrics.hpp"

namespace mxldl::channel
{
    class ChannelManager
    {
    public:
        /// Takes a snapshot of the global configuration (stable storage for
        /// the channels' back-references); the channel list from `cfg` forms
        /// the initial set.
        ChannelManager(config::Config const& cfg, dl::ICard& card, mxlbridge::Domain& domain, ops::Registry& metrics);
        ~ChannelManager();

        void startAll();
        void stopAll();

        struct ApplyResult
        {
            std::vector<int> added;
            std::vector<int> restarted;
            std::vector<int> removed;
        };

        /// Diffs `channels` against the running set by channel index and
        /// stops/starts only what changed (§7.5.3). The list must already be
        /// §4.3-validated; card capability checks are performed here and
        /// returned as an error string without touching any channel.
        std::variant<ApplyResult, std::string> applyChannels(std::vector<config::ChannelConfig> const& channels);

        /// Snapshot of the running channel configuration (for NMOS activation).
        [[nodiscard]] std::vector<config::ChannelConfig> channelConfigs() const;

        /// Installed on each input channel before it starts. See InputChannel::setRuntimeFlowsHandler.
        void setRuntimeFlowsHandler(std::function<void(int channelIndex, InputChannel::RuntimeFlows const&)> handler);

        /// Called after a successful applyChannels, without the manager lock held.
        void setChannelsChangedHandler(std::function<void(std::vector<config::ChannelConfig> const&)> handler);

        struct ChannelView
        {
            config::ChannelConfig cfg;
            State state = State::Init;
            bool flowsReady = false;
            bool signalLocked = false;
            std::uint64_t lastFrameTaiNs = 0;
            std::uint64_t framesTotal = 0;
            std::uint64_t framesDropped = 0;
            std::uint64_t framesRepeated = 0;
            int readOffsetGrains = 0; // outputs: effective read offset
            dl::SdiOutputConfig sdiOutput; // outputs: read at bring-up
            std::uint64_t reconnects = 0;
            std::uint64_t grainsCommitted = 0;
            std::uint32_t bufferedAudioFrames = 0;
            std::uint32_t bufferedVideoFrames = 0;
            std::string activeVideoFlowId;
            std::string activeModeName;
        };

        /// Housekeeping tick for all channels (§2.5): the channels after it,
        /// or none while a channel is being started or stopped (a stop can
        /// take long and must not hold up the caller).
        std::vector<ChannelView> housekeeping();

        [[nodiscard]] std::vector<ChannelView> channels() const;
        /// Channels that count for /readyz (§7.1): with their MXL flows,
        /// whatever the signal or the source does.
        [[nodiscard]] int readyCount() const;
        [[nodiscard]] std::size_t totalCount() const;

    private:
        struct Entry
        {
            config::ChannelConfig cfg;
            std::unique_ptr<InputChannel> input;
            std::unique_ptr<OutputChannel> output;
        };

        void startEntry(Entry& entry);
        static void stopEntry(Entry& entry);
        /// Switches the senders of a running input when nothing else in `ch`
        /// is new; false = the channel must restart.
        static bool switchSenders(Entry& entry, config::ChannelConfig const& ch);
        [[nodiscard]] std::vector<ChannelView> views() const; // _mutex held
        /// Two channels with one label cannot be told apart in the logs and
        /// in NMOS: warns when that is new (_mutex held).
        void checkLabels();
        std::optional<std::string> validateAgainstCard(config::ChannelConfig const& ch) const;

        config::Config _globalCfg; // stable snapshot (global part only used)
        dl::ICard& _card;
        mxlbridge::Domain& _domain;
        ops::Registry& _metrics;

        mutable std::mutex _mutex;
        std::map<int, Entry> _entries;
        bool _started = false;
        std::string _duplicateLabels; // the last warning
        std::function<void(int, InputChannel::RuntimeFlows const&)> _runtimeFlows;
        std::function<void(std::vector<config::ChannelConfig> const&)> _channelsChanged;
    };
}
