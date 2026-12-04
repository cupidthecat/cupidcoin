// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/chain.hpp"

namespace cupid::detail {

inline constexpr int METADATA_INDEX_CACHE_KIB = 1024;
inline constexpr std::size_t METADATA_INDEX_BUILD_BATCH = 256;
struct MetadataIndexStats {
    std::uint64_t file_bytes = 0;
    std::size_t cache_bytes = 0;
    std::size_t cache_writes = 0;
    std::uint64_t nodes = 0;
};

enum class OrderedMetadata : Byte { arrival = 2, active = 3 };

/** Local content-addressed index for validated entries and ordered bindings.
 * Each Chain owns its trusted roots; the shared workspace retains immutable
 * nodes for copied Chain snapshots. Absence is established by the authenticated
 * search path, not by a failed SQL lookup. No workspace survives reopen.
 */
class ChainMetadataIndex {
public:
    ChainMetadataIndex();
    ~ChainMetadataIndex();
    ChainMetadataIndex(const ChainMetadataIndex&) = delete;
    ChainMetadataIndex& operator=(const ChainMetadataIndex&) = delete;
    void begin();
    /** Only a private startup builder may reclaim superseded path nodes.
     * Live appends retain old roots, including on a later main commit failure.
     */
    Hash insert(const Hash& root, const AnchoredIndexRecord& entry, bool private_build = false);
    /** Insert an absent ordinal binding. Each domain has its own trusted root. */
    Hash insert_ordered(const Hash& root, OrderedMetadata domain, std::uint64_t ordinal,
                        const Hash& id, bool private_build = false);
    /** Remove the exact authenticated binding, retaining nodes for older snapshots. */
    Hash erase_ordered(const Hash& root, OrderedMetadata domain, std::uint64_t ordinal,
                       const Hash& expected);
    void commit();
    std::optional<AnchoredIndexRecord> find(const Hash& root, const Hash& id) const;
    Hash ordered(const Hash& root, OrderedMetadata domain, std::uint64_t ordinal) const;
    void visit_ordered(const Hash& root, OrderedMetadata domain,
        const std::function<void(std::uint64_t, const Hash&)>& visit) const;
    void require_usable() const;
    const MetadataSnapshot& published() const noexcept { return published_; }
    void publish(const MetadataSnapshot& snapshot) noexcept { published_ = snapshot; published_once_ = true; }
    MetadataIndexStats stats() const;
private:
    friend class cupid::Chain;
    void invalidate() noexcept;
    struct Impl;
    std::unique_ptr<Impl> impl_;
    MetadataSnapshot published_;
    bool published_once_ = false;
};
} // namespace cupid::detail
