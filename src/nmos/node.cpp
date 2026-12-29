// SPDX-License-Identifier: MIT
#include "nmos/node.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <queue>
#include <set>
#include <stdexcept>
#include <thread>
#include <utility>

#include "nmos/resources.h"

#include "cpprest/host_utils.h"

#include "nmos/activation_mode.h"
#include "nmos/capabilities.h"
#include "nmos/channels.h"
#include "nmos/colorspace.h"
#include "nmos/clock_name.h"
#include "nmos/connection_api.h"
#include "nmos/connection_resources.h"
#include "nmos/format.h"
#include "nmos/group_hint.h"
#include "nmos/interlace_mode.h"
#include "nmos/log_gate.h"
#include "nmos/media_type.h"
#include "nmos/model.h"
#include "nmos/mxl.h"
#include "nmos/node_interfaces.h"
#include "nmos/node_resource.h"
#include "nmos/node_resources.h"
#include "nmos/node_server.h"
#include "nmos/resources.h"
#include "nmos/server.h"
#include "nmos/settings.h"
#include "nmos/slog.h"
#include "nmos/transfer_characteristic.h"
#include "nmos/transport.h"
#include "nmos/version.h"
#include "sdp/json.h"

#include "mxlbridge/domainscan.hpp"
#include "nmos/route_state.hpp"
#include "nmos/routing.hpp"
#include "util/logging.hpp"
#include "util/uuid.hpp"

namespace mxldl::nmosnode
{
    namespace
    {
        utility::string_t us(std::string const& s)
        {
            return utility::conversions::to_string_t(s);
        }

        std::string su(utility::string_t const& s)
        {
            return utility::conversions::to_utf8string(s);
        }

        nmos::rational rateOf(config::VideoMode const& mode)
        {
            return nmos::rational{mode.rateNumerator, mode.rateDenominator};
        }

        /// ANC data flow grain rate, as in the MXL flow definition: the
        /// field rate (twice the frame rate) for interlaced modes (one grain
        /// per field). Video keeps the frame rate.
        nmos::rational ancRateOf(config::VideoMode const& mode)
        {
            return nmos::rational{mode.interlaced ? 2 * mode.rateNumerator : mode.rateNumerator, mode.rateDenominator};
        }

        nmos::interlace_mode interlaceOf(config::VideoMode const& mode)
        {
            if (!mode.interlaced)
            {
                return nmos::interlace_modes::progressive;
            }
            return mode.bottomFieldFirst ? nmos::interlace_modes::interlaced_bff : nmos::interlace_modes::interlaced_tff;
        }

        nmos::media_type videoMedia(config::ChannelConfig const& ch)
        {
            return ch.pixelFormat == config::PixelFormat::YUVA10 ? nmos::media_types::video_v210a : nmos::media_types::video_v210;
        }

        config::VideoMode nominalMode(config::ChannelConfig const& ch)
        {
            if (ch.videoMode)
            {
                return *ch.videoMode;
            }
            if (auto const hd = config::lookupVideoMode("HD1080p50"))
            {
                return *hd;
            }
            config::VideoMode fallback;
            fallback.name = "HD1080p50";
            fallback.width = 1920;
            fallback.height = 1080;
            fallback.rateNumerator = 50;
            fallback.rateDenominator = 1;
            return fallback;
        }

        void addPlatformTags(nmos::resource& resource, std::map<std::string, std::vector<std::string>> const& tags)
        {
            if (tags.empty())
            {
                return;
            }
            if (!resource.data.has_field(nmos::fields::tags) || !resource.data.at(nmos::fields::tags).is_object())
            {
                resource.data[nmos::fields::tags] = web::json::value::object();
            }
            auto& obj = resource.data[nmos::fields::tags];
            for (auto const& [name, values] : tags)
            {
                web::json::value arr = web::json::value::array();
                for (auto const& value : values)
                {
                    web::json::push_back(arr, web::json::value::string(us(value)));
                }
                obj[us(name)] = std::move(arr);
            }
        }

        void tagGroup(nmos::resource& resource, std::string const& group, std::string const& role)
        {
            if (!resource.data.has_field(nmos::fields::tags))
            {
                resource.data[nmos::fields::tags] = web::json::value::object();
            }
            auto& tags = resource.data[U("tags")];
            if (!tags.is_object())
            {
                tags = web::json::value::object();
            }
            web::json::push_back(tags[U("urn:x-nmos:tag:grouphint/v1.0")], nmos::make_group_hint({us(group), us(role)}));
        }

        void setLabel(nmos::resource& resource, std::string const& label, std::string const& description)
        {
            resource.data[U("label")] = web::json::value::string(us(label));
            resource.data[U("description")] = web::json::value::string(us(description));
        }

        std::vector<nmos::channel> audioChannels(int count)
        {
            std::vector<nmos::channel> out;
            out.reserve(static_cast<std::size_t>(count));
            for (int i = 1; i <= count; ++i)
            {
                out.push_back(nmos::channel{us("Ch" + std::to_string(i)), nmos::channel_symbols::Undefined(static_cast<unsigned>(i))});
            }
            return out;
        }

        web::json::value capsWith(web::json::value set, utility::string_t const& mediaType)
        {
            web::json::value sets = web::json::value::array();
            web::json::push_back(sets, std::move(set));
            web::json::value types = web::json::value::array();
            web::json::push_back(types, web::json::value::string(mediaType));
            web::json::value caps = web::json::value::object();
            // IS-04 caps.media_types is what BCP-007-03 checks; the constraint set repeats it.
            caps[U("media_types")] = std::move(types);
            caps[U("constraint_sets")] = std::move(sets);
            caps[U("version")] = web::json::value::string(nmos::make_version());
            return caps;
        }

        bool legActive(nmosroute::Leg const& leg, config::ChannelConfig const& ch)
        {
            if (leg.kind == nmosroute::LegKind::Video)
            {
                return ch.videoMxlActive && !ch.videoFlowId.isNil();
            }
            if (leg.kind == nmosroute::LegKind::Anc)
            {
                return ch.ancMxlActive && ch.ancFlowId && !ch.ancFlowId->isNil();
            }
            for (auto const& af : ch.audioFlows)
            {
                if (af.index == leg.audioIndex)
                {
                    return af.mxlActive && !af.flowId.isNil();
                }
            }
            return false;
        }
    }

    struct Node::Impl
    {
        config::Config cfg;
        channel::ChannelManager& channels;
        std::uint32_t cardId = 0;
        std::string cardName;

        std::string nodeId;
        std::string deviceId;
        std::string primaryDomainId;
        std::string primaryDomainPath;
        std::mutex domainsMu; // domains: scanned at start and again for a domain created later
        std::vector<nmosroute::DomainBinding> domains;
        std::vector<nmosroute::Leg> legs;

        std::mutex flowMu;
        std::map<std::string, std::string> flowByLeg;
        std::map<std::string, std::set<std::string>> formerFlows; // by leg: the ids it wrote before its last format changes

        /// §7.7: saved /active endpoints (null when NMOS_RESUME_CONNECTIONS
        /// is false), and what the restore made of them, for the /active of
        /// the connection resources at build time.
        std::unique_ptr<nmosroute::RouteState> routes;
        std::map<std::string, nmosroute::SavedActivation> restoredActive;

