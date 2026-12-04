// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <ratio>
#include <type_traits>

/** Benchmark-only observation. Probes never affect collector error handling. */
namespace private_index_timing {
using Clock = std::chrono::steady_clock;
using Tick = std::int64_t;
using Duration = std::uint64_t;
static_assert(Clock::is_steady && noexcept(Clock::now()));
static_assert(std::is_integral_v<Clock::rep> && std::is_signed_v<Clock::rep> &&
              std::numeric_limits<Clock::rep>::digits <= std::numeric_limits<Tick>::digits);
inline constexpr auto clock_period_num = Clock::period::num;
inline constexpr auto clock_period_den = Clock::period::den;

/** Floor a nonnegative rational conversion; leave output intact on overflow. */
template<class Ratio>
constexpr bool scale_ticks(Duration ticks, Duration& result) noexcept {
    static_assert(Ratio::num > 0 && Ratio::den > 0);
    constexpr auto numerator = static_cast<Duration>(Ratio::num);
    constexpr auto denominator = static_cast<Duration>(Ratio::den);
    constexpr auto maximum = std::numeric_limits<Duration>::max();
    const auto whole = ticks / denominator;
    if (whole > maximum / numerator) return false;
    Duration fractional = 0;
    if constexpr (numerator != 1 && denominator != 1) {
        const auto addend = ticks % denominator;
        Duration remainder = 0;
        // Divide the fractional product as its numerator bits arrive. Keeping
        // the remainder below denominator avoids a wide intermediate product.
        for (unsigned bit = std::numeric_limits<Duration>::digits; bit != 0; --bit) {
            if (fractional > maximum / 2) return false;
            fractional += fractional;
            if (remainder >= denominator - remainder) {
                remainder -= denominator - remainder;
                if (fractional == maximum) return false;
                ++fractional;
            } else remainder += remainder;
            if ((numerator & (Duration{1} << (bit - 1))) != 0) {
                if (remainder >= denominator - addend) {
                    remainder -= denominator - addend;
                    if (fractional == maximum) return false;
                    ++fractional;
                } else remainder += addend;
            }
        }
    }
    const auto integral = whole * numerator;
    if (fractional > maximum - integral) return false;
    result = integral + fractional;
    return true;
}

constexpr bool ticks_to_nanoseconds(Duration ticks, Duration& result) noexcept {
    return scale_ticks<std::ratio_divide<Clock::period, std::nano>>(ticks, result);
}

enum class Index : unsigned { owner, metadata };
enum class Phase : unsigned { setup, mark, sweep, rewalk, finalization };
enum class Status : unsigned { missing, running, succeeded, unwound, incomplete };
inline constexpr unsigned owner_mask = 1, metadata_mask = 2, both_mask = 3;

enum Error : std::uint32_t {
    nested_capture = 1U << 0,
    invalid_clock = 1U << 1,
    backward_clock = 1U << 2,
    unexpected_transition = 1U << 3,
    overlapping_span = 1U << 4,
    duplicate_span = 1U << 5,
    incomplete_exit = 1U << 6,
    open_span = 1U << 7,
    outside_envelope = 1U << 8,
    arithmetic_overflow = 1U << 9,
    collector_order = 1U << 10,
    invalid_index = 1U << 11,
    inactive_capture = 1U << 12
};

/** Explicit stamps also let tests exercise clock failures without callbacks. */
struct Stamp { Tick tick = 0; bool valid = true; };
inline Stamp stamp(Clock::time_point point) noexcept {
    return {static_cast<Tick>(point.time_since_epoch().count()), true};
}
inline Stamp now() noexcept { return stamp(Clock::now()); }

struct Span {
    // Entry, mark, sweep, rewalk, finalization, exit. On unwind, only the
    // reached prefix and exit are populated; boundary_count includes both.
    std::array<Tick, 6> boundaries{};
    std::array<Duration, 5> phase_ticks{};
    Duration total_ticks = 0;
    std::size_t boundary_count = 0;
    Status status = Status::missing;
};
struct Result {
    std::array<Span, 2> spans{};
    Tick call_begin = 0, call_end = 0;
    Duration call_ticks = 0, collector_ticks = 0, outside_ticks = 0;
    std::uint32_t errors = 0;

