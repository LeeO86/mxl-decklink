// SPDX-License-Identifier: MIT
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>

#include <unistd.h>

#include <doctest/doctest.h>
#include <mxl/flowinfo.h>

#include "config/config.hpp"
#include "mxlbridge/domainscan.hpp"
#include "nmos/routing.hpp"
#include "util/uuid.hpp"

using namespace mxldl;

namespace
{
    config::EnvReader envOf(std::map<std::string, std::string> vars)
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
}

TEST_CASE("NMOS legs are stable and activations retarget one MXL flow")
{
    auto const cfg = config::loadConfig(envOf({
        {"MXL_DECKLINK_CARD_ID", "0xa1b2c3d4"},
        {"CH0_DIRECTION", "input"},
        {"CH0_SUBDEVICE_INDEX", "0"},
        {"CH0_VIDEO_MODE", "HD1080p50"},
        {"CH0_MXL_VIDEO_FLOW_ID", "5fbec3b1-1b0f-417d-9059-8b94a47197ed"},
        {"CH0_AF0_FLOW_ID", "b3bb5be7-9fe9-4324-a5bb-4c70e1084449"},
        {"CH0_AF0_CHANNEL_COUNT", "2"},
        {"CH0_AF0_MAP", "0,1"},
        {"CH1_DIRECTION", "output"},
        {"CH1_SUBDEVICE_INDEX", "1"},
        {"CH1_VIDEO_MODE", "HD1080p50"},
        {"CH1_MXL_VIDEO_FLOW_ID", "00000000-0000-0000-0000-000000000000"},
        {"CH1_AF0_FLOW_ID", "00000000-0000-0000-0000-000000000000"},
        {"CH1_AF0_CHANNEL_COUNT", "2"},
        {"CH1_AF0_MAP", "0,1"},
    }));
    constexpr std::uint32_t card = 0xa1b2c3d4;
    auto const legs = nmosroute::enumerateLegs(cfg, card);
    REQUIRE(legs.size() == 4);
    CHECK(legs[0].sender);
    CHECK(legs[2].sender == false);
    CHECK(nmosroute::enumerateLegs(cfg, card)[0].id == legs[0].id);
    CHECK(nmosroute::nodeIdForCard(card) == nmosroute::stableId(card, "node"));

    auto const domainDir = std::filesystem::temp_directory_path() / ("mxldl-nmos-dom-" + std::to_string(::getpid()));
    std::filesystem::create_directories(domainDir);
    std::vector<nmosroute::DomainBinding> domains{{"11111111-1111-4111-8111-111111111111", domainDir.string()}};
    auto channels = cfg.channels;

    nmosroute::Activation enableReceiver;
    enableReceiver.legId = legs[2].id;
    enableReceiver.masterEnable = true;
    enableReceiver.domainId = domains[0].id;
    enableReceiver.flowId = "5fbec3b1-1b0f-417d-9059-8b94a47197ed";
    CHECK_FALSE(nmosroute::applyActivation(channels, legs, enableReceiver, domains, domainDir.string()).has_value());
    CHECK(channels[1].videoMxlActive);
    CHECK(channels[1].videoFlowId.toString() == "5fbec3b1-1b0f-417d-9059-8b94a47197ed");
    CHECK(channels[1].readerDomainPath.empty());

    nmosroute::Activation disableSender = enableReceiver;
    disableSender.legId = legs[0].id;
    disableSender.masterEnable = false;
    disableSender.flowId.reset();
    CHECK_FALSE(nmosroute::applyActivation(channels, legs, disableSender, domains, domainDir.string()).has_value());
    CHECK_FALSE(channels[0].videoMxlActive);
    CHECK(channels[0].videoFlowId.toString() == "5fbec3b1-1b0f-417d-9059-8b94a47197ed");

    nmosroute::Activation missing;
    missing.legId = legs[2].id;
    missing.masterEnable = true;
    missing.domainId = "22222222-2222-4222-8222-222222222222";
    missing.flowId = "5fbec3b1-1b0f-417d-9059-8b94a47197ed";
    CHECK(nmosroute::applyActivation(channels, legs, missing, domains, domainDir.string()).has_value());
    std::filesystem::remove_all(domainDir);
}