        std::mutex modelMu;
        nmos::node_model* model = nullptr;
        std::atomic<bool> accept{true};
        std::atomic<bool> isRegistered{false};
        std::atomic<bool> wasRegistered{false};
        std::function<void()> persist;

        std::mutex readyMu;
        std::condition_variable readyCv;
        bool ready = false;
        std::string error;

        struct Job
        {
            nmosroute::Activation activation;
            std::optional<std::string> peerId; // sender_id / receiver_id in /active
        };
        std::mutex jobMu;
        std::condition_variable jobCv;
        std::queue<Job> jobs;
        std::atomic<bool> jobStop{false};
        std::thread jobsThread;
        std::thread serverThread;

        explicit Impl(config::Config const& c, channel::ChannelManager& ch, std::uint32_t id, std::string name)
            : cfg(c)
            , channels(ch)
            , cardId(id)
            , cardName(std::move(name))
        {
        }

        void publishError(std::string message)
        {
            std::lock_guard const lock{readyMu};
            error = std::move(message);
            ready = true;
            readyCv.notify_all();
        }

        void publishReady()
        {
            std::lock_guard const lock{readyMu};
            ready = true;
            readyCv.notify_all();
        }

        config::ChannelConfig const* channelFor(int index) const
        {
            for (auto const& ch : cfg.channels)
            {
                if (ch.index == index)
                {
                    return &ch;
                }
            }
            return nullptr;
        }

        std::string currentFlow(std::string const& legId)
        {
            std::lock_guard const lock{flowMu};
            auto const it = flowByLeg.find(legId);
            return it == flowByLeg.end() ? std::string{} : it->second;
        }

        void rememberFlow(std::string const& legId, std::string const& flowId)
        {
            std::lock_guard const lock{flowMu};
            if (!flowId.empty())
            {
                flowByLeg[legId] = flowId;
            }
        }

        /// The flow a sender writes, or wrote before a format change that came
        /// while the request was under way.
        bool ownFlow(std::string const& legId, std::string const& flowId)
        {
            std::lock_guard const lock{flowMu};
            auto const it = flowByLeg.find(legId);
            return (it != flowByLeg.end() && it->second == flowId) || formerFlows[legId].contains(flowId);
        }

        void forgetFormerFlows(std::string const& legId)
        {
            std::lock_guard const lock{flowMu};
            formerFlows.erase(legId);
        }

        // Who asked: the log lines sender_enabled and sender_disabled name the client.
        std::mutex clientMu;
        std::uint64_t requests = 0;
        std::map<std::string, std::pair<std::uint64_t, std::string>> clients; // by sender id, "" = a bulk request

        void rememberClient(std::string path, std::string const& address)
        {
            for (auto at = path.find("//"); at != std::string::npos; at = path.find("//"))
            {
                path.erase(at, 1);
            }
            std::string const single = "/single/senders/";
            auto const at = path.find(single);
            auto const id = at != std::string::npos ? path.substr(at + single.size(), 36) : std::string{};
            if (isSender(id) || path.find("/bulk/senders") != std::string::npos)
            {
                std::lock_guard const lock{clientMu};
                clients[id] = {++requests, address};
            }
        }

        std::string clientOf(std::string const& senderId)
        {
            std::lock_guard const lock{clientMu};
            return std::max(clients[""], clients[senderId]).second;
        }

        /// null is a request for the own value, like "auto".
        static bool isOpen(web::json::value const& params, utility::string_t const& name)
        {
            return params.has_field(name) && (params.at(name).is_null() || (params.at(name).is_string() && params.at(name).as_string() == U("auto")));
        }

        bool isSender(std::string const& legId) const
        {
            return std::any_of(legs.begin(), legs.end(), [&](nmosroute::Leg const& leg) { return leg.id == legId && leg.sender; });
        }

        /// The flow id a leg has in the channel configuration.
        std::optional<std::string> configuredFlow(std::vector<config::ChannelConfig> const& cfgs, std::string const& legId) const
        {
            auto current = cfg;
            current.channels = cfgs;
            for (auto const& leg : nmosroute::enumerateLegs(current, cardId))
            {
                if (leg.id == legId)
                {
                    return leg.initialFlowId;
                }
            }
            return std::nullopt;
        }

        /// Why a sender cannot write the flow id: another sender or another resource of this node has it.
        std::optional<std::string> flowTaken(std::vector<config::ChannelConfig> const& cfgs, nmosroute::Activation const& activation)
        {
            auto const wanted = activation.flowId ? util::parseUuid(*activation.flowId) : std::nullopt;
            if (!wanted || !isSender(activation.legId))
            {
                return std::nullopt;
            }
            if (nmosroute::resourceIds(cfg, cardId).contains(wanted->toString()))
            {
                return "mxl_flow_id " + wanted->toString() + " is the id of another NMOS resource of this node";
            }
            for (auto const& leg : legs)
            {
                if (leg.sender && leg.id != activation.legId &&
                    (currentFlow(leg.id) == wanted->toString() || configuredFlow(cfgs, leg.id) == wanted->toString()))
                {
                    return "mxl_flow_id " + wanted->toString() + " is used by sender " + leg.id;
                }
            }
            return std::nullopt;
        }

        // MXL domains below the scan path, the own output domain always among them.
        void refreshDomains()
        {
            std::vector<nmosroute::DomainBinding> found;
            bool sawPrimary = false;
            for (auto const& d : mxlbridge::scanDomains(cfg.domainScanPath))
            {
                if (!d.id)
                {
                    continue;
                }
                found.push_back(nmosroute::DomainBinding{*d.id, d.path});
                if (d.path == primaryDomainPath)
                {
                    sawPrimary = true;
                }
            }
            if (!sawPrimary)
            {
                found.push_back(nmosroute::DomainBinding{primaryDomainId, primaryDomainPath});
            }
            std::lock_guard const lock{domainsMu};
            domains = std::move(found);
        }

        std::vector<nmosroute::DomainBinding> knownDomains()
        {
            std::lock_guard const lock{domainsMu};
            return domains;
        }

        std::string resolveReceiverDomain(std::string const& flowId)
        {
            // A second pass after a rescan: the flow may live in a domain created after the start.
            for (int pass = 0; pass < 2 && !flowId.empty(); ++pass)
            {
                if (pass == 1)
                {
                    refreshDomains();
                }
                for (auto const& domain : knownDomains())
                {
                    for (auto const& flow : mxlbridge::listFlows(domain.path))
                    {
                        if (flow.id == flowId)
                        {
                            return domain.id;
                        }
                    }
                }
            }
            // Current operating context: the domain this process writes. Auto must
            // resolve to a concrete id; an unresolved auto is an activation error.
            return primaryDomainId;
        }

        void insert(nmos::node_model& model, nmos::resources& resources, nmos::resource&& resource)
        {
            auto const id = resource.id;
            if (!nmos::insert_resource(resources, std::move(resource)).second)
            {
                throw std::runtime_error("failed to insert NMOS resource " + su(id));
            }
        }

        /// §7.7: /active and /staged of a restored leg show the saved route.
        void restoreEndpoint(nmos::resource& connection, nmosroute::Leg const& leg)
        {
            using web::json::value;
            auto const it = restoredActive.find(leg.id);
            if (it == restoredActive.end())
            {
                return;
            }
            auto const& saved = it->second;
            for (auto const* endpoint : {U("active"), U("staged")})
            {
                auto& data = connection.data[endpoint];
                data[U("master_enable")] = value::boolean(saved.masterEnable);
                auto& params = data[U("transport_params")][0];
                if (!saved.domainId.empty())
                {
                    params[U("mxl_domain_id")] = value::string(us(saved.domainId));
                }
                params[U("mxl_flow_id")] = saved.flowId ? value::string(us(*saved.flowId)) : value::null();
                data[leg.sender ? U("receiver_id") : U("sender_id")] = saved.peerId ? value::string(us(*saved.peerId)) : value::null();
            }
        }