    constexpr bool valid() const noexcept { return errors == 0; }
    constexpr bool successful(unsigned expected_mask = both_mask) const noexcept {
        if (!valid() || expected_mask == 0 || (expected_mask & ~both_mask) != 0) return false;
        for (std::size_t index = 0; index < spans.size(); ++index) {
            const bool expected = (expected_mask & (1U << index)) != 0;
            if (expected) {
                if (spans[index].status != Status::succeeded || spans[index].boundary_count != 6) return false;
            } else if (spans[index].status != Status::missing) return false;
        }
        return true;
    }
};

/** Fixed recording state, with the same state machine used by synthetic tests. */
class Recorder {
public:
    constexpr void invalidate(Error error) noexcept { errors_ |= error; }

    constexpr bool enter(Index index, Stamp time) noexcept {
        const auto position = static_cast<unsigned>(index);
        if (position >= records_.size()) { invalidate(invalid_index); return false; }
        if (active_ != -1) { invalidate(overlapping_span); return false; }
        auto& record = records_[position];
        if (record.status != Status::missing) { invalidate(duplicate_span); return false; }
        if (position == 0 && records_[1].status != Status::missing) invalidate(collector_order);
        observe(time);
        record.boundaries[0] = time.tick;
        record.status = Status::running;
        active_ = static_cast<int>(position);
        return true;
    }

    constexpr void next(Index index, Phase phase, Stamp time) noexcept {
        if (!is_active(index)) return;
        auto& record = records_[static_cast<unsigned>(index)];
        const auto boundary = static_cast<unsigned>(phase);
        if (boundary == 0 || boundary > 4 || boundary != record.transitions + 1) {
            invalidate(unexpected_transition);
            return;
        }
        observe(time);
        record.boundaries[boundary] = time.tick;
        ++record.transitions;
    }

    constexpr void leave(Index index, Stamp time, bool succeeded, bool unwinding) noexcept {
        if (!is_active(index)) return;
        auto& record = records_[static_cast<unsigned>(index)];
        observe(time);
        record.boundaries[5] = time.tick;
        record.closed = true;
        record.status = unwinding ? Status::unwound : succeeded ? Status::succeeded : Status::incomplete;
        if ((!unwinding && !succeeded) || (succeeded && record.transitions != 4)) invalidate(incomplete_exit);
        active_ = -1;
    }

    constexpr Result result(Stamp begin, Stamp end) const noexcept {
        Result value;
        value.errors = errors_;
        value.call_begin = begin.tick;
        value.call_end = end.tick;
        if (!begin.valid || !end.valid) value.errors |= invalid_clock;
        value.call_ticks = elapsed(begin.tick, end.tick, value.errors);
        for (std::size_t position = 0; position < records_.size(); ++position) {
            const auto& record = records_[position];
            auto& span = value.spans[position];
            span.status = record.status;
            span.boundaries = record.boundaries;
            if (record.status == Status::missing) continue;
            span.boundary_count = 1 + record.transitions + (record.closed ? 1U : 0U);
            if (!record.closed) { value.errors |= open_span; continue; }
            for (unsigned boundary = 1; boundary <= record.transitions; ++boundary)
                span.phase_ticks[boundary - 1] = elapsed(record.boundaries[boundary - 1],
                                                       record.boundaries[boundary], value.errors);
            // An unwound phase includes the cleanup until scope exit. It is
            // never eligible for successful benchmark output.
            span.phase_ticks[record.transitions] = elapsed(record.boundaries[record.transitions],
                                                          record.boundaries[5], value.errors);
            span.total_ticks = elapsed(record.boundaries[0], record.boundaries[5], value.errors);
            Duration phase_sum = 0;
            for (const auto ticks : span.phase_ticks) add(phase_sum, ticks, value.errors);
            if (phase_sum != span.total_ticks) value.errors |= arithmetic_overflow;
            if (record.boundaries[0] < begin.tick || record.boundaries[5] > end.tick)
                value.errors |= outside_envelope;
            add(value.collector_ticks, span.total_ticks, value.errors);
        }
        if (records_[0].closed && records_[1].closed &&
            records_[0].boundaries[5] > records_[1].boundaries[0]) value.errors |= collector_order;
        if (value.collector_ticks > value.call_ticks) value.errors |= outside_envelope;
        else value.outside_ticks = value.call_ticks - value.collector_ticks;
        return value;
    }

private:
    struct Record {
        std::array<Tick, 6> boundaries{};
        unsigned transitions = 0;
        Status status = Status::missing;
        bool closed = false;
    };
    std::array<Record, 2> records_{};
    std::uint32_t errors_ = 0;
    Tick last_ = 0;
    int active_ = -1;
    bool observed_ = false;

