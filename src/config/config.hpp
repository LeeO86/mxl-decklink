// SPDX-License-Identifier: MIT
// Environment-variable configuration schema per SPECIFICATION.md §4.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "config/videomodes.hpp"
#include "util/uuid.hpp"

namespace mxldl::config
{
    /// Thrown for any invalid configuration; main() maps it to exit 78
    /// (EX_CONFIG) with a structured error log entry (§4.3).
    class ConfigError : public std::runtime_error
    {
    public:
        using std::runtime_error::runtime_error;
    };

    enum class Direction
    {
        Input,
        Output,
    };

    enum class PixelFormat
    {
        YUV10, // bmdFormat10BitYUV → video/v210 (default)
        YUVA10, // fill+key → video/v210a
        YUV8, // bmdFormat8BitYUV, requires CHx_ALLOW_FORMAT_CONVERSION
    };

    enum class AudioSampleType
    {
        Int16,
        Int32,
    };

    /// CHx_SDI_LEVEL: how an output signals 3G-SDI (§7.1).
    enum class SdiLevel
    {
        A, // SMPTE Level A, single link for HD modes
        B, // SMPTE Level B
        Driver, // leave the driver's setting alone
    };

    char const* sdiLevelName(SdiLevel level);

    enum class TimestampSourceCfg
    {
        Hardware,
        Host,
    };

    enum class CardProfile
    {
        OneFullDuplex,
        TwoHalfDuplex,
        FourHalfDuplex,
        OneHalfDuplex,
    };

    enum class DeckLinkLibMode
    {
        Bundled,
        HostMount,
    };

    /// One MXL audio/float32 flow fed from (or feeding into) a subset of the
    /// DeckLink interleaved PCM via `deckLinkChannels` (routing matrix row).
    struct AudioFlowConfig
    {
        int index = 0; // n in CHx_AFn_
        util::Uuid flowId{}; // nil UUID = unassigned (outputs only)
        int channelCount = 2; // MXL flow channel count (1..64)
        std::vector<int> deckLinkChannels; // size == channelCount; DeckLink indices
        std::string label;
        /// IS-05 master_enable for this audio leg. False stops the MXL read/write
        /// without forgetting `flowId` (BCP-007-03).
        bool mxlActive = true;
        /// Output channels: MXL domain directory of this audio flow when it is
        /// not `MXL_DOMAIN_PATH` (set by an IS-05 activation of this audio
        /// receiver). Empty means the process domain. Each receiver has its
        /// own: video and audio of one output may come from different domains.
        std::string readerDomainPath;
        std::string readerDomainId; // its domain id, to find the flow in another directory with this id

        bool operator==(AudioFlowConfig const&) const = default;
    };

    struct ChannelConfig
    {
        int index = 0; // the x in CHx_
        Direction direction = Direction::Input;
        int subdeviceIndex = 0;
        std::string videoModeName = "auto"; // "auto" or table name
        std::optional<VideoMode> videoMode; // resolved when not auto
        PixelFormat pixelFormat = PixelFormat::YUV10;
        bool allowFormatConversion = false;
        bool ancEnable = false;
        bool audioEnable = true;
        int audioChannelCount = 16; // DeckLink interleaved width
        AudioSampleType audioSampleType = AudioSampleType::Int32;

        util::Uuid videoFlowId{};
        std::vector<AudioFlowConfig> audioFlows;
        std::optional<util::Uuid> ancFlowId;
        /// IS-05 master_enable for the video leg and the ANC leg (BCP-007-03).
        /// False parks an output (no playback) and skips that input writer.
        bool videoMxlActive = true;
        bool ancMxlActive = true;
        /// Output channels: MXL domain directory of the video flow, when it is
        /// not `MXL_DOMAIN_PATH` (set by an IS-05 activation of the video
        /// receiver). Empty means the process domain. Audio flows carry their
        /// own (AudioFlowConfig::readerDomainPath).
        std::string readerDomainPath;
        std::string readerDomainId; // as AudioFlowConfig::readerDomainId
        std::string videoFlowLabel; // defaulted at validation
        std::string groupHint;
        std::optional<util::Uuid> deviceId;
        std::optional<util::Uuid> sourceId;

        int grainCount = 0; // 0 = derive default (12 HD / 8 UHD)
        int audioBufferMs = 200;
        int commitBatchHintVideo = 1;
        int commitBatchHintAudio = 256;
        int outputPrerollGrains = 3;
        int readerTimeoutMs = 50;
        /// Output channels: read this many grains behind the newest one
        /// (mirrored sources arrive with 1–2 grains of fabrics lag, §2.4).
        int readOffsetGrains = 0;
        /// Output channels: 3G-SDI level set before the output is enabled.
        SdiLevel sdiLevel = SdiLevel::A;
        std::string label; // defaulted to "ch<x>"

