// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/chain.hpp"
#include "cupid/index_maintenance.hpp"
#include "chain_metadata_tree.hpp"
#include <utility>

namespace cupid::detail {

inline constexpr int METADATA_INDEX_CACHE_KIB = 1024;
inline constexpr std::size_t METADATA_INDEX_BUILD_BATCH = 256;
struct MetadataIndexStats {
    std::uint64_t file_bytes = 0;
    std::uint64_t cache_bytes = 0;
    std::uint64_t cache_writes = 0;
    std::uint64_t nodes = 0;
    std::size_t live_leases = 0;
    std::size_t lease_registrations = 0;
    std::size_t lease_capacity = 0;
};

class MetadataShadowSession;
class ChainMetadataIndex;
/** Source for exact-generation startup. All callbacks run synchronously
 * inside the owning primary read snapshot and unpublished private builder.
 */
struct MetadataRestartSource {
    MetadataSnapshot snapshot;
    std::function<void(ChainMetadataIndex&)> import;
    std::function<void(const Hash&)> require_verified_parent;
    std::function<void(const AnchoredIndexRecord&)> observe_verified_record;
    std::function<void(const Hash&, std::uint64_t, const Work&)> finish_verified;
};
struct MetadataLeaseIdentity;
/** One immutable version. Copies share its registration; destruction only
 * releases fixed-size C++ ownership and never accesses the index database.
 */
class MetadataLease {
public:
    MetadataLease(const MetadataLease&) = delete;
    MetadataLease& operator=(const MetadataLease&) = delete;
    ~MetadataLease() = default;
    const MetadataSnapshot& snapshot() const noexcept { return snapshot_; }
    const Hash& genesis() const noexcept { return genesis_; }
private:
    friend class ChainMetadataIndex;
    MetadataLease(const MetadataSnapshot& snapshot, const Hash& genesis,
                  std::shared_ptr<const MetadataLeaseIdentity> identity)
        : snapshot_(snapshot), genesis_(genesis), identity_(std::move(identity)) {}
    const MetadataSnapshot snapshot_;
    const Hash genesis_;
    const std::shared_ptr<const MetadataLeaseIdentity> identity_;
};
/** Local content-addressed index for validated entries and ordered bindings.
 * Each Chain owns its trusted roots; the shared workspace retains immutable
 * nodes for copied Chain snapshots. Absence is established by the authenticated
 * search path, not by a failed SQL lookup. No workspace survives reopen.
 */
class ChainMetadataIndex {
public:
    /** Exclude collection across every raw intermediate root and callback.
     * The guard releases only scalar state, including after acknowledgement.
     */
    class Preparation {
    public:
        Preparation(const Preparation&) = delete;
        Preparation& operator=(const Preparation&) = delete;
        Preparation(Preparation&& other) noexcept;
        Preparation& operator=(Preparation&&) = delete;
        ~Preparation() noexcept;
        /** Only a lease prepared by this index may cross the publication boundary. */
        void publish(const MetadataLeasePtr& lease) noexcept;
    private:
        friend class ChainMetadataIndex;
        explicit Preparation(ChainMetadataIndex& owner) noexcept : owner_(&owner) {}
        ChainMetadataIndex* owner_;
    };
    /** Keep a borrowed path outside maintenance while its caller can read it. */
    class PathGuard {
    public:
        PathGuard(const PathGuard&) = delete;
        PathGuard& operator=(const PathGuard&) = delete;
        PathGuard(PathGuard&& other) noexcept;
        PathGuard& operator=(PathGuard&&) = delete;
        ~PathGuard() noexcept;
    private:
        friend class ChainMetadataIndex;
        explicit PathGuard(const ChainMetadataIndex& owner) noexcept : owner_(&owner) {}
        const ChainMetadataIndex* owner_;
    };
    ChainMetadataIndex();
    ~ChainMetadataIndex();
    ChainMetadataIndex(const ChainMetadataIndex&) = delete;
    ChainMetadataIndex& operator=(const ChainMetadataIndex&) = delete;
    /** Borrow only the published generation. The session excludes all ordinary
     * index operations and retains the existing lease without registering one.
     */
    static MetadataShadowSession shadow(std::shared_ptr<ChainMetadataIndex> owner,
                                        const MetadataLeasePtr& lease);
    Preparation prepare(bool private_build = false);
    MetadataLeasePtr pin(const MetadataSnapshot& snapshot, const Hash& genesis);
    void require_lease(const MetadataLeasePtr& lease) const;
    PathGuard hold_path(const MetadataLeasePtr& lease) const;
    void require_private_builder() const;
    void begin();
    /** Import sorted unique canonical nodes into an empty private builder.
     * The producer checks its stream and returns the declared node count.
     * All imported dependencies must match the three complete root trees.
     * Commits are confined to this unpublished disposable workspace.
     */
    using ImportNodes = std::function<std::uint64_t(
        const std::function<void(const Hash&, std::span<const Byte>)>&)>;
    void import_private(const MetadataSnapshot& snapshot, const Hash& genesis,
                        const ImportNodes& source);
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
    std::optional<AnchoredIndexRecord> find(const MetadataLeasePtr& lease, const Hash& id) const;
    Hash ordered(const MetadataLeasePtr& lease, OrderedMetadata domain, std::uint64_t ordinal) const;
    void visit_ordered(const MetadataLeasePtr& lease, OrderedMetadata domain,
        const std::function<void(std::uint64_t, const Hash&)>& visit) const;
    /** Raw roots are readable only while a private startup builder excludes GC. */
    std::optional<AnchoredIndexRecord> find_private(const Hash& root, const Hash& id) const;
    Hash ordered_private(const Hash& root, OrderedMetadata domain, std::uint64_t ordinal) const;
    void require_usable() const;
    /** Reading this already-owned descriptor is the scalar shadow-session exemption. */
    const MetadataSnapshot& published() const noexcept { return published_; }
    /** Reject healthy reentry without SQL mutation or authority invalidation. */
    void require_collectable() const;
    /** Reclaim only nodes outside every current, copied and prepared lease. */
    IndexCollectionReport collect();
    MetadataIndexStats stats() const;
private:
    friend class cupid::Chain;
    friend class MetadataShadowSession;
    void publish(const MetadataLeasePtr& lease) noexcept;
    void invalidate() noexcept;
    struct Impl;
    std::unique_ptr<Impl> impl_;
    MetadataSnapshot published_;
    Hash published_genesis_{};
    bool published_once_ = false;
};

/** Exclusive source access for a disposable shadow comparison. Token reads
 * authenticate live nodes; callback exceptions do not invalidate the source.
 * A session never publishes imported roots or changes lease registration.
 */
class MetadataShadowSession {
public:
    MetadataShadowSession(const MetadataShadowSession&) = delete;
    MetadataShadowSession& operator=(const MetadataShadowSession&) = delete;
    MetadataShadowSession(MetadataShadowSession&& other) noexcept;
    MetadataShadowSession& operator=(MetadataShadowSession&&) = delete;
    ~MetadataShadowSession() noexcept;
    const MetadataSnapshot& snapshot() const;
    const Hash& genesis() const;
    void visit_nodes(const std::function<void(const Hash&, std::span<const Byte>)>& visit) const;
    void visit_entries(const std::function<void(const AnchoredIndexRecord&)>& visit) const;
    void visit_ordered(OrderedMetadata domain,
        const std::function<void(std::uint64_t, const Hash&)>& visit) const;
    std::optional<AnchoredIndexRecord> find(const Hash& id) const;
private:
    friend class ChainMetadataIndex;
    MetadataShadowSession(std::shared_ptr<ChainMetadataIndex> owner, MetadataLeasePtr lease) noexcept;
    void require_active() const;
    void visit_tree(const metadata_tree::TreeDescriptor& descriptor,
        const std::function<void(const Hash&, const metadata_tree::Node&, std::span<const Byte>)>& visit) const;
    std::shared_ptr<ChainMetadataIndex> owner_;
    MetadataLeasePtr lease_;
};
} // namespace cupid::detail
