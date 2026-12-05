// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/chain.hpp"
#include <filesystem>

namespace cupid {
/** Create missing directory ancestors privately and persist each new name.
 * Existing directory permissions are left unchanged.
 */
void create_directories_durable(const std::filesystem::path& directory);
Bytes read_file(const std::filesystem::path& path, std::size_t limit);
/** If supplied, renamed is set at the publication point, even if the
 * following directory sync fails. */
void write_file_atomic(const std::filesystem::path& path, std::span<const Byte> data, bool* renamed = nullptr);
void write_file_new(const std::filesystem::path& path, std::span<const Byte> data);

class BlockLog {
public:
    /** Acquire the data-directory lock; legacy contents are validated on use. */
    BlockLog(const std::filesystem::path& directory, const Hash& genesis,
             std::uint32_t network);
    ~BlockLog();
    BlockLog(const BlockLog&) = delete;
    BlockLog& operator=(const BlockLog&) = delete;
    void replay(const std::function<void(const Block&)>& consume);
    void append(const Block& block);
    std::uint64_t size() const;
    bool recovered_tail() const { return recovered_tail_; }
private:
    void validate_prologue() const;
    int fd_ = -1;
    Bytes prologue_;
    bool recovered_tail_ = false;
};
} // namespace cupid
