// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iostream>

namespace live_allocations {
// Count requested C++ bytes that are simultaneously live within one acceptance
// call. Fixture/oracle allocations, SQLite's malloc cache and stack use are
// deliberately outside this measurement; this is not a process RSS estimate.
struct Header { void* base; std::size_t size; std::uint64_t generation; };
inline thread_local std::uint64_t generation = 0;
inline thread_local bool enabled = false;
inline thread_local std::size_t live = 0, peak = 0, calls = 0;

void* allocate(std::size_t size, std::size_t alignment = alignof(std::max_align_t)) {
    alignment = std::max(alignment, alignof(Header));
    const auto payload = std::max<std::size_t>(size, 1);
    if (payload > std::numeric_limits<std::size_t>::max() - sizeof(Header) - alignment)
        throw std::bad_alloc();
    auto* base = std::malloc(payload + sizeof(Header) + alignment);
    if (!base) throw std::bad_alloc();
    const auto start = reinterpret_cast<std::uintptr_t>(base) + sizeof(Header);
    const auto aligned = (start + alignment - 1) & ~(static_cast<std::uintptr_t>(alignment) - 1);
    auto* header = reinterpret_cast<Header*>(aligned) - 1;
    *header = {base, size, enabled ? generation : 0};
    if (enabled) {
        if (size > std::numeric_limits<std::size_t>::max() - live) std::abort();
        live += size;
        peak = std::max(peak, live);
        ++calls;
    }
    return reinterpret_cast<void*>(aligned);
}
void release(void* pointer) noexcept {
    if (!pointer) return;
    const auto* header = static_cast<Header*>(pointer) - 1;
    if (header->generation != 0 && header->generation == generation) {
        if (header->size > live) std::abort();
        live -= header->size;
    }
    std::free(header->base);
}
struct Sample { std::size_t peak, calls; };
class Scope {
public:
    Scope() {
        if (enabled || generation == std::numeric_limits<std::uint64_t>::max()) std::abort();
        ++generation;
        live = peak = calls = 0;
        enabled = true;
    }
    ~Scope() { enabled = false; }
    Sample result() const noexcept { return {peak, calls}; }
};
}

void* operator new(std::size_t size) { return live_allocations::allocate(size); }
void* operator new[](std::size_t size) { return live_allocations::allocate(size); }
void* operator new(std::size_t size, std::align_val_t alignment) {
    return live_allocations::allocate(size, static_cast<std::size_t>(alignment));
}
void* operator new[](std::size_t size, std::align_val_t alignment) {
    return live_allocations::allocate(size, static_cast<std::size_t>(alignment));
}
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try { return live_allocations::allocate(size); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    try { return live_allocations::allocate(size); } catch (...) { return nullptr; }
}
void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try { return live_allocations::allocate(size, static_cast<std::size_t>(alignment)); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try { return live_allocations::allocate(size, static_cast<std::size_t>(alignment)); } catch (...) { return nullptr; }
}
void operator delete(void* value) noexcept { live_allocations::release(value); }
void operator delete[](void* value) noexcept { live_allocations::release(value); }
void operator delete(void* value, std::size_t) noexcept { live_allocations::release(value); }
void operator delete[](void* value, std::size_t) noexcept { live_allocations::release(value); }
void operator delete(void* value, std::align_val_t) noexcept { live_allocations::release(value); }
void operator delete[](void* value, std::align_val_t) noexcept { live_allocations::release(value); }
void operator delete(void* value, std::size_t, std::align_val_t) noexcept { live_allocations::release(value); }
void operator delete[](void* value, std::size_t, std::align_val_t) noexcept { live_allocations::release(value); }
void operator delete(void* value, const std::nothrow_t&) noexcept { live_allocations::release(value); }
void operator delete[](void* value, const std::nothrow_t&) noexcept { live_allocations::release(value); }
void operator delete(void* value, std::align_val_t, const std::nothrow_t&) noexcept { live_allocations::release(value); }
void operator delete[](void* value, std::align_val_t, const std::nothrow_t&) noexcept { live_allocations::release(value); }

