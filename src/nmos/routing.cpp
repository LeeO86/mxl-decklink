// SPDX-License-Identifier: MIT
#include "nmos/routing.hpp"

#include <algorithm>
#include <filesystem>

#include "mxlbridge/domainscan.hpp"
#include "util/uuid.hpp"

namespace mxldl::nmosroute
{
    namespace
    {
        util::Uuid cardSeed(std::uint32_t cardPersistentId)
        {
            util::Uuid seed{};
            seed.bytes[0] = static_cast<std::uint8_t>(cardPersistentId >> 24);
            seed.bytes[1] = static_cast<std::uint8_t>(cardPersistentId >> 16);
            seed.bytes[2] = static_cast<std::uint8_t>(cardPersistentId >> 8);
            seed.bytes[3] = static_cast<std::uint8_t>(cardPersistentId);
            seed.bytes[6] = 0x40;
            seed.bytes[8] = 0x80;
            return seed;
        }

        std::string idFor(util::Uuid const& seed, std::string const& name)
        {
            return util::deriveUuid(seed, name).toString();
        }

        std::string idNamed(config::Config const& cfg, std::uint32_t cardPersistentId, std::string const& name)
        {
            if (!cfg.nmosSeed.empty())
            {
                return idFromSeed(cfg.nmosSeed, name);
            }
            return idFor(cardSeed(cardPersistentId), name);
        }

        config::ChannelConfig* findChannel(std::vector<config::ChannelConfig>& channels, int index)
        {
            for (auto& ch : channels)
            {
                if (ch.index == index)
                {
                    return &ch;
                }
            }
            return nullptr;
        }
    }

    DomainBinding const* findDomain(std::vector<DomainBinding> const& domains, std::string const& id, std::optional<std::string> const& flowId,
        std::string const& inUse)
    {
        DomainBinding const* best = nullptr;
        std::optional<std::uint64_t> bestHead;
        for (auto const& d : domains)
        {
            if (d.id != id)
            {
                continue;
            }
            if (d.path == inUse && (!flowId || mxlbridge::flowIsLive(d.path, *flowId)))
            {
                return &d;
            }
            // An empty optional is less than any head.
            auto const head = flowId ? mxlbridge::flowHead(d.path, *flowId) : std::nullopt;
            if (best == nullptr || head > bestHead)
            {
                best = &d;
                bestHead = head;
            }
        }
        return best;
    }

    std::string stableId(std::uint32_t cardPersistentId, std::string const& name)
    {
        return idFor(cardSeed(cardPersistentId), name);
    }

    std::string idFromSeed(std::string const& seed, std::string const& name)
    {
        return util::uuidV5(util::uuidNamespaceDns(), "mxl-decklink/" + seed + "/" + name).toString();
    }

    std::string nodeIdForCard(std::uint32_t cardPersistentId)
    {
        return stableId(cardPersistentId, "node");
    }

    std::string nodeIdFor(config::Config const& cfg, std::uint32_t cardPersistentId)
    {
        return idNamed(cfg, cardPersistentId, "node");
    }

    std::vector<Leg> enumerateLegs(config::Config const& cfg, std::uint32_t cardPersistentId)
    {
        std::vector<Leg> legs;
        for (auto const& ch : cfg.channels)
        {
            bool const sender = ch.direction == config::Direction::Input;
            auto const role = sender ? std::string("sender") : std::string("receiver");
            auto const prefix = "ch" + std::to_string(ch.index) + "/";

            Leg video;
            video.id = idNamed(cfg, cardPersistentId, role + "/" + prefix + "video");
            video.channelIndex = ch.index;
            video.kind = LegKind::Video;
            video.sender = sender;
            video.sourceId = idNamed(cfg, cardPersistentId, "source/" + prefix + "video");
            video.initialFlowId = ch.videoFlowId.toString();
            legs.push_back(std::move(video));

            if (ch.audioEnable)
            {
                for (auto const& af : ch.audioFlows)
                {
                    auto const key = prefix + "audio" + std::to_string(af.index);
                    Leg audio;
                    audio.id = idNamed(cfg, cardPersistentId, role + "/" + key);
                    audio.channelIndex = ch.index;
                    audio.kind = LegKind::Audio;
                    audio.audioIndex = af.index;
                    audio.sender = sender;
                    audio.sourceId = idNamed(cfg, cardPersistentId, "source/" + key);
                    audio.initialFlowId = af.flowId.toString();
                    legs.push_back(std::move(audio));
                }
            }

            if (ch.ancEnable && ch.ancFlowId)
            {
                Leg anc;
                anc.id = idNamed(cfg, cardPersistentId, role + "/" + prefix + "anc");
                anc.channelIndex = ch.index;
                anc.kind = LegKind::Anc;
                anc.sender = sender;
                anc.sourceId = idNamed(cfg, cardPersistentId, "source/" + prefix + "anc");
                anc.initialFlowId = ch.ancFlowId->toString();
                legs.push_back(std::move(anc));
            }
        }
        return legs;
    }

