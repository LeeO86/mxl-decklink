// SPDX-License-Identifier: MIT
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>

#include <csignal>
#include <sys/resource.h>
#include <unistd.h>

#include <doctest/doctest.h>

#include "config/store.hpp"

using namespace mxldl;
using namespace mxldl::config;

namespace
{
    struct TempDir
    {
        std::filesystem::path path;

        TempDir()
        {
            path = std::filesystem::temp_directory_path() / ("mxldl-store-" + std::to_string(::getpid()) + "-" + std::to_string(counter()++));
            std::filesystem::create_directories(path);
        }

        ~TempDir()
        {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }

        static int& counter()
        {
            static int c = 0;
            return c;
        }
    };

    EnvReader envOf(std::map<std::string, std::string> vars)
    {
        return [vars = std::move(vars)](std::string const& name) -> std::optional<std::string> {
            auto const it = vars.find(name);
            if (it == vars.end())
            {
                return std::nullopt;
            }
            return it->second;
        };
    }

    std::map<std::string, std::string> baseEnv(std::string const& configFile)
    {
        return {
            {"MXL_DECKLINK_CARD_ID", "0xa1b2c3d4"},
            {"MXL_CONFIG_FILE", configFile},
            {"CH0_DIRECTION", "input"},
            {"CH0_SUBDEVICE_INDEX", "0"},
            {"CH0_MXL_VIDEO_FLOW_ID", "5fbec3b1-1b0f-417d-9059-8b94a47197ed"},
            {"CH0_AF0_FLOW_ID", "b3bb5be7-9fe9-4324-a5bb-4c70e1084449"},
            {"CH0_AF0_CHANNEL_COUNT", "2"},
            {"CH0_AF0_MAP", "0,1"},
        };
    }
}

TEST_CASE("missing config file is not an error; store persists on update (§4.5)")
{
    TempDir tmp;
    auto const file = (tmp.path / "cfg.json").string();
    ConfigStore store(envOf(baseEnv(file)));

    CHECK(store.hasFileLayer());
    CHECK_FALSE(std::filesystem::exists(file));
    auto const cfg = store.effectiveConfig();
    CHECK(cfg.channels.size() == 1);

    // Add a channel via the file layer.
    auto const result = store.update({
        {"CH1_DIRECTION", "output"},
        {"CH1_SUBDEVICE_INDEX", "1"},
        {"CH1_VIDEO_MODE", "HD1080p50"},
        {"CH1_MXL_VIDEO_FLOW_ID", "0e635152-e501-4d4e-bb87-9f3fe05eb79a"},
        {"CH1_AF0_FLOW_ID", "9126cc2f-4c26-4c9b-a6cd-93c4381c9be5"},
        {"CH1_AF0_CHANNEL_COUNT", "2"},
        {"CH1_AF0_MAP", "0,1"},
    });
    REQUIRE(std::holds_alternative<ConfigStore::UpdateResult>(result));
    auto const& updated = std::get<ConfigStore::UpdateResult>(result);
    CHECK(updated.config.channels.size() == 2);
    CHECK(std::filesystem::exists(file));

    // A fresh store must read the same state back.
    ConfigStore store2(envOf(baseEnv(file)));
    CHECK(store2.effectiveConfig().channels.size() == 2);
    CHECK(store2.sourceOf("CH1_DIRECTION") == SettingSource::File);
    CHECK(store2.sourceOf("CH0_DIRECTION") == SettingSource::Env);
    CHECK(store2.sourceOf("LOG_LEVEL") == SettingSource::Default);
}

TEST_CASE("a write that fails half way (full disk) keeps the good config file")
{
    TempDir tmp;
    auto const file = (tmp.path / "cfg.json").string();
    ConfigStore store(envOf(baseEnv(file)));
    REQUIRE(std::holds_alternative<ConfigStore::UpdateResult>(store.update({{"CH0_LABEL", "good"}})));

    // A file size limit fails the write after a few bytes, as a full disk does.
    rlimit old{};
    ::getrlimit(RLIMIT_FSIZE, &old);
    auto const handler = ::signal(SIGXFSZ, SIG_IGN);
    rlimit const tiny{8, old.rlim_max};
    ::setrlimit(RLIMIT_FSIZE, &tiny);
    auto const result = store.update({{"CH0_LABEL", "lost"}});
    ::setrlimit(RLIMIT_FSIZE, &old);
    ::signal(SIGXFSZ, handler);

    CHECK(std::holds_alternative<std::string>(result));
    CHECK(store.effectiveValue("CH0_LABEL") == "good");
    CHECK(ConfigStore(envOf(baseEnv(file))).effectiveValue("CH0_LABEL") == "good");
    CHECK_FALSE(std::filesystem::exists(file + ".tmp"));
}

