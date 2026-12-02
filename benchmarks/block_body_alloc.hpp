// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <new>

#ifndef CUPID_BENCH_ALLOCATIONS
#define CUPID_BENCH_ALLOCATIONS 0
#endif

namespace block_body_alloc {
inline constexpr bool enabled = CUPID_BENCH_ALLOCATIONS != 0;
inline constexpr std::size_t class_count = 4;

struct Counts {
    std::uint64_t live_calls = 0;
    std::uint64_t live_bytes = 0;
    std::uint64_t peak_calls = 0;
    std::uint64_t peak_bytes = 0;
    std::uint64_t allocation_calls = 0;
    std::uint64_t requested_bytes = 0;
};
using Snapshot = std::array<Counts, class_count>;

#if CUPID_BENCH_ALLOCATIONS
struct AtomicCounts {
    std::atomic<std::uint64_t> live_calls{0};
    std::atomic<std::uint64_t> live_bytes{0};
    std::atomic<std::uint64_t> peak_calls{0};
    std::atomic<std::uint64_t> peak_bytes{0};
    std::atomic<std::uint64_t> allocation_calls{0};
    std::atomic<std::uint64_t> requested_bytes{0};
};

// Constant initialization and trivial destruction keep these usable by new and
// delete before main and during C++ runtime cleanup. Measurements are sequential.
inline constinit std::array<AtomicCounts, class_count> counters{};
inline constinit std::atomic<std::size_t> canonical_body_bytes{0};

inline void raise_peak(std::atomic<std::uint64_t>& peak, std::uint64_t value) noexcept {
    auto previous = peak.load(std::memory_order_relaxed);
    while (previous < value &&
           !peak.compare_exchange_weak(previous, value, std::memory_order_relaxed)) {}
}

inline void add(std::size_t index, std::size_t size) noexcept {
    auto& value = counters[index];
    const auto calls = value.live_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    const auto bytes = value.live_bytes.fetch_add(size, std::memory_order_relaxed) + size;
    value.allocation_calls.fetch_add(1, std::memory_order_relaxed);
    value.requested_bytes.fetch_add(size, std::memory_order_relaxed);
    raise_peak(value.peak_calls, calls);
    raise_peak(value.peak_bytes, bytes);
}

inline void remove(std::size_t index, std::size_t size) noexcept {
    counters[index].live_calls.fetch_sub(1, std::memory_order_relaxed);
    counters[index].live_bytes.fetch_sub(size, std::memory_order_relaxed);
}

struct alignas(std::max_align_t) Header {
    void* allocation;
    std::size_t requested;
    std::size_t size_class;
};

/** Record successful C++ requests and their lifetimes. The header and alignment
 * padding are observation overhead, excluded from the requested-byte counters.
 * malloc backs the requests and ordinary new_handler behavior handles failure.
 * C allocations bypass these replacements; there is no failure injection.
 */
inline void* allocate(std::size_t requested, std::size_t alignment) {
    if (alignment < alignof(std::max_align_t)) alignment = alignof(std::max_align_t);
    const auto actual = requested == 0 ? 1 : requested;
    for (;;) {
        void* raw = nullptr;
        if ((alignment & (alignment - 1)) == 0 &&
            alignment - 1 <= std::numeric_limits<std::size_t>::max() - sizeof(Header) &&
            actual <= std::numeric_limits<std::size_t>::max() - sizeof(Header) - (alignment - 1)) {
            raw = std::malloc(actual + sizeof(Header) + alignment - 1);
        }
        if (raw != nullptr) {
            const auto start = reinterpret_cast<std::uintptr_t>(raw) + sizeof(Header);
            const auto aligned = (start + alignment - 1) & ~(static_cast<std::uintptr_t>(alignment) - 1);
            auto* header = reinterpret_cast<Header*>(aligned - sizeof(Header));
            std::size_t size_class = 0;
            if (requested == 1952) size_class = 1;
            else if (requested == 3309) size_class = 2;
            else if (requested != 0 && requested == canonical_body_bytes.load(std::memory_order_relaxed))
                size_class = 3;
            ::new (static_cast<void*>(header)) Header{raw, requested, size_class};
            add(0, requested);
            if (size_class != 0) add(size_class, requested);
            return reinterpret_cast<void*>(aligned);
        }
        const auto handler = std::get_new_handler();
        if (handler == nullptr) throw std::bad_alloc();
        handler();
    }
}

inline void release(void* pointer) noexcept {
    if (pointer == nullptr) return;
    auto* header = reinterpret_cast<Header*>(static_cast<unsigned char*>(pointer) - sizeof(Header));
    remove(0, header->requested);
    if (header->size_class != 0) remove(header->size_class, header->requested);
    std::free(header->allocation);
}

inline void set_body_size(std::size_t value) noexcept {
    canonical_body_bytes.store(value, std::memory_order_relaxed);
}

inline Snapshot snapshot() noexcept {
    Snapshot result{};
    for (std::size_t i = 0; i < result.size(); ++i) {
        const auto& value = counters[i];
        result[i] = {value.live_calls.load(std::memory_order_relaxed),
                     value.live_bytes.load(std::memory_order_relaxed),
                     value.peak_calls.load(std::memory_order_relaxed),
                     value.peak_bytes.load(std::memory_order_relaxed),
                     value.allocation_calls.load(std::memory_order_relaxed),
                     value.requested_bytes.load(std::memory_order_relaxed)};
    }
    return result;
}

// Reset only peaks. Allocations can outlive a phase; their original headers
// remain valid and later deletion must still reduce the outstanding counters.
inline void reset_peaks() noexcept {
    for (auto& value : counters) {
        value.peak_calls.store(value.live_calls.load(std::memory_order_relaxed), std::memory_order_relaxed);
        value.peak_bytes.store(value.live_bytes.load(std::memory_order_relaxed), std::memory_order_relaxed);
    }
}
#else
inline void set_body_size(std::size_t) noexcept {}
inline Snapshot snapshot() noexcept { return {}; }
inline void reset_peaks() noexcept {}
#endif
} // namespace block_body_alloc

#if CUPID_BENCH_ALLOCATIONS
// This header is included by one benchmark translation unit only. Scalar,
// array, aligned, sized and nothrow forms share the same allocation metadata.
void* operator new(std::size_t n) { return block_body_alloc::allocate(n, alignof(std::max_align_t)); }
void* operator new[](std::size_t n) { return ::operator new(n); }
void* operator new(std::size_t n, std::align_val_t a) {
    return block_body_alloc::allocate(n, static_cast<std::size_t>(a));
}
void* operator new[](std::size_t n, std::align_val_t a) { return ::operator new(n, a); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
    try { return ::operator new(n); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept {
    try { return ::operator new[](n); } catch (...) { return nullptr; }
}
void* operator new(std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept {
    try { return ::operator new(n, a); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept {
    try { return ::operator new[](n, a); } catch (...) { return nullptr; }
}
void operator delete(void* p) noexcept { block_body_alloc::release(p); }
void operator delete[](void* p) noexcept { block_body_alloc::release(p); }
void operator delete(void* p, std::size_t) noexcept { block_body_alloc::release(p); }
void operator delete[](void* p, std::size_t) noexcept { block_body_alloc::release(p); }
void operator delete(void* p, std::align_val_t) noexcept { block_body_alloc::release(p); }
void operator delete[](void* p, std::align_val_t) noexcept { block_body_alloc::release(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { block_body_alloc::release(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { block_body_alloc::release(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { block_body_alloc::release(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { block_body_alloc::release(p); }
void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept { block_body_alloc::release(p); }
void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept { block_body_alloc::release(p); }
#endif
