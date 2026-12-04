// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "persistent_branch_tree.hpp"
#include "reorg_state.hpp"
#include <memory>

namespace cupid::detail {
inline constexpr int REORG_WORKSPACE_CACHE_KIB = 1024;

/** File-backed private nodes layered over an authenticated primary store.
 * Only one block delta is retained while reconstructing a branch. The owner
 * keeps this workspace alive across primary commit acknowledgement; clearing,
 * cursor finalization and destruction belong before a later commit or at close.
 */
class ReorgWorkspace final : public ReorgState {
public:
    explicit ReorgWorkspace(bool& failed);
    ~ReorgWorkspace();
    ReorgWorkspace(const ReorgWorkspace&) = delete;
    ReorgWorkspace& operator=(const ReorgWorkspace&) = delete;

    /** Start a new attempt from an independently authenticated root and counts.
     * The borrowed store must remain live until unbind(). Previous scratch
     * contents are retired here, before primary database mutation.
     */
    void begin(const BranchNodeStore& primary, const Hash& old_root, SelectedStateCounts counts);
    /** Bind a sealed result to the primary store's current guarded read phase. */
    void bind(const BranchNodeStore& primary);
    /** Finalize scratch cursors before the borrowed primary adapter expires. */
    void unbind() noexcept;
    /** Release the adapter and roll back a composing scratch transaction.
     * Cleanup failure latches the owner unavailable; this function never throws.
     */
    void abort() noexcept;

    void disconnect(const LedgerDelta& delta) override;
    void connect(const LedgerDelta& delta) override;
    Hash root() const noexcept override;
    SelectedStateCounts counts() const noexcept override;
    void seal() override;
    std::optional<Coin> coin(const OutPoint& point) const override;
    bool contains_transaction(const Hash& id) const override;
    bool empty() const override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace cupid::detail
