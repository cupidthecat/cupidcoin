// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/storage.hpp"
#include "cupid/crypto.hpp"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <limits>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace cupid {
namespace {
constexpr std::size_t PROLOGUE_SIZE = 64;
constexpr std::size_t RECORD_HEADER_SIZE = 76;
constexpr std::array<Byte, 8> LOG_MAGIC{'C','U','P','I','D','L','0','1'};
constexpr std::array<Byte, 8> RECORD_MAGIC{'C','U','P','I','D','B','0','1'};

[[noreturn]] void io_error(const char* action) {
    throw Error(std::string(action) + ": " + std::strerror(errno));
}
void append_u32(Bytes& out, std::uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) out.push_back(static_cast<Byte>(value >> (8*i)));
}
std::uint32_t read_u32(std::span<const Byte> b) {
    std::uint32_t result = 0;
    for (unsigned i = 0; i < 4; ++i) result |= std::uint32_t{b[i]} << (8*i);
    return result;
}
void write_all(int fd, std::span<const Byte> data) {
    while (!data.empty()) {
        const auto count = ::write(fd, data.data(), data.size());
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) io_error("write");
        data = data.subspan(static_cast<std::size_t>(count));
    }
}
Bytes read_at(int fd, std::size_t size, off_t offset) {
    Bytes result(size);
    std::size_t used = 0;
    while (used < size) {
        const auto count = ::pread(fd, result.data() + used, size - used,
                                   offset + static_cast<off_t>(used));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) io_error("read");
        if (count == 0) throw Error("unexpected end of file");
        used += static_cast<std::size_t>(count);
    }
    return result;
}
void sync_directory(const std::filesystem::path& path) {
    const auto directory = path.parent_path().empty() ? std::filesystem::path(".") : path.parent_path();
    const int fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) io_error("open directory");
    const int result = ::fsync(fd);
    const int saved = errno;
    ::close(fd);
    if (result < 0) { errno = saved; io_error("sync directory"); }
}
void create_file(const std::filesystem::path& path, std::span<const Byte> data) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) io_error("create file");
    try {
        write_all(fd, data);
        if (::fsync(fd) != 0) io_error("sync file");
    } catch (...) {
        ::close(fd);
        ::unlink(path.c_str());
        throw;
    }
    if (::close(fd) != 0) io_error("close file");
}
}

void create_directories_durable(const std::filesystem::path& directory) {
    if (directory.empty()) throw Error("directory path cannot be empty");
    std::vector<std::filesystem::path> missing;
    for (auto path = std::filesystem::absolute(directory);
         !std::filesystem::exists(path); path = path.parent_path()) {
        if (path == path.parent_path()) throw Error("cannot find directory parent");
        missing.push_back(path);
    }
    for (auto it = missing.rbegin(); it != missing.rend(); ++it) {
        if (::mkdir(it->c_str(), 0700) != 0 && errno != EEXIST) io_error("create directory");
        if (!std::filesystem::is_directory(*it)) throw Error("directory path is not a directory");
        sync_directory(*it);
    }
}

Bytes read_file(const std::filesystem::path& path, std::size_t limit) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) io_error("open file");
    try {
        struct stat info{};
        if (::fstat(fd, &info) != 0) io_error("stat file");
        if (!S_ISREG(info.st_mode) || info.st_size < 0
            || static_cast<std::uint64_t>(info.st_size) > limit)
            throw Error("file is not regular or exceeds its size limit");
        auto bytes = read_at(fd, static_cast<std::size_t>(info.st_size), 0);
        ::close(fd);
        return bytes;
    } catch (...) { ::close(fd); throw; }
}

void write_file_new(const std::filesystem::path& path, std::span<const Byte> data) {
    create_file(path, data);
    sync_directory(path);
}

void write_file_atomic(const std::filesystem::path& path, std::span<const Byte> data, bool* renamed) {
    if (renamed) *renamed = false;
    // The data-directory lock serializes writers. A fresh mkstemp file avoids
    // following attacker-controlled or stale temporary-file symlinks.
    auto name = path.string() + ".tmp.XXXXXX";
    std::vector<char> buffer(name.begin(), name.end());
    buffer.push_back('\0');
    const int fd = ::mkstemp(buffer.data());
    if (fd < 0) io_error("create temporary file");
    const std::filesystem::path temporary(buffer.data());
    bool open = true;
    try {
        write_all(fd, data);
        if (::fsync(fd) != 0) io_error("sync temporary file");
        const int closed = ::close(fd);
        open = false;
        if (closed != 0) io_error("close temporary file");
        if (::rename(temporary.c_str(), path.c_str()) != 0) io_error("replace file");
        if (renamed) *renamed = true;
        sync_directory(path);
    } catch (...) {
        if (open) ::close(fd);
        ::unlink(temporary.c_str());
        throw;
    }
}