        /// §7.7: the IS-04 subscription of a restored leg names the other end
        /// again: a Receiver's {sender_id, active}, a Sender's
        /// {receiver_id, active}.
        void restoreSubscription(nmos::resource& resource, nmosroute::Leg const& leg)
        {
            using web::json::value;
            auto const it = restoredActive.find(leg.id);
            if (it == restoredActive.end())
            {
                return;
            }
            auto const& saved = it->second;
            auto& subscription = resource.data[U("subscription")];
            subscription[U("active")] = value::boolean(saved.masterEnable);
            subscription[leg.sender ? U("receiver_id") : U("sender_id")] = saved.peerId ? value::string(us(*saved.peerId)) : value::null();
        }

        void buildResources(nmos::node_model& model)
        {
            using web::json::value;
            using web::json::value_of;

            auto const clocks = value_of({nmos::make_internal_clock(nmos::clock_names::clk0)});
            auto const hostInterfaces = nmos::get_host_interfaces(model.settings);
            auto const interfaces = nmos::experimental::node_interfaces(hostInterfaces);

            auto node = nmos::make_node(us(nodeId), clocks, nmos::make_node_interfaces(interfaces), model.settings);
            auto const nodeLabel = cfg.nmosLabel.empty() ? cardName : cfg.nmosLabel;
            setLabel(node, nodeLabel, "mxl-decklink BCP-007-03 node");
            addPlatformTags(node, cfg.nmosTags);
            insert(model, model.node_resources, std::move(node));

            std::vector<nmos::id> senderIds;
            std::vector<nmos::id> receiverIds;
            for (auto const& leg : legs)
            {
                (leg.sender ? senderIds : receiverIds).push_back(us(leg.id));
            }
            auto device = nmos::make_device(us(deviceId), us(nodeId), senderIds, receiverIds, model.settings);
            auto const deviceLabel = cfg.nmosLabel.empty() ? (cardName.empty() ? std::string("DeckLink") : cardName)
                                                           : cfg.nmosLabel + " " + (cardName.empty() ? std::string("DeckLink") : cardName);
            setLabel(device, deviceLabel, "DeckLink card bridged to MXL");
            addPlatformTags(device, cfg.nmosTags);
            insert(model, model.node_resources, std::move(device));

            for (auto const& leg : legs)
            {
                auto const* ch = channelFor(leg.channelIndex);
                if (ch == nullptr)
                {
                    continue;
                }
                auto const mode = nominalMode(*ch);
                auto const active = legActive(leg, *ch);
                auto const group = ch->groupHint.empty() ? ch->label : ch->groupHint;
                rememberFlow(leg.id, leg.initialFlowId);

                if (leg.sender)
                {
                    nmos::resource source;
                    nmos::resource flow;
                    auto const flowId = leg.initialFlowId;
                    if (leg.kind == nmosroute::LegKind::Video)
                    {
                        source = nmos::make_video_source(us(leg.sourceId), us(deviceId), nmos::clock_names::clk0, rateOf(mode), model.settings);
                        flow = nmos::make_coded_video_flow(us(flowId), us(leg.sourceId), us(deviceId), rateOf(mode), mode.width, mode.height, interlaceOf(mode),
                            nmos::colorspaces::BT709, nmos::transfer_characteristics::SDR, sdp::samplings::YCbCr_4_2_2, 10, videoMedia(*ch), model.settings);
                    }
                    else if (leg.kind == nmosroute::LegKind::Audio)
                    {
                        config::AudioFlowConfig const* af = nullptr;
                        for (auto const& candidate : ch->audioFlows)
                        {
                            if (candidate.index == leg.audioIndex)
                            {
                                af = &candidate;
                            }
                        }
                        int const count = af != nullptr ? af->channelCount : 2;
                        source = nmos::make_audio_source(us(leg.sourceId), us(deviceId), nmos::clock_names::clk0, rateOf(mode), audioChannels(count), model.settings);
                        flow = nmos::make_raw_audio_flow(us(flowId), us(leg.sourceId), us(deviceId), nmos::rational{48000, 1}, nmos::media_types::audio_float32, 32,
                            model.settings);
                        flow.data[U("channel_count")] = count;
                    }
                    else
                    {
                        source = nmos::make_data_source(us(leg.sourceId), us(deviceId), nmos::clock_names::clk0, ancRateOf(mode), model.settings);
                        flow = nmos::make_sdianc_data_flow(us(flowId), us(leg.sourceId), us(deviceId), model.settings);
                        flow.data[U("grain_rate")] = nmos::make_rational(ancRateOf(mode));
                        flow.data[U("media_type")] = value::string(nmos::media_types::video_smpte291.name);
                    }
                    auto const role = leg.kind == nmosroute::LegKind::Video ? "Video" : leg.kind == nmosroute::LegKind::Audio ? "Audio" : "Data";
                    setLabel(source, ch->label + " " + role, "mxl-decklink source");
                    setLabel(flow, ch->label + " " + role, "mxl-decklink flow");
                    tagGroup(source, group, role);
                    tagGroup(flow, group, role);
                    insert(model, model.node_resources, std::move(source));
                    insert(model, model.node_resources, std::move(flow));

                    auto sender = nmos::make_sender(us(leg.id), us(flowId), nmos::transports::mxl, us(deviceId), {}, {}, model.settings);
                    sender.data[U("subscription")][U("active")] = value::boolean(active);
                    restoreSubscription(sender, leg);
                    setLabel(sender, ch->label + " " + role, "MXL sender");
                    tagGroup(sender, group, role);
                    insert(model, model.node_resources, std::move(sender));

                    auto connection = nmos::make_connection_mxl_sender(us(leg.id), us(primaryDomainId), {});
                    auto& activeParams = connection.data[U("active")][U("transport_params")][0];
                    auto& stagedParams = connection.data[U("staged")][U("transport_params")][0];
                    activeParams[U("mxl_domain_id")] = value::string(us(primaryDomainId));
                    stagedParams[U("mxl_domain_id")] = value::string(us(primaryDomainId));
                    auto const parsedFlow = util::parseUuid(leg.initialFlowId);
                    if (!parsedFlow || parsedFlow->isNil())
                    {
                        activeParams[U("mxl_flow_id")] = value::null();
                        stagedParams[U("mxl_flow_id")] = value::null();
                    }
                    else
                    {
                        activeParams[U("mxl_flow_id")] = value::string(us(leg.initialFlowId));
                        stagedParams[U("mxl_flow_id")] = value::string(us(leg.initialFlowId));
                    }
                    connection.data[U("active")][U("master_enable")] = value::boolean(active);
                    connection.data[U("staged")][U("master_enable")] = value::boolean(active);
                    connection.data[U("transportfile")] = value::null();
                    restoreEndpoint(connection, leg);
                    insert(model, model.connection_resources, std::move(connection));
                }
                else
                {
                    nmos::resource receiver;
                    if (leg.kind == nmosroute::LegKind::Video)
                    {
                        auto const media = videoMedia(*ch);
                        receiver = nmos::make_receiver(us(leg.id), us(deviceId), nmos::transports::mxl, {}, nmos::formats::video, {media}, model.settings);
                        web::json::value set = web::json::value::object();
                        set[U("urn:x-nmos:cap:format:media_type")] = nmos::make_caps_string_constraint({media.name});
                        set[U("urn:x-nmos:cap:format:grain_rate")] = nmos::make_caps_rational_constraint({rateOf(mode)});
                        set[U("urn:x-nmos:cap:format:frame_width")] = nmos::make_caps_integer_constraint({static_cast<int64_t>(mode.width)});
                        set[U("urn:x-nmos:cap:format:frame_height")] = nmos::make_caps_integer_constraint({static_cast<int64_t>(mode.height)});
                        set[U("urn:x-nmos:cap:format:interlace_mode")] = nmos::make_caps_string_constraint({interlaceOf(mode).name});
                        set[U("urn:x-nmos:cap:format:color_sampling")] = nmos::make_caps_string_constraint({sdp::samplings::YCbCr_4_2_2.name});
                        set[U("urn:x-nmos:cap:format:component_depth")] = nmos::make_caps_integer_constraint({int64_t{10}});
                        receiver.data[U("caps")] = capsWith(std::move(set), media.name);
                    }
                    else if (leg.kind == nmosroute::LegKind::Audio)
                    {
                        int count = 2;
                        for (auto const& af : ch->audioFlows)
                        {
                            if (af.index == leg.audioIndex)
                            {
                                count = af.channelCount;
                            }
                        }
                        receiver = nmos::make_receiver(us(leg.id), us(deviceId), nmos::transports::mxl, {}, nmos::formats::audio, {nmos::media_types::audio_float32},
                            model.settings);
                        web::json::value set = web::json::value::object();
                        set[U("urn:x-nmos:cap:format:media_type")] = nmos::make_caps_string_constraint({nmos::media_types::audio_float32.name});
                        set[U("urn:x-nmos:cap:format:channel_count")] = nmos::make_caps_integer_constraint({static_cast<int64_t>(count)});
                        set[U("urn:x-nmos:cap:format:sample_rate")] = nmos::make_caps_rational_constraint({nmos::rational{48000, 1}});
                        set[U("urn:x-nmos:cap:format:sample_depth")] = nmos::make_caps_integer_constraint({int64_t{32}});
                        receiver.data[U("caps")] = capsWith(std::move(set), nmos::media_types::audio_float32.name);
                    }
                    else
                    {
                        receiver = nmos::make_sdianc_data_receiver(us(leg.id), us(deviceId), nmos::transports::mxl, {}, model.settings);
                        web::json::value set = web::json::value::object();
                        set[U("urn:x-nmos:cap:format:media_type")] = nmos::make_caps_string_constraint({nmos::media_types::video_smpte291.name});
                        set[U("urn:x-nmos:cap:format:grain_rate")] = nmos::make_caps_rational_constraint({ancRateOf(mode)});
                        receiver.data[U("caps")] = capsWith(std::move(set), nmos::media_types::video_smpte291.name);
                    }
                    auto const role = leg.kind == nmosroute::LegKind::Video ? "Video" : leg.kind == nmosroute::LegKind::Audio ? "Audio" : "Data";
                    setLabel(receiver, ch->label + " " + role, "MXL receiver");
                    tagGroup(receiver, group, role);
                    receiver.data[U("version")] = value::string(nmos::make_version());
                    restoreSubscription(receiver, leg);
                    insert(model, model.node_resources, std::move(receiver));

                    // No enum of mxl_domain_id: a domain created after the start (a new production's output)
                    // must pass the PATCH; the activation checks it, after a rescan (refreshDomains).
                    auto connection = nmos::make_connection_mxl_receiver(us(leg.id), utility::string_t{});
                    auto& activeParams = connection.data[U("active")][U("transport_params")][0];
                    auto& stagedParams = connection.data[U("staged")][U("transport_params")][0];
                    activeParams[U("mxl_domain_id")] = value::string(us(primaryDomainId));
                    stagedParams[U("mxl_domain_id")] = value::string(us(primaryDomainId));
                    if (!active)
                    {
                        activeParams[U("mxl_flow_id")] = value::null();
                        stagedParams[U("mxl_flow_id")] = value::null();
                    }
                    else
                    {
                        activeParams[U("mxl_flow_id")] = value::string(us(leg.initialFlowId));
                        stagedParams[U("mxl_flow_id")] = value::string(us(leg.initialFlowId));
                    }
                    connection.data[U("active")][U("master_enable")] = value::boolean(active);
                    connection.data[U("staged")][U("master_enable")] = value::boolean(active);
                    restoreEndpoint(connection, leg);
                    insert(model, model.connection_resources, std::move(connection));
                }
            }
            model.notify();
        }

