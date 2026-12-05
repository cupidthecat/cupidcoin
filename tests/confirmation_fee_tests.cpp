// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include "cupid/fee_estimate.hpp"
#include <array>
#include <cerrno>
#include <cstdio>
#include <iostream>
#include <string_view>
#include <unistd.h>

namespace {
std::string_view fault_file;
unsigned fault_skip{};
bool fault_fired{};
bool fault_exact{};
}
extern "C" int __real_fsync(int fd);
extern "C" int __wrap_fsync(int fd) {
    if (!fault_file.empty()) {
        std::array<char, 64> link{};
        std::array<char, 4096> target{};
        std::snprintf(link.data(), link.size(), "/proc/self/fd/%d", fd);
        const auto length = ::readlink(link.data(), target.data(), target.size());
        const std::string_view path(target.data(), length > 0 ? static_cast<std::size_t>(length) : 0);
        if (length > 0 && (fault_exact ? path == fault_file : path.find(fault_file) != std::string_view::npos)) {
            if (fault_skip == 0) {
                fault_fired = true;
                fault_file = {};
                fault_exact = false;
                errno = EIO;
                return -1;
            }
            --fault_skip;
        }
    }
    return __real_fsync(fd);
}

namespace {
using namespace branch_test;

constexpr Amount value = 100000;
constexpr Amount high_rate = 512;
constexpr Amount low_fee = 500;

Block fund(Node& node, const Hash& owner, std::size_t count) {
    auto block = candidate(node.chain().tip_header(), owner, 1, {}, 0, std::vector<Amount>(count, value));
    node.accept_block(block, now);
    return block;
}

Transaction payment(const Block& funding, std::uint32_t index, const KeyPair& alice, const Hash& recipient,
                    Amount fee, bool two_outputs = false) {
    const auto& reward = funding.transactions.front();
    if (two_outputs)
        return spend(point(reward, index), coin(reward, funding.header.height, index), alice,
            {{1000, ML_DSA_65, recipient}, {value - fee - 1000, ML_DSA_65, alice.owner()}});
    return spend(point(reward, index), coin(reward, funding.header.height, index), alice, recipient, fee);
}

Block connect(Node& node, const Hash& miner, std::uint64_t salt,
              std::vector<Transaction> transactions = {}, Amount fees = 0) {
    const auto block = candidate(node.chain().tip_header(), miner, salt, std::move(transactions), fees);
    require(node.accept_block(block, now).tip_changed, "selected extension accepted");
    return block;
}

void check_mature_cohorts(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob,
                          ChainstateMode initial = ChainstateMode::normal) {
    const auto miner = KeyPair::generate().owner();
    Block funding;
    Hash tip;
    std::uint32_t index = 0;
    std::uint64_t wall = 1000;
    const auto clock = [&] { return wall; };
    for (unsigned cohort = 0; cohort < 4; ++cohort) {
        Node node(directory, params, cohort == 0 ? initial : ChainstateMode::normal, {}, clock);
        if (cohort == 0) {
            require(!node.estimate_confirmation_fee(1).rate_per_kb, "empty estimator has no rate");
            funding = fund(node, alice.owner(), 64);
        }
        std::vector<Transaction> fast, slow;
        Amount high_fees = 0;
        for (unsigned n = 0; n < 6; ++n) {
            const bool two_outputs = n % 2 != 0;
            const auto size = quote_fee(1, two_outputs ? 2 : 1, 0).bytes;
            const Amount fee = high_rate * size / 1000;
            auto tx = payment(funding, index++, alice, bob.owner(), fee, two_outputs);
            require(encode_transaction(tx).size() + 4 == size &&
                (fee * 1000 + size - 1) / size == high_rate &&
                (fee * 1000 + size - 5) / (size - 4) > high_rate,
                "fixture distinguishes signed framed rate from unframed rate");
            node.submit(tx);
            fast.push_back(std::move(tx));
            high_fees += fee;
        }
        for (unsigned n = 0; n < 6; ++n) {
            auto tx = payment(funding, index++, alice, bob.owner(), low_fee);
            node.submit(tx);
            slow.push_back(std::move(tx));
        }
        const auto before = read_file(directory / "fee-estimator.dat", 400000);
        node.submit(fast.front());
        require(read_file(directory / "fee-estimator.dat", 400000) == before,
                "duplicate admission does not refresh or duplicate evidence");
        const auto conflict = payment(funding, index - 1, alice, miner, 3000);
        rejects("rejected conflicting admission", [&] { node.submit(conflict); });
        if (cohort == 0) {
            const auto early = node.estimate_confirmation_fee(1);
            require(early.immature == 12 && early.observations == 0 && early.unknown_pending == 0 &&
                    !early.rate_per_kb, "fresh admission cohorts are immature");
        }
        // Include a transaction that never entered this node's pool.
        auto unseen = payment(funding, index++, alice, miner, 9000);
        fast.push_back(unseen);
        connect(node, miner, 10 + cohort * 2, fast, high_fees + 9000);
        if (cohort == 0) {
            const auto one = node.estimate_confirmation_fee(1);
            const auto two = node.estimate_confirmation_fee(2);
            require(one.observations == 12 && one.successes == 6 && !one.rate_per_kb &&
                    two.observations == 0 && two.immature == 12 && !two.rate_per_kb,
                    "full target elapsed before counting successes; unseen mined transaction excluded");
        }
        tip = id(connect(node, miner, 11 + cohort * 2, slow, 6 * low_fee));
    }
    {
        Node node(directory, params, ChainstateMode::normal, {}, clock);
        const auto one = node.estimate_confirmation_fee(1, tip);
        const auto two = node.estimate_confirmation_fee(2, tip);
        require(one.status == ConfirmationFeeStatus::estimated && one.rate_per_kb == high_rate &&
                one.observations == 48 && one.successes == 24 && one.removed == 0 &&
                one.sample_count == 24 && one.sample_successes == 24 &&
                one.sample_admission_blocks == 4 && one.sample_confirmation_blocks == 4 &&
                one.tail_count == 24, "one-block target uses only independently supported high-rate bucket");
        require(two.rate_per_kb == 128 && two.observations == 48 && two.successes == 48 &&
                two.sample_count == 24 && two.tail_count == 48 && two.tail_successes == 48,
                "two-block target supports lower fee from delayed confirmations");
        require(!node.estimate_confirmation_fee(24).rate_per_kb &&
                node.estimate_confirmation_fee(24).immature == 48, "longer target refuses immature history");
        rejects("invalid zero target", [&] { node.estimate_confirmation_fee(0); });
        rejects("oversized target", [&] { node.estimate_confirmation_fee(25); });
        rejects("stale selected tip", [&] { node.estimate_confirmation_fee(2, id(funding)); });
    }
    const auto history = read_file(directory / "fee-estimator.dat", 400000);
    {
        Node different_policy(directory, params, ChainstateMode::normal, {128, MAX_MEMPOOL_BYTES, DEFAULT_MEMPOOL_AGE_SECONDS}, clock);
        require(!different_policy.estimate_confirmation_fee(1).rate_per_kb &&
                different_policy.estimate_confirmation_fee(1).observations == 0, "changed local policy resets evidence");
    }
    auto corrupt = history;
    corrupt.back() ^= 1;
    write_file_atomic(directory / "fee-estimator.dat", corrupt);
    {
        Node node(directory, params, ChainstateMode::normal, {}, clock);
        require(node.estimate_confirmation_fee(1).status == ConfirmationFeeStatus::unavailable &&
                !node.estimate_confirmation_fee(1).rate_per_kb, "corrupt cache cannot emit a rate");
        node.verify();
    }
    write_file_atomic(directory / "fee-estimator.dat", history);
    {
        Node node(directory, params, ChainstateMode::normal, {}, clock);
        auto alternate = funding;
        for (unsigned i = 0; i < 8; ++i) {
            alternate = candidate(alternate.header, miner, 100 + i);
            require(!node.accept_block(alternate, now).tip_changed, "losing branch does not change observation tip");
        }
        require(node.estimate_confirmation_fee(1).rate_per_kb == high_rate, "losing branches do not reset observations");
        alternate = candidate(alternate.header, miner, 200);
        require(node.accept_block(alternate, now).tip_changed, "longer fork replaces selected history");
        const auto reorg = node.estimate_confirmation_fee(1);
        require(reorg.status == ConfirmationFeeStatus::unknown_pending &&
                reorg.observations == 0 && reorg.unknown_pending == node.pending().size() &&
                reorg.unknown_pending == 52 && !reorg.rate_per_kb, "reorganization resets samples and excludes recovered admissions");
        rejects("reorg invalidates prior expected tip", [&] { node.estimate_confirmation_fee(1, tip); });
    }
    {
        Node node(directory, params, ChainstateMode::normal, {}, clock);
        require(node.estimate_confirmation_fee(1).status == ConfirmationFeeStatus::unknown_pending,
                "restart does not resurrect orphaned confirmation history");
        node.mine(miner, now);
        require(node.pending().empty() && node.estimate_confirmation_fee(1).observations == 0 &&
                !node.estimate_confirmation_fee(1).rate_per_kb, "confirming recovered untracked pool does not fabricate samples");
    }
}

void check_removals(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    std::uint64_t wall = 1000;
    const auto clock = [&] { return wall; };
    const MempoolLimits limits{2, MAX_MEMPOOL_BYTES, 10};
    Node node(directory, params, ChainstateMode::normal, limits, clock);
    const auto funding = fund(node, alice.owner(), 4);
    const auto low = payment(funding, 0, alice, bob.owner(), 10);
    const auto high = payment(funding, 1, alice, bob.owner(), 1000);
    const auto best = payment(funding, 2, alice, bob.owner(), 2000);
    const auto miner = alice.owner();
    node.submit(low);
    node.submit(high);
    ++wall;
    node.submit(best);
    require(!node.pending_transaction(transaction_id(low)), "higher rate evicts low-rate payment");
    wall = 1010;
    require(node.expire_pending() == 1 && node.pending_transaction(transaction_id(best)),
            "expiry actually removes the second observation");
    node.submit(high);
    require(node.estimate_confirmation_fee(1).status == ConfirmationFeeStatus::unknown_pending &&
            node.estimate_confirmation_fee(1).unknown_pending == 1,
            "readmitting the same ID within the window cannot turn its first removal into a fresh success");
    connect(node, miner, 2, {low, high}, 1010);
    const auto first = node.estimate_confirmation_fee(1);
    require(first.observations == 3 && first.successes == 0 && first.removed == 2 &&
            !first.rate_per_kb, "evicted and expired admissions remain misses even if later mined; pending is a miss");
    connect(node, miner, 3, {best}, 2000);
    const auto second = node.estimate_confirmation_fee(2);
    require(second.observations == 3 && second.successes == 1 && second.removed == 2 &&
            !second.rate_per_kb, "continuous pending observation succeeds at its actual two-block delay");
}

void check_restart_and_faults(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    const auto clock = [] { return std::uint64_t{1000}; };
    Block funding;
    Transaction a, b, c;
    const auto file = directory / "fee-estimator.dat";
    {
        Node node(directory, params, ChainstateMode::normal, {}, clock);
        funding = fund(node, alice.owner(), 4);
        a = payment(funding, 0, alice, bob.owner(), 100);
        b = payment(funding, 1, alice, bob.owner(), 200);
        c = payment(funding, 2, alice, bob.owner(), 300);
        node.submit(a);
    }
    {
        Node node(directory, params, ChainstateMode::normal, {}, clock);
        require(node.estimate_confirmation_fee(1).immature == 1 &&
                node.estimate_confirmation_fee(1).unknown_pending == 0, "active admission survives matching restart");
        // The next mempool file write fails after estimator invalidation.
        fault_file = "mempool.dat.tmp.";
        fault_skip = 0;
        fault_fired = false;
        rejects("pool publication fails after cache invalidation", [&] { node.submit(b); });
        require(fault_fired && node.pending().size() == 1 &&
                node.estimate_confirmation_fee(1).status == ConfirmationFeeStatus::unavailable &&
                read_file(file, 400000).empty(), "failed pool publication leaves no reusable estimator snapshot");
    }
    {
        Node node(directory, params, ChainstateMode::normal, {}, clock);
        require(node.estimate_confirmation_fee(1).unknown_pending == 1 &&
                node.estimate_confirmation_fee(1).status == ConfirmationFeeStatus::unknown_pending,
                "interrupted publication does not invent prior admission heights");
        node.submit(b);
        // First fsync invalidates; the second is the post-publication rewrite.
        fault_file = "fee-estimator.dat";
        fault_skip = 1;
        fault_fired = false;
        require(node.submit(c) == transaction_id(c) && fault_fired &&
                node.pending().size() == 3 &&
                node.estimate_confirmation_fee(1).status == ConfirmationFeeStatus::unavailable,
                "post-publication cache fault cannot undo a durable admission or return an estimate");
    }
    {
        Node node(directory, params, ChainstateMode::normal, {}, clock);
        require(node.pending().size() == 3 && node.estimate_confirmation_fee(1).unknown_pending == 3,
                "partial cache rewrite is discarded after restart");
        node.mine(alice.owner(), now);
        require(node.estimate_confirmation_fee(1).observations == 0,
                "untracked restored pending confirmations never become successes");
        const auto d = payment(funding, 3, alice, bob.owner(), 400);
        node.submit(d);
        fault_file = "fee-estimator.dat";
        fault_skip = 0;
        fault_fired = false;
        rejects("failed durable invalidation blocks same-tip expiry", [&] {
            // A new admission must fail before publishing a modified pool.
            const auto reward = node.block(node.chain().tip()).transactions.front();
            const auto tx = spend(point(reward), coin(reward, node.chain().tip_header().height), alice, bob.owner(), 100);
            node.submit(tx);
        }, "invalidate");
        require(fault_fired && node.pending().size() == 1 &&
                node.estimate_confirmation_fee(1).status == ConfirmationFeeStatus::unavailable,
                "failure before publication preserves live pool and hides uncertain observations");
    }
}

void check_explicit_replacement(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    std::uint64_t wall = 1000;
    const auto clock = [&] { return wall; };
    const MempoolLimits limits{2, MAX_MEMPOOL_BYTES, 10};
    Transaction original, replacement, other;
    const auto increment = quote_fee(1, 2, 1000).fee;
    const Amount fee = 100 + increment;
    ConfirmationFeeEstimate after;
    {
        Node node(directory, params, ChainstateMode::normal, limits, clock);
        const auto funding = fund(node, alice.owner(), 3);
        original = payment(funding, 0, alice, bob.owner(), 100);
        replacement = payment(funding, 0, alice, bob.owner(), fee, true);
        other = payment(funding, 1, alice, bob.owner(), 500);
        node.submit(original);
        node.submit(other);
        const auto old_id = transaction_id(original), new_id = transaction_id(replacement);
        const auto before = node.estimate_confirmation_fee(1);
        const auto old_file = read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES);
        const auto old_ages = read_file(directory / "mempool.age", 8192);
        const auto old_fee = read_file(directory / "fee-estimator.dat", 400000);
        auto reject = [&](const Transaction& tx, const Hash& target, const Hash& reviewed, Amount approved) {
            rejects("invalid replacement", [&] { node.replace_pending(target, tx, reviewed, approved); });
            require(node.pending().size() == 2 && node.pending_id(0) == old_id &&
                    node.pending_id(1) == transaction_id(other) && node.estimate_confirmation_fee(1) == before &&
                    read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == old_file &&
                    read_file(directory / "mempool.age", 8192) == old_ages &&
                    read_file(directory / "fee-estimator.dat", 400000) == old_fee,
                    "rejected replacement changes neither pool, ages nor estimator");
        };
        reject(replacement, Hash{}, new_id, fee);
        reject(replacement, old_id, Hash{}, fee);
        reject(original, old_id, old_id, 100);
        reject(replacement, old_id, new_id, fee + 1);
        auto invalid = replacement;
        invalid.inputs.front().signature.front() ^= 1;
        reject(invalid, old_id, new_id, fee);
        const auto different = payment(funding, 2, alice, bob.owner(), fee, true);
        reject(different, old_id, transaction_id(different), fee);
        const auto short_fee = payment(funding, 0, alice, bob.owner(), fee - 1, true);
        reject(short_fee, old_id, transaction_id(short_fee), fee - 1);
        rejects("ordinary admission cannot implicitly replace", [&] { node.submit(replacement); });
        wall = 1010;
        reject(replacement, old_id, new_id, fee);
        wall = 1001;
        require(node.replace_pending(old_id, replacement, new_id, fee) == new_id &&
                node.pending_id(0) == transaction_id(other) && node.pending_id(1) == new_id &&
                node.pending_admitted_at(0) == 1000 && node.pending_admitted_at(1) == wall &&
                encode_transaction(node.pending().back()) == encode_transaction(replacement),
                "replacement retains unrelated entry and exact signed bytes at the new admission time");
        require(node.transaction_status(old_id).status == TransactionStatus::unknown &&
                node.payment_status(original).inputs == PaymentInputState::reserved,
                "replaced ID is unknown and its confirmed inputs remain reserved");
        after = node.estimate_confirmation_fee(1);
    }
    {
        Node node(directory, params, ChainstateMode::normal, limits, clock);
        require(node.estimate_confirmation_fee(1) == after && node.pending().size() == 2 &&
                encode_transaction(node.pending().back()) == encode_transaction(replacement) &&
                node.pending_admitted_at(1) == wall, "replacement and fee observations survive restart");
        connect(node, alice.owner(), 2, {replacement}, fee);
        const auto evidence = node.estimate_confirmation_fee(1);
        require(evidence.observations == 3 && evidence.removed == 1 && evidence.successes == 1 &&
                node.pending().size() == 1 && node.pending_id(0) == transaction_id(other),
                "old observation is a removal; only the admitted replacement can confirm successfully");
    }
    {
        Node node(directory, params, ChainstateMode::normal, limits, clock);
        const auto evidence = node.estimate_confirmation_fee(1);
        require(evidence.observations == 3 && evidence.removed == 1 && evidence.successes == 1,
                "selected-tip publication retains the correct replacement observation on restart");
    }
}