TEST_CASE("env overrides file and is immutable through the store (§7.5.2)")
{
    TempDir tmp;
    auto const file = (tmp.path / "cfg.json").string();
    {
        std::ofstream out(file);
        out << R"({"CH0_LABEL": "from-file", "LOG_LEVEL": "debug"})";
    }
    auto env = baseEnv(file);
    env["CH0_LABEL"] = "from-env";
    ConfigStore store(envOf(env));

    CHECK(store.effectiveValue("CH0_LABEL") == "from-env");
    CHECK(store.sourceOf("CH0_LABEL") == SettingSource::Env);
    CHECK(store.effectiveValue("LOG_LEVEL") == "debug");
    CHECK(store.effectiveConfig().channels[0].label == "from-env");

    auto const rejected = store.update({{"CH0_LABEL", "changed"}});
    REQUIRE(std::holds_alternative<std::string>(rejected));
    CHECK(std::get<std::string>(rejected).find("environment variable") != std::string::npos);
}

TEST_CASE("invalid merges are rejected atomically (§4.5)")
{
    TempDir tmp;
    auto const file = (tmp.path / "cfg.json").string();
    ConfigStore store(envOf(baseEnv(file)));

    // Duplicate writer UUID with CH0 → §4.3 violation.
    auto const rejected = store.update({
        {"CH2_DIRECTION", "input"},
        {"CH2_SUBDEVICE_INDEX", "2"},
        {"CH2_MXL_VIDEO_FLOW_ID", "5fbec3b1-1b0f-417d-9059-8b94a47197ed"},
        {"CH2_AF0_FLOW_ID", "169feb2c-3fae-42a5-ae2e-f6f8cbce29cf"},
        {"CH2_AF0_CHANNEL_COUNT", "2"},
        {"CH2_AF0_MAP", "0,1"},
    });
    REQUIRE(std::holds_alternative<std::string>(rejected));
    CHECK_FALSE(std::filesystem::exists(file)); // nothing persisted
    CHECK(store.effectiveConfig().channels.size() == 1);
}