TEST_CASE("NMOS_SEED ids are stable and independent of the card id")
{
    auto cfg = config::loadConfig(envOf({
        {"NMOS_SEED", "studio-1-decklink"},
        {"CH0_DIRECTION", "input"},
        {"CH0_SUBDEVICE_INDEX", "0"},
        {"CH0_VIDEO_MODE", "HD1080p50"},
        {"CH0_AUDIO_ENABLE", "false"},
        {"CH0_MXL_VIDEO_FLOW_ID", "5fbec3b1-1b0f-417d-9059-8b94a47197ed"},
    }));
    auto const a = nmosroute::nodeIdFor(cfg, 1);
    auto const b = nmosroute::nodeIdFor(cfg, 2);
    CHECK(a == b);
    CHECK(a == nmosroute::idFromSeed("studio-1-decklink", "node"));
    CHECK(nmosroute::idFromSeed("studio-1-decklink", "node") != nmosroute::idFromSeed("studio-1-decklink", "device"));
}

TEST_CASE("adoptOutputDomain refuses to overwrite a different id")
{
    namespace fs = std::filesystem;
    auto const root = fs::temp_directory_path() / ("mxldl-adopt-" + std::to_string(::getpid()));
    fs::create_directories(root);
    auto const created = mxlbridge::adoptOutputDomain({root.string(), "11111111-1111-4111-8111-111111111111", std::nullopt});
    CHECK(created == "11111111-1111-4111-8111-111111111111");
    auto const again = mxlbridge::adoptOutputDomain({root.string(), std::nullopt, 50'000'000ULL});
    CHECK(again == created);
    CHECK(fs::exists(root / "options.json"));
    CHECK_THROWS_AS(mxlbridge::adoptOutputDomain({root.string(), "22222222-2222-4222-8222-222222222222", std::nullopt}), std::runtime_error);
    fs::remove_all(root);
}

