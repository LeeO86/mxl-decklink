// SPDX-License-Identifier: MIT
#include <sstream>
#include <string>

#include <doctest/doctest.h>

#include "util/json.hpp"

using namespace mxldl;

namespace
{
    std::string repeat(std::string const& s, int n)
    {
        std::string out;
        for (int i = 0; i < n; ++i)
        {
            out += s;
        }
        return out;
    }
}

TEST_CASE("JSON deeper than 64 levels is refused, not parsed")
{
    picojson::value v;
    CHECK(json::parse(v, repeat("[", 64) + repeat("]", 64)).empty());
    CHECK_FALSE(json::parse(v, repeat("[", 65) + repeat("]", 65)).empty());
    CHECK_FALSE(json::parse(v, repeat("[", 100000)).empty());
    CHECK_FALSE(json::parse(v, repeat("{\"a\":", 60000)).empty());
    std::istringstream file(repeat("[", 100000));
    CHECK_FALSE(json::parse(v, file).empty());

    // Many side by side, and brackets inside a string (also after an escaped quote), are fine.
    CHECK(json::parse(v, "[" + repeat("[],", 1000) + "{}]").empty());
    CHECK(json::parse(v, "[\"\\\"" + repeat("[", 1000) + "\"]").empty());
    CHECK(v.get<picojson::array>()[0].get<std::string>().size() == 1001);
}