namespace {
using namespace branch_test;

/** Retain canonical signed inputs so a comparison can replay identical witnesses
 * and block identifiers. Fixed test keys alone do not pin randomized signatures.
 */
class FixtureStream {
public:
    enum class Mode { generate, record, replay };
    FixtureStream(Mode mode, const std::filesystem::path& file, std::size_t depth, std::size_t outputs)
        : expected_(2 * depth + 4) {
        Bytes header{'C', 'U', 'P', 'R', 'O', 'R', 'G', '1'};
        append_integer(header, depth, 8);
        append_integer(header, outputs, 4);
        commitment_ = tagged_hash("CupidCoin/reorg-fixture/start/v1", header);
        if (mode == Mode::record) {
            if (std::filesystem::exists(file)) throw Error("refusing to replace a recorded reorganization fixture");
            output_.open(file, std::ios::binary);
            write(header);
        } else if (mode == Mode::replay) {
            input_.open(file, std::ios::binary);
            Bytes actual(header.size());
            read(actual);
            require(actual == header, "recorded fixture binds its version, depth and output count");
        }
    }
    template<class Generate> Block next(Generate generate) {
        Block block;
        Bytes body;
        if (input_.is_open()) {
            std::array<Byte, 4> frame{};
            read(frame);
            std::uint32_t length = 0;
            for (unsigned i = 0; i < frame.size(); ++i) length |= static_cast<std::uint32_t>(frame[i]) << (8 * i);
            require(length != 0 && length <= MAX_BLOCK_BYTES, "recorded block stays within the consensus byte limit");
            body.resize(length);
            read(body);
            block = decode_block(body);
            require(encode_block(block) == body, "recorded block has canonical bytes");
        } else {
            block = generate();
            body = encode_block(block);
        }
        const auto body_hash = block_body_checksum(body);
        commitment_ = tagged_hash_parts("CupidCoin/reorg-fixture/record/v1", {commitment_, body_hash});
        if (output_.is_open()) {
            Bytes frame;
            append_integer(frame, body.size(), 4);
            write(frame);
            write(body);
        }
        ++count_;
        return block;
    }
    void finish() {
        require(count_ == expected_, "fixture contains the complete ordered branch sequence");
        if (input_.is_open())
            require(input_.peek() == std::char_traits<char>::eof() && !input_.bad(), "fixture has no trailing block data");
        if (output_.is_open()) {
            output_.flush();
            if (!output_) throw Error("cannot flush recorded reorganization fixture");
            output_.close();
            if (!output_) throw Error("cannot close recorded reorganization fixture");
        }
    }
    const Hash& commitment() const noexcept { return commitment_; }
private:
    void read(std::span<Byte> bytes) {
        input_.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!input_) throw Error("cannot read complete recorded reorganization fixture");
    }
    void write(std::span<const Byte> bytes) {
        output_.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!output_) throw Error("cannot write recorded reorganization fixture");
    }
    std::ifstream input_;
    std::ofstream output_;
    std::size_t expected_, count_ = 0;
    Hash commitment_{};
};

class SignedBranch {
public:
    SignedBranch(const Block& funding, const KeyPair& key, std::size_t outputs, Amount fee, std::uint64_t salt)
        : header_(funding.header), previous_(point(funding.transactions.front())),
          coin_(coin(funding.transactions.front(), funding.header.height)), key_(key),
          outputs_(outputs), fee_(fee), salt_(salt) {}
    Block next() {
        std::vector<TxOutput> outputs(outputs_, TxOutput{1, ML_DSA_65, key_.owner()});
        outputs.front().amount = coin_.output.amount - fee_ - static_cast<Amount>(outputs_ - 1);
        auto payment = spend(previous_, coin_, key_, std::move(outputs));
        auto block = candidate(header_, key_.owner(), salt_ + header_.height, {payment}, fee_);
        header_ = block.header;
        previous_ = point(payment);
        coin_ = coin(payment, header_.height);
        return block;
    }
private:
    BlockHeader header_;
    OutPoint previous_;
    Coin coin_;
    const KeyPair& key_;
    std::size_t outputs_;
    Amount fee_;
    std::uint64_t salt_;
};

