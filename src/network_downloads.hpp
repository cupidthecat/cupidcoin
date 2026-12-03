// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/types.hpp"
#include <array>
#include <cassert>
#include <optional>

namespace cupid::transport {
/** Pending body requests shared by one runtime owner.
 * Outbound sync slots and one received offer share deduplication while holding
 * separate capacity. A slow publisher cannot take a slot from sync.
 * It must outlive every lease that refers to it; no other thread may use it.
 */
class BlockDownloads {
public:
    explicit BlockDownloads(std::size_t limit = 64) : limit_(limit) {
        if (limit > offer_slot) throw Error("block download limit exceeds outbound capacity");
    }
    BlockDownloads(const BlockDownloads&) = delete;
    BlockDownloads& operator=(const BlockDownloads&) = delete;
private:
    bool contains(const Hash& id) const noexcept {
        for (std::size_t i = 0; i < limit_; ++i)
            if (entries_[i] && *entries_[i] == id) return true;
        return entries_[offer_slot] == id;
    }
    std::optional<std::size_t> acquire(const Hash& id) {
        if (contains(id)) return std::nullopt;
        for (std::size_t i = 0; i < limit_; ++i) {
            if (entries_[i]) continue;
            entries_[i] = id;
            return i;
        }
        throw Error("block download claims exhausted");
    }
    std::optional<std::size_t> acquire_offer(const Hash& id) noexcept {
        if (entries_[offer_slot] || contains(id)) return std::nullopt;
        entries_[offer_slot] = id;
        return offer_slot;
    }
    static constexpr std::size_t offer_slot = 64;
    std::array<std::optional<Hash>, offer_slot + 1> entries_{};
    std::size_t limit_;
    friend class BlockDownloadLease;
};

/** One session's claim, released on completion or stack unwinding.
 * A null registry preserves independent one-shot synchronization. A failed
 * acquisition retains nothing and does not consume any operation allowance.
 */
class BlockDownloadLease {
public:
    explicit BlockDownloadLease(BlockDownloads* downloads = nullptr) noexcept : downloads_(downloads) {}
    ~BlockDownloadLease() { release(); }
    BlockDownloadLease(const BlockDownloadLease&) = delete;
    BlockDownloadLease& operator=(const BlockDownloadLease&) = delete;
    bool available(const Hash& id) const noexcept { return !downloads_ || !downloads_->contains(id); }
    bool try_acquire(const Hash& id) {
        assert(!slot_);
        if (!downloads_) return true;
        slot_ = downloads_->acquire(id);
        return slot_.has_value();
    }
    bool try_acquire_offer(const Hash& id) noexcept {
        assert(!slot_);
        if (!downloads_) return false;
        slot_ = downloads_->acquire_offer(id);
        return slot_.has_value();
    }
    void release() noexcept {
        if (!slot_) return;
        assert(downloads_ && downloads_->entries_[*slot_]);
        downloads_->entries_[*slot_].reset();
        slot_.reset();
    }
private:
    BlockDownloads* downloads_;
    std::optional<std::size_t> slot_;
};
} // namespace cupid::transport
