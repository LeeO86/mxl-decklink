// SPDX-License-Identifier: MIT
// Watch of the threads that must keep moving (SPECIFICATION.md §7.1 /livez).
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace mxldl::util
{
    /// One watched thread or callback. It is watched from a beat() on and not
    /// after a rest(): during a start, a stop, or while no callback runs.
    class Heartbeat
    {
    public:
        explicit Heartbeat(std::string name)
            : _name(std::move(name))
        {
            std::lock_guard const lock{mutex()};
            all().push_back(this);
        }

        ~Heartbeat()
        {
            std::lock_guard const lock{mutex()};
            all().erase(std::remove(all().begin(), all().end(), this), all().end());
        }

        Heartbeat(Heartbeat const&) = delete;
        Heartbeat& operator=(Heartbeat const&) = delete;

        void beat()
        {
            _lastNs.store(nowNs());
        }

        void rest()
        {
            _lastNs.store(0);
        }

        /// For a callback: watched while it runs.
        struct Running
        {
            explicit Running(Heartbeat& heartbeat)
                : heartbeat(heartbeat)
            {
                heartbeat.beat();
            }
            ~Running()
            {
                heartbeat.rest();
            }
            Running(Running const&) = delete;
            Running& operator=(Running const&) = delete;
            Heartbeat& heartbeat;
        };

        /// The names of all that did not move for `limit`. Takes no lock that
        /// a watched thread can hold.
        static std::vector<std::string> stalled(std::chrono::nanoseconds limit = std::chrono::seconds(10))
        {
            std::vector<std::string> names;
            std::lock_guard const lock{mutex()};
            auto const now = nowNs();
            for (auto const* h : all())
            {
                auto const last = h->_lastNs.load();
                if (last != 0 && now - last > limit.count())
                {
                    names.push_back(h->_name);
                }
            }
            return names;
        }

    private:
        // Not CLOCK_TAI: it can jump.
        static std::int64_t nowNs()
        {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }

        static std::mutex& mutex()
        {
            static std::mutex m;
            return m;
        }

        static std::vector<Heartbeat*>& all()
        {
            static std::vector<Heartbeat*> list;
            return list;
        }

        std::string const _name;
        std::atomic<std::int64_t> _lastNs{0};
    };
}
