// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/types.hpp"
#include <filesystem>
#include <ostream>

namespace cupid {
/** Execute a bounded mining-work operation. Fetch, allocation and submission
 * use the local mining socket. Offline operations do not open a node or wallet. */
void run_mining_work(const std::filesystem::path& directory, const ConsensusParams& params,
                     std::span<const std::string_view> args, std::ostream& output);
}
