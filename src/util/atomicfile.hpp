// SPDX-License-Identifier: MIT
// State files: replaced atomically and durably.
#pragma once

#include <string>

namespace mxldl::util
{
    /// Writes and fsyncs a temp file, renames it over `path` and fsyncs the
    /// directory. Empty on success, else the error; `path` is then unchanged.
    std::string writeFileAtomic(std::string const& path, std::string const& text);
}
