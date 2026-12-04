// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "restart_metadata_shadow_access.hpp"
#include "cupid/node.hpp"

namespace cupid::detail {

void RestartMetadataShadow::with_snapshot(const Node& node, const Chain& selected,
    const std::function<void(const MetadataShadowBinding&, const MetadataShadowSession&)>& consume) {
    node.chainstate_.with_metadata_shadow(selected, consume);
}

MetadataShadowReport RestartMetadataShadow::export_file(const Node& node,
    const std::filesystem::path& path, const MetadataShadowLimits& limits) {
    MetadataShadowReport report;
    with_snapshot(node, node.chain_, [&](const auto& binding, const auto& source) {
        report = export_metadata_shadow(path, binding, source, limits);
    });
    return report;
}

MetadataShadowReport RestartMetadataShadow::compare_file(const Node& node,
    const std::filesystem::path& path, const MetadataShadowLimits& limits) {
    MetadataShadowReport report;
    with_snapshot(node, node.chain_, [&](const auto& binding, const auto& source) {
        report = compare_metadata_shadow(path, binding, source, limits);
    });
    return report;
}

} // namespace cupid::detail