void check_replacement_faults(const std::filesystem::path& root, const KeyPair& alice, const KeyPair& bob) {
    const auto clock = [] { return std::uint64_t{1000}; };
    // Stabilization, fee staging, age staging, and pool publication each have
    // separate file/directory durability boundaries. The final directory sync
    // follows the actual pool rename; all other faults precede it.
    for (unsigned phase = 0; phase < 7; ++phase) {
        const auto directory = root / std::to_string(phase);
        Transaction original, replacement;
        Bytes before_file;
        ConfirmationFeeEstimate before, visible;
        constexpr Amount fee = 10000;
        const bool renamed = phase == 6;
        {
            Node node(directory, params, ChainstateMode::normal, {}, clock);
            const auto funding = fund(node, alice.owner(), 2);
            original = payment(funding, 0, alice, bob.owner(), 100);
            replacement = payment(funding, 0, alice, bob.owner(), fee);
            node.submit(original);
            before_file = read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES);
            before = node.estimate_confirmation_fee(1);
            const auto target = directory.string();
            switch (phase) {
            case 1: fault_file = "fee-estimator.dat.tmp."; break;
            case 3: fault_file = "mempool.age.tmp."; break;
            case 5: fault_file = "mempool.dat.tmp."; break;
            default: fault_file = target; fault_exact = true; break;
            }
            fault_skip = fault_exact ? phase / 2 : 0;
            fault_fired = false;
            rejects("replacement persistence fault", [&] {
                node.replace_pending(transaction_id(original), replacement, transaction_id(replacement), fee);
            });
            require(fault_fired && node.pending().size() == 1 &&
                    encode_transaction(node.pending().front()) == encode_transaction(renamed ? replacement : original),
                    "live pending bytes match the pool rename boundary");
            visible = node.estimate_confirmation_fee(1);
            require((renamed || visible == before) &&
                    (read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == before_file) == !renamed,
                    "precommit failure preserves old evidence; postrename publication is coherent");
        }
        {
            Node node(directory, params, ChainstateMode::normal, {}, clock);
            require(node.estimate_confirmation_fee(1) == visible && node.pending().size() == 1 &&
                    encode_transaction(node.pending().front()) == encode_transaction(renamed ? replacement : original),
                    "restart selects the complete observation matching the visible pool");
            if (!renamed) {
                require(node.replace_pending(transaction_id(original), replacement, transaction_id(replacement), fee) ==
                        transaction_id(replacement), "retry after precommit failure succeeds");
            }
            // The replaced transaction is still consensus-valid if another
            // miner confirms it; neither old nor new observation is a success.
            connect(node, alice.owner(), 2, {original}, 100);
            const auto observed = node.estimate_confirmation_fee(1);
            require(node.pending().empty() && observed.observations == 2 && observed.removed == 2 &&
                    observed.successes == 0, "policy replacement never changes consensus validity or invents confirmations");
        }
    }
}

