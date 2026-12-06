// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/chainstate.hpp"
#include <filesystem>
#include <iosfwd>
#include <span>
#include <string_view>

namespace cupid {
/** Recognize the public watch-only commands before any wallet handling. */
bool is_watch_command(std::string_view command) noexcept;

struct WatchNodeOptions {
    ChainstateMode mode = ChainstateMode::normal;
    std::optional<RestartAnchor> anchor;
    bool disk_selected = false;
    OmittedBodyPolicy body_policy = OmittedBodyPolicy::require_all;
    std::optional<VerifiedMetadataRestart> verified_restart = std::nullopt;
};

/** Execute one test-network watch-only command and write its JSON result.
 * The caller supplies the resolved data directory, command name and only its
 * positional arguments (excluding the executable, global options and command).
 *
 * watch-balance ADDRESS...
 * watch-pending ADDRESS...
 * watch-history FIRST COUNT ADDRESS...
 * watch-history --cursor TOKEN COUNT ADDRESS...
 * watch-history-indexed (same arguments, direct access only)
 * watch-utxos COUNT ADDRESS...
 * watch-utxos --cursor TOKEN COUNT ADDRESS...
 * watch-utxos-economical RATE FUTURE_RATE [--cursor TOKEN] COUNT ADDRESS...
 * Economics are calculated locally from the same public page using explicit
 * signed framed-byte rates; no coin is reserved or selected for signing.
 *
 * Supply 1..256 distinct addresses on the selected network. FIRST is positive and COUNT is
 * 1..16 for history, 1..128 for UTXOs. Pass the returned non-null cursor to continue with the same owners
 * at the same selected tip. A cursor has the form
 * v1:<owner-set commitment>:<tip>:<next height>, using lowercase hex hashes
 * and a positive canonical decimal height. It is public pagination state,
 * not a signed or authenticated token.
 * UTXO cursors use u1:<owner-set commitment>:<tip>:<last owner>:<txid>:<index>
 * with lowercase hex hashes and a canonical decimal output index (zero allowed).
 * UTXO inspection reads all matching owner-index rows plus one resident-ledger
 * pass per page to detect omissions; result storage is page-bounded. Reservation
 * is current local mempool state and may change at the same tip. This command
 * does not select or authorize coins for signing.
 *
 * Invalid commands, arguments and owner-set mismatches throw before Node is
 * opened. Tip/range checks that depend on the selected chain run after open.
 * No wallet files or passphrase are needed.
 */
void run_watch_command(const std::filesystem::path& directory, std::string_view command,
                       std::span<const std::string_view> args, std::ostream& output, bool rpc = false,
                       ConsensusParams params = {}, const WatchNodeOptions& startup = {});
} // namespace cupid
