// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "startup_timing.hpp"

#include <cstdlib>
#include <iostream>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#ifdef _MSC_VER
#include <malloc.h>
#endif

namespace allocation_fault {
thread_local bool deny = false;
thread_local std::size_t attempts = 0;
void* allocate(std::size_t bytes, std::size_t alignment = alignof(std::max_align_t)) {
    if (deny) { ++attempts; throw std::bad_alloc(); }
    void* memory = nullptr;
    if (alignment <= alignof(std::max_align_t)) memory = std::malloc(bytes == 0 ? 1 : bytes);
#ifdef _MSC_VER
    else memory = _aligned_malloc(bytes == 0 ? 1 : bytes, alignment);
#else
    else if (posix_memalign(&memory, alignment, bytes == 0 ? 1 : bytes) != 0) memory = nullptr;
#endif
    if (!memory) throw std::bad_alloc();
    return memory;
}
void release(void* memory, std::size_t alignment = alignof(std::max_align_t)) noexcept {
#ifdef _MSC_VER
    if (alignment > alignof(std::max_align_t)) { _aligned_free(memory); return; }
#else
    (void)alignment;
#endif
    std::free(memory);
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
void operator delete(void* value) noexcept { allocation_fault::release(value); }
void operator delete[](void* value) noexcept { allocation_fault::release(value); }
void operator delete(void* value, std::size_t) noexcept { allocation_fault::release(value); }
void operator delete[](void* value, std::size_t) noexcept { allocation_fault::release(value); }
void operator delete(void* value, std::align_val_t alignment) noexcept {
    allocation_fault::release(value, static_cast<std::size_t>(alignment));
}
void operator delete[](void* value, std::align_val_t alignment) noexcept {
    allocation_fault::release(value, static_cast<std::size_t>(alignment));
}
void operator delete(void* value, std::size_t, std::align_val_t alignment) noexcept {
    allocation_fault::release(value, static_cast<std::size_t>(alignment));
}
void operator delete[](void* value, std::size_t, std::align_val_t alignment) noexcept {
    allocation_fault::release(value, static_cast<std::size_t>(alignment));
}
void operator delete(void* value, const std::nothrow_t&) noexcept { allocation_fault::release(value); }
void operator delete[](void* value, const std::nothrow_t&) noexcept { allocation_fault::release(value); }
void operator delete(void* value, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    allocation_fault::release(value, static_cast<std::size_t>(alignment));
}
void operator delete[](void* value, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    allocation_fault::release(value, static_cast<std::size_t>(alignment));
}

namespace {
using namespace startup_timing;
std::size_t checks = 0;
void require(bool condition, const char* label) {
    if (!condition) throw std::runtime_error(std::string("test failed: ") + label);
    ++checks;
}
constexpr std::size_t index(Phase phase) noexcept { return static_cast<std::size_t>(phase); }
constexpr bool has(const Result& result, Error error) noexcept { return (result.errors & error) != 0; }
bool empty(const WorkspaceSnapshot& snapshot) noexcept {
    for (auto* connection : snapshot.connections) if (connection) return false;
    return true;
}
struct Handles {
    std::array<std::max_align_t, 4> storage{};
    sqlite3* at(std::size_t position) noexcept { return reinterpret_cast<sqlite3*>(&storage[position]); }
};
constexpr Result known_result() noexcept {
    Recorder recorder;
    (void)recorder.enter_load({10});
    const auto primary = recorder.enter(Phase::primary_checks, {12});
    recorder.leave(primary, {17});
    const auto history = recorder.enter(Phase::history_verification, {20});
    const auto root = recorder.enter(Phase::root_authority_build, {30});
    recorder.leave(root, {40});
    const auto owner = recorder.enter(Phase::owner_build, {45});
    const auto selected = recorder.enter(Phase::selected_state, {50});
    const auto owner_again = recorder.enter(Phase::owner_build, {55});
    recorder.leave(owner_again, {60});
    recorder.leave(selected, {65});
    recorder.leave(owner, {70});
    recorder.leave(history, {80});
    const auto records = recorder.enter(Phase::metadata_records, {82});
    recorder.leave(records, {90});
    const auto active = recorder.enter(Phase::metadata_active, {90});
    recorder.leave(active, {102});
    const auto selected_again = recorder.enter(Phase::selected_state, {102});
    recorder.leave(selected_again, {105});
    recorder.leave_load({110}, true, false);
    return recorder.result({5}, {120}, true);
}
constexpr std::array<Duration, phase_count> exclusive(const Result& result) noexcept {
    std::array<Duration, phase_count> values{};
    for (std::size_t phase = 0; phase < values.size(); ++phase) values[phase] = result.phases[phase].exclusive_ticks;
    return values;
}
constexpr Result extreme_result() noexcept {
    Recorder recorder;
    (void)recorder.enter_load({std::numeric_limits<Tick>::min()});
    const auto phase = recorder.enter(Phase::primary_checks, {-1});
    recorder.leave(phase, {1});
    recorder.leave_load({std::numeric_limits<Tick>::max()}, true, false);
    return recorder.result({std::numeric_limits<Tick>::min()}, {std::numeric_limits<Tick>::max()}, true);
}
constexpr bool arithmetic_boundaries() noexcept {
    Duration value = 71;
    if (checked_clock::elapsed(2, 1, value) || value != 71) return false;
    if (!checked_clock::elapsed(std::numeric_limits<Tick>::min(), std::numeric_limits<Tick>::max(), value) ||
        value != std::numeric_limits<Duration>::max()) return false;
    if (checked_clock::add(value, 1) || value != std::numeric_limits<Duration>::max()) return false;
    if (!checked_clock::add(value, 0)) return false;
    value = 71;
    if (scale_ticks<std::ratio<1000>>(std::numeric_limits<Duration>::max(), value) || value != 71) return false;
    if (!scale_ticks<std::ratio<3, 2>>(3, value) || value != 4) return false;
    if (!scale_ticks<std::ratio<2, 3>>(2, value) || value != 1) return false;
    return scale_ticks<std::ratio<4'611'686'018'427'387'903, 4'611'686'018'427'387'904>>(
        std::numeric_limits<Duration>::max(), value) && value == std::numeric_limits<Duration>::max() - 4;
}
static_assert(known_result().successful());
static_assert(exclusive(known_result()) == std::array<Duration, phase_count>{5, 25, 10, 8, 12, 13, 15, 12});
static_assert(known_result().call_ticks == 115 && known_result().load_ticks == 100 &&
              known_result().phase_ticks == 100 && known_result().outside_load_ticks == 15);
static_assert(known_result().phases[index(Phase::owner_build)].inclusive_ticks == 30 &&
              known_result().phases[index(Phase::selected_state)].inclusive_ticks == 18 &&
              known_result().maximum_depth == 5 && known_result().event_count == 20);
static_assert(extreme_result().successful() && extreme_result().load_ticks == std::numeric_limits<Duration>::max());
static_assert(arithmetic_boundaries());
static_assert(std::is_nothrow_constructible_v<Capture> && std::is_nothrow_destructible_v<Capture> &&
              std::is_nothrow_constructible_v<LoadScope> && std::is_nothrow_destructible_v<LoadScope> &&
              std::is_nothrow_constructible_v<PhaseScope, Phase> && std::is_nothrow_destructible_v<PhaseScope>);
static_assert(noexcept(std::declval<Capture&>().arm()) && noexcept(std::declval<Capture&>().stop(false)) &&
              noexcept(std::declval<LoadScope&>().success()) &&
              noexcept(std::declval<Capture&>().workspaces(root_mask)) &&
              noexcept(register_workspace(Workspace::owner, nullptr)) &&
              noexcept(unregister_workspace(Workspace::owner, nullptr)));

void expected_intervals() {
    const auto result = known_result();
    require(result.successful() && result.phase_ticks == result.load_ticks, "exclusive phases partition the complete load");
    require(exclusive(result) == std::array<Duration, phase_count>{5, 25, 10, 8, 12, 13, 15, 12},
            "nested calls suspend and resume the containing phase");
    require(result.phases[index(Phase::owner_build)].calls == 2 &&
            result.phases[index(Phase::owner_build)].inclusive_ticks == 30 &&
            result.phases[index(Phase::owner_build)].exclusive_ticks == 15,
            "repeated nested phase counts inclusive work without double-counting exclusive time");
    require(result.phases[index(Phase::load_other)].inclusive_ticks == 100 &&
            result.phases[index(Phase::load_other)].exclusive_ticks == 12,
            "load_other contains only unassigned time in the partition");
    require(result.call_ticks == result.load_ticks + result.outside_load_ticks, "constructor envelope preserves its remainder");
    require(extreme_result().successful() && extreme_result().phase_ticks == std::numeric_limits<Duration>::max(),
            "native signed clock endpoints span the full unsigned duration");
    require(arithmetic_boundaries(), "checked arithmetic preserves outputs on overflow and backward time");
    Recorder zero;
    (void)zero.enter_load({-7});
    const auto token = zero.enter(Phase::metadata_records, {-7});
    zero.leave(token, {-7});
    zero.leave_load({-7}, true, false);
    const auto zero_result = zero.result({-7}, {-7}, true);
    require(zero_result.successful() && zero_result.load_ticks == 0 &&
            zero_result.phases[index(Phase::metadata_records)].calls == 1, "zero duration remains a recorded call");
    require(phase_name(Phase::root_authority_build) == "root_authority_build" &&
            status_name(Status::succeeded) == "succeeded" &&
            phase_name(static_cast<Phase>(999)) == "unknown" && status_name(static_cast<Status>(999)) == "unknown",
            "report names are bounded and stable");
}

void clock_rejections() {
    {
        Recorder recorder;
        (void)recorder.enter_load({10, false});
        recorder.leave_load({20}, true, false);
        require(has(recorder.result({0}, {30}, true), invalid_clock), "invalid load stamp is retained");
    }
    {
        Recorder recorder;
        (void)recorder.enter_load({10});
        const auto token = recorder.enter(Phase::history_verification, {20});
        recorder.leave(token, {19});
        recorder.leave_load({30}, true, false);
        require(has(recorder.result({0}, {40}, true), backward_clock), "backward phase exit invalidates the observation");
    }
    {
        Recorder recorder;
        (void)recorder.enter_load({10});
        require(!recorder.enter(Phase::owner_build, {9}).entered, "backward phase entry does not push a frame");
        recorder.leave_load({20}, true, false);
        require(has(recorder.result({0}, {30}, true), backward_clock), "backward entry remains invalid after normal cleanup");
    }
    {
        Recorder recorder;
        (void)recorder.enter_load({10});
        const auto token = recorder.enter(Phase::owner_build, {11});
        recorder.leave(token, {15, false});
        recorder.leave_load({20}, true, false);
        require(has(recorder.result({0}, {30}, true), invalid_clock), "invalid phase exit survives later valid time");
    }
    {
        Recorder recorder;
        (void)recorder.enter_load({10});
        recorder.leave_load({20}, true, false);
        require(has(recorder.result({11}, {30}, true), outside_envelope), "load beginning before constructor is rejected");
        require(has(recorder.result({0}, {19}, true), outside_envelope), "load ending after constructor is rejected");
        require(has(recorder.result({30}, {0}, true), backward_clock), "backward constructor envelope is rejected");
        require(has(recorder.result({0, false}, {30}, true), invalid_clock) &&
                has(recorder.result({0}, {30, false}, true), invalid_clock), "invalid constructor endpoints are rejected");
    }
    {
        Recorder recorder;
        constexpr auto low = std::numeric_limits<Tick>::min(), high = std::numeric_limits<Tick>::max();
        (void)recorder.enter_load({low});
        const auto outer = recorder.enter(Phase::owner_build, {low});
        const auto inner = recorder.enter(Phase::owner_build, {low});
        recorder.leave(inner, {high});
        recorder.leave(outer, {high});
        recorder.leave_load({high}, true, false);
        const auto result = recorder.result({low}, {high}, true);
        require(has(result, arithmetic_overflow) && result.phase_ticks == std::numeric_limits<Duration>::max(),
                "inclusive aggregation overflow invalidates an otherwise representable exclusive partition");
    }
}

void state_rejections() {
    {
        Recorder recorder;
        const auto result = recorder.result({0}, {10}, false);
        require(result.valid() && result.status == Status::missing && !result.successful(), "missing load is distinguishable from success");
        require(!recorder.enter(Phase::owner_build, {1}).entered && (recorder.errors() & unexpected_transition),
                "direct phase entry requires an active load");
    }
    {
        Recorder recorder;
        (void)recorder.enter_load({0});
        require(has(recorder.result({0}, {10}, true), open_span), "unfinished load cannot yield a valid result");
        require(!recorder.enter_load({1}) && (recorder.errors() & duplicate_load), "duplicate load cannot replace prior state");
        recorder.leave_load({2}, true, false);
        require(!recorder.result({0}, {10}, true).successful(), "later completion cannot erase duplicate-load failure");
    }
    {
        Recorder recorder;
        (void)recorder.enter_load({0});
        require(!recorder.enter(static_cast<Phase>(phase_count), {1}).entered && (recorder.errors() & invalid_phase),
                "invalid phase index is rejected before indexing storage");
        recorder.leave_load({2}, true, false);
    }
    {
        Recorder recorder;
        (void)recorder.enter_load({0});
        const auto outer = recorder.enter(Phase::history_verification, {1});
        const auto inner = recorder.enter(Phase::root_authority_build, {2});
        recorder.leave(outer, {3});
        auto wrong = inner;
        ++wrong.serial;
        recorder.leave(wrong, {3});
        recorder.leave(inner, {4});
        recorder.leave(outer, {5});
        recorder.leave(outer, {6});
        recorder.leave_load({7}, true, false);
        require(has(recorder.result({0}, {8}, true), unexpected_transition),
                "out-of-order, stale and duplicate exits remain visible after valid cleanup");
    }
    {
        Recorder recorder;
        (void)recorder.enter_load({0});
        (void)recorder.enter(Phase::owner_build, {1});
        recorder.leave_load({2}, true, false);
        require(has(recorder.result({0}, {3}, true), open_span), "load exit with an open child is invalid");
    }
    {
        Recorder recorder;
        (void)recorder.enter_load({0});
        recorder.leave_load({1}, false, false);
        const auto result = recorder.result({0}, {2}, true);
        require(result.status == Status::incomplete && has(result, incomplete_exit), "normal exit requires a success marker");
        recorder.leave_load({2}, true, false);
        require(recorder.errors() & unexpected_transition, "second load exit is rejected");
    }
    {
        Recorder recorder;
        (void)recorder.enter_load({0});
        std::array<ScopeToken, stack_capacity - 1> tokens{};
        for (std::size_t position = 0; position < tokens.size(); ++position)
            tokens[position] = recorder.enter(Phase::owner_build, {static_cast<Tick>(position + 1)});
        require(!recorder.enter(Phase::owner_build, {20}).entered && (recorder.errors() & stack_overflow),
                "fixed stack exhaustion fails without an extra frame");
        for (std::size_t position = tokens.size(); position != 0; --position)
            recorder.leave(tokens[position - 1], {static_cast<Tick>(40 - position)});
        recorder.leave_load({50}, true, false);
        const auto result = recorder.result({0}, {60}, true);
        require(result.maximum_depth == stack_capacity && !result.valid() && result.phase_ticks == result.load_ticks,
                "stack exhaustion preserves bounded cleanup and invalid status");
    }
}

void failure_status() {
    Recorder unwind;
    (void)unwind.enter_load({10});
    const auto child = unwind.enter(Phase::history_verification, {20});
    unwind.leave(child, {30}, true);
    unwind.leave_load({40}, false, true);
    const auto failed = unwind.result({0}, {50}, false);
    require(failed.valid() && !failed.successful() && failed.status == Status::unwound &&
            failed.phase_ticks == failed.load_ticks, "unwinding preserves a valid measured partition");
    require(failed.phases[index(Phase::history_verification)].unwound_calls == 1 &&
            failed.phases[index(Phase::load_other)].unwound_calls == 1, "unwind counts belong to reached scopes");
    Recorder post_load;
    (void)post_load.enter_load({10});
    post_load.leave_load({20}, true, false);
    const auto later_failure = post_load.result({0}, {30}, false);
    require(later_failure.valid() && later_failure.status == Status::succeeded &&
            !later_failure.constructor_returned && !later_failure.successful(),
            "constructor failure after successful load does not fabricate a recorder error or startup success");
}

void workspace_lifetimes() {
    Handles handles;
    {
        WorkspaceRegistry registry;
        registry.add(Workspace::owner, handles.at(0));
        registry.remove(Workspace::owner, handles.at(0));
        registry.arm();
        registry.add(Workspace::root_authority, handles.at(0));
        registry.add(Workspace::metadata, handles.at(1));
        registry.add(Workspace::owner, handles.at(2));
        registry.stop();
        const auto snapshot = registry.snapshot(all_workspace_mask);
        require(snapshot.valid() && snapshot.mask == all_workspace_mask &&
                snapshot.connections == std::array<sqlite3*, 3>{handles.at(0), handles.at(1), handles.at(2)},
                "registry publishes three exact roles only after constructor capture");
        registry.add(Workspace::root_authority, handles.at(3));
        registry.add(static_cast<Workspace>(99), nullptr);
        registry.remove(Workspace::root_authority, handles.at(3));
        require(registry.snapshot(all_workspace_mask).valid() && !registry.fully_closed(),
                "post-capture unrelated workspaces neither replace handles nor require closure");
        registry.remove(Workspace::root_authority, handles.at(0));
        registry.remove(Workspace::metadata, handles.at(1));
        registry.remove(Workspace::owner, handles.at(2));
        registry.add(Workspace::root_authority, handles.at(0));
        registry.remove(Workspace::root_authority, handles.at(0));
        require(registry.fully_closed() && registry.errors() == 0,
                "tracked closures remain observable after stop and later pointer reuse is ignored");
    }
    {
        WorkspaceRegistry registry;
        registry.arm();
        registry.add(Workspace::root_authority, handles.at(0));
        registry.add(Workspace::metadata, handles.at(1));
        registry.stop();
        const auto snapshot = registry.snapshot(root_mask | metadata_mask);
        require(snapshot.valid() && snapshot.connections[2] == nullptr,
                "resident selected state requires root and metadata workspaces without an owner workspace");
        registry.remove(Workspace::root_authority, handles.at(0));
        registry.remove(Workspace::metadata, handles.at(1));
        require(registry.fully_closed(), "resident-mode workspace closure is complete");
    }
    for (unsigned mask : {0U, 8U, all_workspace_mask, root_mask | owner_mask}) {
        WorkspaceRegistry registry;
        registry.arm();
        registry.add(Workspace::root_authority, handles.at(0));
        registry.stop();
        const auto snapshot = registry.snapshot(mask);
        require(!snapshot.valid() && empty(snapshot), "invalid or incomplete expected sets expose no usable pointers");
    }
    {
        WorkspaceRegistry registry;
        registry.arm();
        registry.add(Workspace::root_authority, handles.at(0));
        registry.add(Workspace::owner, handles.at(1));
        registry.stop();
        const auto snapshot = registry.snapshot(root_mask);
        require(!snapshot.valid() && empty(snapshot), "unexpected extra registered role is rejected");
    }
    for (unsigned fault = 0; fault != 4; ++fault) {
        WorkspaceRegistry registry;
        registry.arm();
        registry.add(Workspace::root_authority, handles.at(0));
        if (fault == 0) registry.add(Workspace::root_authority, handles.at(1));
        if (fault == 1) registry.add(Workspace::owner, handles.at(0));
        if (fault == 2) registry.add(Workspace::owner, nullptr);
        if (fault == 3) registry.add(static_cast<Workspace>(99), handles.at(1));
        registry.stop();
        const auto snapshot = registry.snapshot(root_mask);
        require(!snapshot.valid() && empty(snapshot), "duplicate role, shared pointer, null or unknown role fails closed");
        registry.remove(Workspace::root_authority, handles.at(0));
        require(registry.fully_closed(), "invalid registry still tracks the accepted handle to closure");
    }
    {
        WorkspaceRegistry registry;
        registry.arm();
        registry.add(Workspace::root_authority, handles.at(0));
        registry.remove(Workspace::owner, handles.at(0));
        registry.stop();
        require(registry.fully_closed() && (registry.errors() & workspace_lifetime),
                "wrong-role closure removes the stale pointer and retains the lifetime error");
        const auto snapshot = registry.snapshot(root_mask);
        require(!snapshot.valid() && empty(snapshot), "wrong-role closure never exposes a stale pointer");
    }
    {
        WorkspaceRegistry registry;
        registry.arm();
        registry.add(Workspace::root_authority, handles.at(0));
        registry.remove(Workspace::root_authority, handles.at(0));
        registry.add(Workspace::root_authority, handles.at(1));
        registry.stop();
        require(registry.errors() & duplicate_workspace, "a startup role cannot be silently replaced after early destruction");
        require(!registry.snapshot(root_mask).valid(), "a destroyed constructor workspace cannot be sampled");
    }
    {
        WorkspaceRegistry registry;
        registry.arm();
        registry.remove(Workspace::owner, handles.at(3));
        registry.stop();
        require(registry.errors() & workspace_lifetime, "unknown closure during constructor capture is reported");
    }
    {
        WorkspaceRegistry registry;
        registry.arm();
        registry.add(Workspace::root_authority, handles.at(0));
        const auto snapshot = registry.snapshot(root_mask);
        require(!snapshot.valid() && empty(snapshot), "a still-accepting registry cannot expose handles");
        registry.stop();
        require(!registry.snapshot(root_mask).valid(), "later stop does not erase premature observation");
    }
    {
        WorkspaceRegistry registry;
        registry.stop();
        registry.arm();
        registry.arm();
        registry.stop();
        registry.stop();
        require(registry.errors() & capture_state, "invalid registry state transitions are retained");
    }
}

void successful_scope() {
    LoadScope load;
    { PhaseScope phase(Phase::primary_checks); }
    load.success();
}
void native_lifetimes() {
    { LoadScope ignored; PhaseScope phase(Phase::owner_build); ignored.success(); }
    {
        Capture capture;
        { LoadScope ignored; ignored.success(); }
        capture.arm();
        const auto begin = Clock::now();
        { PhaseScope ignored(static_cast<Phase>(999)); }
        successful_scope();
        capture.stop(true);
        const auto end = Clock::now();
        { LoadScope ignored; PhaseScope phase(static_cast<Phase>(999)); ignored.success(); }
        const auto result = capture.result(begin, end);
        require(result.successful() && result.phases[index(Phase::owner_build)].calls == 0,
                "scopes before arm, outside load and after stop are suppressed");
    }
    {
        Capture capture;
        capture.arm();
        const auto begin = Clock::now();
        Stamp cleanup_time;
        bool cleaned = false;
        {
            LoadScope load;
            struct Cleanup {
                Stamp& time;
                bool& ran;
                ~Cleanup() { time = now(); ran = true; }
            } cleanup{cleanup_time, cleaned};
            { PhaseScope phase(Phase::selected_state); }
            load.success();
        }
        capture.stop(true);
        const auto result = capture.result(begin, Clock::now());
        require(cleaned && result.successful() && result.load_end >= cleanup_time.tick,
                "first-declared load scope closes after original local cleanup");
    }
    {
        Capture capture;
        capture.arm();
        const auto begin = Clock::now();
        try {
            LoadScope load;
            PhaseScope phase(Phase::history_verification);
            throw 17;
        } catch (int value) { require(value == 17, "probes preserve the original exception"); }
        capture.stop(false);
        const auto result = capture.result(begin, Clock::now());
        require(result.valid() && result.status == Status::unwound && !result.successful() &&
                result.phases[index(Phase::history_verification)].unwound_calls == 1,
                "native unwinding retains valid partial timing and failed construction");
    }
    {
        Capture capture;
        capture.arm();
        const auto begin = Clock::now();
        try {
            LoadScope load;
            struct ThrowOnCleanup { ~ThrowOnCleanup() noexcept(false) { throw 23; } } cleanup;
            load.success();
        } catch (int value) { require(value == 23, "local cleanup failure propagates after the success marker"); }
        capture.stop(false);
        const auto result = capture.result(begin, Clock::now());
        require(result.valid() && result.status == Status::unwound && !result.successful(),
                "unwinding overrides a previously placed success marker");
    }
    {
        Capture capture;
        capture.arm();
        const auto begin = Clock::now();
        {
            LoadScope load;
            try { PhaseScope phase(Phase::owner_build); throw 31; }
            catch (int value) { require(value == 31, "internally handled exception remains available to the caller"); }
            load.success();
        }
        capture.stop(true);
        const auto result = capture.result(begin, Clock::now());
        require(result.successful() && result.phases[index(Phase::owner_build)].unwound_calls == 1,
                "a recovered inner exception does not invent failure for a successful load");
    }
    {
        Capture capture;
        capture.arm();
        const auto begin = Clock::now();
        successful_scope();
        capture.stop(false);
        const auto result = capture.result(begin, Clock::now());
        require(result.valid() && result.status == Status::succeeded && !result.constructor_returned && !result.successful(),
                "post-load constructor failure is separate from load timing");
        require(capture.fully_closed(), "failed constructor with no registered handles is fully closed");
    }
    {
        Capture capture;
        capture.arm();
        const auto begin = Clock::now();
        capture.stop(false);
        const auto result = capture.result(begin, Clock::now());
        require(result.valid() && result.status == Status::missing && !result.successful(),
                "pre-load constructor failure has a missing load and no manufactured timing error");
    }
    {
        Capture capture;
        capture.arm();
        const auto begin = Clock::now();
        { LoadScope load; }
        capture.stop(true);
        require(has(capture.result(begin, Clock::now()), incomplete_exit), "RAII load requires explicit successful completion");
    }
    {
        Capture capture;
        capture.arm();
        const auto begin = Clock::now();
        { LoadScope load; load.success(); load.success(); }
        capture.stop(true);
        require(has(capture.result(begin, Clock::now()), unexpected_transition), "duplicate success marker is retained");
    }
    {
        Capture capture;
        capture.arm();
        const auto begin = Clock::now();
        { LoadScope load; capture.stop(true); load.success(); }
        require(has(capture.result(begin, Clock::now()), open_span), "stopping with an active load remains invalid after it closes");
    }
}

void capture_boundaries() {
    Handles handles;
    {
        Capture outer;
        outer.arm();
        const auto begin = Clock::now();
        register_workspace(Workspace::root_authority, handles.at(0));
        successful_scope();
        outer.stop(true);
        {
            Capture inner;
            inner.arm();
            const auto inner_begin = Clock::now();
            unregister_workspace(Workspace::root_authority, handles.at(0));
            successful_scope();
            inner.stop(true);
            require(!inner.result(inner_begin, Clock::now()).valid(), "nested capture invalidates its own timing");
            const auto snapshot = inner.workspaces(root_mask);
            require(!snapshot.valid() && empty(snapshot), "nested capture exposes no workspace pointers");
        }
        require(has(outer.result(begin, Clock::now()), nested_capture), "nested capture invalidates the outer timing");
        require(outer.fully_closed(), "inner capture cannot hide destruction of an outer tracked handle");
        const auto snapshot = outer.workspaces(root_mask);
        require(!snapshot.valid() && empty(snapshot), "outer invalid capture exposes no stale handles");
    }
    {
        std::optional<Capture> outer;
        outer.emplace();
        outer->arm();
        std::optional<LoadScope> load;
        load.emplace();
        Capture inner;
        inner.arm();
        const auto begin = Clock::now();
        outer.reset();
        load.reset();
        inner.stop(false);
        require(!inner.result(begin, Clock::now()).valid() && inner.fully_closed(),
                "out-of-order capture destruction unlinks safely before a stale scope exits");
    }
    {
        Capture fresh;
        fresh.arm();
        const auto begin = Clock::now();
        successful_scope();
        fresh.stop(true);
        require(fresh.result(begin, Clock::now()).successful(), "fresh capture works after invalid nesting and destruction");
    }
    {
        Capture capture;
        capture.arm();
        const auto begin = Clock::now();
        register_workspace(Workspace::root_authority, handles.at(0));
        successful_scope();
        capture.stop(true);
        const auto snapshot = capture.workspaces(root_mask);
        require(snapshot.valid() && snapshot.connections[0] == handles.at(0), "capture publishes its live constructor handle");
        register_workspace(Workspace::root_authority, handles.at(1));
        unregister_workspace(Workspace::root_authority, handles.at(1));
        require(capture.workspaces(root_mask).connections[0] == handles.at(0),
                "new post-capture workspace leaves the original handle visible");
        unregister_workspace(Workspace::root_authority, handles.at(0));
        require(capture.fully_closed() && capture.result(begin, Clock::now()).successful(),
                "ordinary tracked destruction does not invalidate completed timing");
    }
    {
        Capture capture;
        capture.stop(false);
        capture.arm();
        const auto begin = Clock::now();
        capture.arm();
        successful_scope();
        capture.stop(true);
        capture.stop(true);
        require(has(capture.result(begin, Clock::now()), capture_state), "capture state misuse cannot become valid after retry");
    }
    Result secondary;
    {
        Capture primary;
        primary.arm();
        const auto begin = Clock::now();
        std::thread worker([&] {
            Capture capture;
            capture.arm();
            const auto start = Clock::now();
            successful_scope();
            capture.stop(true);
            secondary = capture.result(start, Clock::now());
        });
        successful_scope();
        primary.stop(true);
        const auto end = Clock::now();
        worker.join();
        require(primary.result(begin, end).successful(), "concurrent thread capture does not invalidate this thread");
    }
    require(secondary.successful(), "secondary thread records an independent successful load");
}

void allocation_free() {
    { Capture warm; }
    Handles handles;
    Result result;
    WorkspaceSnapshot snapshot;
    bool closed = false;
    allocation_fault::attempts = 0;
    allocation_fault::deny = true;
    {
        Capture capture;
        capture.arm();
        const auto begin = Clock::now();
        {
            LoadScope load;
            { PhaseScope primary(Phase::primary_checks); }
            { PhaseScope owner(Phase::owner_build); PhaseScope selected(Phase::selected_state); }
            register_workspace(Workspace::root_authority, handles.at(0));
            register_workspace(Workspace::metadata, handles.at(1));
            register_workspace(Workspace::owner, handles.at(2));
            load.success();
        }
        capture.stop(true);
        const auto end = Clock::now();
        snapshot = capture.workspaces(all_workspace_mask);
        unregister_workspace(Workspace::root_authority, handles.at(0));
        unregister_workspace(Workspace::metadata, handles.at(1));
        unregister_workspace(Workspace::owner, handles.at(2));
        closed = capture.fully_closed();
        result = capture.result(begin, end);
    }
    allocation_fault::deny = false;
    require(allocation_fault::attempts == 0 && result.successful() && snapshot.valid() && closed,
            "capture, probes, registry, results and teardown make no C++ allocation request");
}
}

int main() {
    try {
        expected_intervals();
        clock_rejections();
        state_rejections();
        failure_status();
        workspace_lifetimes();
        native_lifetimes();
        capture_boundaries();
        allocation_free();
        std::cout << "startup timing checks: " << checks << '\n';
        return 0;
    } catch (const std::exception& error) {
        allocation_fault::deny = false;
        std::cerr << error.what() << '\n';
        return 1;
    }
}