    std::set<std::string> resourceIds(config::Config const& cfg, std::uint32_t cardPersistentId)
    {
        std::set<std::string> ids{idNamed(cfg, cardPersistentId, "node"), idNamed(cfg, cardPersistentId, "device")};
        for (auto const& leg : enumerateLegs(cfg, cardPersistentId))
        {
            ids.insert(leg.id);
            if (leg.sender)
            {
                ids.insert(leg.sourceId);
            }
        }
        return ids;
    }

    std::optional<std::string> flowIdConflict(config::Config const& before, config::Config const& after, std::uint32_t cardPersistentId)
    {
        auto const ids = resourceIds(after, cardPersistentId);
        auto const old = enumerateLegs(before, cardPersistentId);
        for (auto const& leg : enumerateLegs(after, cardPersistentId))
        {
            if (!leg.sender || !ids.contains(leg.initialFlowId))
            {
                continue;
            }
            // One that was there before does not block other changes; the start replaces it.
            bool const kept = std::any_of(old.begin(), old.end(), [&](Leg const& o) { return o.id == leg.id && o.initialFlowId == leg.initialFlowId; });
            if (!kept)
            {
                return "flow id " + leg.initialFlowId + " (channel " + std::to_string(leg.channelIndex) + ") is the id of another NMOS resource of this node";
            }
        }
        return std::nullopt;
    }

    std::vector<std::string> replaceConflictingFlowIds(config::Config& cfg, std::uint32_t cardPersistentId)
    {
        std::vector<std::string> replaced;
        auto const ids = resourceIds(cfg, cardPersistentId);
        for (auto const& leg : enumerateLegs(cfg, cardPersistentId))
        {
            if (!leg.sender || !ids.contains(leg.initialFlowId))
            {
                continue;
            }
            auto const flowId = *util::parseUuid(idNamed(cfg, cardPersistentId, "flow/" + leg.id));
            auto& ch = *findChannel(cfg.channels, leg.channelIndex);
            if (leg.kind == LegKind::Video)
            {
                ch.videoFlowId = flowId;
            }
            else if (leg.kind == LegKind::Anc)
            {
                ch.ancFlowId = flowId;
            }
            for (auto& af : ch.audioFlows)
            {
                if (leg.kind == LegKind::Audio && af.index == leg.audioIndex)
                {
                    af.flowId = flowId;
                }
            }
            replaced.push_back(leg.initialFlowId);
        }
        return replaced;
    }

