// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once

#include "checked_clock.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <string_view>

struct sqlite3;

/** Benchmark-only probes. Recording failures never change a Node operation. */
namespace startup_timing {
using checked_clock::Clock;
using checked_clock::Tick;
using checked_clock::Duration;
using checked_clock::Stamp;
using checked_clock::stamp;
using checked_clock::now;
using checked_clock::clock_period_num;
using checked_clock::clock_period_den;
using checked_clock::scale_ticks;
using checked_clock::ticks_to_nanoseconds;

enum class Phase : unsigned {
    primary_checks, history_verification, root_authority_build, metadata_records,
    metadata_active, selected_state, owner_build, load_other
};
inline constexpr std::size_t phase_count = 8;
inline constexpr std::size_t stack_capacity = 16;
enum class Workspace : unsigned { root_authority, metadata, owner };
inline constexpr unsigned root_mask = 1, metadata_mask = 2, owner_mask = 4;
inline constexpr unsigned all_workspace_mask = root_mask | metadata_mask | owner_mask;
enum class Status : unsigned { missing, running, succeeded, unwound, incomplete };
enum Error : std::uint32_t {
    nested_capture = 1U << 0, invalid_clock = 1U << 1, backward_clock = 1U << 2,
    unexpected_transition = 1U << 3, stack_overflow = 1U << 4, duplicate_load = 1U << 5,
    incomplete_exit = 1U << 6, open_span = 1U << 7, outside_envelope = 1U << 8,
    arithmetic_overflow = 1U << 9, invalid_phase = 1U << 10, inactive_capture = 1U << 11,
    invalid_workspace = 1U << 12, duplicate_workspace = 1U << 13, missing_workspace = 1U << 14,
    workspace_lifetime = 1U << 15, capture_state = 1U << 16
};

constexpr std::string_view phase_name(Phase phase) noexcept {
    constexpr std::array names{"primary_checks", "history_verification", "root_authority_build",
        "metadata_records", "metadata_active", "selected_state", "owner_build", "load_other"};
    const auto position = static_cast<unsigned>(phase);
    return position < names.size() ? names[position] : "unknown";
}
constexpr std::string_view status_name(Status status) noexcept {
    constexpr std::array names{"missing", "running", "succeeded", "unwound", "incomplete"};
    const auto position = static_cast<unsigned>(status);
    return position < names.size() ? names[position] : "unknown";
}

struct PhaseResult {
    Duration exclusive_ticks = 0, inclusive_ticks = 0;
    std::uint64_t calls = 0, unwound_calls = 0;
};
struct Result {
    std::array<PhaseResult, phase_count> phases{};
    Tick call_begin = 0, call_end = 0, load_begin = 0, load_end = 0;
    Duration call_ticks = 0, load_ticks = 0, phase_ticks = 0, outside_load_ticks = 0;
    Status status = Status::missing;
    std::uint32_t errors = 0;
    std::size_t maximum_depth = 0;
    std::uint64_t event_count = 0;
    bool constructor_returned = false;
    constexpr bool valid() const noexcept { return errors == 0; }
    constexpr bool successful() const noexcept {
        return valid() && constructor_returned && status == Status::succeeded;
    }
};

struct ScopeToken {
    std::uint64_t serial = 0;
    std::size_t depth = 0;
    bool entered = false;
};

/** Every event charges the previous top phase before changing the fixed stack. */
class Recorder {
public:
    constexpr void invalidate(Error error) noexcept { errors_ |= error; }
    constexpr std::uint32_t errors() const noexcept { return errors_; }
    constexpr bool recording() const noexcept { return status_ == Status::running; }
    constexpr Status status() const noexcept { return status_; }

