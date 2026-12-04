// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "private_index_collection_timing.hpp"

#include <cstdlib>
#include <iostream>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace allocation_fault {
thread_local bool deny = false;
thread_local std::size_t attempts = 0;
void* allocate(std::size_t bytes, std::size_t alignment = alignof(std::max_align_t)) {
    if (deny) { ++attempts; throw std::bad_alloc(); }
    void* memory = nullptr;
    if (alignment <= alignof(std::max_align_t)) memory = std::malloc(bytes == 0 ? 1 : bytes);
    else if (posix_memalign(&memory, alignment, bytes == 0 ? 1 : bytes) != 0) memory = nullptr;
    if (!memory) throw std::bad_alloc();
    return memory;
}
}
void* operator new(std::size_t bytes) { return allocation_fault::allocate(bytes); }
void* operator new[](std::size_t bytes) { return allocation_fault::allocate(bytes); }
void* operator new(std::size_t bytes, std::align_val_t alignment) {
    return allocation_fault::allocate(bytes, static_cast<std::size_t>(alignment));
}
void* operator new[](std::size_t bytes, std::align_val_t alignment) {
    return allocation_fault::allocate(bytes, static_cast<std::size_t>(alignment));
}
void* operator new(std::size_t bytes, const std::nothrow_t&) noexcept {
    try { return allocation_fault::allocate(bytes); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t bytes, const std::nothrow_t&) noexcept {
    try { return allocation_fault::allocate(bytes); } catch (...) { return nullptr; }
}
void* operator new(std::size_t bytes, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try { return allocation_fault::allocate(bytes, static_cast<std::size_t>(alignment)); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t bytes, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try { return allocation_fault::allocate(bytes, static_cast<std::size_t>(alignment)); } catch (...) { return nullptr; }
}
void operator delete(void* value) noexcept { std::free(value); }
void operator delete[](void* value) noexcept { std::free(value); }
void operator delete(void* value, std::size_t) noexcept { std::free(value); }
void operator delete[](void* value, std::size_t) noexcept { std::free(value); }
void operator delete(void* value, std::align_val_t) noexcept { std::free(value); }
void operator delete[](void* value, std::align_val_t) noexcept { std::free(value); }
void operator delete(void* value, std::size_t, std::align_val_t) noexcept { std::free(value); }
void operator delete[](void* value, std::size_t, std::align_val_t) noexcept { std::free(value); }
void operator delete(void* value, const std::nothrow_t&) noexcept { std::free(value); }
void operator delete[](void* value, const std::nothrow_t&) noexcept { std::free(value); }
void operator delete(void* value, std::align_val_t, const std::nothrow_t&) noexcept { std::free(value); }
void operator delete[](void* value, std::align_val_t, const std::nothrow_t&) noexcept { std::free(value); }

namespace {
using namespace private_index_timing;
std::size_t checks = 0;
void require(bool condition, const char* label) {
    if (!condition) throw std::runtime_error(std::string("test failed: ") + label);
    ++checks;
}
constexpr std::array<Tick, 6> owner_times{10, 12, 15, 20, 27, 38};
constexpr std::array<Tick, 6> metadata_times{40, 51, 64, 81, 100, 123};
constexpr void record(Recorder& recorder, Index index, const std::array<Tick, 6>& times,
                      bool succeeded = true, bool unwinding = false) noexcept {
    (void)recorder.enter(index, {times[0]});
    recorder.next(index, Phase::mark, {times[1]});
    recorder.next(index, Phase::sweep, {times[2]});
    recorder.next(index, Phase::rewalk, {times[3]});
    recorder.next(index, Phase::finalization, {times[4]});
    recorder.leave(index, {times[5]}, succeeded, unwinding);
}
constexpr Result known_result() noexcept {
    Recorder recorder;
    record(recorder, Index::owner, owner_times);
    record(recorder, Index::metadata, metadata_times);
    return recorder.result({5}, {130});
}
constexpr Result extreme_result() noexcept {
    Recorder recorder;
    constexpr auto low = std::numeric_limits<Tick>::min(), high = std::numeric_limits<Tick>::max();
    record(recorder, Index::owner, {low, low + 1, -1, 0, 1, high});
    return recorder.result({low}, {high});
}
static_assert(known_result().successful());
static_assert(known_result().spans[0].phase_ticks == std::array<Duration, 5>{2, 3, 5, 7, 11});
static_assert(known_result().spans[1].phase_ticks == std::array<Duration, 5>{11, 13, 17, 19, 23});
static_assert(known_result().call_ticks == 125 && known_result().collector_ticks == 111 &&
              known_result().outside_ticks == 14);
static_assert(extreme_result().successful(owner_mask));
static_assert(extreme_result().spans[0].total_ticks == std::numeric_limits<Duration>::max());
template<class Ratio>
constexpr bool conversion_is(Duration ticks, Duration expected) noexcept {
    Duration result = 91;
    return scale_ticks<Ratio>(ticks, result) && result == expected;
}
template<class Ratio>
constexpr bool conversion_overflows(Duration ticks) noexcept {
    Duration result = 91;
    return !scale_ticks<Ratio>(ticks, result) && result == 91;
}
static_assert(conversion_is<std::ratio<1>>(std::numeric_limits<Duration>::max(),
                                          std::numeric_limits<Duration>::max()));
static_assert(conversion_is<std::ratio<2, 3>>(2, 1));
static_assert(conversion_is<std::ratio<3, 2>>(3, 4));
static_assert(conversion_overflows<std::ratio<1000>>(std::numeric_limits<Duration>::max() / 1000 + 1));
static_assert(conversion_is<std::ratio<4'611'686'018'427'387'903, 4'611'686'018'427'387'904>>(
    std::numeric_limits<Duration>::max(), std::numeric_limits<Duration>::max() - 4));
static_assert(noexcept(std::declval<CollectorScope&>().next(Phase::mark)) &&
              noexcept(std::declval<CollectorScope&>().success()) &&
              std::is_nothrow_constructible_v<Capture> && std::is_nothrow_destructible_v<Capture> &&
              std::is_nothrow_constructible_v<CollectorScope, Index> &&
              std::is_nothrow_destructible_v<CollectorScope>);

void clock_conversion() {
    constexpr auto maximum = std::numeric_limits<Duration>::max();
    require(conversion_is<std::ratio<1000>>(maximum / 1000, (maximum / 1000) * 1000),
            "integer scaling accepts its final representable multiple");
    require(conversion_overflows<std::ratio<1000>>(maximum / 1000 + 1),
            "integer scaling rejects overflow without replacing the output");
    require(conversion_is<std::ratio<1, 1000>>(maximum, maximum / 1000),
            "division floors a nonintegral clock conversion");
    require(conversion_is<std::ratio<3, 2>>(3, 4) && conversion_is<std::ratio<2, 3>>(1, 0) &&
            conversion_is<std::ratio<5, 7>>(10, 7), "fractional periods use exact integer floor conversion");
    require(conversion_is<std::ratio<4'611'686'018'427'387'903, 4'611'686'018'427'387'904>>(
                maximum, maximum - 4), "large intermediate product does not reject a representable conversion");
    require(conversion_overflows<std::ratio<4'611'686'018'427'387'904, 4'611'686'018'427'387'903>>(maximum),
            "large rational result rejects overflow");
    Duration native = 91;
    require(ticks_to_nanoseconds(0, native) && native == 0, "native period conversion handles zero");
}

void expected_intervals() {
    const auto value = known_result();
    require(value.successful() && value.spans[0].boundaries == owner_times &&
            value.spans[1].boundaries == metadata_times, "independent timestamp fixture");
    require(value.spans[0].total_ticks == 28 && value.spans[1].total_ticks == 83,
            "collector spans include every phase");
    require(value.call_ticks == 125 && value.collector_ticks == 111 && value.outside_ticks == 14,
            "outside time includes entry, inter-collector and return gaps");
    require(!value.successful(owner_mask) && !value.successful(metadata_mask) &&
            !value.successful(0) && !value.successful(4), "expected index mask is exact");
    Recorder recorder;
    record(recorder, Index::owner, {0, 0, 0, 0, 0, 0});
    const auto zero = recorder.result({0}, {0});
    require(zero.successful(owner_mask) && zero.call_ticks == 0 && zero.collector_ticks == 0,
            "zero-duration phases are valid observations");
    require(extreme_result().successful(owner_mask) &&
            extreme_result().call_ticks == std::numeric_limits<Duration>::max(),
            "full signed native clock range has no subtraction overflow");
}

void clock_rejections() {
    for (unsigned fault = 0; fault < 8; ++fault) {
        Recorder recorder;
        auto times = owner_times;
        if (fault == 0) times[2] = times[1] - 1;
        (void)recorder.enter(Index::owner, {times[0], fault != 1});
        recorder.next(Index::owner, Phase::mark, {times[1], fault != 2});
        recorder.next(Index::owner, Phase::sweep, {times[2]});
        recorder.next(Index::owner, Phase::rewalk, {times[3]});
        recorder.next(Index::owner, Phase::finalization, {times[4]});
        recorder.leave(Index::owner, {times[5], fault != 3}, true, false);
        const auto result = recorder.result({fault == 6 ? 11 : 5, fault != 4},
                                            {fault == 7 ? 37 : 130, fault != 5});
        const auto expected = fault == 0 ? backward_clock : fault < 6 ? invalid_clock : outside_envelope;
        require((result.errors & expected) != 0 && !result.successful(owner_mask),
                "invalid clock or envelope rejects success for the intended reason");
    }
    Recorder backwards;
    record(backwards, Index::owner, owner_times);
    require(!backwards.result({130}, {5}).valid(), "backwards whole-call interval rejects success");
    Recorder overflow;
    constexpr auto low = std::numeric_limits<Tick>::min(), high = std::numeric_limits<Tick>::max();
    record(overflow, Index::owner, {low, low, low, low, low, high});
    record(overflow, Index::metadata, {low, low, low, low, low, high});
    const auto result = overflow.result({low}, {high});
    require((result.errors & arithmetic_overflow) != 0 && !result.successful(),
            "overflowing sum cannot wrap into a valid outside interval");
}

void state_rejections() {
    Recorder absent;
    require(!absent.result({0}, {1}).successful(), "absent probes cannot produce a success record");
    for (unsigned fault = 0; fault < 10; ++fault) {
        Recorder recorder;
        (void)recorder.enter(Index::owner, {10});
        Error expected = unexpected_transition;
        switch (fault) {
        case 0: recorder.next(Index::owner, Phase::sweep, {11}); break;
        case 1:
            recorder.next(Index::owner, Phase::mark, {11});
            recorder.next(Index::owner, Phase::mark, {12});
            break;
        case 2: recorder.next(Index::owner, Phase::setup, {11}); break;
        case 3: recorder.next(Index::owner, static_cast<Phase>(5), {11}); break;
        case 4: recorder.next(Index::metadata, Phase::mark, {11}); break;
        case 5:
            (void)recorder.enter(Index::metadata, {11});
            expected = overlapping_span;
            break;
        case 6:
            (void)recorder.enter(static_cast<Index>(2), {11});
            expected = invalid_index;
            break;
        case 7:
            recorder.leave(Index::owner, {11}, false, false);
            expected = incomplete_exit;
            break;
        case 8:
            recorder.leave(Index::owner, {11}, true, false);
            expected = incomplete_exit;
            break;
        default: expected = open_span; break;
        }
        const auto value = recorder.result({0}, {20});
        require((value.errors & expected) != 0 && !value.successful(owner_mask),
                "invalid transition or missing exit rejects success for the intended reason");
    }
    Recorder duplicate;
    record(duplicate, Index::owner, owner_times);
    (void)duplicate.enter(Index::owner, {50});
    require((duplicate.result({0}, {100}).errors & duplicate_span) != 0, "collector cannot be recorded twice");
    Recorder closed;
    record(closed, Index::owner, owner_times);
    closed.leave(Index::owner, {50}, true, false);
    require(!closed.result({0}, {100}).valid(), "duplicate exit rejects observation");
    Recorder reversed;
    record(reversed, Index::metadata, owner_times);
    record(reversed, Index::owner, metadata_times);
    require((reversed.result({0}, {130}).errors & collector_order) != 0,
            "metadata before owner is outside the combined-call contract");
}

void failure_status() {
    Recorder early;
    (void)early.enter(Index::owner, {10});
    early.leave(Index::owner, {18}, false, true);
    auto result = early.result({0}, {20});
    require(result.valid() && !result.successful(owner_mask) && result.spans[0].status == Status::unwound &&
            result.spans[0].boundary_count == 2 && result.spans[0].phase_ticks[0] == 8,
            "early unwind records setup and cleanup without success");
    Recorder late;
    record(late, Index::owner, owner_times);
    record(late, Index::metadata, metadata_times, false, true);
    result = late.result({0}, {130});
    require(result.valid() && !result.successful() && result.spans[0].status == Status::succeeded &&
            result.spans[1].status == Status::unwound && result.spans[1].boundary_count == 6,
            "all boundaries and an earlier committed collector do not imply success");
}

void phases(CollectorScope& scope) noexcept {
    scope.next(Phase::mark);
    scope.next(Phase::sweep);
    scope.next(Phase::rewalk);
    scope.next(Phase::finalization);
}
void successful_scope(Index index) noexcept {
    CollectorScope scope(index);
    phases(scope);
    scope.success();
}
void native_lifetimes() {
    Result normal;
    Clock::time_point cleanup{};
    {
        Capture capture;
        const auto begin = Clock::now();
        {
            CollectorScope scope(Index::owner);
            struct Cleanup {
                Clock::time_point& time;
                ~Cleanup() noexcept { time = Clock::now(); }
            } younger{cleanup};
            phases(scope);
            scope.success();
        }
        normal = capture.result(begin, Clock::now());
    }
    require(normal.successful(owner_mask) && normal.spans[0].boundaries[5] >= stamp(cleanup).tick &&
            normal.spans[0].boundaries[4] <= stamp(cleanup).tick,
            "first-declared scope exits after original local cleanup");
    {
        Capture capture;
        const auto begin = Clock::now();
        try {
            CollectorScope scope(Index::owner);
            scope.next(Phase::mark);
            throw 17;
        } catch (int value) { require(value == 17, "probe preserves the original exception"); }
        const auto result = capture.result(begin, Clock::now());
        require(result.valid() && !result.successful(owner_mask) &&
                result.spans[0].status == Status::unwound && result.spans[0].boundary_count == 3,
                "native unwinding captures a partial boundary prefix");
    }
    {
        Capture outer;
        const auto begin = Clock::now();
        {
            Capture nested;
            const auto nested_begin = Clock::now();
            successful_scope(Index::owner);
            require(!nested.result(nested_begin, Clock::now()).valid(), "nested capture is invalid");
        }
        successful_scope(Index::owner);
        require(!outer.result(begin, Clock::now()).valid(), "nesting invalidates the outer capture too");
    }
    {
        Capture fresh;
        const auto begin = Clock::now();
        successful_scope(Index::owner);
        successful_scope(Index::metadata);
        require(fresh.result(begin, Clock::now()).successful(), "fresh capture works after invalid nesting");
    }
    Result secondary;
    {
        Capture main;
        const auto begin = Clock::now();
        std::thread other([&] {
            Capture capture;
            const auto other_begin = Clock::now();
            successful_scope(Index::metadata);
            secondary = capture.result(other_begin, Clock::now());
        });
        successful_scope(Index::owner);
        other.join();
        require(main.result(begin, Clock::now()).successful(owner_mask), "capture remains local to its thread");
    }
    require(secondary.successful(metadata_mask), "other thread records its own collector");
}

void allocation_free() {
    { Capture warm; }
    Result value;
    allocation_fault::attempts = 0;
    allocation_fault::deny = true;
    {
        Capture capture;
        const auto begin = Clock::now();
        successful_scope(Index::owner);
        successful_scope(Index::metadata);
        value = capture.result(begin, Clock::now());
    }
    allocation_fault::deny = false;
    require(allocation_fault::attempts == 0 && value.successful(),
            "capture, probes, result and destruction make no C++ allocation request");
}
}

int main() {
    try {
        clock_conversion();
        expected_intervals();
        clock_rejections();
        state_rejections();
        failure_status();
        native_lifetimes();
        allocation_free();
        std::cout << "private index phase checks: " << checks << '\n';
        return 0;
    } catch (const std::exception& error) {
        allocation_fault::deny = false;
        std::cerr << error.what() << '\n';
        return 1;
    }
}
