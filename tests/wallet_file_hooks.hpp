// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#ifndef CUPID_WALLET_FILE_TESTING
#error "Wallet file hooks may only be compiled into the dedicated test target"
#endif
#include <cstddef>
#include <sys/types.h>

namespace cupid::wallet_file::testing {
enum class Event {
    temporary_created, write_progress, file_synced, file_closed, published, directory_synced
};

/** Overrides only wallet file I/O in the dedicated test object. No production
 * target compiles this interface or exposes an activation mechanism.
 */
struct Hooks {
    ssize_t (*write)(int, const void*, std::size_t) = nullptr;
    ssize_t (*read)(int, void*, std::size_t) = nullptr;
    bool (*fail_sync)(bool directory) = nullptr;
    int (*close)(int) = nullptr;
    int (*publish)(int, const char*, const char*) = nullptr;
    void (*event)(Event) = nullptr;
};
void set_hooks(const Hooks* hooks) noexcept;
} // namespace cupid::wallet_file::testing