TEST_CASE("a new video mode of an input gives its video and ANC flow new ids; the audio ids and ids of the environment stay")
{
    TempDir tmp;
    auto const file = (tmp.path / "cfg.json").string();
    std::string const videoId = "169feb2c-3fae-42a5-ae2e-f6f8cbce29cf";
    std::string const ancId = "7c0e8a53-0c0c-4f5a-8a55-0b8f3f2d9c11";
    std::string const audioId = "2f0c7c43-7f3e-4b0e-9d1b-0f6f2a1b7d22";
    ConfigStore store(envOf(baseEnv(file)));
    REQUIRE(std::holds_alternative<ConfigStore::UpdateResult>(store.update({
        {"CH1_DIRECTION", "input"},
        {"CH1_SUBDEVICE_INDEX", "1"},
        {"CH1_VIDEO_MODE", "HD1080p50"},
        {"CH1_MXL_VIDEO_FLOW_ID", videoId},
        {"CH1_VIDEO_ANC_ENABLE", "true"},
        {"CH1_MXL_ANC_FLOW_ID", ancId},
        {"CH1_AF0_FLOW_ID", audioId},
        {"CH1_AF0_CHANNEL_COUNT", "2"},
        {"CH1_AF0_MAP", "0,1"},
    })));
    auto const id = [&](std::string const& key) { return *store.effectiveValue(key); };
    CHECK(id("CH1_MXL_VIDEO_FLOW_ID") == videoId);

    auto const refused = [&](std::map<std::string, std::optional<std::string>> const& changes) {
        auto const before = store.exportDocument();
        auto const result = store.update(changes);
        return std::holds_alternative<std::string>(result) && std::get<std::string>(result).find("had another video mode") != std::string::npos &&
               store.exportDocument() == before;
    };

    auto const backup = store.exportDocument();
    auto const result = store.update({{"CH1_VIDEO_MODE", "HD1080p25"}});
    REQUIRE(std::holds_alternative<ConfigStore::UpdateResult>(result));
    auto const second = id("CH1_MXL_VIDEO_FLOW_ID");
    CHECK(second != videoId);
    CHECK(std::get<ConfigStore::UpdateResult>(result).config.channels[1].videoFlowId.toString() == second);
    CHECK(id("CH1_MXL_ANC_FLOW_ID") != ancId);
    CHECK(id("CH1_AF0_FLOW_ID") == audioId);
    CHECK(ConfigStore(envOf(baseEnv(file))).effectiveValue("CH1_MXL_VIDEO_FLOW_ID") == second);

    // The same request, and one with the present id, change nothing.
    for (std::map<std::string, std::optional<std::string>> const& again :
        {std::map<std::string, std::optional<std::string>>{{"CH1_VIDEO_MODE", "HD1080p25"}}, {{"CH1_VIDEO_MODE", "HD1080p25"}, {"CH1_MXL_VIDEO_FLOW_ID", second}}})
    {
        auto const same = store.update(again);
        REQUIRE(std::holds_alternative<ConfigStore::UpdateResult>(same));
        CHECK(std::get<ConfigStore::UpdateResult>(same).changedKeys.empty());
    }
    // An id that already had another format is refused, each time.
    for (int i = 0; i < 2; ++i)
    {
        CHECK(refused({{"CH1_VIDEO_MODE", "HD1080p25"}, {"CH1_MXL_VIDEO_FLOW_ID", videoId}}));
        CHECK(refused({{"CH1_VIDEO_MODE", "HD720p50"}, {"CH1_MXL_VIDEO_FLOW_ID", second}}));
        CHECK(refused({{"CH1_VIDEO_MODE", "HD720p50"}, {"CH1_MXL_ANC_FLOW_ID", id("CH1_MXL_ANC_FLOW_ID")}}));
    }
    // A backup of before the change brings back the old mode with its id.
    REQUIRE(std::holds_alternative<ConfigStore::UpdateResult>(store.importDocument(backup)));
    CHECK(id("CH1_VIDEO_MODE") == "HD1080p50");
    CHECK(id("CH1_MXL_VIDEO_FLOW_ID") == videoId);
    CHECK(id("CH1_MXL_ANC_FLOW_ID") == ancId);
    REQUIRE(std::holds_alternative<ConfigStore::UpdateResult>(store.update({{"CH1_VIDEO_MODE", "HD1080p25"}})));
    CHECK(refused({{"CH1_VIDEO_MODE", "HD1080p25"}, {"CH1_MXL_VIDEO_FLOW_ID", videoId}}));
    // The same with a request.
    REQUIRE(std::holds_alternative<ConfigStore::UpdateResult>(
        store.update({{"CH1_VIDEO_MODE", "HD1080p50"}, {"CH1_MXL_VIDEO_FLOW_ID", videoId}, {"CH1_MXL_ANC_FLOW_ID", ancId}})));
    CHECK(id("CH1_MXL_VIDEO_FLOW_ID") == videoId);

    // A new one is taken.
    std::string const own = "3d1a1f0e-52a5-4f5e-9d0b-5a3b7c1e2f44";
    REQUIRE(std::holds_alternative<ConfigStore::UpdateResult>(store.update({{"CH1_VIDEO_MODE", "HD720p50"}, {"CH1_MXL_VIDEO_FLOW_ID", own}})));
    CHECK(id("CH1_MXL_VIDEO_FLOW_ID") == own);

    // An id of the environment stays (warning in the log).
    REQUIRE(std::holds_alternative<ConfigStore::UpdateResult>(store.update({{"CH0_VIDEO_MODE", "HD720p50"}})));
    CHECK(id("CH0_MXL_VIDEO_FLOW_ID") == "5fbec3b1-1b0f-417d-9059-8b94a47197ed");
}

TEST_CASE("unknown file keys are rejected at load (§4.5)")
{
    TempDir tmp;
    auto const file = (tmp.path / "cfg.json").string();
    {
        std::ofstream out(file);
        out << R"({"CH0_TYPO_KEY": "x"})";
    }
    CHECK_THROWS_AS(ConfigStore(envOf(baseEnv(file))), ConfigError);
}

