// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <new>

namespace private_index_alloc {
// Each scope counts its own successful C++ requests. Existing objects, allocation
// headers, alignment padding, C allocations and stack storage are excluded.
// The benchmark creates no worker threads; cross-thread ownership is not measured.
struct alignas(std::max_align_t) Header {
    void* base;
    std::size_t bytes;
    std::uint64_t generation;
};
struct Sample {
    std::uint64_t peak_bytes = 0, allocation_calls = 0, requested_bytes = 0, live_bytes_at_return = 0;
};
inline thread_local bool enabled = false;
inline thread_local std::uint64_t generation = 0, live = 0, peak = 0, calls = 0, requested = 0;

inline void* allocate(std::size_t size, std::size_t alignment = alignof(std::max_align_t)) {
    alignment = std::max(alignment, alignof(Header));
    const auto payload = std::max<std::size_t>(size, 1);
    for (;;) {
        void* base = nullptr;
        if ((alignment & (alignment - 1)) == 0 &&
            alignment - 1 <= std::numeric_limits<std::size_t>::max() - sizeof(Header) &&
            payload <= std::numeric_limits<std::size_t>::max() - sizeof(Header) - (alignment - 1))
            base = std::malloc(payload + sizeof(Header) + alignment - 1);
        if (base) {
            const auto start = reinterpret_cast<std::uintptr_t>(base) + sizeof(Header);
            const auto aligned = (start + alignment - 1) & ~(static_cast<std::uintptr_t>(alignment) - 1);
            auto* header = reinterpret_cast<Header*>(aligned - sizeof(Header));
            ::new (static_cast<void*>(header)) Header{base, size, enabled ? generation : 0};
            if (enabled) {
                if (size > std::numeric_limits<std::uint64_t>::max() - live ||
                    size > std::numeric_limits<std::uint64_t>::max() - requested ||
                    calls == std::numeric_limits<std::uint64_t>::max()) std::abort();
                live += size;
                requested += size;
                peak = std::max(peak, live);
                ++calls;
            }
            return reinterpret_cast<void*>(aligned);
        }
        const auto handler = std::get_new_handler();
        if (!handler) throw std::bad_alloc();
        handler();
    }
}

inline void release(void* pointer) noexcept {
    if (!pointer) return;
    const auto* header = reinterpret_cast<const Header*>(static_cast<const unsigned char*>(pointer) - sizeof(Header));
    if (header->generation != 0 && header->generation == generation) {
        if (header->bytes > live) std::abort();
        live -= header->bytes;
    }
    std::free(header->base);
}

class Scope {
public:
    Scope() noexcept {
        if (enabled || generation == std::numeric_limits<std::uint64_t>::max()) std::abort();
        ++generation;
        live = peak = calls = requested = 0;
        enabled = true;
    }
    ~Scope() { enabled = false; }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
    Sample result() const noexcept { return {peak, calls, requested, live}; }
};
} // namespace private_index_alloc

// Included only by private_index_collection_bench.cpp. Every standard scalar,
// array, aligned, sized and nothrow allocation form uses the same metadata.
void* operator new(std::size_t size) { return private_index_alloc::allocate(size); }
void* operator new[](std::size_t size) { return private_index_alloc::allocate(size); }
void* operator new(std::size_t size, std::align_val_t alignment) {
    return private_index_alloc::allocate(size, static_cast<std::size_t>(alignment));
}
void* operator new[](std::size_t size, std::align_val_t alignment) {
    return private_index_alloc::allocate(size, static_cast<std::size_t>(alignment));
}
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try { return private_index_alloc::allocate(size); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    try { return private_index_alloc::allocate(size); } catch (...) { return nullptr; }
}
void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try { return private_index_alloc::allocate(size, static_cast<std::size_t>(alignment)); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try { return private_index_alloc::allocate(size, static_cast<std::size_t>(alignment)); } catch (...) { return nullptr; }
}
void operator delete(void* pointer) noexcept { private_index_alloc::release(pointer); }
void operator delete[](void* pointer) noexcept { private_index_alloc::release(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { private_index_alloc::release(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { private_index_alloc::release(pointer); }
void operator delete(void* pointer, std::align_val_t) noexcept { private_index_alloc::release(pointer); }
void operator delete[](void* pointer, std::align_val_t) noexcept { private_index_alloc::release(pointer); }
void operator delete(void* pointer, std::size_t, std::align_val_t) noexcept { private_index_alloc::release(pointer); }
void operator delete[](void* pointer, std::size_t, std::align_val_t) noexcept { private_index_alloc::release(pointer); }
void operator delete(void* pointer, const std::nothrow_t&) noexcept { private_index_alloc::release(pointer); }
void operator delete[](void* pointer, const std::nothrow_t&) noexcept { private_index_alloc::release(pointer); }
void operator delete(void* pointer, std::align_val_t, const std::nothrow_t&) noexcept { private_index_alloc::release(pointer); }
void operator delete[](void* pointer, std::align_val_t, const std::nothrow_t&) noexcept { private_index_alloc::release(pointer); }
