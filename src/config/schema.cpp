// SPDX-License-Identifier: MIT
#include "schema.hpp"

#include <cstdlib>

#include "config/videomodes.hpp"

namespace mxldl::config
{
    namespace
    {
        std::vector<SettingMeta> buildSchema()
        {
            std::vector<std::string> videoModes = {"auto"};
            for (auto const& m : allVideoModes())
            {
                videoModes.push_back(m.name);
            }

            return {
                // --- Global (§4.1) -------------------------------------------------
                {"MXL_DECKLINK_CARD_ID", SettingKind::Global, "hex32", {}, "",
                    "BMDDeckLinkPersistentID of the card (hex, e.g. 0xa1b2c3d4). Stable across reboots; recommended selector. Optional — defaults to card index 0 when unset.", true},
                {"MXL_DECKLINK_CARD_NAME", SettingKind::Global, "string", {}, "",
                    "Card display name selector (lab use; not reboot-stable).", true},
                {"MXL_DECKLINK_CARD_INDEX", SettingKind::Global, "int", {}, "0",
                    "Zero-based card index selector. Default when no CARD_ID/NAME/INDEX is set (first-deploy friendly).", true},
                {"MXL_DECKLINK_CARD_PROFILE", SettingKind::Global, "enum",
                    {"one-full-duplex", "two-half-duplex", "four-half-duplex", "one-half-duplex"}, "",
                    "Card profile applied at startup (SDI cards only).", true},
                {"MXL_OUTPUT_DOMAIN_DIR", SettingKind::Global, "path", {}, "/Volumes/mxl/mxl-decklink",
                    "This function's own MXL output domain directory. Created when missing. Alias: MXL_DOMAIN_PATH.", true},
                {"MXL_DOMAIN_PATH", SettingKind::Global, "path", {}, "",
                    "Alias of MXL_OUTPUT_DOMAIN_DIR. Kept so existing deployments keep working.", true},
                {"MXL_OUTPUT_DOMAIN_ID", SettingKind::Global, "uuid", {}, "",
                    "Stable id written into domain_def.json when the file is created. An existing file with a different id is left untouched and startup fails.", true},
                {"MXL_HISTORY_DURATION_MS", SettingKind::Global, "int", {}, "",
                    "history_duration written to options.json only when that file does not already exist.", true},
                {"MXL_HISTORY_DURATION_NS", SettingKind::Global, "int", {}, "",
                    "The same setting in nanoseconds. Set only one of the two.", true},
                {"MXL_TIMESTAMP_SOURCE", SettingKind::Global, "enum", {"hardware", "host"}, "hardware",
                    "Frame timestamp source (§3.5).", true},
                {"MXL_HUGEPAGE_PATH", SettingKind::Global, "path", {}, "", "Optional HugePages mount for grain buffers.", true},
                {"MXL_CPU_PIN_LIST", SettingKind::Global, "cpulist", {}, "",
                    "CPU list for streaming-thread pinning (outside Kubernetes only).", true},
                {"MXL_REALTIME_PRIORITY", SettingKind::Global, "int", {}, "50", "SCHED_FIFO priority (1-99); requires RT_SCHED.", true},
                {"RT_SCHED", SettingKind::Global, "bool", {}, "false", "Enable SCHED_FIFO for the channel threads (needs an rtprio limit).", true},
                {"MXL_PTP_INTERFACE", SettingKind::Global, "string", {}, "", "PTP status correlation interface (informational).", true},
                {"WEB_ENABLE", SettingKind::Global, "bool", {}, "true",
                    "Enable the web interface and the mutating REST API (§7.5). Health endpoints and /metrics are always served.", true},
                {"WEB_PORT", SettingKind::Global, "port", {}, "8080",
                    "Consolidated HTTP port: web UI, REST API, /livez /readyz /statusz, /metrics (§7.1).", true},
                {"NMOS_ENABLE", SettingKind::Global, "bool", {}, "false",
                    "Expose an AMWA IS-04/IS-05 node for MXL flows (BCP-007-03). Requires a build with MXL_DECKLINK_NMOS.", true},
                {"NMOS_PORT", SettingKind::Global, "port", {}, "3212",
                    "HTTP port for the NMOS Node and Connection APIs. The next port is used for NMOS WebSocket subscriptions.", true},
                {"NMOS_LABEL", SettingKind::Global, "string", {}, "",
                    "NMOS node label and device-label prefix. Defaults to the DeckLink card name.", true},
                {"NMOS_SEED", SettingKind::Global, "string", {}, "",
                    "UUIDv5 seed for the node, device, sources, senders, receivers, and the default output domain id. Same seed, same ids after restart.", true},
                {"NMOS_TAGS", SettingKind::Global, "string", {}, "",
                    "JSON object of tag name to array of strings, added to the node and device.", true},
                {"NMOS_REGISTRY_ADDRESS", SettingKind::Global, "string", {}, "",
                    "Unicast IS-04 Registration API host. With NMOS_DNS_SD=false an empty value does not browse or advertise.", true},
                {"NMOS_REGISTRY_PORT", SettingKind::Global, "port", {}, "3210",
                    "Registration API port used with NMOS_REGISTRY_ADDRESS.", true},
                {"NMOS_QUERY_ADDRESS", SettingKind::Global, "string", {}, "",
                    "Query API host. Defaults to NMOS_REGISTRY_ADDRESS.", true},
                {"NMOS_QUERY_PORT", SettingKind::Global, "port", {}, "",
                    "Query API port. Defaults to NMOS_REGISTRY_PORT + 1.", true},
                {"NMOS_DNS_SD", SettingKind::Global, "bool", {}, "false",
                    "When false, DNS-SD browsing and mDNS self-advertisement are both off (no Avahi required).", true},
                {"NMOS_RESUME_CONNECTIONS", SettingKind::Global, "bool", {}, "true",
                    "Restore the last IS-05 activation of every MXL sender and receiver after a restart (state/connections.json next to the config file).", true},
                {"NMOS_HOST_ADDRESS", SettingKind::Global, "string", {}, "",
                    "IP address literal announced in IS-04 and IS-05. Default: first non-loopback IPv4.", true},
                {"CONFIG_DIR", SettingKind::Global, "path", {}, "/config",
                    "Directory for state this process writes (config file). Survives restarts when mounted.", true},
                {"STATE_DIR", SettingKind::Global, "path", {}, "",
                    "Second name of CONFIG_DIR. Set only one of the two. Env-only setting.", true},
                {"MXL_CONFIG_FILE", SettingKind::Global, "path", {}, "",
                    "JSON configuration file. Overrides CONFIG_DIR/mxl-decklink.json. Env-only setting.", true},
                {"MXL_CLEANUP_ON_EXIT", SettingKind::Global, "bool", {}, "false",
                    "On SIGTERM, remove this function's own output domain directory.", true},
                {"MXL_DOMAIN_SCAN_PATH", SettingKind::Global, "path", {}, "/Volumes/mxl",
                    "Parent of MXL domain directories (§7.6), including mirror-* siblings.", true},
                {"MXL_HEALTH_MIN_HEALTHY_CHANNELS", SettingKind::Global, "int", {}, "1",
                    "Readiness threshold (§7.2). Auto-clamped to 0 when no channels are configured yet.", true},
                {"SIGNAL_LOSS_TIMEOUT_S", SettingKind::Global, "int", {}, "30", "Window without signal before a stream reset cycle (§3.6).", true},
                {"STARTUP_MAX_RETRIES", SettingKind::Global, "int", {}, "10", "Card-level startup retries (§3.10).", true},
                {"SHUTDOWN_TIMEOUT_S", SettingKind::Global, "int", {}, "10", "SIGTERM grace period (§3.10).", true},
                {"LOG_LEVEL", SettingKind::Global, "enum", {"trace", "debug", "info", "warn", "error"}, "info", "Log level.", true},
                {"LOG_FORMAT", SettingKind::Global, "enum", {"json", "text"}, "json", "Log format.", true},
                {"DECKLINK_LIB_MODE", SettingKind::Global, "enum", {"bundled", "hostmount"}, "bundled",
                    "Documentation of the libDeckLinkAPI.so provisioning pattern (§5.1).", true},
                {"MXL_DECKLINK_BACKEND", SettingKind::Global, "enum", {"sdk", "mock"}, "sdk", "Testing facility: 'mock' uses the software card.",
                    true},

                // --- Per channel (§4.2), keyed by suffix ---------------------------
                {"DIRECTION", SettingKind::Channel, "enum", {"input", "output"}, "",
                    "Channel direction; presence activates the channel.", false},
                {"SUBDEVICE_INDEX", SettingKind::Channel, "int", {}, "", "Zero-based sub-device index within the card.", false},
                {"VIDEO_MODE", SettingKind::Channel, "enum", videoModes, "auto",
                    "'auto' (input format detection, inputs only) or an explicit mode (§3.2.1). "
                    "Another mode gives an input new video and ANC flow ids: connect its receivers again.",
                    false},
                {"PIXEL_FORMAT", SettingKind::Channel, "enum", {"10BitYUV", "10BitYUVA", "8BitYUV"}, "10BitYUV",
                    "DeckLink pixel format (§3.3). 10BitYUVA: outputs only.", false},
                {"ALLOW_FORMAT_CONVERSION", SettingKind::Channel, "bool", {}, "false", "Permit 8-bit → v210 expansion (§3.3).", false},
                {"VIDEO_ANC_ENABLE", SettingKind::Channel, "bool", {}, "false", "Create an additional video/smpte291 ANC flow.", false},
                {"AUDIO_ENABLE", SettingKind::Channel, "bool", {}, "true", "Enable DeckLink audio and MXL audio flows.", false},
                {"AUDIO_CHANNEL_COUNT", SettingKind::Channel, "enum", {"2", "8", "16", "32", "64"}, "16",
                    "DeckLink interleaved PCM width (routing matrix source/sink size).", false},
                {"AUDIO_SAMPLE_TYPE", SettingKind::Channel, "enum", {"16bit", "32bit"}, "32bit", "DeckLink audio sample type.", false},
                {"MXL_VIDEO_FLOW_ID", SettingKind::Channel, "uuid", {}, "", "Video flow UUID (stable, managed externally).", false},
                {"MXL_ACTIVE", SettingKind::Channel, "bool", {}, "true",
                    "IS-05 master_enable for the video leg. Persisted so a connection survives a restart.", false},
                {"MXL_ANC_FLOW_ID", SettingKind::Channel, "uuid", {}, "", "ANC flow UUID (required when ANC enabled).", false},
                {"MXL_VIDEO_FLOW_LABEL", SettingKind::Channel, "string", {}, "", "Human-readable video flow label.", false},
                {"MXL_GROUP_HINT", SettingKind::Channel, "string", {}, "", "NMOS grouphint value (defaults to the channel label).", false},
                // Audio-flow templates (§4.2): concrete keys are CHx_AFn_FLOW_ID etc.
                {"FLOW_ID", SettingKind::AudioFlow, "uuid", {}, "",
                    "MXL audio flow UUID. Nil UUID (00000000-…) means unassigned (outputs only).", false},
                {"CHANNEL_COUNT", SettingKind::AudioFlow, "int", {}, "2", "MXL audio/float32 channel count for this flow (1–64).", false},
                {"MAP", SettingKind::AudioFlow, "intlist", {}, "",
                    "Comma-separated DeckLink channel indices (length = CHANNEL_COUNT) mapping into this flow.", false},
                {"LABEL", SettingKind::AudioFlow, "string", {}, "", "Human-readable audio flow label.", false},
                {"MXL_ACTIVE", SettingKind::AudioFlow, "bool", {}, "true",
                    "IS-05 master_enable for this audio flow.", false},
                {"MXL_DEVICE_ID", SettingKind::Channel, "uuid", {}, "", "device_id in the flow descriptors.", false},
                {"MXL_SOURCE_ID", SettingKind::Channel, "uuid", {}, "", "source_id in the flow descriptors.", false},
                {"GRAIN_COUNT", SettingKind::Channel, "int", {}, "", "Requested video ring depth in grains (12 HD / 8 UHD default).", false},
                {"AUDIO_BUFFER_MS", SettingKind::Channel, "int", {}, "200", "Requested audio ring length in ms.", false},
                {"COMMIT_BATCH_HINT", SettingKind::Channel, "int", {}, "", "maxCommitBatchSizeHint for the flow writers.", false},
                {"OUTPUT_PREROLL_GRAINS", SettingKind::Channel, "int", {}, "3", "Output channels: grains buffered before playback start.", false},
                {"READER_TIMEOUT_MS", SettingKind::Channel, "int", {}, "50", "Output channels: longest wait for a grain or audio block; never past the frames the card still holds (preroll - 1).", false},
                {"SDI_LEVEL", SettingKind::Channel, "enum", {"A", "B", "driver"}, "A",
                    "Output channels: 3G-SDI SMPTE level set before the output starts (A: Level A, single link for HD modes; B: Level B; driver: leave the driver's setting).", false},
                {"READ_OFFSET_GRAINS", SettingKind::Channel, "int", {}, "0",
                    "Output channels: read this many grains behind the newest grain (1-2 for mirrored sources with fabrics lag).", false},
                {"LABEL", SettingKind::Channel, "string", {}, "", "Channel label for logs/metrics (defaults to ch<x>).", false},
            };
        }
    }

