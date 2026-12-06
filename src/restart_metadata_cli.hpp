// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/chainstate.hpp"

namespace cupid {
/** Validate the explicit artifact/descriptor paths, limits and retained
 * digest before opening the primary node. Startup authenticates the content
 * again within its pinned primary read snapshot.
 */
VerifiedMetadataRestart read_verified_restart_option(const std::filesystem::path& directory,
    const ConsensusParams& params, const std::filesystem::path& artifact,
    const std::filesystem::path& descriptor, const Hash& retained,
    std::uint64_t max_nodes, std::uint64_t max_bytes);

/** Export from a stopped, fully validated indexed v3 node. Both output paths
 * must be new and outside the node directory. Returns a separately retainable
 * digest only after both files have been written and locally synchronized.
 */
Hash export_verified_restart(const std::filesystem::path& directory, const ConsensusParams& params,
    const std::filesystem::path& artifact, const std::filesystem::path& descriptor,
    std::uint64_t max_nodes, std::uint64_t max_bytes);
} // namespace cupid
