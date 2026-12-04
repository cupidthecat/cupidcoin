// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include "root_authority.hpp"
#include "startup_timing.hpp"
#include <iostream>
#include <numeric>
#include <optional>

namespace {
using namespace branch_test;
namespace timing = startup_timing;

struct Anchors { RestartAnchor prefix, full; };
Anchors seed(const std::filesystem::path& path, const Forks& fixture) {
    Node node(path, params, ChainstateMode::persistent_branches);
    Anchors anchors;
    for (const auto* block : fixture.order()) {
        require(node.accept_block(*block, now).added, "signed fixture block is admitted");
        if (block == &fixture.b4) anchors.prefix = node.restart_anchor();
    }
    anchors.full = node.restart_anchor();
    require(anchors.prefix.blocks == 7 && anchors.full.blocks == 10,
            "retained anchors cover a real inactive fork and its later suffix");
    require(encoded(node.pending()) == std::vector<Bytes>{encode_transaction(fixture.z)},
            "the final winning branch restores exactly its disconnected unconfirmed payment");
    return anchors;
}

void identity(const Node& node, const Forks& fixture, const Chain& reference,
              const RestartAnchor& full, bool disk) {
    const auto& chain = node.chain();
    require(chain.indexed_metadata() && chain.disk_selected() == disk &&
            chain.tip() == reference.tip() && chain.work() == reference.work() &&
            node.restart_anchor() == full,
            "profiled startup preserves metadata mode, selected work and complete history commitment");
    require(chain.same_arrivals(reference), "every active and inactive arrival remains in its original order");
    for (std::uint64_t height = 0; height <= reference.tip_header().height; ++height)
        require(chain.active_id(height) == reference.active_id(height),
                "profiled startup restores every selected height binding");
    for (const auto* block : fixture.order()) {
        const auto block_id = id(*block);
        const auto actual = chain.entry(block_id);
        const auto expected = reference.entry(block_id);
        require(encode_header(actual.header) == encode_header(expected.header) &&
                actual.body_hash == expected.body_hash && actual.work == expected.work &&
                *chain.delta(block_id) == *reference.delta(block_id),
                "authenticated metadata and undo agree with independent consensus replay");
        require(encode_block(node.block(block_id)) == encode_block(*block),
                "stored signed bodies retain their exact bytes");
    }
    const auto& expected = fixture.states.at(reference.tip());
    auto coin = expected.coins.begin();
    auto transaction = expected.transaction_ids.begin();
    const auto counts = node.visit_selected_state([&](const OutPoint& point, const Coin& value) {
        require(coin != expected.coins.end() && coin->first == point && coin->second == value,
                "selected coin stream matches the independently specified fixture");
        ++coin;
    }, [&](const Hash& value) {
        require(transaction != expected.transaction_ids.end() && *transaction == value,
                "selected history stream matches the independently specified fixture");
        ++transaction;
    });
    require(coin == expected.coins.end() && transaction == expected.transaction_ids.end() &&
            counts == SelectedStateCounts{expected.coins.size(), expected.transaction_ids.size()} &&
            counts == chain.selected_counts(),
            "selected state remains complete after profiled startup");
    // The final A-branch winner confirms S and returns B's Z payment to the
    // pool: its Q output exists and remains unspent on the selected branch.
    require(encoded(node.pending()) == std::vector<Bytes>{encode_transaction(fixture.z)},
            "startup preserves the exact pending payment restored by the fixture reorganization");
    if (!disk) require(chain.ledger() == expected, "resident materialization agrees with the streamed state");
}

std::size_t phase(timing::Phase value) { return static_cast<std::size_t>(value); }
auto workspace_mask(bool disk) {
    return timing::root_mask | timing::metadata_mask | (disk ? timing::owner_mask : 0U);
}
void partition(const timing::Result& result) {
    require(result.valid(), "real startup has a valid timing observation");
    const auto total = std::accumulate(result.phases.begin(), result.phases.end(), timing::Duration{},
        [](auto sum, const auto& value) { return sum + value.exclusive_ticks; });
    require(total == result.load_ticks && result.phase_ticks == result.load_ticks &&
            result.load_ticks + result.outside_load_ticks == result.call_ticks,
            "exclusive phase costs and constructor residual partition both measured envelopes exactly");
    require(result.call_begin <= result.load_begin && result.load_begin <= result.load_end &&
            result.load_end <= result.call_end,
            "the load envelope lies inside the observed constructor call");
    for (const auto& value : result.phases)
        require(value.inclusive_ticks >= value.exclusive_ticks,
                "exclusive accounting never exceeds a phase's inclusive spans");
}
void successful(const timing::Result& result, bool disk) {
    partition(result);
    require(result.successful() && result.constructor_returned && result.status == timing::Status::succeeded,
            "successful output requires both completed load and returned Node construction");
    for (const auto value : {timing::Phase::primary_checks, timing::Phase::history_verification,
                            timing::Phase::root_authority_build, timing::Phase::metadata_records,
                            timing::Phase::metadata_active, timing::Phase::selected_state})
        require(result.phases[phase(value)].calls != 0,
                "real indexed startup reaches every validation and metadata construction phase");
    const auto& owner = result.phases[phase(timing::Phase::owner_build)];
    require(disk ? owner.calls != 0 : owner.calls == 0 && owner.exclusive_ticks == 0 && owner.inclusive_ticks == 0,
            "owner reconstruction is attributed only when selected state uses its private owner index");
    for (const auto& value : result.phases)
        require(value.unwound_calls == 0, "successful startup contains no unwound phase");
    require(result.maximum_depth >= (disk ? 4U : 3U),
            "real callback nesting is preserved rather than counted as overlapping flat spans");
}
void unchanged(const timing::Result& before, const timing::Result& after) {
    require(before.call_begin == after.call_begin && before.call_end == after.call_end &&
            before.load_begin == after.load_begin && before.load_end == after.load_end &&
            before.call_ticks == after.call_ticks && before.load_ticks == after.load_ticks &&
            before.outside_load_ticks == after.outside_load_ticks && before.phase_ticks == after.phase_ticks &&
            before.status == after.status && before.errors == after.errors &&
            before.maximum_depth == after.maximum_depth && before.event_count == after.event_count &&
            before.constructor_returned == after.constructor_returned,
            "later node operations leave the frozen startup observation unchanged");
    for (std::size_t i = 0; i < before.phases.size(); ++i) {
        const auto& left = before.phases[i];
        const auto& right = after.phases[i];
        require(left.exclusive_ticks == right.exclusive_ticks && left.inclusive_ticks == right.inclusive_ticks &&
                left.calls == right.calls && left.unwound_calls == right.unwound_calls,
                "later validation does not enter a completed startup phase");
    }
}
void workspace_identity(const timing::WorkspaceSnapshot& observed, bool disk, std::uint64_t records) {
    require(observed.valid() && observed.mask == workspace_mask(disk),
            "the successful constructor retains exactly the expected private workspace roles");
    constexpr std::array<const char*, 3> tables{"verified", "metadata_nodes", "owner_nodes"};
    for (std::size_t i = 0; i < tables.size(); ++i) {
        auto* database = observed.connections[i];
        if (i == static_cast<std::size_t>(timing::Workspace::owner) && !disk) {
            require(database == nullptr, "resident selected state has no owner workspace");
            continue;
        }
        require(database && sqlite3_get_autocommit(database) != 0 &&
                sqlite3_txn_state(database, nullptr) == SQLITE_TXN_NONE,
                "captured private connections are alive and idle after successful startup");
        Database borrowed(database);
        for (std::size_t j = 0; j < tables.size(); ++j)
            require(borrowed.scalar("SELECT count(*) FROM sqlite_schema WHERE type='table' AND name='" +
                                   std::string(tables[j]) + "'") == (i == j ? 1 : 0),
                    "each workspace handle belongs to its declared role and no other role");
        const auto rows = borrowed.scalar("SELECT count(*) FROM " + std::string(tables[i]));
        require(i == static_cast<std::size_t>(timing::Workspace::root_authority)
                    ? rows == static_cast<sqlite3_int64>(records) : rows > 0,
                "captured workspaces contain the real reconstructed records");
        for (std::size_t j = 0; j < i; ++j)
            require(database != observed.connections[j], "each private role owns a distinct SQLite connection");
    }
}

void matrix(const std::filesystem::path& path, const Forks& fixture, const Chain& reference,
            const Anchors& anchors) {
    const std::array<std::optional<RestartAnchor>, 3> choices{std::nullopt, anchors.full, anchors.prefix};
    for (const bool disk : {false, true}) for (const auto& anchor : choices) {
        std::optional<StartupStorageReport> plain_report;
        {
            Node plain(path, params, ChainstateMode::indexed_metadata, {}, unix_time, anchor, disk);
            identity(plain, fixture, reference, anchors.full, disk);
            plain_report = plain.startup_storage_report();
        }
        timing::Capture capture;
        require(capture.fully_closed(), "an unarmed capture owns no workspace handles");
        capture.arm();
        const auto begin = timing::Clock::now();
        auto node = std::make_unique<Node>(path, params, ChainstateMode::indexed_metadata,
                                          MempoolLimits{}, unix_time, anchor, disk);
        const auto end = timing::Clock::now();
        capture.stop(true);
        const auto result = capture.result(begin, end);
        successful(result, disk);
        const auto workspaces = capture.workspaces(workspace_mask(disk));
        workspace_identity(workspaces, disk, anchors.full.blocks);
        require(!capture.fully_closed(), "live Node ownership keeps its captured workspaces open");
        require(node->startup_storage_report() == plain_report && plain_report &&
                plain_report->anchored_blocks == (anchor ? anchor->blocks : 0) &&
                plain_report->block_records == anchors.full.blocks - (anchor ? anchor->blocks : 0) &&
                plain_report->branch_roots_verified == plain_report->block_records,
                "profiling preserves complete verification or the exact anchored prefix and verified suffix");
        identity(*node, fixture, reference, anchors.full, disk);
        node->verify();
        {
            detail::RootAuthority later;
            later.begin();
            later.commit();
            const auto current = capture.workspaces(workspace_mask(disk));
            require(current.valid() && current.connections == workspaces.connections,
                    "an authority created after capture stops cannot replace a captured handle");
        }
        const auto current = capture.workspaces(workspace_mask(disk));
        require(current.valid() && current.connections == workspaces.connections,
                "independent verification and temporary authority destruction preserve captured identities");
        unchanged(result, capture.result(begin, end));
        std::optional<Chain> held(node->chain());
        node.reset();
        require(!capture.fully_closed(), "a retained Chain still owns the captured metadata workspace");
        require(held->header(reference.tip()).height == reference.tip_header().height &&
                held->active_id(reference.tip_header().height) == reference.tip(),
                "retained metadata remains authenticated after Node destruction");
        held.reset();
        require(capture.fully_closed(), "the final Chain owner releases the last captured connection");
        unchanged(result, capture.result(begin, end));
        successful(capture.result(begin, end), disk);
    }
}

struct Failure {
    bool storage = false;
    std::string message;
    bool operator==(const Failure&) const = default;
};
template<class Open> Failure failure(const Open& open) {
    try { auto node = open(); }
    catch (const CoinViewError& error) { return {true, error.what()}; }
    catch (const Error& error) { return {false, error.what()}; }
    throw Error("test expected Node construction to fail");
}
enum class FailureStage { before_load, during_load, after_load };
template<class Open> void observed_failure(const Open& open, const Failure& expected, FailureStage stage, bool nested) {
    timing::Capture capture;
    capture.arm();
    std::optional<timing::Capture> inner;
    if (nested) { inner.emplace(); inner->arm(); }
    Failure actual;
    bool returned = false;
    std::unique_ptr<Node> node;
    const auto begin = timing::Clock::now();
    auto end = begin;
    try {
        node = open();
        end = timing::Clock::now();
        returned = true;
    } catch (const CoinViewError& error) {
        end = timing::Clock::now();
        actual = {true, error.what()};
    } catch (const Error& error) {
        end = timing::Clock::now();
        actual = {false, error.what()};
    }
    if (inner) inner->stop(returned);
    capture.stop(returned);
    require(!returned && actual == expected,
            "profiling preserves the original constructor exception type and exact message");
    const auto result = capture.result(begin, end);
    require(!result.successful() && !result.constructor_returned && capture.fully_closed(),
            "failed construction cannot report success or retain destroyed workspace handles");
    if (nested) {
        require(!result.valid() && !inner->result(begin, end).valid() && inner->fully_closed(),
                "overlapping captures are both invalid without interrupting construction cleanup");
        for (auto* observed : {&capture, &*inner}) {
            const auto workspaces = observed->workspaces(workspace_mask(true));
            require(!workspaces.valid() && std::ranges::all_of(workspaces.connections,
                        [](auto* database) { return database == nullptr; }),
                    "an invalid observation never exposes a possibly stale connection");
        }
    } else if (stage == FailureStage::before_load) {
        require(result.status == timing::Status::missing && result.load_ticks == 0,
                "a failure before load does not invent a completed load interval");
    } else {
        partition(result);
        require(result.status == (stage == FailureStage::during_load ? timing::Status::unwound : timing::Status::succeeded),
                "load unwind and a later constructor failure retain different load outcomes");
        if (stage == FailureStage::during_load)
            require(result.phases[phase(timing::Phase::history_verification)].unwound_calls != 0,
                    "actual history verification failure records the reached unwind path");
    }
}

void rejection_paths(const std::filesystem::path& path, const Forks& fixture, const Anchors& anchors) {
    for (const bool disk : {false, true}) {
        MempoolLimits invalid;
        invalid.max_transactions = 0;
        const auto before_load = [&] {
            return std::make_unique<Node>(path, params, ChainstateMode::indexed_metadata, invalid, unix_time,
                                          std::optional<RestartAnchor>{}, disk);
        };
        const auto early = failure(before_load);
        require(!early.storage && early.message == "invalid mempool policy limits",
                "the pre-load failure reaches the real policy guard");
        observed_failure(before_load, early, FailureStage::before_load, false);
        observed_failure(before_load, early, FailureStage::before_load, true);
        auto wrong = anchors.full;
        wrong.digest.front() ^= 1;
        const auto bad_anchor = [&] {
            return std::make_unique<Node>(path, params, ChainstateMode::indexed_metadata, MempoolLimits{},
                                          unix_time, wrong, disk);
        };
        const auto anchored = failure(bad_anchor);
        require(anchored.storage && anchored.message.find("anchor") != std::string::npos,
                "incorrect authority reaches the real anchor rejection");
        observed_failure(bad_anchor, anchored, FailureStage::during_load, false);
        observed_failure(bad_anchor, anchored, FailureStage::during_load, true);
    }
    const auto key = blob(id(fixture.b3));
    Bytes original_root;
    {
        Database database(path);
        original_root = database.bytes("SELECT root FROM branch_roots WHERE block_id=" + key);
        database.execute("UPDATE branch_roots SET root=(SELECT root FROM branch_roots WHERE block_id=" +
                         blob(id(fixture.a3)) + ") WHERE block_id=" + key);
    }
    for (const bool disk : {false, true}) {
        const auto corrupt = [&] {
            return std::make_unique<Node>(path, params, ChainstateMode::indexed_metadata, MempoolLimits{},
                                          unix_time, std::optional<RestartAnchor>{}, disk);
        };
        const auto rejection = failure(corrupt);
        require(rejection.storage && rejection.message.find("branch root differs") != std::string::npos,
                "a well-formed substituted inactive root is rejected by authenticated replay");
        observed_failure(corrupt, rejection, FailureStage::during_load, false);
        observed_failure(corrupt, rejection, FailureStage::during_load, true);
    }
    {
        Database database(path);
        database.execute("UPDATE branch_roots SET root=" + blob(original_root) + " WHERE block_id=" + key);
    }
    const auto pool = path / "mempool.dat";
    const bool present = std::filesystem::exists(pool);
    const auto original_pool = present ? read_file(pool, MAX_MEMPOOL_BYTES) : Bytes{};
    write_file_atomic(pool, Bytes{0xff, 0xff, 0xff, 0xff});
    for (const bool disk : {false, true}) {
        const auto after_load = [&] {
            return std::make_unique<Node>(path, params, ChainstateMode::indexed_metadata, MempoolLimits{},
                                          unix_time, std::optional<RestartAnchor>{}, disk);
        };
        const auto late = failure(after_load);
        require(!late.storage && late.message == "mempool count limit exceeded",
                "a real mempool failure occurs after the verified load completes");
        observed_failure(after_load, late, FailureStage::after_load, false);
        observed_failure(after_load, late, FailureStage::after_load, true);
    }
    if (present) write_file_atomic(pool, original_pool);
    else require(std::filesystem::remove(pool), "remove only the test-created damaged mempool file");
}

void invalid_observer(const std::filesystem::path& path, const Forks& fixture, const Chain& reference,
                      const Anchors& anchors) {
    for (const bool disk : {false, true}) {
        timing::Capture outer;
        outer.arm();
        timing::Capture inner;
        inner.arm();
        const auto begin = timing::Clock::now();
        auto node = std::make_unique<Node>(path, params, ChainstateMode::indexed_metadata,
                                          MempoolLimits{}, unix_time, anchors.prefix, disk);
        const auto end = timing::Clock::now();
        inner.stop(true);
        outer.stop(true);
        for (auto* capture : {&outer, &inner}) {
            require(!capture->result(begin, end).valid() && !capture->result(begin, end).successful(),
                    "overlapping observation invalidates measurement even when the real constructor returns");
            const auto workspaces = capture->workspaces(workspace_mask(disk));
            require(!workspaces.valid() && std::ranges::all_of(workspaces.connections,
                        [](auto* database) { return database == nullptr; }),
                    "invalid measurement exposes no handles to post-startup diagnostics");
        }
        identity(*node, fixture, reference, anchors.full, disk);
        node->verify();
        require(node->restart_anchor() == anchors.full,
                "an observer failure cannot poison or change the successfully validated Node");
        node.reset();
        require(inner.fully_closed() && outer.fully_closed(),
                "nested invalid observations still follow real workspace destruction");
    }
}
} // namespace

int main() {
    try {
        require_crypto();
        TemporaryDirectory temporary;
        const Forks fixture(KeyPair::generate(), KeyPair::generate());
        Chain reference(params);
        for (const auto* block : fixture.order()) reference.add(*block, now);
        const auto path = temporary.path / "startup";
        const auto anchors = seed(path, fixture);
        matrix(path, fixture, reference, anchors);
        rejection_paths(path, fixture, anchors);
        invalid_observer(path, fixture, reference, anchors);
        // Repaired primary data must still pass fresh ordinary and profiled opens.
        matrix(path, fixture, reference, anchors);
        std::cout << "startup timing integration: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
