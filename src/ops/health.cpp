// SPDX-License-Identifier: MIT
#include "health.hpp"

#include "util/heartbeat.hpp"
#include "util/logging.hpp"
#include "util/taiclock.hpp"

namespace mxldl::ops
{
    HealthService::HealthService(config::Config const& cfg, channel::ChannelManager& channels, Registry& metrics)
        : _cfg(cfg)
        , _channels(channels)
        , _metrics(metrics)
    {}

    void HealthService::setRegistration(std::function<Registration()> registration)
    {
        _registration = std::move(registration);
    }

    HttpResponse HealthService::metricsText()
    {
        if (_registration)
        {
            _metrics.gauge("mxl_decklink_nmos_registered", "The NMOS node is registered with the registry (0/1)").set(_registration().now ? 1 : 0);
        }
        _metrics.gauge("mxl_decklink_timing_trusted", "CLOCK_TAI has the current TAI-UTC offset (0/1)").set(util::timingTrusted() ? 1 : 0);
        return {200, "text/plain; version=0.0.4; charset=utf-8", _metrics.render()};
    }

    HttpResponse HealthService::livez()
    {
        // §7.1: a thread that must move stands still, never a missing input,
        // registry or controller.
        std::string stalled;
        for (auto const& name : util::Heartbeat::stalled())
        {
            stalled += (stalled.empty() ? "" : ", ") + name;
        }
        {
            std::lock_guard const lock{_stalledMutex};
            if (stalled != _stalled)
            {
                _stalled = stalled;
                if (!stalled.empty())
                {
                    log::error("media_thread_stalled", {{"threads", stalled}, {"details", "did not move for 10 s"}});
                }
            }
        }
        if (!stalled.empty())
        {
            return {503, "text/plain; charset=utf-8", "stalled for 10 s: " + stalled + "\n"};
        }
        return {200, "text/plain; charset=utf-8", "ok\n"};
    }

    HttpResponse HealthService::readyz()
    {
        // §7.1: the flows exist and the node was registered once. A lost
        // signal, a missing source or a registry lost later is in the body
        // only.
        auto const channelsReady = _channels.readyCount();
        auto const registration = _registration ? _registration() : Registration{true, true};
        std::string reason;
        if (!registration.once)
        {
            reason = "nmos node is not registered";
        }
        else if (channelsReady < _cfg.minHealthyChannels)
        {
            reason = "channels without their MXL flows";
        }
        std::string body = "{\"ready\":" + std::string(reason.empty() ? "true" : "false");
        if (!reason.empty())
        {
            body += ",\"reason\":\"" + reason + "\"";
        }
        if (_registration)
        {
            body += ",\"nmos_registered\":" + std::string(registration.now ? "true" : "false");
        }
        body += ",\"timing_trusted\":" + std::string(util::timingTrusted() ? "true" : "false");
        body += ",\"ready_channels\":" + std::to_string(channelsReady) + ",\"required\":" + std::to_string(_cfg.minHealthyChannels) +
                ",\"channels\":[";
        bool first = true;
        for (auto const& v : _channels.channels())
        {
            if (!first)
            {
                body += ',';
            }
            first = false;
            body += "{\"index\":" + std::to_string(v.cfg.index) + ",\"label\":\"" + log::jsonEscape(v.cfg.label) + "\",\"state\":\"" +
                    channel::stateName(v.state) + "\"}";
        }
        body += "]}";
        return {reason.empty() ? 200 : 503, "application/json", body};
    }

    HttpResponse HealthService::statusz()
    {
        // §7.1: full report — always 200.
        std::string body = "{\"channels\":[";
        bool first = true;
        for (auto const& v : _channels.channels())
        {
            if (!first)
            {
                body += ',';
            }
            first = false;
            body += "{\"index\":" + std::to_string(v.cfg.index);
            body += ",\"label\":\"" + log::jsonEscape(v.cfg.label) + "\"";
            body += ",\"direction\":\"" + std::string(config::directionName(v.cfg.direction)) + "\"";
            body += ",\"subdevice_index\":" + std::to_string(v.cfg.subdeviceIndex);
            body += ",\"state\":\"" + std::string(channel::stateName(v.state)) + "\"";
            body += ",\"signal_locked\":" + std::string(v.signalLocked ? "true" : "false");
            body += ",\"active_video_mode\":\"" + log::jsonEscape(v.activeModeName) + "\"";
            body += ",\"last_frame_tai_ns\":" + std::to_string(v.lastFrameTaiNs);
            body += ",\"frames_total\":" + std::to_string(v.framesTotal);
            body += ",\"frames_dropped\":" + std::to_string(v.framesDropped);
            body += ",\"frames_repeated\":" + std::to_string(v.framesRepeated);
            body += ",\"read_offset_grains\":" + std::to_string(v.readOffsetGrains);
            if (v.cfg.direction == config::Direction::Output)
            {
                body += ",\"sdi_output\":" + dl::sdiOutputJson(v.sdiOutput);
            }
            body += ",\"reconnects\":" + std::to_string(v.reconnects);
            body += ",\"grains_committed\":" + std::to_string(v.grainsCommitted);
            body += ",\"active_video_flow_id\":\"" + v.activeVideoFlowId + "\"";
            if (v.cfg.direction == config::Direction::Input)
            {
                body += ",\"sender_enabled\":" + std::string(v.cfg.videoMxlActive ? "true" : "false");
                if (v.cfg.ancEnable)
                {
                    body += ",\"anc_sender_enabled\":" + std::string(v.cfg.ancMxlActive ? "true" : "false");
                }
            }
            body += ",\"audio\":{";
            body += "\"enabled\":" + std::string(v.cfg.audioEnable ? "true" : "false");
            body += ",\"deck_channel_count\":" + std::to_string(v.cfg.audioChannelCount);
            body += ",\"flow_count\":" + std::to_string(v.cfg.audioFlows.size());
            if (v.cfg.direction == config::Direction::Output)
            {
                body += ",\"decklink_buffered_audio_frames\":" + std::to_string(v.bufferedAudioFrames);
            }
            else
            {
                body += ",\"decklink_buffered_audio_frames\":null";
            }
            body += ",\"flows\":[";
            bool firstAf = true;
            for (auto const& af : v.cfg.audioFlows)
            {
                if (!firstAf)
                {
                    body += ',';
                }
                firstAf = false;
                body += "{\"index\":" + std::to_string(af.index);
                body += ",\"flow_id\":\"" + af.flowId.toString() + "\"";
                body += ",\"channel_count\":" + std::to_string(af.channelCount);
                body += ",\"unassigned\":" + std::string(af.flowId.isNil() ? "true" : "false");
                if (v.cfg.direction == config::Direction::Input)
                {
                    body += ",\"sender_enabled\":" + std::string(af.mxlActive ? "true" : "false");
                }
                body += ",\"map\":[";
                for (std::size_t i = 0; i < af.deckLinkChannels.size(); ++i)
                {
                    if (i > 0)
                    {
                        body += ',';
                    }
                    body += std::to_string(af.deckLinkChannels[i]);
                }
                body += "]}";
            }
            body += "]}";
            body += "}";
        }
        body += "]}";
        return {200, "application/json", body};
    }
}
