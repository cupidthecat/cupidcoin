// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "restart_cache_descriptor.hpp"

namespace cupid {
class Node;
namespace detail {

struct RestartCacheShadowExport {
    RestartCacheDescriptorBytes descriptor;
    MetadataShadowReport metadata;
};

/** Internal experiment after ordinary unanchored indexed startup.
 * The caller serializes Node operations. The synchronous callback cannot
 * retain its session or reenter the owner.
 */
class RestartMetadataShadow {
public:
    static MetadataShadowReport export_file(const Node& node, const std::filesystem::path& path,
                                           const MetadataShadowLimits& limits);
    static MetadataShadowReport compare_file(const Node& node, const std::filesystem::path& path,
                                            const MetadataShadowLimits& limits);
    /** Return a canonical exact-generation descriptor after ordinary verified
     * disk-selected startup. The caller must retain its digest independently.
     */
    static RestartCacheDescriptorBytes capture_descriptor(const Node& node);
    /** Capture the descriptor and export its metadata artifact under the same
     * pinned generation. Local synchronization does not retain a digest independently.
     */
    static RestartCacheShadowExport export_file_with_descriptor(const Node& node,
        const std::filesystem::path& path, const MetadataShadowLimits& limits, bool synchronize = false);
    /** Verify the supplied digest, then compare the entire captured descriptor
     * and metadata artifact in one owning read snapshot. No startup authority.
     */
    static MetadataShadowReport compare_file_with_descriptor(const Node& node,
        const std::filesystem::path& path, const MetadataShadowLimits& limits,
        std::span<const Byte> descriptor, const Hash& retained_digest);
    /** The explicit selected Chain lets tests reject foreign or superseded copies. */
    static void with_snapshot(const Node& node, const Chain& selected,
        const std::function<void(const MetadataShadowBinding&, const MetadataShadowSession&)>& consume);
};

} // namespace detail
} // namespace cupid
