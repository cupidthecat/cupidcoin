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

RestartCacheDescriptorBytes RestartMetadataShadow::capture_descriptor(const Node& node) {
    RestartCacheDescriptorBytes result{};
    node.chainstate_.with_metadata_shadow(node.chain_, {}, [&](const auto& descriptor, const auto&) {
        result = encode_restart_cache_descriptor(descriptor);
    });
    return result;
}

RestartCacheShadowExport RestartMetadataShadow::export_file_with_descriptor(const Node& node,
    const std::filesystem::path& path, const MetadataShadowLimits& limits, bool synchronize) {
    RestartCacheShadowExport result{};
    node.chainstate_.with_metadata_shadow(node.chain_, {}, [&](const auto& descriptor, const auto& source) {
        result.descriptor = encode_restart_cache_descriptor(descriptor);
        result.metadata = export_metadata_shadow(path, descriptor.metadata, source, limits, synchronize);
    });
    return result;
}

MetadataShadowReport RestartMetadataShadow::compare_file_with_descriptor(const Node& node,
    const std::filesystem::path& path, const MetadataShadowLimits& limits,
    std::span<const Byte> descriptor, const Hash& retained_digest) {
    const auto expected = verify_restart_cache_descriptor(descriptor, retained_digest);
    MetadataShadowReport result;
    node.chainstate_.with_metadata_shadow(node.chain_, {}, [&](const auto& current, const auto& source) {
        if (current != expected) throw Error("restart cache descriptor differs from the verified generation");
        result = compare_metadata_shadow(path, current.metadata, source, limits);
    });
    return result;
}

} // namespace cupid::detail