    constexpr bool enter_load(Stamp time) noexcept {
        if (status_ != Status::missing) { invalidate(duplicate_load); return false; }
        status_ = Status::running;
        load_begin_ = last_ = time.tick;
        if (!time.valid) invalidate(invalid_clock);
        depth_ = maximum_depth_ = 1;
        frames_[0] = {Phase::load_other, time.tick, 0};
        phases_[position(Phase::load_other)].calls = 1;
        increment(events_);
        return true;
    }
    constexpr ScopeToken enter(Phase phase, Stamp time) noexcept {
        if (!recording()) { invalidate(unexpected_transition); return {}; }
        if (position(phase) >= phase_count) { invalidate(invalid_phase); return {}; }
        if (depth_ == stack_capacity) { invalidate(stack_overflow); return {}; }
        if (!charge(time)) return {};
        if (serial_ == std::numeric_limits<std::uint64_t>::max()) {
            invalidate(arithmetic_overflow);
            return {};
        }
        ++serial_;
        frames_[depth_++] = {phase, time.tick, serial_};
        if (depth_ > maximum_depth_) maximum_depth_ = depth_;
        increment(phases_[position(phase)].calls);
        return {serial_, depth_, true};
    }
    constexpr void leave(ScopeToken token, Stamp time, bool unwinding = false) noexcept {
        if (!token.entered || !recording() || depth_ <= 1 || token.depth != depth_ ||
            frames_[depth_ - 1].serial != token.serial) {
            invalidate(unexpected_transition);
            return;
        }
        const auto frame = frames_[depth_ - 1];
        const bool charged = charge(time);
        if (charged) inclusive(frame, time.tick);
        if (unwinding) increment(phases_[position(frame.phase)].unwound_calls);
        --depth_;
    }
    constexpr void leave_load(Stamp time, bool succeeded, bool unwinding) noexcept {
        if (!recording()) { invalidate(unexpected_transition); return; }
        if (depth_ != 1) invalidate(open_span);
        const bool charged = charge(time);
        if (charged) inclusive(frames_[0], time.tick);
        if (unwinding) increment(phases_[position(Phase::load_other)].unwound_calls);
        load_end_ = time.tick;
        depth_ = 0;
        status_ = unwinding ? Status::unwound : succeeded ? Status::succeeded : Status::incomplete;
        if (!succeeded && !unwinding) invalidate(incomplete_exit);
    }
    constexpr Result result(Stamp begin, Stamp end, bool constructor_returned) const noexcept {
        Result value;
        value.phases = phases_;
        value.call_begin = begin.tick;
        value.call_end = end.tick;
        value.load_begin = load_begin_;
        value.load_end = load_end_;
        value.status = status_;
        value.errors = errors_;
        value.maximum_depth = maximum_depth_;
        value.event_count = events_;
        value.constructor_returned = constructor_returned;
        if (!begin.valid || !end.valid) value.errors |= invalid_clock;
        if (!checked_clock::elapsed(begin.tick, end.tick, value.call_ticks)) value.errors |= backward_clock;
        if (status_ == Status::running) value.errors |= open_span;
        if (status_ != Status::missing && status_ != Status::running) {
            if (!checked_clock::elapsed(load_begin_, load_end_, value.load_ticks)) value.errors |= backward_clock;
            for (const auto& phase : phases_)
                if (!checked_clock::add(value.phase_ticks, phase.exclusive_ticks)) value.errors |= arithmetic_overflow;
            if (value.phase_ticks != value.load_ticks) value.errors |= arithmetic_overflow;
            if (load_begin_ < begin.tick || load_end_ > end.tick || value.load_ticks > value.call_ticks)
                value.errors |= outside_envelope;
            else value.outside_load_ticks = value.call_ticks - value.load_ticks;
        }
        return value;
    }

private:
    struct Frame { Phase phase = Phase::load_other; Tick begin = 0; std::uint64_t serial = 0; };
    std::array<Frame, stack_capacity> frames_{};
    std::array<PhaseResult, phase_count> phases_{};
    std::size_t depth_ = 0, maximum_depth_ = 0;
    std::uint64_t serial_ = 0, events_ = 0;
    Tick load_begin_ = 0, load_end_ = 0, last_ = 0;
    Status status_ = Status::missing;
    std::uint32_t errors_ = 0;
    static constexpr std::size_t position(Phase phase) noexcept { return static_cast<std::size_t>(phase); }
    constexpr void increment(std::uint64_t& value) noexcept {
        if (value == std::numeric_limits<std::uint64_t>::max()) invalidate(arithmetic_overflow);
        else ++value;
    }
    constexpr bool charge(Stamp time) noexcept {
        increment(events_);
        if (!time.valid) { invalidate(invalid_clock); return false; }
        Duration delta = 0;
        if (!checked_clock::elapsed(last_, time.tick, delta)) { invalidate(backward_clock); return false; }
        if (depth_ == 0) { invalidate(unexpected_transition); return false; }
        if (!checked_clock::add(phases_[position(frames_[depth_ - 1].phase)].exclusive_ticks, delta))
            invalidate(arithmetic_overflow);
        last_ = time.tick;
        return true;
    }
    constexpr void inclusive(const Frame& frame, Tick end) noexcept {
        Duration delta = 0;
        if (!checked_clock::elapsed(frame.begin, end, delta)) invalidate(backward_clock);
        else if (!checked_clock::add(phases_[position(frame.phase)].inclusive_ticks, delta))
            invalidate(arithmetic_overflow);
    }
};

struct WorkspaceSnapshot {
    std::array<sqlite3*, 3> connections{};
    unsigned mask = 0;
    std::uint32_t errors = 0;
    constexpr bool valid() const noexcept { return errors == 0; }
};

/** Three startup identities only. These pointers are never dereferenced by a probe. */
class WorkspaceRegistry {
public:
    void arm() noexcept {
        if (state_ != State::idle) { errors_ |= capture_state; return; }
        state_ = State::accepting;
    }
    void stop() noexcept {
        if (state_ != State::accepting) { errors_ |= capture_state; return; }
        state_ = State::frozen;
    }
    void add(Workspace role, sqlite3* database) noexcept {
        if (state_ != State::accepting) return;
        const auto index = static_cast<unsigned>(role);
        if (index >= slots_.size() || !database) { errors_ |= invalid_workspace; return; }
        if (slots_[index].seen) { errors_ |= duplicate_workspace; return; }
        for (const auto& slot : slots_)
            if (slot.live && slot.database == database) { errors_ |= duplicate_workspace; return; }
        slots_[index] = {database, true, true};
    }
    void remove(Workspace role, sqlite3* database) noexcept {
        if (state_ == State::idle) return;
        for (unsigned index = 0; index < slots_.size(); ++index) {
            auto& slot = slots_[index];
            if (!slot.live || slot.database != database) continue;
            if (static_cast<unsigned>(role) != index) errors_ |= workspace_lifetime;
            slot.live = false;
            slot.database = nullptr;
            return;
        }
        // New post-constructor workspaces are deliberately outside this registry.
        if (state_ == State::accepting) errors_ |= workspace_lifetime;
    }
    WorkspaceSnapshot snapshot(unsigned expected_mask) noexcept {
        WorkspaceSnapshot result;
        unsigned seen = 0;
        for (unsigned index = 0; index < slots_.size(); ++index) {
            if (slots_[index].seen) seen |= 1U << index;
            if (slots_[index].live) {
                result.mask |= 1U << index;
                result.connections[index] = slots_[index].database;
            }
        }
        if (state_ != State::frozen) errors_ |= capture_state;
        if (expected_mask == 0 || (expected_mask & ~all_workspace_mask) != 0) errors_ |= invalid_workspace;
        else if (seen != expected_mask || result.mask != expected_mask) errors_ |= missing_workspace;
        result.errors = errors_;
        if (result.errors != 0) result.connections = {};
        return result;
    }
    bool fully_closed() const noexcept {
        for (const auto& slot : slots_) if (slot.live) return false;
        return true;
    }
    std::uint32_t errors() const noexcept { return errors_; }
private:
    enum class State { idle, accepting, frozen };
    struct Slot { sqlite3* database = nullptr; bool seen = false, live = false; };
    std::array<Slot, 3> slots_{};
    State state_ = State::idle;
    std::uint32_t errors_ = 0;
};

class Capture;
namespace detail { inline thread_local Capture* current = nullptr; }

/** Install before the Node and retain until its tracked workspaces are destroyed. */
class Capture {
public:
    Capture() noexcept : previous_(detail::current) {
        if (previous_) {
            previous_->recorder_.invalidate(nested_capture);
            recorder_.invalidate(nested_capture);
        }
        detail::current = this;
        (void)now();
        (void)std::uncaught_exceptions();
    }
    ~Capture() noexcept {
        auto** link = &detail::current;
        while (*link && *link != this) {
            (*link)->recorder_.invalidate(inactive_capture);
            link = &(*link)->previous_;
        }
        if (*link == this) *link = previous_;
        else if (detail::current) detail::current->recorder_.invalidate(inactive_capture);
    }
    Capture(const Capture&) = delete;
    Capture& operator=(const Capture&) = delete;
    void arm() noexcept {
        if (state_ != State::idle || detail::current != this) {
            recorder_.invalidate(capture_state);
            return;
        }
        state_ = State::armed;
        registry_.arm();
    }
    void stop(bool constructor_returned) noexcept {
        if (state_ != State::armed) { recorder_.invalidate(capture_state); return; }
        if (detail::current != this) recorder_.invalidate(inactive_capture);
        if (recorder_.recording()) recorder_.invalidate(open_span);
        constructor_returned_ = constructor_returned;
        state_ = State::stopped;
        registry_.stop();
    }
    Result result(Clock::time_point begin, Clock::time_point end) const noexcept {
        return result(stamp(begin), stamp(end));
    }
    Result result(Stamp begin, Stamp end) const noexcept {
        auto value = recorder_.result(begin, end, constructor_returned_);
        value.errors |= registry_.errors();
        if (detail::current != this) value.errors |= inactive_capture;
        if (state_ != State::stopped) value.errors |= capture_state;
        return value;
    }
    WorkspaceSnapshot workspaces(unsigned expected_mask) noexcept {
        auto value = registry_.snapshot(expected_mask);
        value.errors |= recorder_.errors();
        if (detail::current != this) value.errors |= inactive_capture;
        if (state_ != State::stopped || !constructor_returned_ || recorder_.status() != Status::succeeded)
            value.errors |= capture_state;
        if (value.errors != 0) value.connections = {};
        return value;
    }
    bool fully_closed() const noexcept { return registry_.fully_closed(); }
    std::uint32_t errors() const noexcept { return recorder_.errors() | registry_.errors(); }

private:
    friend class LoadScope;
    friend class PhaseScope;
    friend void register_workspace(Workspace, sqlite3*) noexcept;
    friend void unregister_workspace(Workspace, sqlite3*) noexcept;
    enum class State { idle, armed, stopped };
    Recorder recorder_;
    WorkspaceRegistry registry_;
    Capture* previous_ = nullptr;
    State state_ = State::idle;
    bool constructor_returned_ = false;

