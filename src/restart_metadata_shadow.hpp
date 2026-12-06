// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "chain_metadata_index.hpp"
#include <array>
#include <filesystem>

namespace cupid::detail {

inline constexpr std::size_t METADATA_SHADOW_HEADER_BYTES = 520;

/** Captured after full verification from one owning primary read snapshot.
 * File contents never establish this binding or authorize a node to start.
 */
struct MetadataShadowBinding {
    std::uint32_t network = 0;
    Hash parameters{}, genesis{};
    std::uint64_t arrivals = 0;
    Hash anchor{}, tip{};
    std::uint64_t height = 0;
    Work work{};
    Hash selected_root{};
    std::uint64_t coins = 0, transaction_ids = 0;
    Hash entries{}, arrival_root{}, active{};
    bool operator==(const MetadataShadowBinding&) const = default;
};

/** Explicit caller budgets, additional to the captured tree cardinality bound.
 * The file allowance includes the fixed header. Zero permits no artifact.
 */
struct MetadataShadowLimits {
    std::uint64_t max_nodes = 0;
    std::uint64_t max_file_bytes = 0;
};

struct MetadataShadowHeader {
    MetadataShadowBinding binding;
    std::uint64_t nodes = 0, frame_bytes = 0;
    bool operator==(const MetadataShadowHeader&) const = default;
};

struct MetadataShadowReport {
    std::uint64_t nodes = 0, frame_bytes = 0;
    bool operator==(const MetadataShadowReport&) const = default;
};

using MetadataShadowHeaderBytes = std::array<Byte, METADATA_SHADOW_HEADER_BYTES>;
MetadataShadowHeaderBytes encode_metadata_shadow_header(const MetadataShadowHeader& header);
MetadataShadowHeader decode_metadata_shadow_header(std::span<const Byte> bytes);

/** Export only reachable metadata into a new exclusive regular file.
 * The optional local synchronization also checks file and parent-directory
 * fsync. Neither mode establishes independent operator retention.
 */
MetadataShadowReport export_metadata_shadow(const std::filesystem::path& path,
    const MetadataShadowBinding& expected, const MetadataShadowSession& source,
    const MetadataShadowLimits& limits, bool synchronize = false);

/** Authenticate an isolated import and compare all complete semantic sequences.
 * Each comparison establishes exhaustion on both sides.
 * No imported lease, private index or authority is published into the node.
 */
MetadataShadowReport compare_metadata_shadow(const std::filesystem::path& path,
    const MetadataShadowBinding& expected, const MetadataShadowSession& source,
    const MetadataShadowLimits& limits);

/** Read the bounded canonical file into a caller-owned unpublished workspace.
 * Checks framing and individual node encodings, not dependency completeness;
 * the recipient must authenticate the complete reachable union before use.
 */
MetadataShadowHeader read_metadata_shadow(const std::filesystem::path& path,
    const MetadataShadowBinding& expected, const MetadataShadowLimits& limits,
    const std::function<void(const Hash&, std::span<const Byte>)>& consume);

} // namespace cupid::detail