TEST_CASE("unset removes file keys; env block renders the effective config")
{
    TempDir tmp;
    auto const file = (tmp.path / "cfg.json").string();
    ConfigStore store(envOf(baseEnv(file)));

    auto r1 = store.update({{"CH0_LABEL", "cam-1"}});
    REQUIRE(std::holds_alternative<ConfigStore::UpdateResult>(r1));
    CHECK(store.effectiveValue("CH0_LABEL") == "cam-1");
    CHECK(store.renderEnvBlock().find("CH0_LABEL=cam-1\n") != std::string::npos);
    CHECK(store.renderEnvBlock().find("MXL_DECKLINK_CARD_ID=0xa1b2c3d4\n") != std::string::npos);

    auto r2 = store.update({{"CH0_LABEL", std::nullopt}});
    REQUIRE(std::holds_alternative<ConfigStore::UpdateResult>(r2));
    CHECK_FALSE(store.effectiveValue("CH0_LABEL").has_value());
}

TEST_CASE("default config file lives under CONFIG_DIR")
{
    TempDir tmp;
    auto env = baseEnv("");
    env.erase("MXL_CONFIG_FILE");
    env["CONFIG_DIR"] = tmp.path.string();
    ConfigStore store(envOf(env));
    CHECK(store.hasFileLayer());
    CHECK(*store.filePath() == tmp.path.string() + "/mxl-decklink.json");
    auto const saved = store.update({{"CH0_LABEL", "x"}});
    REQUIRE(std::holds_alternative<ConfigStore::UpdateResult>(saved));
    auto const exported = store.exportDocument();
    CHECK(exported.find("CH0_LABEL") != std::string::npos);
    auto const imported = store.importDocument("{\"settings\":{\"CH0_LABEL\":\"cam\"}}");
    REQUIRE(std::holds_alternative<ConfigStore::UpdateResult>(imported));
    CHECK(store.effectiveValue("CH0_LABEL") == "cam");
}

TEST_CASE("a setting with two names: the environment wins over the file under either name, STATE_DIR holds the file")
{
    TempDir tmp;
    auto env = baseEnv("");
    env.erase("MXL_CONFIG_FILE");
    env["STATE_DIR"] = tmp.path.string();
    {
        ConfigStore store(envOf(env));
        CHECK(*store.filePath() == tmp.path.string() + "/mxl-decklink.json");
        REQUIRE(std::holds_alternative<ConfigStore::UpdateResult>(store.update({{"MXL_HISTORY_DURATION_MS", "300"}})));
        CHECK(std::holds_alternative<std::string>(store.update({{"MXL_HISTORY_DURATION_NS", "400000000"}}))); // both, different
    }
    env["MXL_HISTORY_DURATION_NS"] = "500000000";
    ConfigStore store(envOf(env));
    CHECK(store.effectiveConfig().historyDurationNs == 500'000'000ULL);
    CHECK(std::holds_alternative<std::string>(store.update({{"MXL_HISTORY_DURATION_MS", "250"}})));
    CHECK(std::holds_alternative<ConfigStore::UpdateResult>(store.update({{"MXL_HISTORY_DURATION_MS", std::nullopt}})));
}

TEST_CASE("global part comparison drives restart_required (§7.5.3)")
{
    TempDir tmp;
    auto const file = (tmp.path / "cfg.json").string();
    ConfigStore store(envOf(baseEnv(file)));
    auto const active = store.effectiveConfig();

    // Channel-only change: global part equal.
    auto r1 = store.update({{"CH0_LABEL", "cam-1"}});
    REQUIRE(std::holds_alternative<ConfigStore::UpdateResult>(r1));
    CHECK(globalPartEquals(std::get<ConfigStore::UpdateResult>(r1).config, active));

    // Global change: differs.
    auto r2 = store.update({{"SIGNAL_LOSS_TIMEOUT_S", "60"}});
    REQUIRE(std::holds_alternative<ConfigStore::UpdateResult>(r2));
    CHECK_FALSE(globalPartEquals(std::get<ConfigStore::UpdateResult>(r2).config, active));
}
