// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace mxldl::channel
{
    /// Tells when the supervisor thread of a channel hangs in a call, for
    /// example of the driver. Not for /livez: one bad channel must not restart
    /// the others.
    class SupervisorWatch
    {
    public:
        /// Longer than any normal step of a channel. Tests set a shorter one.
        static inline std::atomic<std::chrono::milliseconds> limit{std::chrono::seconds(60)};

        /// Supervisor thread, at each round. True when it had hung.
        bool moved()
        {
            _lastNs.store(nowNs());
            return _hangs.exchange(false);
        }

        /// Housekeeping thread.
        bool hangs()
        {
            auto const last = _lastNs.load();
            if (last != 0 && nowNs() - last > std::chrono::nanoseconds(limit.load()).count())
            {
                _hangs.store(true);
            }
            return _hangs.load();
        }

        /// Any thread: what the housekeeping found.
        [[nodiscard]] bool found() const
        {
            return _hangs.load();
        }

    private:
        static std::int64_t nowNs()
        {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }

        std::atomic<std::int64_t> _lastNs{0};
        std::atomic<bool> _hangs{false};
    };
}