BlockLog::BlockLog(const std::filesystem::path& directory, const Hash& genesis,
                   std::uint32_t network) {
    create_directories_durable(directory);
    const auto file = directory / "blocks.log";
    fd_ = ::open(file.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    const bool created = fd_ >= 0;
    if (fd_ < 0 && errno == EEXIST)
        fd_ = ::open(file.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd_ < 0) io_error("open block log");
    try {
        if (::flock(fd_, LOCK_EX | LOCK_NB) != 0)
            throw Error("data directory is already open by another node");
        struct stat info{};
        if (::fstat(fd_, &info) != 0) io_error("stat block log");
        if (!S_ISREG(info.st_mode)) throw Error("block log is not a regular file");
        prologue_.assign(LOG_MAGIC.begin(), LOG_MAGIC.end());
        append_u32(prologue_, 1);
        append_u32(prologue_, network);
        prologue_.insert(prologue_.end(), genesis.begin(), genesis.end());
        if (created) {
            write_all(fd_, prologue_);
            if (::fsync(fd_) != 0) io_error("sync block log");
            sync_directory(file);
        }
    } catch (...) { ::close(fd_); fd_ = -1; throw; }
}

BlockLog::~BlockLog() { if (fd_ >= 0) ::close(fd_); }

std::uint64_t BlockLog::size() const {
    struct stat info{};
    if (::fstat(fd_, &info) != 0) io_error("stat block log");
    if (info.st_size < 0) throw Error("block log size is invalid");
    return static_cast<std::uint64_t>(info.st_size);
}

void BlockLog::validate_prologue() const {
    if (size() < PROLOGUE_SIZE || read_at(fd_, PROLOGUE_SIZE, 0) != prologue_)
        throw Error("block log has a corrupt header or belongs to another network");
}

void BlockLog::replay(const std::function<void(const Block&)>& consume) {
    validate_prologue();
    struct stat info{};
    if (::fstat(fd_, &info) != 0) io_error("stat block log");
    off_t position = static_cast<off_t>(PROLOGUE_SIZE);
    while (position < info.st_size) {
        const auto remaining = info.st_size - position;
        if (remaining < static_cast<off_t>(RECORD_HEADER_SIZE)) break;
        const auto header = read_at(fd_, RECORD_HEADER_SIZE, position);
        if (!std::equal(RECORD_MAGIC.begin(), RECORD_MAGIC.end(), header.begin()))
            throw Error("block log record magic is corrupt");
        const auto header_hash = tagged_hash("CupidCoin/store-header/v1",
                                             std::span(header).first(60));
        if (!std::equal(header_hash.begin(), header_hash.begin()+16, header.begin()+60))
            throw Error("block log record header checksum failed");
        const auto length = read_u32(std::span(header).subspan(8,4));
        if (length < 136 || length > MAX_BLOCK_BYTES)
            throw Error("block log record length is invalid");
        const auto total = static_cast<off_t>(RECORD_HEADER_SIZE) + length;
        if (remaining < total) break;
        const auto payload = read_at(fd_, length, position + static_cast<off_t>(RECORD_HEADER_SIZE));
        const auto digest = tagged_hash("CupidCoin/store-block/v1", payload);
        if (!std::equal(digest.begin(), digest.end(), header.begin()+12))
            throw Error("block log record checksum failed");
        consume(decode_block(payload));
        position += total;
    }
    if (position != info.st_size) {
        // Only an incomplete last record is discarded. Complete corrupt records
        // are errors, and their bytes remain available for investigation.
        if (::ftruncate(fd_, position) != 0 || ::fsync(fd_) != 0)
            io_error("recover incomplete block log tail");
        recovered_tail_ = true;
    }
}

void BlockLog::append(const Block& block) {
    validate_prologue();
    const auto payload = encode_block(block);
    Bytes record(RECORD_MAGIC.begin(), RECORD_MAGIC.end());
    append_u32(record, static_cast<std::uint32_t>(payload.size()));
    const auto digest = tagged_hash("CupidCoin/store-block/v1", payload);
    record.insert(record.end(), digest.begin(), digest.end());
    const auto header_hash = tagged_hash("CupidCoin/store-header/v1", record);
    record.insert(record.end(), header_hash.begin(), header_hash.begin()+16);
    record.insert(record.end(), payload.begin(), payload.end());
    const auto original = ::lseek(fd_, 0, SEEK_END);
    if (original < 0) io_error("seek block log");
    try {
        write_all(fd_, record);
        if (::fsync(fd_) != 0) io_error("sync accepted block");
    } catch (...) {
        if (::ftruncate(fd_, original) != 0 || ::fsync(fd_) != 0)
            throw std::runtime_error("fatal: block log write and rollback failed; restart only after inspecting storage");
        throw;
    }
}
} // namespace cupid