        /// IS-04 and IS-05 /active of a sender show its new flow (model write
        /// lock held).
        void replaceFlow(nmosroute::Leg const& leg, std::string const& flowId, config::VideoMode const& mode)
        {
            rememberFlow(leg.id, flowId);
            auto const* ch = channelFor(leg.channelIndex);
            if (ch == nullptr)
            {
                return;
            }
            auto const version = web::json::value::string(nmos::make_version());
            nmos::id oldFlow;
            if (auto const sender = nmos::find_resource(model->node_resources, {us(leg.id), nmos::types::sender});
                sender != model->node_resources.end() && sender->data.has_field(U("flow_id")) && sender->data.at(U("flow_id")).is_string())
            {
                oldFlow = sender->data.at(U("flow_id")).as_string();
            }
            if (oldFlow != us(flowId))
            {
                nmos::resource flow;
                if (leg.kind == nmosroute::LegKind::Video)
                {
                    flow = nmos::make_coded_video_flow(us(flowId), us(leg.sourceId), us(deviceId), rateOf(mode), mode.width, mode.height, interlaceOf(mode),
                        nmos::colorspaces::BT709, nmos::transfer_characteristics::SDR, sdp::samplings::YCbCr_4_2_2, 10, videoMedia(*ch), model->settings);
                    setLabel(flow, ch->label + " Video", "mxl-decklink flow");
                }
                else if (leg.kind == nmosroute::LegKind::Audio)
                {
                    int count = 2;
                    for (auto const& af : ch->audioFlows)
                    {
                        if (af.index == leg.audioIndex)
                        {
                            count = af.channelCount;
                        }
                    }
                    flow = nmos::make_raw_audio_flow(us(flowId), us(leg.sourceId), us(deviceId), nmos::rational{48000, 1}, nmos::media_types::audio_float32, 32,
                        model->settings);
                    flow.data[U("channel_count")] = count;
                    setLabel(flow, ch->label + " Audio", "mxl-decklink flow");
                }
                else
                {
                    flow = nmos::make_sdianc_data_flow(us(flowId), us(leg.sourceId), us(deviceId), model->settings);
                    flow.data[U("grain_rate")] = nmos::make_rational(ancRateOf(mode));
                    flow.data[U("media_type")] = web::json::value::string(nmos::media_types::video_smpte291.name);
                    setLabel(flow, ch->label + " Data", "mxl-decklink flow");
                }
                tagGroup(flow, ch->groupHint.empty() ? ch->label : ch->groupHint,
                    leg.kind == nmosroute::LegKind::Video ? "Video" : leg.kind == nmosroute::LegKind::Audio ? "Audio" : "Data");
                // Two senders that swap their ids: the new id is still the other one's flow, and the
                // old id is already the other one's new flow.
                if (nmos::find_resource(model->node_resources, {us(flowId), nmos::types::flow}) != model->node_resources.end())
                {
                    nmos::erase_resource(model->node_resources, us(flowId));
                }
                insert(*model, model->node_resources, std::move(flow));
                if (auto const old = nmos::find_resource(model->node_resources, {oldFlow, nmos::types::flow});
                    old != model->node_resources.end() && old->has_data() && old->data.at(U("source_id")).as_string() == us(leg.sourceId))
                {
                    nmos::erase_resource(model->node_resources, oldFlow);
                }
            }
            nmos::modify_resource(model->node_resources, us(leg.sourceId), [&](nmos::resource& resource) {
                resource.data[U("grain_rate")] = nmos::make_rational(leg.kind == nmosroute::LegKind::Anc ? ancRateOf(mode) : rateOf(mode));
                resource.data[U("version")] = version;
            });
            nmos::modify_resource(model->node_resources, us(leg.id), [&](nmos::resource& resource) {
                if (resource.data.has_field(U("flow_id")))
                {
                    resource.data[U("flow_id")] = web::json::value::string(us(flowId));
                }
                resource.data[U("version")] = version;
            });
            nmos::modify_resource(model->connection_resources, us(leg.id), [&](nmos::resource& resource) {
                auto& active = resource.data[U("active")][U("transport_params")][0][U("mxl_flow_id")];
                auto& staged = resource.data[U("staged")][U("transport_params")][0][U("mxl_flow_id")];
                if (staged == active)
                {
                    staged = web::json::value::string(us(flowId)); // not a value that a controller staged for later
                }
                active = web::json::value::string(us(flowId));
                resource.data[U("version")] = version;
            });
        }