void check_replacement_limits(const std::filesystem::path& root, const KeyPair& alice, const KeyPair& bob) {
    const auto clock = [] { return std::uint64_t{1000}; };
    const auto one = quote_fee(1, 1, 0).bytes;
    const MempoolLimits limits{2, 4 + 2 * one, DEFAULT_MEMPOOL_AGE_SECONDS};
    {
        Node node(root / "capacity", params, ChainstateMode::normal, limits, clock);
        const auto funding = fund(node, alice.owner(), 2);
        const auto original = payment(funding, 0, alice, bob.owner(), 100);
        const auto other = payment(funding, 1, alice, bob.owner(), 100);
        const auto larger = payment(funding, 0, alice, bob.owner(), 10000, true);
        node.submit(original);
        node.submit(other);
        const auto before = node.estimate_confirmation_fee(1);
        rejects("replacement cannot evict unrelated payment", [&] {
            node.replace_pending(transaction_id(original), larger, transaction_id(larger), 10000);
        }, "without unrelated eviction");
        require(node.pending_id(0) == transaction_id(original) && node.pending_id(1) == transaction_id(other) &&
                node.estimate_confirmation_fee(1) == before, "byte limit rejection preserves both entries and evidence");
    }
    {
        Node node(root / "rate", params, ChainstateMode::normal, {}, clock);
        const auto funding = fund(node, alice.owner(), 2);
        const auto original = payment(funding, 0, alice, bob.owner(), 50000);
        const auto& reward = funding.transactions.front();
        // With more outputs, the fee increment alone is sufficient but the
        // exact framed rate decreases. All outputs are valid and funded.
        const auto larger = spend(point(reward), coin(reward, funding.header.height), alice,
            std::vector<TxOutput>(50, TxOutput{800, ML_DSA_65, bob.owner()}));
        require(encode_transaction(larger).size() + 4 <= 10000 &&
                60000 * one < 50000 * (encode_transaction(larger).size() + 4),
                "rate fixture passes increment but fails exact fee rate");
        node.submit(original);
        const auto before = node.estimate_confirmation_fee(1);
        rejects("replacement cannot lower fee rate", [&] {
            node.replace_pending(transaction_id(original), larger, transaction_id(larger), 60000);
        }, "fee rate");
        require(node.pending_id(0) == transaction_id(original) && node.estimate_confirmation_fee(1) == before,
                "rate rejection preserves original observation");
    }
}

