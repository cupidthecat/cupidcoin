// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/types.hpp"
#include <filesystem>

namespace cupid::wallet_file {
/** Serialize operations involving wallet.cpw and wallet.pem without opening
 * node storage. The owner-only lock file is stable and is never unlinked.
 */
class Lock {
public:
    explicit Lock(const std::filesystem::path& directory);
    ~Lock();
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
private:
#ifdef _WIN32
    void* handle_ = nullptr;
#else
    int descriptor_ = -1;
#endif
};

/** Read an owner-only regular file. Buffer must include a byte beyond limit
 * so that oversized files are rejected rather than accepted as a prefix.
 */
std::size_t read_private(const std::filesystem::path& path, std::span<Byte> buffer,
                         std::size_t limit);
std::optional<std::size_t> read_private_if_exists(const std::filesystem::path& path, std::span<Byte> buffer,
                                                 std::size_t limit);

/** Publish complete private bytes without replacing any occupied destination.
 * A failure after publication preserves the final file and reports uncertainty.
 */
void write_private(const std::filesystem::path& path, std::span<const Byte> bytes);

/** Replace an authenticated wallet with verified ciphertext. The caller must
 * hold the wallet directory lock. Refuse if the existing bytes differ from
 * expected; verify staged bytes before the atomic rename. */
void replace_private(const std::filesystem::path& path, std::span<const Byte> expected,
                     std::span<const Byte> bytes);

/** Remove the expected record and flush its directory. An absent record is
 * safe to retry. The caller holds the wallet directory lock. */
void remove_private(const std::filesystem::path& path, std::span<const Byte> expected);
} // namespace cupid::wallet_file