        /// An activation restarted an input channel: it writes its configured
        /// flow ids again (until the next format change).
        void senderFlowsRestarted(std::vector<config::ChannelConfig> const& cfgs, int channelIndex)
        {
            std::lock_guard const guard{modelMu};
            if (model == nullptr)
            {
                return;
            }
            auto lock = model->write_lock();
            for (auto const& leg : legs)
            {
                auto const flowId = leg.sender && leg.channelIndex == channelIndex ? configuredFlow(cfgs, leg.id) : std::nullopt;
                if (flowId)
                {
                    forgetFormerFlows(leg.id);
                }
                if (!flowId || *flowId == currentFlow(leg.id))
                {
                    continue;
                }
                for (auto const& ch : cfgs)
                {
                    if (ch.index == channelIndex)
                    {
                        replaceFlow(leg, *flowId, nominalMode(ch));
                    }
                }
            }
            model->notify();
        }

        /// A change that did not come over IS-05 (the web UI): labels, flow
        /// ids and active flags in IS-04 and IS-05 follow, and the route is
        /// saved. Added or removed channels and other formats need a restart.
        void onChannelsChanged(std::vector<config::ChannelConfig> const& cfgs)
        {
            using web::json::value;
            if (!accept.load() || std::this_thread::get_id() == jobsThread.get_id())
            {
                return;
            }
            auto const known = knownDomains();
            std::lock_guard const guard{modelMu};
            auto edited = cfg;
            edited.channels = cfgs;
            if (model == nullptr)
            {
                return;
            }
            auto lock = model->write_lock();
            auto const version = value::string(nmos::make_version());
            for (auto const& leg : nmosroute::enumerateLegs(edited, cardId))
            {
                auto const connection = nmos::find_resource(model->connection_resources, us(leg.id));
                auto const ch = std::find_if(cfgs.begin(), cfgs.end(), [&](auto const& c) { return c.index == leg.channelIndex; });
                auto const* old = channelFor(leg.channelIndex);
                if (connection == model->connection_resources.end() || old == nullptr || *old == *ch)
                {
                    continue; // added since the start, or not changed
                }
                auto const flow = util::parseUuid(leg.initialFlowId);
                bool const haveFlow = flow && !flow->isNil();
                bool const on = haveFlow && legActive(leg, *ch);
                auto const before = readActivation(*connection, connection->data.at(U("active")));
                // An input that restarts writes its configured flow ids again.
                bool const newFlow = haveFlow && leg.initialFlowId != (leg.sender ? currentFlow(leg.id) : configuredFlow(cfg.channels, leg.id));
                if (newFlow && leg.sender)
                {
                    forgetFormerFlows(leg.id);
                    replaceFlow(leg, leg.initialFlowId, nominalMode(*ch));
                }
                if (newFlow || on != before.masterEnable)
                {
                    nmosroute::Activation activation{leg.id, on, before.domainId, before.flowId};
                    if (newFlow)
                    {
                        activation.domainId = primaryDomainId;
                        activation.flowId = leg.initialFlowId;
                    }
                    nmos::modify_resource(model->connection_resources, us(leg.id), [&](nmos::resource& resource) {
                        auto& active = resource.data[U("active")];
                        auto& staged = resource.data[U("staged")];
                        // /staged follows, but not where a controller staged
                        // something else (a switch for later).
                        auto const set = [](value& now, value& next, value const& to) {
                            if (next == now)
                            {
                                next = to;
                            }
                            now = to;
                        };
                        auto const peer = leg.sender ? U("receiver_id") : U("sender_id");
                        set(active[U("master_enable")], staged[U("master_enable")], value::boolean(on));
                        set(active[peer], staged[peer], value::null());
                        auto& activeParams = active[U("transport_params")][0];
                        auto& stagedParams = staged[U("transport_params")][0];
                        set(activeParams[U("mxl_domain_id")], stagedParams[U("mxl_domain_id")], value::string(us(activation.domainId)));
                        set(activeParams[U("mxl_flow_id")], stagedParams[U("mxl_flow_id")],
                            activation.flowId ? value::string(us(*activation.flowId)) : value::null());
                        resource.data[U("version")] = version;
                    });
                    nmos::modify_resource(model->node_resources, us(leg.id), [&](nmos::resource& resource) {
                        resource.data[U("subscription")][U("active")] = value::boolean(on);
                        resource.data[U("subscription")][leg.sender ? U("receiver_id") : U("sender_id")] = value::null();
                        resource.data[U("version")] = version;
                    });
                    saveActivation(Job{activation, std::nullopt}, known);
                }

                if (old->label == ch->label && old->groupHint == ch->groupHint)
                {
                    continue;
                }
                std::string const role = leg.kind == nmosroute::LegKind::Video ? "Video" : leg.kind == nmosroute::LegKind::Audio ? "Audio" : "Data";
                for (auto const& id : {leg.id, leg.sourceId, leg.sender ? currentFlow(leg.id) : std::string()})
                {
                    nmos::modify_resource(model->node_resources, us(id), [&](nmos::resource& resource) {
                        resource.data[U("label")] = value::string(us(ch->label + " " + role));
                        resource.data[U("tags")][U("urn:x-nmos:tag:grouphint/v1.0")] = value::array();
                        tagGroup(resource, ch->groupHint.empty() ? ch->label : ch->groupHint, role);
                        resource.data[U("version")] = version;
                    });
                }
            }
            cfg.channels = cfgs;
            model->notify();
        }