    std::optional<std::string> applyActivation(std::vector<config::ChannelConfig>& channels, std::vector<Leg> const& legs, Activation const& activation,
        std::vector<DomainBinding> const& domains, std::string const& primaryDomainPath, bool requireDomainDirectory)
    {
        Leg const* leg = nullptr;
        for (auto const& candidate : legs)
        {
            if (candidate.id == activation.legId)
            {
                leg = &candidate;
                break;
            }
        }
        if (leg == nullptr)
        {
            return "no NMOS sender/receiver with id " + activation.legId;
        }

        auto* channel = findChannel(channels, leg->channelIndex);
        if (channel == nullptr)
        {
            return "channel " + std::to_string(leg->channelIndex) + " is no longer configured";
        }

        // A sender writes the own domain, whatever other directory has its id; a receiver stays
        // with the directory it reads while that one is live.
        std::string inUse = leg->sender ? primaryDomainPath : channel->readerDomainPath;
        if (leg->kind == LegKind::Audio && !leg->sender)
        {
            for (auto const& af : channel->audioFlows)
            {
                if (af.index == leg->audioIndex)
                {
                    inUse = af.readerDomainPath;
                }
            }
        }
        if (inUse.empty())
        {
            inUse = primaryDomainPath;
        }
        auto const* domain = findDomain(domains, activation.domainId, leg->sender ? std::nullopt : activation.flowId, inUse);
        if (activation.masterEnable && domain == nullptr)
        {
            return "mxl_domain_id " + activation.domainId + " is not a domain mounted in this process";
        }
        if (leg->sender && domain != nullptr && domain->path != primaryDomainPath)
        {
            return "MXL senders write only the configured domain " + primaryDomainPath;
        }

        util::Uuid flowId{};
        bool haveFlow = false;
        if (activation.flowId)
        {
            auto const parsed = util::parseUuid(*activation.flowId);
            if (!parsed)
            {
                return "mxl_flow_id is not a UUID";
            }
            flowId = *parsed;
            haveFlow = true;
        }
        if (activation.masterEnable && (!haveFlow || flowId.isNil()))
        {
            return "master_enable requires a non-nil mxl_flow_id";
        }

        auto updated = *channel;
        if (leg->kind == LegKind::Video)
        {
            updated.videoMxlActive = activation.masterEnable;
            if (haveFlow)
            {
                updated.videoFlowId = flowId;
            }
        }
        else if (leg->kind == LegKind::Audio)
        {
            bool found = false;
            for (auto& af : updated.audioFlows)
            {
                if (af.index == leg->audioIndex)
                {
                    af.mxlActive = activation.masterEnable;
                    if (haveFlow)
                    {
                        af.flowId = flowId;
                    }
                    found = true;
                    break;
                }
            }
            if (!found)
            {
                return "audio flow " + std::to_string(leg->audioIndex) + " is not configured on channel " + std::to_string(leg->channelIndex);
            }
        }
        else
        {
            updated.ancMxlActive = activation.masterEnable;
            if (haveFlow)
            {
                updated.ancFlowId = flowId;
            }
        }

        if (!leg->sender && leg->kind != LegKind::Anc)
        {
            // Each receiver keeps its own domain: the video and the audio of
            // one output may come from different functions (domains).
            std::string path;
            if (domain != nullptr && domain->path != primaryDomainPath)
            {
                path = domain->path;
            }
            if (leg->kind == LegKind::Video)
            {
                updated.readerDomainPath = path;
                updated.readerDomainId = activation.domainId;
            }
            else
            {
                for (auto& af : updated.audioFlows)
                {
                    if (af.index == leg->audioIndex)
                    {
                        af.readerDomainPath = path;
                        af.readerDomainId = activation.domainId;
                    }
                }
            }
            if (domain != nullptr && requireDomainDirectory && !std::filesystem::is_directory(domain->path))
            {
                return "MXL domain directory does not exist: " + domain->path;
            }
        }

        *channel = std::move(updated);
        return std::nullopt;
    }

    std::vector<config::ChannelConfig> keepRoutes(std::vector<config::ChannelConfig> const& before, std::vector<config::ChannelConfig> after,
        std::vector<config::ChannelConfig> const& running)
    {
        auto const find = [](auto const& list, int index) {
            auto const it = std::find_if(list.begin(), list.end(), [&](auto const& e) { return e.index == index; });
            return it == list.end() ? nullptr : &*it;
        };
        for (auto& ch : after)
        {
            auto const* old = find(before, ch.index);
            auto const* now = find(running, ch.index);
            if (old == nullptr || now == nullptr || old->direction != ch.direction || now->direction != ch.direction)
            {
                continue;
            }
            if (ch.videoFlowId == old->videoFlowId && ch.videoMxlActive == old->videoMxlActive)
            {
                ch.videoFlowId = now->videoFlowId;
                ch.videoMxlActive = now->videoMxlActive;
                ch.readerDomainPath = now->readerDomainPath;
                ch.readerDomainId = now->readerDomainId;
            }
            if (ch.ancFlowId == old->ancFlowId && ch.ancMxlActive == old->ancMxlActive)
            {
                ch.ancFlowId = now->ancFlowId;
                ch.ancMxlActive = now->ancMxlActive;
            }
            for (auto& af : ch.audioFlows)
            {
                auto const* oldAf = find(old->audioFlows, af.index);
                auto const* nowAf = find(now->audioFlows, af.index);
                if (oldAf != nullptr && nowAf != nullptr && af.flowId == oldAf->flowId && af.mxlActive == oldAf->mxlActive)
                {
                    af.flowId = nowAf->flowId;
                    af.mxlActive = nowAf->mxlActive;
                    af.readerDomainPath = nowAf->readerDomainPath;
                    af.readerDomainId = nowAf->readerDomainId;
                }
            }
        }
        return after;
    }
}
