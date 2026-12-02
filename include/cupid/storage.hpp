// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/chain.hpp"
#include <filesystem>

namespace cupid {
Bytes read_file(const std::filesystem::path& path, std::size_t limit);
void write_file_atomic(const std::filesystem::path& path, std::span<const Byte> data);
void write_file_new(const std::filesystem::path& path, std::span<const Byte> data);

class BlockLog {
public:
    BlockLog(const std::filesystem::path& directory, const Hash& genesis,
             std::uint32_t network);
    ~BlockLog();
    BlockLog(const BlockLog&) = delete;
    BlockLog& operator=(const BlockLog&) = delete;
    void replay(const std::function<void(const Block&)>& consume);
    void append(const Block& block);
    bool recovered_tail() const { return recovered_tail_; }
private:
    int fd_ = -1;
    bool recovered_tail_ = false;
};
} // namespace cupid