    constexpr bool is_active(Index index) noexcept {
        const auto position = static_cast<unsigned>(index);
        if (position >= records_.size()) { invalidate(invalid_index); return false; }
        if (active_ != static_cast<int>(position)) { invalidate(unexpected_transition); return false; }
        return true;
    }
    constexpr void observe(Stamp time) noexcept {
        if (!time.valid) invalidate(invalid_clock);
        if (observed_ && time.tick < last_) invalidate(backward_clock);
        last_ = time.tick;
        observed_ = true;
    }
    static constexpr Duration elapsed(Tick begin, Tick end, std::uint32_t& errors) noexcept {
        if (end < begin) { errors |= backward_clock; return 0; }
        // Unsigned subtraction also handles an interval crossing signed zero
        // without overflowing the native signed clock representation.
        return static_cast<Duration>(end) - static_cast<Duration>(begin);
    }
    static constexpr void add(Duration& total, Duration amount, std::uint32_t& errors) noexcept {
        if (amount > std::numeric_limits<Duration>::max() - total) { errors |= arithmetic_overflow; return; }
        total += amount;
    }
};

namespace detail { inline thread_local Recorder* current = nullptr; }

/** Install before the enclosing timer. Scopes and captures must nest normally. */
class Capture {
public:
    Capture() noexcept : previous_(detail::current) {
        if (previous_) { previous_->invalidate(nested_capture); recorder_.invalidate(nested_capture); }
        detail::current = &recorder_;
        // Warm the clock, TLS access and unwind-status path outside the sample.
        (void)now();
        (void)std::uncaught_exceptions();
    }
    ~Capture() noexcept {
        if (detail::current == &recorder_) detail::current = previous_;
        else if (detail::current) detail::current->invalidate(nested_capture);
    }
    Capture(const Capture&) = delete;
    Capture& operator=(const Capture&) = delete;
    Result result(Clock::time_point begin, Clock::time_point end) const noexcept {
        auto value = recorder_.result(stamp(begin), stamp(end));
        if (detail::current != &recorder_) value.errors |= inactive_capture;
        return value;
    }

private:
    Recorder recorder_;
    Recorder* previous_;
};

/** Declare first so exit is observed after every original collector local. */
class CollectorScope {
public:
    explicit CollectorScope(Index index) noexcept : recorder_(detail::current), index_(index) {
        if (recorder_) {
            exceptions_ = std::uncaught_exceptions();
            entered_ = recorder_->enter(index_, now());
        }
    }
    ~CollectorScope() noexcept {
        if (entered_) recorder_->leave(index_, now(), succeeded_, std::uncaught_exceptions() > exceptions_);
    }
    CollectorScope(const CollectorScope&) = delete;
    CollectorScope& operator=(const CollectorScope&) = delete;
    void next(Phase phase) noexcept {
        if (!entered_) return;
        if (succeeded_) recorder_->invalidate(unexpected_transition);
        recorder_->next(index_, phase, now());
    }
    void success() noexcept {
        if (!entered_) return;
        if (succeeded_) recorder_->invalidate(unexpected_transition);
        succeeded_ = true;
    }

private:
    Recorder* recorder_ = nullptr;
    Index index_;
    int exceptions_ = 0;
    bool entered_ = false, succeeded_ = false;
};
}
