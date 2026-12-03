// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "wallet_file.hpp"
#include "cupid/storage.hpp"
#include <openssl/rand.h>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <memory>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <type_traits>
#include <unistd.h>
#include <utility>
#ifdef __linux__
#include <linux/fs.h>
#include <sys/syscall.h>
#endif
#ifdef __APPLE__
#include <sys/acl.h>
#endif
#ifdef CUPID_WALLET_FILE_TESTING
#include "wallet_file_hooks.hpp"
#endif

namespace cupid::wallet_file {
namespace {
#ifdef CUPID_WALLET_FILE_TESTING
const testing::Hooks* hooks = nullptr;
void event(testing::Event point) {
    if (hooks && hooks->event) hooks->event(point);
}
#define WALLET_EVENT(point) event(testing::Event::point)
#else
#define WALLET_EVENT(point) static_cast<void>(0)
#endif

ssize_t write_bytes(int fd, const void* data, std::size_t size) {
#ifdef CUPID_WALLET_FILE_TESTING
    if (hooks && hooks->write) return hooks->write(fd, data, size);
#endif
    return ::write(fd, data, size);
}

ssize_t read_bytes(int fd, void* data, std::size_t size) {
#ifdef CUPID_WALLET_FILE_TESTING
    if (hooks && hooks->read) return hooks->read(fd, data, size);
#endif
    return ::read(fd, data, size);
}

int flush_file(int fd, bool directory) {
#ifdef __APPLE__
    // Request a device flush for the ciphertext before publishing its name.
    if (!directory) return ::fcntl(fd, F_FULLFSYNC, 0);
#else
    (void)directory;
#endif
    return ::fsync(fd);
}

int sync_file(int fd, bool directory) {
#ifdef CUPID_WALLET_FILE_TESTING
    if (hooks && hooks->fail_sync && hooks->fail_sync(directory)) {
        errno = EIO;
        return -1;
    }
#endif
    return flush_file(fd, directory);
}

int close_file(int fd) {
#ifdef CUPID_WALLET_FILE_TESTING
    if (hooks && hooks->close) return hooks->close(fd);
#endif
    return ::close(fd);
}

class FileDescriptor {
public:
    explicit FileDescriptor(int value) : value_(value) {}
    ~FileDescriptor() { if (value_ >= 0) ::close(value_); }
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;
    int get() const { return value_; }
    int release() { return std::exchange(value_, -1); }
    void close_checked() {
        // Never retry an uncertain close. The descriptor may already be reused.
        const auto fd = release();
        if (close_file(fd) != 0) throw Error("Cannot close temporary wallet file");
    }
private:
    int value_;
};

#ifdef __APPLE__
void check_acl(int fd) {
    // Darwin ACL grants can extend access even when the BSD mode is private.
    std::unique_ptr<std::remove_pointer_t<acl_t>, decltype(&::acl_free)> acl(::acl_get_fd(fd), ::acl_free);
    if (!acl) {
        if (errno == ENOENT) return;
        throw Error("Cannot check wallet access control list");
    }
    acl_entry_t entry;
    for (int index = ACL_FIRST_ENTRY; ; index = ACL_NEXT_ENTRY) {
        if (::acl_get_entry(acl.get(), index, &entry) != 0) {
            if (errno == EINVAL) return; // All entries were checked.
            throw Error("Cannot check wallet access control list");
        }
        acl_tag_t tag;
        if (::acl_get_tag_type(entry, &tag) != 0 || tag != ACL_EXTENDED_DENY)
            throw Error("Wallet path must not have access control grants");
    }
}
#endif

void check_directory(int fd) {
    struct stat status{};
    if (::fstat(fd, &status) != 0 || !S_ISDIR(status.st_mode) ||
        status.st_uid != ::geteuid() || (status.st_mode & 0022) != 0)
        throw Error("Wallet directory must be owned by the current user and not writable by others");
#ifdef __APPLE__
    check_acl(fd);
#endif
}

void check_private_file(int fd) {
    struct stat status{};
    if (::fstat(fd, &status) != 0 || !S_ISREG(status.st_mode) ||
        status.st_uid != ::geteuid() || (status.st_mode & 0077) != 0 || status.st_nlink != 1)
        throw Error("Wallet must be an owner-only regular file; use a filesystem with private permissions");
#ifdef __APPLE__
    check_acl(fd);
#endif
}

void publish(int directory, const char* temporary, const char* name, bool replacing) {
#ifdef CUPID_WALLET_FILE_TESTING
    if (hooks && hooks->publish) {
        if (hooks->publish(directory, temporary, name) != 0)
            throw Error("Cannot publish wallet file");
        return;
    }
#endif
    if (replacing) {
        if (::renameat(directory, temporary, directory, name) != 0)
            throw Error("Cannot replace wallet file");
        return;
    }
#if defined(__linux__) && defined(SYS_renameat2)
    if (::syscall(SYS_renameat2, directory, temporary, directory, name, RENAME_NOREPLACE) != 0)
        throw Error("Cannot publish wallet file; existing files are never overwritten");
#elif defined(__APPLE__)
    if (::renameatx_np(directory, temporary, directory, name, RENAME_EXCL) != 0)
        throw Error("Cannot publish wallet file with exclusive rename");
#else
    throw Error("Wallet publication requires a filesystem with exclusive rename");
#endif
}

// Compare through the owning directory descriptor with a fixed-size buffer.
void check_contents(int directory, const char* name, std::span<const Byte> expected,
                    const char* error) {
    FileDescriptor file(::openat(directory, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (file.get() < 0) throw Error(error);
    check_private_file(file.get());
    std::array<Byte, 4096> buffer{};
    std::size_t offset = 0;
    while (offset < expected.size()) {
        const auto size = std::min(buffer.size(), expected.size() - offset);
        const auto count = read_bytes(file.get(), buffer.data(), size);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) throw Error(error);
        const auto length = static_cast<std::size_t>(count);
        if (length > size ||
            !std::equal(buffer.data(), buffer.data() + length, expected.data() + offset))
            throw Error(error);
        offset += length;
    }
    ssize_t extra;
    do { extra = read_bytes(file.get(), buffer.data(), 1); } while (extra < 0 && errno == EINTR);
    if (extra != 0) throw Error(error);
}
} // namespace

#ifdef CUPID_WALLET_FILE_TESTING
void testing::set_hooks(const Hooks* value) noexcept { hooks = value; }
#endif

Lock::Lock(const std::filesystem::path& path) {
    create_directories_durable(path);
    FileDescriptor directory(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (directory.get() < 0) throw Error("Cannot open wallet directory");
    check_directory(directory.get());
    constexpr const char* name = ".wallet.lock";
    auto fd = ::openat(directory.get(), name,
                       O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    const bool created = fd >= 0;
    if (fd < 0 && errno == EEXIST)
        fd = ::openat(directory.get(), name, O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    FileDescriptor file(fd);
    if (file.get() < 0) throw Error("Cannot open wallet lock");
    if (created && ::fchmod(file.get(), 0600) != 0) throw Error("Cannot restrict wallet lock permissions");
    check_private_file(file.get());
    if (::flock(file.get(), LOCK_EX | LOCK_NB) != 0)
        throw Error("Wallet directory is already open by another wallet operation");
    if (created && (flush_file(file.get(), false) != 0 || flush_file(directory.get(), true) != 0))
        throw Error("Cannot persist wallet lock");
    descriptor_ = file.release();
}

Lock::~Lock() { if (descriptor_ >= 0) ::close(descriptor_); }

std::size_t read_private(const std::filesystem::path& path, std::span<Byte> bytes,
                         std::size_t limit) {
    const auto size = read_private_if_exists(path, bytes, limit);
    if (!size) throw Error("Cannot open wallet file");
    return *size;
}

std::optional<std::size_t> read_private_if_exists(const std::filesystem::path& path, std::span<Byte> bytes,
                                                 std::size_t limit) {
    if (bytes.size() <= limit) throw Error("Wallet read buffer is too small");
    FileDescriptor file(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (file.get() < 0) {
        if (errno == ENOENT) return std::nullopt;
        throw Error("Cannot open wallet file");
    }
    check_private_file(file.get());
    std::size_t size = 0;
    while (size <= limit) {
        const auto count = read_bytes(file.get(), bytes.data() + size, limit + 1 - size);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) throw Error("Cannot read wallet file");
        if (count == 0) break;
        size += static_cast<std::size_t>(count);
    }
    if (size == 0 || size > limit) throw Error("Invalid wallet file size");
    return size;
}

namespace {
void write_private_impl(const std::filesystem::path& path, std::span<const Byte> bytes,
                        std::span<const Byte> expected) {
    const auto parent = path.parent_path().empty() ? std::filesystem::path(".") : path.parent_path();
    const auto name = path.filename().native();
    if (name.empty() || name == "." || name == "..") throw Error("Invalid wallet filename");
    const bool replacing = !expected.empty();
    FileDescriptor directory(::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC |
                                    (replacing ? O_NOFOLLOW : 0)));
    if (directory.get() < 0) throw Error("Cannot open wallet directory");
    check_directory(directory.get());
    std::array<Byte, 16> random{};
    if (RAND_bytes(random.data(), static_cast<int>(random.size())) != 1)
        throw Error("Cannot generate temporary wallet filename");
    const auto temporary = ".cupid-wallet-" + hex(random);
    FileDescriptor file(::openat(directory.get(), temporary.c_str(),
                                O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (file.get() < 0) throw Error("Cannot create temporary wallet file");
    struct Cleanup {
        int directory;
        const std::string& name;
        bool active = true;
        ~Cleanup() { if (active) (void)::unlinkat(directory, name.c_str(), 0); }
    } cleanup{directory.get(), temporary};
    if (::fchmod(file.get(), 0600) != 0) throw Error("Cannot restrict wallet permissions");
    check_private_file(file.get());
    WALLET_EVENT(temporary_created);
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const auto count = write_bytes(file.get(), bytes.data() + offset, bytes.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) throw Error("Cannot finish writing temporary wallet file");
        offset += static_cast<std::size_t>(count);
        WALLET_EVENT(write_progress);
    }
    if (sync_file(file.get(), false) != 0) throw Error("Cannot flush temporary wallet file");
    WALLET_EVENT(file_synced);
    file.close_checked();
    WALLET_EVENT(file_closed);
    if (replacing) {
        check_contents(directory.get(), temporary.c_str(), bytes, "Cannot verify staged wallet file");
        check_contents(directory.get(), name.c_str(), expected, "Original wallet changed before replacement");
    }
    publish(directory.get(), temporary.c_str(), name.c_str(), replacing);
    cleanup.active = false;
    WALLET_EVENT(published);
    if (sync_file(directory.get(), true) != 0)
        throw Error("Wallet was written, but its directory could not be flushed; preserve the file before retrying");
    WALLET_EVENT(directory_synced);
}
} // namespace

void write_private(const std::filesystem::path& path, std::span<const Byte> bytes) {
    write_private_impl(path, bytes, {});
}

void replace_private(const std::filesystem::path& path, std::span<const Byte> expected,
                     std::span<const Byte> bytes) {
    if (expected.empty() || bytes.empty()) throw Error("Cannot replace an empty wallet file");
    write_private_impl(path, bytes, expected);
}

void remove_private(const std::filesystem::path& path, std::span<const Byte> expected) {
    if (expected.empty()) throw Error("Cannot remove an empty wallet record");
    const auto parent = path.parent_path().empty() ? std::filesystem::path(".") : path.parent_path();
    const auto name = path.filename().native();
    if (name.empty() || name == "." || name == "..") throw Error("Invalid wallet filename");
    FileDescriptor directory(::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (directory.get() < 0) throw Error("Cannot open wallet directory");
    check_directory(directory.get());
    struct stat status{};
    if (::fstatat(directory.get(), name.c_str(), &status, AT_SYMLINK_NOFOLLOW) == 0) {
        check_contents(directory.get(), name.c_str(), expected, "Wallet record changed before removal");
        if (::unlinkat(directory.get(), name.c_str(), 0) != 0) throw Error("Cannot remove wallet record");
    } else if (errno != ENOENT) {
        throw Error("Cannot inspect wallet record");
    }
    if (sync_file(directory.get(), true) != 0) throw Error("Cannot flush wallet record removal");
}
#undef WALLET_EVENT
} // namespace cupid::wallet_file
