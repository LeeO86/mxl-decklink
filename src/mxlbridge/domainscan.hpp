// SPDX-License-Identifier: MIT
// MXL domain and flow discovery + domain creation (SPECIFICATION.md §7.6).
//
// Everything here is deliberately filesystem-based (documented MXL
// on-disk layout: {domain}/{uuid}.mxl-flow/{flow_def.json,data,...},
// domain-level options.json, and the mxl-hands-on domain_def.json marker):
// no mxlInstance is created on foreign domains, so browsing can never disturb
// them.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace mxldl::mxlbridge
{
    struct DomainInfo
    {
        std::string path;
        std::optional<std::string> id; // from domain_def.json
        std::optional<std::string> label;
        std::optional<std::string> description;
        bool isTmpfs = false;
        bool hasOptionsJson = false;
        std::optional<std::uint64_t> historyDurationNs; // from options.json
        std::size_t flowCount = 0;
    };

    struct FlowSummary
    {
        std::string id; // flow UUID
        std::string format; // urn:x-nmos:format:…
        std::string mediaType; // video/v210, audio/float32, video/smpte291
        std::string label;
        std::string groupHint;
        // Video geometry / rate (when present in the descriptor).
        std::optional<std::uint32_t> width;
        std::optional<std::uint32_t> height;
        std::optional<std::int64_t> rateNumerator;
        std::optional<std::int64_t> rateDenominator;
        bool interlaced = false;
        std::optional<std::uint32_t> channelCount; // audio
        // Liveness + runtime info (flock check / mxlFlowInfo header).
        bool active = false;
        std::optional<std::uint64_t> headIndex;
        std::optional<std::uint64_t> lastWriteTimeNs;
        std::optional<std::uint32_t> grainCount;
    };

    /// Scans `root` (bounded depth) for MXL domains: directories carrying a
    /// domain_def.json, an options.json, or at least one *.mxl-flow entry.
    std::vector<DomainInfo> scanDomains(std::string const& root, int maxDepth = 3);

    /// Lists the flows of one domain directory.
    std::vector<FlowSummary> listFlows(std::string const& domainPath);

    /// Newest grain or sample index of a flow in `domainPath`, from its header
    /// (0 = nothing written yet). nullopt when the flow is not there.
    std::optional<std::uint64_t> flowHead(std::string const& domainPath, std::string const& flowId);

    /// True when the newest grain or sample of the flow is less than 500 ms
    /// old. The files of a killed writer stay, so that the directory exists
    /// says nothing.
    bool flowIsLive(std::string const& domainPath, std::string const& flowId);

    struct CreateDomainRequest
    {
        std::string path; // absolute, must be contained in the scan root
        std::string label;
        std::string description;
        std::optional<std::uint64_t> historyDurationNs; // writes options.json
    };

    struct CreateDomainResult
    {
        std::string path;
        std::string id; // generated domain UUID
        bool isTmpfs = false; // callers warn when false
    };

    /// Creates a domain directory per §7.6: mkdir -p, domain_def.json
    /// (generated id + label/description), optional options.json. Fails when
    /// the path escapes `scanRoot` or a domain already exists there.
    std::variant<CreateDomainResult, std::string> createDomain(CreateDomainRequest const& request, std::string const& scanRoot);

    struct OutputDomainSpec
    {
        std::string path;
        /// When set, an existing domain_def.json with a different id is an error
        /// and is not overwritten. When unset, an existing id is kept.
        std::optional<std::string> id;
        /// Written to options.json only when that file does not exist.
        std::optional<std::uint64_t> historyDurationNs;
    };

    /// Creates the output domain when needed. Never rewrites an existing
    /// domain_def.json. Throws std::runtime_error. A message starting with
    /// "domain_id_mismatch:" means the configured id does not match the file.
    [[nodiscard]] std::string adoptOutputDomain(OutputDomainSpec const& spec);

    /// Before the own flow is written: makes the own domain again when somebody
    /// removed it, and removes a leftover directory of the flow without a data
    /// file, on which MXL's writer would fail for ever.
    void prepareOwnFlow(OutputDomainSpec const& spec, std::string const& flowId);

    /// True when a process has a flow of this domain open for writing.
    [[nodiscard]] bool hasActiveWriter(std::string const& domainPath);

    /// Removes the own output domain at a clean stop. Reads the id again first:
    /// a directory that now has another id, holds another domain, or a flow that another
    /// process writes, stays.
    /// Returns why it was not removed.
    [[nodiscard]] std::optional<std::string> removeOutputDomain(std::string const& domainPath, std::string const& id);

    /// Reads `domain_def.json` in `domainPath`. When the file is missing, writes
    /// one with a path-stable UUID (BCP-007-03 domain identity). Does not rewrite
    /// an existing file. Returns the id.
    std::string ensureDomainId(std::string const& domainPath);

    /// True when `path` resolves (via weakly_canonical) to `root` or a
    /// subdirectory of it. Rejects `..` traversal and non-segment prefix
    /// matches (e.g. `/dev/shm-evil` does not count as under `/dev/shm`).
    bool pathIsUnderRoot(std::string const& path, std::string const& root);
}
