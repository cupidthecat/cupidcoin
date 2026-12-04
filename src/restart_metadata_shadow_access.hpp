// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "restart_metadata_shadow.hpp"

namespace cupid {
class Node;
namespace detail {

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
    /** The explicit selected Chain lets tests reject foreign or superseded copies. */
    static void with_snapshot(const Node& node, const Chain& selected,
        const std::function<void(const MetadataShadowBinding&, const MetadataShadowSession&)>& consume);
};

} // namespace detail
} // namespace cupid