        void onRuntimeFlows(int channelIndex, channel::InputChannel::RuntimeFlows const& flows)
        {
            if (!accept.load())
            {
                return;
            }
            std::lock_guard const guard{modelMu};
            if (model == nullptr)
            {
                return;
            }
            auto lock = model->write_lock();
            for (auto const& leg : legs)
            {
                if (!leg.sender || leg.channelIndex != channelIndex)
                {
                    continue;
                }
                std::string flowId;
                config::VideoMode mode = flows.mode;
                if (leg.kind == nmosroute::LegKind::Video)
                {
                    flowId = flows.videoId;
                }
                else if (leg.kind == nmosroute::LegKind::Anc)
                {
                    if (!flows.ancId)
                    {
                        continue;
                    }
                    flowId = *flows.ancId;
                }
                else
                {
                    for (auto const& audio : flows.audioIds)
                    {
                        if (audio.first == leg.audioIndex)
                        {
                            flowId = audio.second;
                        }
                    }
                }
                if (flowId.empty())
                {
                    continue;
                }
                if (auto const former = currentFlow(leg.id); former != flowId)
                {
                    std::lock_guard const flowLock{flowMu};
                    formerFlows[leg.id].insert(former);
                }
                replaceFlow(leg, flowId, mode);
            }
            model->notify();
        }

        void workerLoop()
        {
            while (!jobStop.load())
            {
                Job job;
                {
                    std::unique_lock lock{jobMu};
                    jobCv.wait(lock, [&] { return jobStop.load() || !jobs.empty(); });
                    if (jobStop.load() && jobs.empty())
                    {
                        return;
                    }
                    job = std::move(jobs.front());
                    jobs.pop();
                }
                try
                {
                    runJob(job);
                }
                catch (std::exception const& ex)
                {
                    log::error("nmos_activation_failed", {{"leg", job.activation.legId}, {"details", ex.what()}});
                }
            }
        }

        bool senderOn(std::vector<config::ChannelConfig> const& cfgs, std::string const& legId) const
        {
            for (auto const& leg : legs)
            {
                for (auto const& ch : cfgs)
                {
                    if (leg.id == legId && ch.index == leg.channelIndex)
                    {
                        return legActive(leg, ch);
                    }
                }
            }
            return false;
        }

        void runJob(Job const& job)
        {
            auto cfgs = channels.channelConfigs();
            refreshDomains(); // domains come and go after the start
            auto const known = knownDomains();
            auto activation = job.activation;
            bool const sender = isSender(activation.legId);
            bool const own = sender && activation.flowId && ownFlow(activation.legId, *activation.flowId);
            if (own)
            {
                // The flow it writes now. After a format change that id is
                // derived from the configured one, which stays.
                std::lock_guard const guard{modelMu}; // cfg
                activation.flowId = configuredFlow(cfgs, activation.legId);
            }
            std::optional<std::string> err;
            {
                std::lock_guard const guard{modelMu}; // cfg
                err = flowTaken(cfgs, activation);
            }
            if (!err)
            {
                err = nmosroute::applyActivation(cfgs, legs, activation, known, primaryDomainPath);
            }
            if (err)
            {
                log::error("nmos_activation_rejected", {{"leg", job.activation.legId}, {"details", *err}});
                return;
            }
            bool const wasOn = sender && senderOn(channels.channelConfigs(), activation.legId);
            auto const applied = channels.applyChannels(cfgs);
            if (std::holds_alternative<std::string>(applied))
            {
                log::error("nmos_activation_apply_failed", {{"leg", job.activation.legId}, {"details", std::get<std::string>(applied)}});
            }
            else
            {
                log::info("nmos_activation_applied",
                    {
                        {"leg", job.activation.legId},
                        {"master_enable", job.activation.masterEnable},
                        {"domain_id", job.activation.domainId},
                        {"flow_id", job.activation.flowId.value_or("")},
                    });
                if (sender && wasOn != activation.masterEnable)
                {
                    log::info(activation.masterEnable ? "sender_enabled" : "sender_disabled",
                        {{"sender", activation.legId}, {"client", clientOf(activation.legId)}});
                }
                for (auto const index : std::get<channel::ChannelManager::ApplyResult>(applied).restarted)
                {
                    senderFlowsRestarted(cfgs, index);
                }
                {
                    std::lock_guard const guard{modelMu};
                    if (model != nullptr)
                    {
                        auto lock = model->write_lock();
                        cfg.channels = cfgs;
                        // The request named the flow of before a format change.
                        if (auto const now = currentFlow(activation.legId); own && now != *job.activation.flowId)
                        {
                            nmos::modify_resource(model->connection_resources, us(activation.legId), [&](nmos::resource& resource) {
                                for (auto const* endpoint : {U("active"), U("staged")})
                                {
                                    auto& flow = resource.data[endpoint][U("transport_params")][0][U("mxl_flow_id")];
                                    if (flow == web::json::value::string(us(*job.activation.flowId)))
                                    {
                                        flow = web::json::value::string(us(now));
                                    }
                                }
                                resource.data[U("version")] = web::json::value::string(nmos::make_version());
                            });
                            model->notify();
                        }
                    }
                }
                saveActivation(job, known);
                if (persist)
                {
                    try
                    {
                        persist();
                    }
                    catch (std::exception const& ex)
                    {
                        log::warn("nmos_activation_persist_failed", {{"details", ex.what()}});
                    }
                }
            }
        }

        void enqueue(nmosroute::Activation activation, std::optional<std::string> peerId)
        {
            {
                std::lock_guard const lock{jobMu};
                jobs.push(Job{std::move(activation), std::move(peerId)});
            }
            jobCv.notify_one();
        }

        /// §7.7: remember an accepted activation for the next start.
        void saveActivation(Job const& job, std::vector<nmosroute::DomainBinding> const& known)
        {
            if (!routes)
            {
                return;
            }
            nmosroute::SavedActivation saved;
            saved.legId = job.activation.legId;
            saved.sender = isSender(saved.legId);
            saved.masterEnable = job.activation.masterEnable;
            saved.domainId = job.activation.domainId;
            if (auto const* d = nmosroute::findDomain(known, saved.domainId, saved.sender ? std::nullopt : job.activation.flowId,
                    saved.sender ? primaryDomainPath : std::string()))
            {
                saved.domainPath = d->path;
            }
            saved.flowId = job.activation.flowId;
            saved.peerId = job.peerId;
            if (routes->save(saved))
            {
                log::info("nmos_connection_saved", {{"leg", saved.legId}, {"path", routes->path()}});
            }
        }

        static std::optional<std::string> readPeer(nmos::resource const& connection)
        {
            auto const& active = connection.data.at(U("active"));
            auto const field = connection.type == nmos::types::sender ? U("receiver_id") : U("sender_id");
            if (active.has_field(field) && active.at(field).is_string())
            {
                return su(active.at(field).as_string());
            }
            return std::nullopt;
        }

