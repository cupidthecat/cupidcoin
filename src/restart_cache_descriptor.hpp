// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "restart_metadata_shadow.hpp"

namespace cupid::detail {

inline constexpr std::size_t RESTART_CACHE_DESCRIPTOR_BYTES = 640;

/** Complete generation bindings for the disk-selected, indexed v3 shadow
 * experiment. The root-map commitment is a transcript, not a queryable tree.
 * A retained digest binds the optional exact-generation metadata import;
 * independently validated history and state remain necessary for startup.
 */
struct RestartCacheDescriptor {
    MetadataShadowBinding metadata;
    Hash root_map{}, owner_root{};
    std::uint64_t owner_coins = 0;
    bool operator==(const RestartCacheDescriptor&) const = default;
};

/** An arrival-ordered transcript of the independently checked block/root
 * pairs. Genesis is bound separately and has the canonical empty root.
 */
class RestartRootMapCommitment {
public:
    explicit RestartRootMapCommitment(const Hash& genesis);
    void add(const Hash& id, const Hash& root);
    Hash finish(std::uint64_t arrivals) const;
private:
    Hash genesis_, digest_;
    std::uint64_t count_ = 0;
};

using RestartCacheDescriptorBytes = std::array<Byte, RESTART_CACHE_DESCRIPTOR_BYTES>;
RestartCacheDescriptorBytes encode_restart_cache_descriptor(const RestartCacheDescriptor& descriptor);
RestartCacheDescriptor decode_restart_cache_descriptor(std::span<const Byte> bytes);
/** Digest for independent operator retention, over the complete canonical
 * encoding. Computing a digest does not establish its provenance or durability.
 */
Hash restart_cache_descriptor_digest(std::span<const Byte> bytes);
RestartCacheDescriptor verify_restart_cache_descriptor(std::span<const Byte> bytes, const Hash& retained_digest);
/** Exclusive local descriptor publication with checked file and directory
 * synchronization. Failure can leave a new incomplete file; never replace it.
 */
void write_restart_cache_descriptor_file(const std::filesystem::path& path,
                                         const RestartCacheDescriptorBytes& bytes);

} // namespace cupid::detail
