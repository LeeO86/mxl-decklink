// SPDX-License-Identifier: MIT
// The only place that parses JSON: picojson recurses once per level and has no
// limit, so very deep input would overflow the stack.
#pragma once

#include <iterator>
#include <istream>
#include <string>

#include <picojson/picojson.h>

namespace mxldl::json
{
    constexpr int kMaxDepth = 64;

    /// True when more than kMaxDepth arrays/objects are open at once; brackets
    /// inside strings do not count.
    inline bool tooDeep(std::string const& text)
    {
        int depth = 0;
        bool inString = false;
        for (std::size_t i = 0; i < text.size(); ++i)
        {
            char const c = text[i];
            if (inString)
            {
                if (c == '\\')
                {
                    ++i;
                }
                else if (c == '"')
                {
                    inString = false;
                }
            }
            else if (c == '"')
            {
                inString = true;
            }
            else if (c == '[' || c == '{')
            {
                if (++depth > kMaxDepth)
                {
                    return true;
                }
            }
            else if (c == ']' || c == '}')
            {
                --depth;
            }
        }
        return false;
    }

    /// Like picojson::parse: empty on success, else the error.
    inline std::string parse(picojson::value& out, std::string const& text)
    {
        if (tooDeep(text))
        {
            return "nested deeper than " + std::to_string(kMaxDepth) + " levels";
        }
        return picojson::parse(out, text);
    }

    inline std::string parse(picojson::value& out, std::istream& in)
    {
        return json::parse(out, std::string(std::istreambuf_iterator<char>(in), {}));
    }
}