        /// §7.7: apply the saved activations before the channels start.
        void restoreConnections()
        {
            routes = std::make_unique<nmosroute::RouteState>(nmosroute::routeStatePath(cfg));
            routes->load();
            auto const saved = routes->all();
            if (saved.empty())
            {
                return;
            }
            auto cfgs = channels.channelConfigs();
            auto const outcomes = nmosroute::restoreActivations(cfgs, legs, saved, knownDomains(), primaryDomainId, primaryDomainPath);
            for (auto const& o : outcomes)
            {
                using Kind = nmosroute::RestoreOutcome::Kind;
                switch (o.kind)
                {
                    case Kind::Skipped:
                        log::warn("restored_activation_skipped", {{"leg", o.active.legId}, {"reason", o.reason}});
                        continue;
                    case Kind::Disabled:
                        log::warn("restored_activation_disabled", {{"leg", o.active.legId}, {"flow_id", o.active.flowId.value_or("")}, {"reason", o.reason}});
                        break;
                    case Kind::Waiting:
                        log::info("nmos_connection_restored",
                            {
                                {"leg", o.active.legId},
                                {"master_enable", o.active.masterEnable},
                                {"domain_id", o.active.domainId},
                                {"flow_id", o.active.flowId.value_or("")},
                                {"waiting", o.reason},
                            });
                        break;
                    case Kind::Restored:
                        log::info("nmos_connection_restored",
                            {
                                {"leg", o.active.legId},
                                {"master_enable", o.active.masterEnable},
                                {"domain_id", o.active.domainId},
                                {"flow_id", o.active.flowId.value_or("")},
                            });
                        break;
                }
                restoredActive[o.active.legId] = o.active;
            }
            auto const applied = channels.applyChannels(cfgs);
            if (auto const err = std::get_if<std::string>(&applied))
            {
                log::error("nmos_connection_restore_failed", {{"details", *err}});
                restoredActive.clear();
                return;
            }
            cfg.channels = std::move(cfgs);
        }

        /// A PATCH that could not be applied is refused here (400 with the
        /// reason), so /active never shows it. Called with the model lock
        /// held: no channel manager lock here.
        void checkPatch(nmos::resource const& connection, web::json::value const& staged)
        {
            auto activation = readActivation(connection, staged);
            bool const sender = connection.type == nmos::types::sender;
            if (activation.domainId.empty() || activation.domainId == "auto")
            {
                activation.domainId = sender ? primaryDomainId : resolveReceiverDomain(activation.flowId.value_or(""));
            }
            if (sender && isOpen(staged.at(U("transport_params")).at(0), U("mxl_flow_id")))
            {
                activation.flowId = currentFlow(activation.legId);
            }
            refreshDomains();
            auto channelsCopy = cfg.channels;
            auto err = flowTaken(cfg.channels, activation);
            if (!err)
            {
                err = nmosroute::applyActivation(channelsCopy, legs, activation, knownDomains(), primaryDomainPath);
            }
            if (err)
            {
                log::warn("nmos_patch_refused", {{"leg", activation.legId}, {"details", *err}});
                throw web::json::json_exception(us(*err));
            }
        }

        /// `endpoint`: the /active or /staged of `connection`.
        nmosroute::Activation readActivation(nmos::resource const& connection, web::json::value const& endpoint)
        {
            nmosroute::Activation activation;
            activation.legId = su(connection.id);
            auto const& active = endpoint;
            activation.masterEnable = active.at(U("master_enable")).as_bool();
            auto const& params = active.at(U("transport_params")).at(0);
            if (params.has_field(U("mxl_domain_id")) && params.at(U("mxl_domain_id")).is_string())
            {
                activation.domainId = su(params.at(U("mxl_domain_id")).as_string());
            }
            if (params.has_field(U("mxl_flow_id")) && params.at(U("mxl_flow_id")).is_string())
            {
                auto const flow = su(params.at(U("mxl_flow_id")).as_string());
                if (flow != "auto")
                {
                    activation.flowId = flow;
                }
            }
            return activation;
        }

