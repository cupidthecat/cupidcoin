// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "restart_metadata_cli.hpp"
#include "restart_metadata_shadow_access.hpp"
#include "chainstate_codec.hpp"
#include "cupid/node.hpp"
#include <algorithm>
#include <utility>

namespace cupid {
namespace {
using std::filesystem::path;
struct OutputPaths {
    path artifact, descriptor;
};
OutputPaths external_paths(const path& directory, const path& artifact, const path& descriptor) {
    const auto node = std::filesystem::canonical(directory);
    const auto resolve = [&](const path& value) {
        if (value.empty()) throw Error("restart cache path cannot be empty");
        const auto absolute = std::filesystem::absolute(value);
        if (absolute.filename().empty() || absolute.filename() == "." || absolute.filename() == "..")
            throw Error("restart cache path needs a file name");
        // Resolve the parent only. The actual file is opened with O_NOFOLLOW.
        const auto resolved = std::filesystem::canonical(absolute.parent_path()) / absolute.filename();
        if (std::mismatch(node.begin(), node.end(), resolved.begin(), resolved.end()).first == node.end())
            throw Error("restart cache files must be outside the node directory");
        return resolved;
    };
    OutputPaths paths{resolve(artifact), resolve(descriptor)};
    if (paths.artifact == paths.descriptor) throw Error("restart cache artifact and descriptor need distinct paths");
    return paths;
}
void require_limits(std::uint64_t nodes, std::uint64_t bytes) {
    if (nodes == 0 || bytes < detail::METADATA_SHADOW_HEADER_BYTES + Hash{}.size() + 4 +
                             detail::metadata_tree::ORDERED_BYTES)
        throw Error("restart cache requires positive node and complete-file byte limits");
}
} // namespace

VerifiedMetadataRestart read_verified_restart_option(const std::filesystem::path& directory,
    const ConsensusParams& params, const path& artifact, const path& descriptor, const Hash& retained,
    std::uint64_t max_nodes, std::uint64_t max_bytes) {
    require_limits(max_nodes, max_bytes);
    const auto paths = external_paths(directory, artifact, descriptor);
    if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(paths.artifact)) ||
        std::filesystem::file_size(paths.artifact) > max_bytes)
        throw Error("restart cache artifact must be a regular file within its byte limit");
    auto bytes = read_file(paths.descriptor, detail::RESTART_CACHE_DESCRIPTOR_BYTES);
    const auto verified = detail::verify_restart_cache_descriptor(bytes, retained);
    const auto& binding = verified.metadata;
    if (binding.network != params.network || binding.genesis != block_id(genesis_block(params).header) ||
        binding.parameters != tagged_hash("CupidCoin/chainstate-parameters/v1", chainstate_codec::parameters(params)))
        throw Error("restart cache descriptor belongs to another network or parameter set");
    return {paths.artifact, std::move(bytes), retained, max_nodes, max_bytes};
}

Hash export_verified_restart(const path& directory, const ConsensusParams& params,
    const path& artifact, const path& descriptor, std::uint64_t max_nodes, std::uint64_t max_bytes) {
    require_limits(max_nodes, max_bytes);
    const auto paths = external_paths(directory, artifact, descriptor);
    if (std::filesystem::exists(std::filesystem::symlink_status(paths.artifact)) ||
        std::filesystem::exists(std::filesystem::symlink_status(paths.descriptor)))
        throw Error("restart cache export requires two new files");
    const Node node(directory, params, ChainstateMode::indexed_metadata, {}, unix_time, {}, true);
    const auto result = detail::RestartMetadataShadow::export_file_with_descriptor(node,
        paths.artifact, {max_nodes, max_bytes}, true);
    const auto digest = detail::restart_cache_descriptor_digest(result.descriptor);
    detail::write_restart_cache_descriptor_file(paths.descriptor, result.descriptor);
    return digest;
}
} // namespace cupid
