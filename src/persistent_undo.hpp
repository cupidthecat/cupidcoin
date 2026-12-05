// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/consensus.hpp"
#include <functional>
#include <memory>
#include <optional>

struct sqlite3;

namespace cupid { class Chain; }

namespace cupid::detail {
inline constexpr std::size_t MAX_BRANCH_REPLAY_BLOCKS = 256;

/** One checked owning read from the chainstate connection. The store owns the
 * provider; chains hold only weak references, and returned deltas are immutable
 * owning values independent of the connection. No decoded cache is retained.
 */
class UndoSource {
public:
    virtual ~UndoSource() = default;
    virtual std::shared_ptr<const LedgerDelta> read(const Chain& chain, const Hash& id, const Work& work,
                                                   const Hash& expected_hash) const = 0;
};

/** Use the existing connection, including its owned startup or write snapshot.
 * No additional database, transaction, or schema is introduced.
 */
using UndoReplay = std::function<LedgerDelta(const Chain&, const Hash&, std::size_t)>;
std::shared_ptr<const UndoSource> make_undo_source(sqlite3* database,
                                                  const bool& loaded,
                                                  const bool& operation_active,
                                                  bool& failed,
                                                  const std::optional<std::uint64_t>& omission_prefix,
                                                  UndoReplay replay);
Hash undo_commitment(const Hash& id, const Work& work, const LedgerDelta& delta);
} // namespace cupid::detail