        void serverMain()
        {
            nmos::experimental::log_model logModel;
            std::ostream errorLog(std::cerr.rdbuf());
            std::filebuf discarded;
            std::ostream accessLog(&discarded);
            nmos::experimental::log_gate gate(errorLog, accessLog, logModel);

            try
            {
                nmos::node_model nodeModel;
                nodeId = nmosroute::nodeIdFor(cfg, cardId);
                deviceId = cfg.nmosSeed.empty() ? nmosroute::stableId(cardId, "device") : nmosroute::idFromSeed(cfg.nmosSeed, "device");
                web::json::value settings = web::json::value::object();
                settings[U("http_port")] = cfg.nmosPort;
                settings[U("label")] = web::json::value::string(us(cfg.nmosLabel.empty() ? cardName : cfg.nmosLabel));
                settings[U("description")] = web::json::value::string(U("mxl-decklink"));
                settings[U("seed_id")] = web::json::value::string(us(nodeId));
                settings[U("service_name_prefix")] = web::json::value::string(U("mxl-decklink"));
                settings[U("logging_level")] = 20;
                settings[U("control_protocol_ws_port")] = -1;
                // Addresses only: never a hostname, 0.0.0.0, or loopback.
                settings[U("href_mode")] = 2;
                if (!cfg.nmosHostAddress.empty())
                {
                    settings[U("host_address")] = web::json::value::string(us(cfg.nmosHostAddress));
                    web::json::value addresses = web::json::value::array();
                    web::json::push_back(addresses, web::json::value::string(us(cfg.nmosHostAddress)));
                    settings[U("host_addresses")] = std::move(addresses);
                }
                if (!cfg.nmosDnsSd)
                {
                    auto const off = (std::numeric_limits<int>::max)();
                    settings[U("pri")] = off;
                    settings[U("highest_pri")] = off;
                    settings[U("authorization_highest_pri")] = off;
                }
                if (!cfg.nmosRegistryAddress.empty())
                {
                    settings[U("registry_address")] = web::json::value::string(us(cfg.nmosRegistryAddress));
                    settings[U("registration_port")] = cfg.nmosRegistryPort;
                }
                nodeModel.settings = settings;
                nmos::insert_node_default_settings(nodeModel.settings);
                logModel.settings = nodeModel.settings;
                logModel.level = nmos::fields::logging_level(logModel.settings);

                primaryDomainPath = cfg.domainPath;
                primaryDomainId = cfg.outputDomainId.empty() ? mxlbridge::ensureDomainId(cfg.domainPath) : cfg.outputDomainId;
                refreshDomains();
                legs = nmosroute::enumerateLegs(cfg, cardId);
                if (cfg.nmosResumeConnections)
                {
                    restoreConnections();
                }

                // Park unassigned output receivers so they wait for IS-05 instead of retrying.
                {
                    auto cfgs = channels.channelConfigs();
                    bool changed = false;
                    for (auto& ch : cfgs)
                    {
                        if (ch.direction == config::Direction::Output && ch.videoFlowId.isNil() && ch.videoMxlActive)
                        {
                            ch.videoMxlActive = false;
                            changed = true;
                        }
                    }
                    if (changed)
                    {
                        auto const applied = channels.applyChannels(cfgs);
                        if (auto const err = std::get_if<std::string>(&applied))
                        {
                            throw std::runtime_error(*err);
                        }
                        cfg.channels = std::move(cfgs);
                    }
                }

                auto implementation = nmos::experimental::node_implementation()
                                          .on_parse_transport_file([](nmos::resource const&, nmos::resource const&, utility::string_t const&, utility::string_t const&,
                                                                       slog::base_gate&) -> web::json::value {
                                              throw std::runtime_error("MXL does not use a transport file");
                                          })
                                          .on_validate_connection_resource_patch([this](nmos::resource const&, nmos::resource const& connection, web::json::value const& staged,
                                                                                    slog::base_gate&) { checkPatch(connection, staged); })
                                          .on_resolve_auto([this](nmos::resource const& resource, nmos::resource const&, web::json::value& params) {
                                              if (!params.is_array() || params.size() == 0)
                                              {
                                                  return;
                                              }
                                              auto& legParams = params.at(0);
                                              bool const sender = resource.type == nmos::types::sender;
                                              for (auto const* name : {U("mxl_domain_id"), U("mxl_flow_id")})
                                              {
                                                  if (isOpen(legParams, name) && (sender || name == utility::string_t(U("mxl_domain_id"))))
                                                  {
                                                      legParams[name] = web::json::value::string(U("auto"));
                                                  }
                                              }
                                              nmos::details::resolve_auto(legParams, U("mxl_domain_id"), [&] {
                                                  if (sender)
                                                  {
                                                      return web::json::value::string(us(primaryDomainId));
                                                  }
                                                  std::string flow;
                                                  if (legParams.has_field(U("mxl_flow_id")) && legParams.at(U("mxl_flow_id")).is_string())
                                                  {
                                                      auto const text = su(legParams.at(U("mxl_flow_id")).as_string());
                                                      if (text != "auto")
                                                      {
                                                          flow = text;
                                                      }
                                                  }
                                                  auto const domain = resolveReceiverDomain(flow);
                                                  if (domain.empty())
                                                  {
                                                      throw std::runtime_error("cannot resolve mxl_domain_id");
                                                  }
                                                  return web::json::value::string(us(domain));
                                              });
                                              if (sender)
                                              {
                                                  nmos::details::resolve_auto(legParams, U("mxl_flow_id"), [&] {
                                                      auto const flow = currentFlow(su(resource.id));
                                                      if (flow.empty())
                                                      {
                                                          throw std::runtime_error("cannot resolve mxl_flow_id");
                                                      }
                                                      return web::json::value::string(us(flow));
                                                  });
                                              }
                                          })
                                          .on_set_transportfile([](nmos::resource const&, nmos::resource const&, web::json::value& transportFile) {
                                              transportFile = web::json::value::null();
                                          })
                                          // Not an authorization, everything is allowed: the only hook that sees the client of a request.
                                          .on_validate_authorization([this](nmos::experimental::scope const&) -> web::http::experimental::listener::route_handler {
                                              return [this](web::http::http_request request, web::http::http_response, utility::string_t const&,
                                                         web::http::experimental::listener::route_parameters const&) {
                                                  if (request.method() == web::http::methods::PATCH || request.method() == web::http::methods::POST)
                                                  {
                                                      rememberClient(su(request.request_uri().path()), su(request.remote_address()));
                                                  }
                                                  return pplx::task_from_result(true);
                                              };
                                          })
                                          .on_registration_changed([this](web::uri const& registrationUri) {
                                              isRegistered.store(!registrationUri.is_empty());
                                              if (!registrationUri.is_empty())
                                              {
                                                  wasRegistered.store(true);
                                              }
                                              log::info("nmos_registration",
                                                  {{"registered", !registrationUri.is_empty()},
                                                      {"registry", registrationUri.is_empty() ? "" : su(registrationUri.to_string())}});
                                          })
                                          .on_connection_activated([this](nmos::resource const&, nmos::resource const& connection) {
                                              if (!accept.load())
                                              {
                                                  return;
                                              }
                                              enqueue(readActivation(connection, connection.data.at(U("active"))), readPeer(connection));
                                          });

                auto server = nmos::experimental::make_node_server(nodeModel, implementation, logModel, gate);
                server.thread_functions.push_back([this, &nodeModel] {
                    try
                    {
                        {
                            auto lock = nodeModel.write_lock();
                            buildResources(nodeModel);
                        }
                        publishReady();
                        auto lock = nodeModel.write_lock();
                        nodeModel.wait(lock, [&] { return nodeModel.shutdown; });
                    }
                    catch (std::exception const& ex)
                    {
                        publishError(ex.what());
                    }
                });

                {
                    std::lock_guard const guard{modelMu};
                    model = &nodeModel;
                }
                nmos::server_guard guard(server);
                log::info("nmos_node_ready",
                    {
                        {"port", cfg.nmosPort},
                        {"node_id", nodeId},
                        {"domain_id", primaryDomainId},
                        {"registry", cfg.nmosRegistryAddress.empty() ? "dns-sd" : cfg.nmosRegistryAddress},
                    });

                {
                    std::unique_lock lock{readyMu};
                    readyCv.wait(lock, [&] { return ready; });
                }
                if (!error.empty())
                {
                    throw std::runtime_error(error);
                }

                // Block until stop() flags shutdown. The implementation thread
                // observes nodeModel.shutdown; this thread just keeps the guard alive.
                while (accept.load())
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
                {
                    auto lock = nodeModel.write_lock();
                    nodeModel.shutdown = true;
                    nodeModel.notify();
                }
                {
                    std::lock_guard const guard{modelMu};
                    model = nullptr;
                }
            }
            catch (std::exception const& ex)
            {
                publishError(ex.what());
                log::error("nmos_node_failed", {{"details", ex.what()}});
                std::lock_guard const guard{modelMu};
                model = nullptr;
            }
        }
    };

    Node::Node(config::Config const& cfg, channel::ChannelManager& channels, std::uint32_t cardPersistentId, std::string cardName)
        : _impl(std::make_unique<Impl>(cfg, channels, cardPersistentId, std::move(cardName)))
    {
    }

    Node::~Node()
    {
        stop();
    }

    void Node::setPersist(std::function<void()> persist)
    {
        _impl->persist = std::move(persist);
    }

    bool Node::registered() const
    {
        return _impl && _impl->isRegistered.load();
    }

    bool Node::registeredOnce() const
    {
        return _impl && _impl->wasRegistered.load();
    }

    void Node::start()
    {
        _impl->channels.setRuntimeFlowsHandler([impl = _impl.get()](int index, channel::InputChannel::RuntimeFlows const& flows) {
            impl->onRuntimeFlows(index, flows);
        });
        _impl->channels.setChannelsChangedHandler([impl = _impl.get()](std::vector<config::ChannelConfig> const& cfgs) { impl->onChannelsChanged(cfgs); });
        _impl->jobsThread = std::thread([impl = _impl.get()] { impl->workerLoop(); });
        _impl->serverThread = std::thread([impl = _impl.get()] { impl->serverMain(); });

        std::unique_lock lock{_impl->readyMu};
        _impl->readyCv.wait(lock, [&] { return _impl->ready; });
        if (!_impl->error.empty())
        {
            auto const message = _impl->error;
            lock.unlock();
            stop();
            throw std::runtime_error(message);
        }
    }

    void Node::stop()
    {
        if (!_impl)
        {
            return;
        }
        _impl->channels.setChannelsChangedHandler(nullptr);
        if (_impl->model != nullptr)
        {
            {
                auto lock = _impl->model->write_lock();
                nmos::erase_resource(_impl->model->node_resources, us(_impl->nodeId), false);
                _impl->model->notify();
            }
            auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (_impl->isRegistered.load() && std::chrono::steady_clock::now() < deadline)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }
        _impl->accept.store(false);
        _impl->jobStop.store(true);
        _impl->jobCv.notify_all();
        if (_impl->jobsThread.joinable())
        {
            _impl->jobsThread.join();
        }
        if (_impl->serverThread.joinable())
        {
            _impl->serverThread.join();
        }
    }
}