    std::vector<SettingMeta> const& settingsSchema()
    {
        static std::vector<SettingMeta> const schema = buildSchema();
        return schema;
    }

    std::optional<std::pair<int, std::string>> parseChannelKey(std::string_view key)
    {
        if (key.size() < 4 || key.substr(0, 2) != "CH")
        {
            return std::nullopt;
        }
        std::size_t i = 2;
        int idx = 0;
        bool haveDigit = false;
        while (i < key.size() && key[i] >= '0' && key[i] <= '9')
        {
            idx = idx * 10 + (key[i] - '0');
            haveDigit = true;
            ++i;
        }
        if (!haveDigit || i >= key.size() || key[i] != '_' || idx > 15)
        {
            return std::nullopt;
        }
        return std::make_pair(idx, std::string(key.substr(i + 1)));
    }

    std::optional<std::pair<int, std::string>> parseAudioFlowSuffix(std::string_view suffix)
    {
        // AF<n>_<FIELD> with n in 0..15.
        if (suffix.size() < 4 || suffix[0] != 'A' || suffix[1] != 'F')
        {
            return std::nullopt;
        }
        std::size_t i = 2;
        int idx = 0;
        bool haveDigit = false;
        while (i < suffix.size() && suffix[i] >= '0' && suffix[i] <= '9')
        {
            idx = idx * 10 + (suffix[i] - '0');
            haveDigit = true;
            ++i;
        }
        if (!haveDigit || i >= suffix.size() || suffix[i] != '_' || idx > 15)
        {
            return std::nullopt;
        }
        return std::make_pair(idx, std::string(suffix.substr(i + 1)));
    }

    std::optional<SettingMeta> lookupSetting(std::string_view key)
    {
        if (auto const ch = parseChannelKey(key))
        {
            if (auto const af = parseAudioFlowSuffix(ch->second))
            {
                for (auto const& m : settingsSchema())
                {
                    if (m.kind == SettingKind::AudioFlow && m.key == af->second)
                    {
                        return m;
                    }
                }
                return std::nullopt;
            }
            for (auto const& m : settingsSchema())
            {
                if (m.kind == SettingKind::Channel && m.key == ch->second)
                {
                    return m;
                }
            }
            return std::nullopt;
        }
        for (auto const& m : settingsSchema())
        {
            if (m.kind == SettingKind::Global && m.key == key)
            {
                return m;
            }
        }
        return std::nullopt;
    }
}