void check_window(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    const auto clock = [] { return std::uint64_t{1000}; };
    Node node(directory, params, ChainstateMode::normal, {}, clock);
    const auto funding = fund(node, alice.owner(), 2);
    node.submit(payment(funding, 0, alice, bob.owner(), 0));
    for (std::uint64_t i = 0; i < CONFIRMATION_FEE_WINDOW; ++i)
        connect(node, alice.owner(), 300 + i);
    const auto result = node.estimate_confirmation_fee(1);
    require(result.observations == 0 && result.unknown_pending == 1 &&
            result.status == ConfirmationFeeStatus::unknown_pending && !result.rate_per_kb,
            "old live admission ages out and suppresses estimates rather than hiding its delay");
}

void check_capacity_and_profile(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    const auto path = directory / "regtest";
    const auto file = path / "fee-estimator.dat";
    std::uint64_t wall = 1000;
    const auto clock = [&] { return wall; };
    const MempoolLimits limits{MAX_MEMPOOL_TXS, MAX_MEMPOOL_BYTES, 10};
    Block funding;
    {
        Node node(path, params, ChainstateMode::normal, limits, clock);
        funding = fund(node, alice.owner(), 2);
        node.submit(payment(funding, 0, alice, bob.owner(), 0));
        wall = 1010;
        require(node.expire_pending() == 1, "remove fixture admission before building bounded cache");
        connect(node, alice.owner(), 2);
    }
    const auto saved = read_file(file, 400000);
    // Construct a canonical, checksummed full-cache fixture from the real
    // header. This tests the storage bound without 4,096 disk publications.
    constexpr std::size_t header_bytes = 8 + 4 + 4 * 48 + 2 * 8;
    Bytes full(saved.begin(), saved.begin() + static_cast<std::ptrdiff_t>(header_bytes));
    append_integer(full, MAX_CONFIRMATION_FEE_RECORDS, 4);
    for (std::size_t i = 0; i < MAX_CONFIRMATION_FEE_RECORDS; ++i) {
        Hash fake_id{};
        fake_id[0] = static_cast<Byte>((i + 1) >> 8);
        fake_id[1] = static_cast<Byte>(i + 1);
        full.insert(full.end(), fake_id.begin(), fake_id.end());
        append_integer(full, 1, 8);
        append_integer(full, 0, 8);
        append_integer(full, quote_fee(1, 1, 0).bytes, 8);
        full.push_back(2); // removed
        append_integer(full, 0, 8);
    }
    const auto checksum = tagged_hash("CupidCoin/confirmation-fees/v1", full);
    full.insert(full.end(), checksum.begin(), checksum.end());
    write_file_atomic(file, full);
    {
        Node node(path, params, ChainstateMode::normal, limits, clock);
        require(node.estimate_confirmation_fee(1).observations == MAX_CONFIRMATION_FEE_RECORDS &&
                node.estimate_confirmation_fee(1).removed == MAX_CONFIRMATION_FEE_RECORDS &&
                !node.estimate_confirmation_fee(1).rate_per_kb, "full bounded cache cannot recommend on censored samples");
        node.submit(payment(funding, 1, alice, bob.owner(), 1000));
        const auto estimate = node.estimate_confirmation_fee(1);
        require(estimate.observations == 0 && estimate.immature == 1 && estimate.history_start_height == 2 &&
                estimate.unknown_pending == 0, "capacity exhaustion resets history before retaining the new admission");
    }
    auto oversized = full;
    oversized.resize(400001);
    write_file_atomic(file, oversized);
    {
        Node node(path, params, ChainstateMode::normal, limits, clock);
        require(node.estimate_confirmation_fee(1).status == ConfirmationFeeStatus::unavailable &&
                !node.estimate_confirmation_fee(1).rate_per_kb, "oversized cache is rejected before parsing");
    }
    for (const auto profile : {"private-test", "testnet-v1"}) {
        const auto selected = test_network_params(profile);
        require(selected.has_value(), "named test network exists");
        const auto foreign = directory / profile;
        { Node node(foreign, *selected); }
        write_file_new(foreign / "fee-estimator.dat", saved);
        Node node(foreign, *selected);
        const auto estimate = node.estimate_confirmation_fee(1);
        require(estimate.status == ConfirmationFeeStatus::insufficient_samples &&
                estimate.observations == 0 && !estimate.rate_per_kb,
                "foreign profile cache cannot supply observations");
    }
}
} // namespace

int main() {
    try {
        TemporaryDirectory temporary;
        const auto alice = KeyPair::generate();
        const auto bob = KeyPair::generate();
        check_mature_cohorts(temporary.path / "cohorts", alice, bob);
        check_mature_cohorts(temporary.path / "persistent-cohorts", alice, bob,
                             ChainstateMode::persistent_branches);
        check_removals(temporary.path / "removals", alice, bob);
        check_restart_and_faults(temporary.path / "faults", alice, bob);
        check_explicit_replacement(temporary.path / "replacement", alice, bob);
        check_replacement_faults(temporary.path / "replacement-faults", alice, bob);
        check_replacement_limits(temporary.path / "replacement-limits", alice, bob);
        check_window(temporary.path / "window", alice, bob);
        check_capacity_and_profile(temporary.path / "capacity", alice, bob);
        std::cout << checks << " confirmation fee estimator checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