        [[nodiscard]] bool isAutoMode() const
        {
            return videoModeName == "auto";
        }

        [[nodiscard]] int effectiveGrainCount() const;

        bool operator==(ChannelConfig const&) const = default;
    };

    /// Name of an audio flow in the channel's labels and group hints: "Audio",
    /// from the second flow on with its number ("Audio 2").
    std::string audioRole(ChannelConfig const& channel, int audioFlowIndex);

    struct Config
    {
        // Card selection (§4.1) — exactly one of the three is set.
        std::optional<std::uint32_t> cardId; // BMDDeckLinkPersistentID
        std::optional<std::string> cardName;
        std::optional<int> cardIndex;

        std::optional<CardProfile> cardProfile;
        /// Own output domain directory. `MXL_OUTPUT_DOMAIN_DIR`, with
        /// `MXL_DOMAIN_PATH` kept as an alias.
        std::string domainPath = "/Volumes/mxl/mxl-decklink";
        /// Set when `MXL_OUTPUT_DOMAIN_ID` (or the NMOS seed) names the domain.
        /// Empty until startup resolves `domain_def.json`.
        std::string outputDomainId;
        /// Written into options.json only when the file does not already exist.
        std::optional<std::uint64_t> historyDurationNs;
        TimestampSourceCfg timestampSource = TimestampSourceCfg::Hardware;
        std::optional<std::string> hugepagePath;
        std::optional<std::vector<int>> cpuPinList;
        int realtimePriority = 50;
        bool rtSched = false;
        std::optional<std::string> ptpInterface;
        // One consolidated HTTP port (§7.1): web UI + REST API + health
        // endpoints + Prometheus metrics. WEB_ENABLE only gates the UI and
        // the mutating API; health/metrics are always served.
        bool webEnable = true;
        int webPort = 8080;
        /// Optional BCP-007-03 NMOS node (IS-04 v1.3 + IS-05 v1.2). The binary
        /// must be built with MXL_DECKLINK_NMOS; otherwise NMOS_ENABLE is rejected.
        bool nmosEnable = false;
        int nmosPort = 3212;
        std::string nmosLabel;
        /// UUIDv5 name. Empty keeps the legacy card-id identity.
        std::string nmosSeed;
        /// Tag name → values. Applied to the node and the device.
        std::map<std::string, std::vector<std::string>> nmosTags;
        std::string nmosRegistryAddress;
        int nmosRegistryPort = 3210;
        /// Empty means the registration address.
        std::string nmosQueryAddress;
        /// Negative means registration port + 1.
        int nmosQueryPort = -1;
        /// When false, DNS-SD browse and mDNS advertisement are both off.
        bool nmosDnsSd = false;
        /// Restore the last IS-05 /active of every Sender and Receiver after
        /// a restart (state/connections.json next to the config file, §7.7).
        bool nmosResumeConnections = true;
        /// IP literal announced in IS-04/IS-05. Empty means the first
        /// non-loopback IPv4, resolved at startup when NMOS is enabled.
        std::string nmosHostAddress;
        std::optional<std::string> configFile; // §4.5
        std::string configDir = "/config";
        bool cleanupOnExit = false;
        std::string domainScanPath = "/Volumes/mxl"; // §7.6
        int minHealthyChannels = 1;
        int signalLossTimeoutS = 30;
        int startupMaxRetries = 10;
        int shutdownTimeoutS = 10;
        std::string logLevel = "info";
        std::string logFormat = "json";
        DeckLinkLibMode libMode = DeckLinkLibMode::Bundled;

        // Testing facility (documented in README, not in the spec): "sdk" or "mock".
        std::string backend = "sdk";

        /// Set at runtime when the process fell back to the mock card because
        /// the real DeckLink open failed and no channels were configured yet.
        bool cardOpenFallback = false;

        std::vector<ChannelConfig> channels;

        /// True when the configuration was assembled from legacy v1.0
        /// single-channel variables (§4.4).
        bool legacyMode = false;
    };

    /// Environment accessor indirection so tests can inject variables.
    using EnvReader = std::function<std::optional<std::string>(std::string const&)>;

    /// Reads the real process environment.
    EnvReader systemEnv();

    /// The directory for state: `CONFIG_DIR`, with `STATE_DIR` as its second
    /// name. Throws ConfigError when both are set and differ.
    std::string configDirectory(EnvReader const& reader);

    /// Parses and validates the full configuration (§4.1–§4.4).
    /// Throws ConfigError on any violation.
    Config loadConfig(EnvReader const& env);

    /// True when the card-wide (non-channel) parts are identical — used to
    /// decide `restart_required` for runtime config changes (§7.5.3).
    bool globalPartEquals(Config const& a, Config const& b);

    char const* directionName(Direction d);
    char const* profileName(CardProfile p);
}
