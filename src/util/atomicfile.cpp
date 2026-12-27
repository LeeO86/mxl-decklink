// SPDX-License-Identifier: MIT
#include "util/atomicfile.hpp"

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <system_error>

#include <fcntl.h>
#include <unistd.h>

namespace mxldl::util
{
    namespace
    {
        /// Writes `text` to `path` and flushes it to the disk. Empty on
        /// success, else the error.
        std::string writeDurably(std::string const& path, std::string const& text)
        {
            int const fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
            if (fd < 0)
            {
                return "cannot open " + path + ": " + std::strerror(errno);
            }
            std::size_t done = 0;
            while (done < text.size())
            {
                auto const n = ::write(fd, text.data() + done, text.size() - done);
                if (n < 0 && errno == EINTR)
                {
                    continue;
                }
                if (n <= 0)
                {
                    auto const err = std::string("cannot write ") + path + ": " + std::strerror(errno);
                    ::close(fd);
                    return err;
                }
                done += static_cast<std::size_t>(n);
            }
            if (::fsync(fd) != 0)
            {
                auto const err = std::string("fsync ") + path + ": " + std::strerror(errno);
                ::close(fd);
                return err;
            }
            ::close(fd);
            return {};
        }

        /// The rename itself is durable only once its directory is synced.
        void syncDirectory(std::filesystem::path const& dir)
        {
            int const fd = ::open(dir.empty() ? "." : dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (fd >= 0)
            {
                (void)::fsync(fd);
                ::close(fd);
            }
        }
    }

    std::string writeFileAtomic(std::string const& path, std::string const& text)
    {
        auto const tmp = path + ".tmp";
        std::error_code ec;
        auto failed = writeDurably(tmp, text);
        if (failed.empty())
        {
            std::filesystem::rename(tmp, path, ec);
            if (ec)
            {
                failed = "cannot replace " + path + ": " + ec.message();
            }
        }
        if (!failed.empty())
        {
            std::filesystem::remove(tmp, ec);
            return failed;
        }
        syncDirectory(std::filesystem::path(path).parent_path());
        return {};
    }
}
