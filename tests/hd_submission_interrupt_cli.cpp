// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace {
std::string_view boundary() {
    const auto* value = std::getenv("CUPID_TEST_SUBMISSION_BOUNDARY");
    return value ? value : "";
}

bool matches_directory(int fd, const char* variable) {
    const auto* directory = std::getenv(variable);
    struct stat actual{}, expected{};
    return directory && ::fstat(fd, &actual) == 0 && S_ISDIR(actual.st_mode) &&
        ::stat(directory, &expected) == 0 && actual.st_dev == expected.st_dev &&
        actual.st_ino == expected.st_ino;
}

bool journal_present(int fd) {
    const auto* name = std::getenv("CUPID_TEST_SUBMISSION_NAME");
    struct stat record{};
    return name && matches_directory(fd, "CUPID_TEST_WALLET_DIR") &&
        ::fstatat(fd, name, &record, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(record.st_mode);
}

bool nonempty_pool(int fd) {
    struct stat pool{};
    return matches_directory(fd, "CUPID_TEST_NODE_DIR") &&
        ::fstatat(fd, "mempool.dat", &pool, AT_SYMLINK_NOFOLLOW) == 0 &&
        S_ISREG(pool.st_mode) && pool.st_size > 4;
}

bool replaced_pool(int fd) {
    const auto* original = std::getenv("CUPID_TEST_ORIGINAL_POOL_INODE");
    struct stat pool{};
    return original && matches_directory(fd, "CUPID_TEST_NODE_DIR") &&
        ::fstatat(fd, "mempool.dat", &pool, AT_SYMLINK_NOFOLLOW) == 0 &&
        S_ISREG(pool.st_mode) && pool.st_size > 4 && pool.st_ino != std::strtoull(original, nullptr, 10);
}

[[noreturn]] void interrupt() {
    ::raise(SIGKILL);
    ::_exit(127);
}
}

extern "C" int __real_fsync(int fd);
extern "C" int __wrap_fsync(int fd) {
    const auto mode = boundary();
    if (mode == "journal-sync-failure" && journal_present(fd)) {
        errno = EIO;
        return -1;
    }
    const auto result = __real_fsync(fd);
    if (result != 0) return result;
    if ((mode == "after-journal" && journal_present(fd)) ||
        (mode == "after-pool" && nonempty_pool(fd)) ||
        (mode == "after-replacement-pool" && replaced_pool(fd))) interrupt();
    return result;
}

extern "C" int __real_unlinkat(int directory, const char* name, int flags);
extern "C" int __wrap_unlinkat(int directory, const char* name, int flags) {
    const auto* record = std::getenv("CUPID_TEST_SUBMISSION_NAME");
    if (boundary() == "cleanup-failure" && record && std::string_view(name) == record &&
        matches_directory(directory, "CUPID_TEST_WALLET_DIR")) {
        errno = EIO;
        return -1;
    }
    return __real_unlinkat(directory, name, flags);
}