TEST_CASE("ensureDomainId writes a stable domain_def.json")
{
    namespace fs = std::filesystem;
    auto const root = fs::temp_directory_path() / ("mxldl-domain-" + std::to_string(::getpid()));
    fs::create_directories(root);
    auto const first = mxlbridge::ensureDomainId(root.string());
    auto const second = mxlbridge::ensureDomainId(root.string());
    CHECK(first == second);
    CHECK(util::parseUuid(first).has_value());
    std::ifstream in(root / "domain_def.json");
    std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(body.find("\"tags\"") != std::string::npos);
    fs::remove_all(root);
}
TEST_CASE("of an origin and its mirror with one domain id, the directory with the newest data of the flow is read")
{
    auto const root = std::filesystem::temp_directory_path() / ("mxldl-double-" + std::to_string(::getpid()));
    std::string const flow = "5fbec3b1-1b0f-417d-9059-8b94a47197ed";
    auto const write = [&](char const* dir, std::uint64_t head) {
        mxlFlowInfo info{};
        info.version = 1;
        info.runtime.headIndex = head;
        std::filesystem::create_directories(root / dir / (flow + ".mxl-flow"));
        std::ofstream(root / dir / (flow + ".mxl-flow") / "data", std::ios::binary).write(reinterpret_cast<char const*>(&info), sizeof info);
    };
    std::filesystem::create_directories(root / "origin");
    write("mirror", 1000);
    std::string const id = "11111111-1111-4111-8111-111111111111";
    std::vector<nmosroute::DomainBinding> const domains = {{id, root / "origin"}, {id, root / "mirror"}};
    CHECK(nmosroute::findDomain(domains, id, flow)->path == (root / "mirror").string());
    CHECK(nmosroute::findDomain(domains, id)->path == (root / "origin").string());
    write("origin", 900); // files left by a killed writer
    CHECK(nmosroute::findDomain(domains, id, flow)->path == (root / "mirror").string());
    write("origin", 1100);
    CHECK(nmosroute::findDomain(domains, id, flow)->path == (root / "origin").string());
    CHECK(nmosroute::findDomain(domains, "22222222-2222-4222-8222-222222222222", flow) == nullptr);
    // The directory in use counts for senders (no flow), and for receivers only while it is live.
    CHECK(nmosroute::findDomain(domains, id, std::nullopt, root / "mirror")->path == (root / "mirror").string());
    CHECK(nmosroute::findDomain(domains, id, flow, root / "mirror")->path == (root / "origin").string());

    // A sender goes off and on in its own domain, although a mirror with the same id is listed first.
    config::ChannelConfig in;
    in.direction = config::Direction::Input;
    in.videoFlowId = *util::parseUuid(flow);
    config::Config cfg;
    cfg.nmosSeed = "double";
    cfg.channels = {in};
    auto const legs = nmosroute::enumerateLegs(cfg, 1);
    for (bool const on : {false, true})
    {
        auto channels = cfg.channels;
        CHECK_FALSE(nmosroute::applyActivation(channels, legs, {legs[0].id, on, id, flow}, domains, root / "mirror"));
        CHECK(channels[0].videoMxlActive == on);
    }
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST_CASE("an edit in the web UI keeps the routes it does not touch")
{
    util::Uuid const own = *util::parseUuid("11111111-1111-4111-8111-111111111111");
    util::Uuid const routed = *util::parseUuid("22222222-2222-4222-8222-222222222222");
    config::ChannelConfig out;
    out.index = 1;
    out.direction = config::Direction::Output;
    out.videoFlowId = own; // from the environment
    out.audioFlows.push_back({});
    out.audioFlows[0].flowId = own;
    std::vector<config::ChannelConfig> const before = {out};
    auto running = before; // routed over IS-05 since
    running[0].videoFlowId = routed;
    running[0].readerDomainPath = "/dev/shm/mxl/other";
    running[0].audioFlows[0].flowId = routed;
    running[0].audioFlows[0].readerDomainPath = "/dev/shm/mxl/other";

    auto after = before;
    after[0].label = "renamed";
    config::ChannelConfig added;
    added.index = 2;
    after.push_back(added);
    auto kept = nmosroute::keepRoutes(before, after, running);
    REQUIRE(kept.size() == 2);
    CHECK(kept[0].label == "renamed");
    kept[0].label = running[0].label;
    CHECK(kept[0] == running[0]);
    CHECK(kept[1] == added);

    // The video flow is assigned in the UI: only that leg follows the edit.
    util::Uuid const assigned = *util::parseUuid("33333333-3333-4333-8333-333333333333");
    after[0].videoFlowId = assigned;
    kept = nmosroute::keepRoutes(before, after, running);
    CHECK(kept[0].videoFlowId == assigned);
    CHECK(kept[0].readerDomainPath.empty());
    CHECK(kept[0].audioFlows[0] == running[0].audioFlows[0]);
}

TEST_CASE("the id of another NMOS resource is no flow id for a sender: an edit is refused, a saved one is replaced at the start")
{
    config::Config cfg;
    cfg.nmosSeed = "conflict";
    config::ChannelConfig in;
    in.direction = config::Direction::Input;
    in.videoFlowId = *util::parseUuid("11111111-1111-4111-8111-111111111111");
    in.audioEnable = false;
    cfg.channels = {in};
    CHECK(nmosroute::replaceConflictingFlowIds(cfg, 1).empty());
    auto const ids = nmosroute::resourceIds(cfg, 1);
    CHECK(ids.size() == 4); // node, device, source, sender
    for (auto const& id : ids)
    {
        CAPTURE(id);
        auto bad = cfg;
        bad.channels[0].videoFlowId = *util::parseUuid(id);
        CHECK(nmosroute::flowIdConflict(cfg, bad, 1));
        CHECK_FALSE(nmosroute::flowIdConflict(bad, bad, 1)); // does not block other edits
        auto again = bad;
        CHECK(nmosroute::replaceConflictingFlowIds(bad, 1) == std::vector<std::string>{id});
        CHECK_FALSE(ids.contains(bad.channels[0].videoFlowId.toString()));
        CHECK(nmosroute::replaceConflictingFlowIds(again, 1).size() == 1);
        CHECK(again.channels[0].videoFlowId == bad.channels[0].videoFlowId); // stable
    }
}
