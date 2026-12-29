// SPDX-License-Identifier: MIT
#include "housekeeping.hpp"

#include <chrono>
#include <map>

#include "util/threading.hpp"

namespace mxldl::ops
{
    Housekeeping::Housekeeping(config::Config const& cfg, channel::ChannelManager& channels, mxlbridge::Domain& domain, Registry& metrics)
        : _cfg(cfg)
        , _channels(channels)
        , _domain(domain)
        , _metrics(metrics)
    {}

    Housekeeping::~Housekeeping()
    {
        stop();
    }

    void Housekeeping::start()
    {
        _running.store(true);
        _thread = std::thread([this] {
            util::setThreadName("housekeeping");
            loop();
        });
    }

    void Housekeeping::stop()
    {
        _running.store(false);
        if (_thread.joinable())
        {
            _thread.join();
        }
    }

    void Housekeeping::loop()
    {
        int gcCountdown = 0;
        std::map<int, Labels> activeFlow; // per channel: the series that is 1
        while (_running.load())
        {
            _heartbeat.beat();

            // §3.8: publish the active video flow UUID as an info metric.
            for (auto const& v : _channels.housekeeping())
            {
                Labels labels = {
                    {"channel_index", std::to_string(v.cfg.index)},
                    {"channel_label", v.cfg.label},
                    {"direction", config::directionName(v.cfg.direction)},
                    {"flow_id", v.activeVideoFlowId},
                };
                auto const flowGauge = [this](Labels const& l) -> Gauge& {
                    return _metrics.gauge("mxl_decklink_active_video_flow_id", "Active video flow UUID (info metric: 1 = active, 0 = a former flow or its sender is off)", l);
                };
                auto& last = activeFlow[v.cfg.index];
                if (!last.empty() && last != labels)
                {
                    flowGauge(last).set(0.0);
                }
                bool const written = v.cfg.direction == config::Direction::Output || v.cfg.videoMxlActive;
                flowGauge(labels).set(written ? 1.0 : 0.0);
                last = std::move(labels);
            }

            // §2.2/mxl.h: periodic stale-flow garbage collection (~60 s).
            if (--gcCountdown <= 0)
            {
                _heartbeat.rest(); // removing old flows may take long
                _domain.garbageCollect();
                _heartbeat.beat();
                gcCountdown = 60;
            }

            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        _heartbeat.rest();
    }
}