void exact_state(const Node& node, const Chain& reference) {
    require(node.chain().tip() == reference.tip() && node.chain().work() == reference.work(),
            "bounded preparation selects the independently validated branch");
    const auto& expected = reference.ledger();
    auto next_coin = expected.coins.begin();
    auto next_history = expected.transaction_ids.begin();
    const auto counts = node.visit_selected_state([&](const OutPoint& point, const Coin& coin) {
        require(next_coin != expected.coins.end() && next_coin->first == point && next_coin->second == coin,
                "every selected coin agrees with the resident reference");
        ++next_coin;
    }, [&](const Hash& id) {
        require(next_history != expected.transaction_ids.end() && *next_history == id,
                "every selected history identifier agrees with the resident reference");
        ++next_history;
    });
    require(next_coin == expected.coins.end() && next_history == expected.transaction_ids.end() &&
            counts == SelectedStateCounts{expected.coins.size(), expected.transaction_ids.size()} &&
            counts == node.chain().selected_counts(), "complete selected streams and cardinalities agree");
    for (std::uint64_t height = 0; height <= reference.tip_header().height; ++height)
        require(node.chain().active_id(height) == reference.active_id(height),
                "each authenticated active height agrees with the reference");
    require(node.pending().empty(), "conflicting disconnected payments do not enter the pending pool");
}

live_allocations::Sample measured_accept(Node& node, const Block& block) {
    ChainChange change;
    live_allocations::Sample result;
    {
        live_allocations::Scope measurement;
        change = node.accept_block(block, now);
        result = measurement.result();
    }
    require(change.added && change.tip_changed, "measured operation is a winning reorganization");
    return result;
}

struct Measurements { live_allocations::Sample forward, reverse; };
Measurements growing_fork(const std::filesystem::path& path, const KeyPair& key,
                          std::size_t depth, std::size_t outputs,
                          FixtureStream::Mode mode = FixtureStream::Mode::generate,
                          const std::filesystem::path& fixture_file = {}) {
    FixtureStream blocks(mode, fixture_file, depth, outputs);
    const auto funding = blocks.next([&] { return candidate(genesis_block(params).header, key.owner(), 1); });
    { Node seed(path, params, ChainstateMode::persistent_branches); seed.accept_block(funding, now); }
    Measurements measured;
    Chain reference_a(params), reference_b(params);
    reference_a.add(funding, now);
    reference_b.add(funding, now);
    Hash old_tip{};
    Work old_work{};
    SelectedStateCounts old_counts{};
    {
        Node node(path, params, ChainstateMode::indexed_metadata, {}, unix_time, {}, true);
        SignedBranch a(funding, key, outputs, 1000, 10000), b(funding, key, outputs, 1001, 20000);
        for (std::size_t i = 0; i < depth; ++i) {
            auto block = blocks.next([&] { return a.next(); });
            reference_a.add(block, now);
            require(node.accept_block(block, now).tip_changed, "build selected signed branch");
        }
        for (std::size_t i = 0; i < depth; ++i) {
            auto block = blocks.next([&] { return b.next(); });
            reference_b.add(block, now);
            require(!node.accept_block(block, now).tip_changed, "import losing or tied signed branch");
        }
        const auto old = node.chain();
        old_tip = old.tip();
        old_work = old.work();
        old_counts = old.selected_counts();
        auto winner = blocks.next([&] { return b.next(); });
        reference_b.add(winner, now);
        measured.forward = measured_accept(node, winner);
        exact_state(node, reference_b);
        require(old.tip() == reference_a.tip() && !old.contains(id(winner)) &&
                old.active_id(depth + 1) == reference_a.tip(), "captured metadata remains unchanged after publication");

        auto tied = blocks.next([&] { return a.next(); });
        reference_a.add(tied, now);
        require(!node.accept_block(tied, now).tip_changed, "reverse branch first ties selected work");
        auto reverse = blocks.next([&] { return a.next(); });
        reference_a.add(reverse, now);
        measured.reverse = measured_accept(node, reverse);
        exact_state(node, reference_a);
        blocks.finish();
    }
    {
        Node reopened(path, params, ChainstateMode::indexed_metadata, {}, unix_time, {}, true);
        exact_state(reopened, reference_a);
    }
    std::cout << "{\"depth\":" << depth << ",\"payment_outputs\":" << outputs
              << ",\"fixture_commitment\":\"" << hex(blocks.commitment())
              << "\",\"old_tip\":\"" << hex(old_tip) << "\",\"old_work\":\"" << hex(old_work)
              << "\",\"old_coins\":" << old_counts.coins << ",\"old_history\":" << old_counts.transaction_ids
              << ",\"forward_tip\":\"" << hex(reference_b.tip()) << "\",\"forward_work\":\"" << hex(reference_b.work())
              << "\",\"forward_coins\":" << reference_b.selected_counts().coins
              << ",\"forward_history\":" << reference_b.selected_counts().transaction_ids
              << ",\"reverse_tip\":\"" << hex(reference_a.tip()) << "\",\"reverse_work\":\"" << hex(reference_a.work())
              << "\",\"reverse_coins\":" << reference_a.selected_counts().coins
              << ",\"reverse_history\":" << reference_a.selected_counts().transaction_ids
              << ",\"forward_peak_cpp_bytes\":" << measured.forward.peak
              << ",\"forward_allocation_calls\":" << measured.forward.calls
              << ",\"reverse_peak_cpp_bytes\":" << measured.reverse.peak
              << ",\"reverse_allocation_calls\":" << measured.reverse.calls << "}\n";
    return measured;
}

