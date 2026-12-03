// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include <filesystem>
#include <iosfwd>
#include <span>
#include <string_view>

namespace cupid {
/** Recognize the public watch-only commands before any wallet handling. */
bool is_watch_command(std::string_view command) noexcept;

/** Execute one regtest watch-only command and write its JSON result.
 * The caller supplies the resolved data directory, command name and only its
 * positional arguments (excluding the executable, global options and command).
 *
 * watch-balance ADDRESS...
 * watch-pending ADDRESS...
 * watch-history FIRST COUNT ADDRESS...
 * watch-history --cursor TOKEN COUNT ADDRESS...
 *
 * Supply 1..256 distinct regtest addresses. FIRST is positive and COUNT is
 * 1..16. Pass the returned non-null cursor to continue with the same owners
 * at the same selected tip. A cursor has the form
 * v1:<owner-set commitment>:<tip>:<next height>, using lowercase hex hashes
 * and a positive canonical decimal height. It is public pagination state,
 * not a signed or authenticated token.
 *
 * Invalid commands, arguments and owner-set mismatches throw before Node is
 * opened. Tip/range checks that depend on the selected chain run after open.
 * No wallet files or passphrase are needed.
 */
void run_watch_command(const std::filesystem::path& directory, std::string_view command,
                       std::span<const std::string_view> args, std::ostream& output);
} // namespace cupid