    static Capture* live(Capture* wanted) noexcept {
        for (auto* capture = detail::current; capture; capture = capture->previous_)
            if (capture == wanted) return capture;
        if (detail::current) detail::current->recorder_.invalidate(inactive_capture);
        return nullptr;
    }
};

/** Register only after successful Impl construction; unregister before it closes. */
inline void register_workspace(Workspace role, sqlite3* database) noexcept {
    if (detail::current) detail::current->registry_.add(role, database);
}
inline void unregister_workspace(Workspace role, sqlite3* database) noexcept {
    // A nested invalid capture must not hide destruction from an outer registry.
    for (auto* capture = detail::current; capture; capture = capture->previous_)
        capture->registry_.remove(role, database);
}

/** Declare first in load(), then mark success only after its original work finishes. */
class LoadScope {
public:
    LoadScope() noexcept : capture_(detail::current) {
        if (capture_ && capture_->state_ == Capture::State::armed) {
            exceptions_ = std::uncaught_exceptions();
            entered_ = capture_->recorder_.enter_load(now());
        }
    }
    ~LoadScope() noexcept {
        if (entered_)
            if (auto* capture = Capture::live(capture_))
                capture->recorder_.leave_load(now(), succeeded_, std::uncaught_exceptions() > exceptions_);
    }
    LoadScope(const LoadScope&) = delete;
    LoadScope& operator=(const LoadScope&) = delete;
    void success() noexcept {
        if (!entered_) return;
        if (auto* capture = Capture::live(capture_)) {
            if (succeeded_) capture->recorder_.invalidate(unexpected_transition);
            succeeded_ = true;
        }
    }
private:
    Capture* capture_ = nullptr;
    int exceptions_ = 0;
    bool entered_ = false, succeeded_ = false;
};

/** Nested spans charge only the current top phase; normal scope exit needs no marker. */
class PhaseScope {
public:
    explicit PhaseScope(Phase phase) noexcept : capture_(detail::current) {
        if (capture_ && capture_->state_ == Capture::State::armed && capture_->recorder_.recording()) {
            exceptions_ = std::uncaught_exceptions();
            token_ = capture_->recorder_.enter(phase, now());
        }
    }
    ~PhaseScope() noexcept {
        if (token_.entered)
            if (auto* capture = Capture::live(capture_))
                capture->recorder_.leave(token_, now(), std::uncaught_exceptions() > exceptions_);
    }
    PhaseScope(const PhaseScope&) = delete;
    PhaseScope& operator=(const PhaseScope&) = delete;
private:
    Capture* capture_ = nullptr;
    ScopeToken token_;
    int exceptions_ = 0;
};
} // namespace startup_timing