void compare_fork_depths(const std::filesystem::path& path, const KeyPair& key, std::size_t outputs) {
    const auto short_fork = growing_fork(path / ("short-" + std::to_string(outputs)), key, 64, outputs);
    const auto long_fork = growing_fork(path / ("long-" + std::to_string(outputs)), key, 512, outputs);
    require(long_fork.forward.peak <= short_fork.forward.peak + 64 * 1024 &&
            long_fork.reverse.peak <= short_fork.reverse.peak + 64 * 1024,
            "eightfold fork depth does not retain its paths or all touched keys");
    require(long_fork.forward.peak < 512 * 1024 && long_fork.reverse.peak < 512 * 1024,
            "signed fixture preparation stays within its fixed C++ working allocation allowance");
}

std::size_t fixture_size(std::string_view value, std::size_t maximum) {
    std::size_t result = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result);
    if (error != std::errc{} || end != value.data() + value.size() || result == 0 || result > maximum)
        throw Error("invalid reorganization fixture size");
    return result;
}
}

int main(int argc, char** argv) {
    try {
        require_crypto();
        TemporaryDirectory temp;
        std::array<Byte, MLDSA_SEED_BYTES> fixture_seed{};
        fixture_seed.fill(0x39); // Public test material; never used for network funds.
        const auto key = KeyPair::derive_from_seed(MldsaSeed(fixture_seed));
        if (argc == 5) {
            const std::string_view option = argv[1];
            require(option == "--record" || option == "--replay", "fixture mode is record or replay");
            const auto measured = growing_fork(temp.path / "recorded", key,
                fixture_size(argv[3], 4096), fixture_size(argv[4], 16),
                option == "--record" ? FixtureStream::Mode::record : FixtureStream::Mode::replay, argv[2]);
            require(measured.forward.peak < 512 * 1024 && measured.reverse.peak < 512 * 1024,
                    "recorded signed fixture stays within the same fixed C++ allocation allowance");
        } else if (argc == 3 && std::string_view(argv[1]) == "--group") {
            const auto outputs = fixture_size(argv[2], 8);
            require(outputs == 1 || outputs == 8, "fixture group has one or eight payment outputs");
            compare_fork_depths(temp.path, key, outputs);
        } else if (argc == 3) {
            (void)growing_fork(temp.path / "requested", key,
                fixture_size(argv[1], 4096), fixture_size(argv[2], 16));
        } else {
            require(argc == 1, "optional arguments are --group 1|8 or fork depth and payment output count");
            for (const std::size_t outputs : {1U, 8U})
                compare_fork_depths(temp.path, key, outputs);
        }
        std::cout << "reorganization memory: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
