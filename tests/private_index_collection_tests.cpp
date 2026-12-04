// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include "cupid/index_maintenance.hpp"
#include <iostream>
#include <utility>

void* operator new(std::size_t size) { return allocation_fault::allocate(size); }
void* operator new[](std::size_t size) { return allocation_fault::allocate(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try { return allocation_fault::allocate(size); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    try { return allocation_fault::allocate(size); } catch (...) { return nullptr; }
}
namespace {
void* aligned_allocation(std::size_t size, std::align_val_t alignment) {
    if (allocation_fault::enabled) {
        if (allocation_fault::remaining == 0) throw std::bad_alloc();
        --allocation_fault::remaining;
    }
    void* memory = nullptr;
    if (::posix_memalign(&memory, static_cast<std::size_t>(alignment), size == 0 ? 1 : size) != 0)
        throw std::bad_alloc();
    return memory;
}
}
void* operator new(std::size_t size, std::align_val_t alignment) { return aligned_allocation(size, alignment); }
void* operator new[](std::size_t size, std::align_val_t alignment) { return aligned_allocation(size, alignment); }
void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try { return aligned_allocation(size, alignment); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try { return aligned_allocation(size, alignment); } catch (...) { return nullptr; }
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete(void* memory, const std::nothrow_t&) noexcept { std::free(memory); }
void operator delete[](void* memory, const std::nothrow_t&) noexcept { std::free(memory); }
void operator delete(void* memory, std::align_val_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::align_val_t) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t, std::align_val_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept { std::free(memory); }
void operator delete(void* memory, std::align_val_t, const std::nothrow_t&) noexcept { std::free(memory); }
void operator delete[](void* memory, std::align_val_t, const std::nothrow_t&) noexcept { std::free(memory); }

namespace {
using namespace branch_test;

// Public APIs supply the authority. Captured handles only observe SQL and inject
// reached failures on the real connections, without a production test switch.
class Capture {
public:
    struct Entry { Capture* owner = nullptr; sqlite3* db = nullptr; };
    Capture() {
        require(!active_, "connection capture has one owner");
        active_ = this;
        if (sqlite3_auto_extension(reinterpret_cast<void (*)()>(opened)) != SQLITE_OK) {
            active_ = nullptr;
            throw Error("cannot capture private-index connections");
        }
    }
    ~Capture() {
        for (auto& entry : entries_) if (entry.db) {
            sqlite3_set_authorizer(entry.db, nullptr, nullptr);
            sqlite3_trace_v2(entry.db, 0, nullptr, nullptr);
        }
        sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(opened));
        active_ = nullptr;
    }
    Capture(const Capture&) = delete;
    Capture& operator=(const Capture&) = delete;
    sqlite3* table(const char* name) const {
        for (const auto& entry : entries_) {
            if (!entry.db) continue;
            sqlite3_stmt* statement = nullptr;
            const auto prepared = sqlite3_prepare_v2(entry.db,
                "SELECT 1 FROM sqlite_schema WHERE name=?1", -1, &statement, nullptr);
            int stepped = SQLITE_ERROR;
            if (prepared == SQLITE_OK && sqlite3_bind_text(statement, 1, name, -1, SQLITE_STATIC) == SQLITE_OK)
                stepped = sqlite3_step(statement);
            sqlite3_finalize(statement);
            if (prepared != SQLITE_OK || (stepped != SQLITE_ROW && stepped != SQLITE_DONE))
                throw Error("cannot inspect captured private-index connection");
            if (stepped == SQLITE_ROW) return entry.db;
        }
        return nullptr;
    }
    sqlite3* primary() const {
        const auto result = table("blocks");
        require(result != nullptr, "capture the primary connection");
        return result;
    }
    std::size_t live_count() const noexcept {
        return static_cast<std::size_t>(std::count_if(entries_.begin(), entries_.end(),
            [](const Entry& entry) { return entry.db != nullptr; }));
    }
    std::pair<std::size_t, std::size_t> sql_count() const noexcept { return {authorizations, statements}; }
    sqlite3* denied_database = nullptr;
    const char* denied_table = nullptr;
    std::size_t denials = 0;
    bool after_ack = false;
    std::size_t authorizations = 0, statements = 0;
    std::size_t late_sql = 0, late_statements = 0, late_closes = 0, late_opens = 0;
private:
    static int opened(sqlite3* db, char**, const sqlite3_api_routines*) noexcept {
        if (!active_ || active_->used_ == active_->entries_.size()) return SQLITE_ERROR;
        if (active_->after_ack) { ++active_->late_opens; return SQLITE_ERROR; }
        auto& entry = active_->entries_[active_->used_++];
        entry = {active_, db};
        const auto traced = sqlite3_trace_v2(db, SQLITE_TRACE_CLOSE | SQLITE_TRACE_STMT, trace, &entry);
        return traced == SQLITE_OK ? sqlite3_set_authorizer(db, authorize, &entry) : traced;
    }
    static int authorize(void* context, int action, const char* first,
                         const char*, const char*, const char*) noexcept {
        auto& entry = *static_cast<Entry*>(context);
        auto& capture = *entry.owner;
        ++capture.authorizations;
        if (capture.after_ack) { ++capture.late_sql; return SQLITE_DENY; }
        if (action == SQLITE_DELETE && entry.db == capture.denied_database &&
            first && capture.denied_table && std::string_view(first) == capture.denied_table) {
            ++capture.denials;
            return SQLITE_DENY;
        }
        return SQLITE_OK;
    }
    static int trace(unsigned event, void* context, void*, void*) noexcept {
        auto& entry = *static_cast<Entry*>(context);
        auto& capture = *entry.owner;
        if (event == SQLITE_TRACE_CLOSE) {
            if (capture.after_ack) ++capture.late_closes;
            entry.db = nullptr;
        } else if (event == SQLITE_TRACE_STMT) {
            ++capture.statements;
            if (capture.after_ack) ++capture.late_statements;
        }
        return 0;
    }
    inline static Capture* active_ = nullptr;
    std::array<Entry, 32> entries_{};
    std::size_t used_ = 0;
};

class Stored {
public:
    explicit Stored(const std::filesystem::path& path, const ConsensusParams& rules = params,
                    ChainstateMode mode = ChainstateMode::indexed_metadata, bool disk = true)
        : chain(rules), legacy(path, chain.tip(), rules.network), storage(path, rules) {
        storage.load(chain, legacy, mode, {}, disk);
    }
    ChainChange add(const Block& block, const std::function<void(const ChainUpdate&)>& policy = {}) {
        return storage.accept_block(chain, block, now, policy);
    }
    Chain chain;
    BlockLog legacy;
    Chainstate storage;
};

class CommitReentry {
public:
    CommitReentry(Capture& capture, Stored& stored)
        : capture_(capture), stored_(stored), primary_(capture.primary()) {
        sqlite3_commit_hook(primary_, invoke, this);
    }
    ~CommitReentry() { sqlite3_commit_hook(primary_, nullptr, nullptr); }
    std::size_t calls = 0;
    bool refused = false, unexpected = false, performed_sql = false;
private:
    static int invoke(void* context) noexcept {
        auto& self = *static_cast<CommitReentry*>(context);
        ++self.calls;
        const auto before = self.capture_.sql_count();
        try { (void)self.stored_.storage.collect_private_indexes(self.stored_.chain); }
        catch (const Error&) { self.refused = true; }
        catch (...) { self.unexpected = true; }
        self.performed_sql = self.capture_.sql_count() != before;
        return self.refused && !self.unexpected && !self.performed_sql ? 0 : 1;
    }
    Capture& capture_;
    Stored& stored_;
    sqlite3* primary_;
};

void activate(const std::filesystem::path& path, const ConsensusParams& rules = params) {
    Node node(path, rules, ChainstateMode::persistent_branches);
}
void seed(const std::filesystem::path& path, const Forks& fixture, bool branches = true) {
    Node node(path, params, ChainstateMode::persistent_branches);
    for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.a3, &fixture.a4})
        node.accept_block(*block, now);
    if (branches) for (const auto* block : {&fixture.b2, &fixture.b3, &fixture.b4})
        node.accept_block(*block, now);
}

void metadata_is(const Chain& actual, const Chain& expected) {
    require(actual.tip() == expected.tip() && actual.work() == expected.work() &&
            actual.genesis_id() == expected.genesis_id() && actual.selected_counts() == expected.selected_counts() &&
            actual.tip_header().height == expected.tip_header().height && actual.same_arrivals(expected),
            "snapshot preserves independent tip, work, counts, genesis and complete arrival order");
    const auto compare_entry = [&](const Hash& id) {
        const auto left = actual.entry(id), right = expected.entry(id);
        require(actual.contains(id) && encode_header(left.header) == encode_header(right.header) &&
                left.body_hash == right.body_hash && left.work == right.work &&
                actual.is_active(id) == expected.is_active(id),
                "snapshot preserves each accepted header, body commitment, work and active membership");
    };
    compare_entry(expected.genesis_id());
    expected.visit_arrivals(compare_entry);
    for (std::size_t ordinal = 0; ordinal < expected.arrival_count(); ++ordinal)
        require(actual.arrival_id(ordinal) == expected.arrival_id(ordinal), "every arrival ordinal remains exact");
    for (std::uint64_t height = 0; height <= expected.tip_header().height; ++height)
        require(actual.active_id(height) == expected.active_id(height), "every active-height binding remains exact");
    require(!actual.contains(Hash{}), "unrelated metadata absence remains authenticated");
    rejects("snapshot keeps its arrival boundary", [&] { (void)actual.arrival_id(expected.arrival_count()); });
    rejects("snapshot keeps its height boundary", [&] { (void)actual.active_id(expected.tip_header().height + 1); });
}

template<class Visit> void ledger_is(const Chain& actual, const Ledger& expected, Visit visit) {
    Ledger found;
    const auto counts = visit([&](const OutPoint& point, const Coin& value) {
        require(found.coins.emplace(point, value).second, "selected traversal emits each coin once");
    }, [&](const Hash& id) {
        require(found.transaction_ids.insert(id).second, "selected traversal emits each history ID once");
    });
    require(found == expected && counts == actual.selected_counts() &&
            counts == SelectedStateCounts{expected.coins.size(), expected.transaction_ids.size()},
            "collection preserves complete selected coins and history against an independent ledger");
}

void store_is(Stored& stored, const Chain& expected) {
    metadata_is(stored.chain, expected);
    ledger_is(stored.chain, expected.ledger(), [&](const auto& coins, const auto& history) {
        return stored.storage.visit_selected_state(stored.chain, coins, history);
    });
    std::set<Hash> owners{Hash{}};
    for (const auto& [point, value] : expected.ledger().coins) { (void)point; owners.insert(value.output.owner); }
    for (const auto& owner : owners) {
        Utxos found, wanted;
        for (const auto& [point, value] : expected.ledger().coins)
            if (value.output.owner == owner) wanted.emplace(point, value);
        stored.storage.for_owner_coins(stored.chain, owner, [&](const OutPoint& point, const Coin& value) {
            require(found.emplace(point, value).second, "owner traversal emits each outpoint once");
        });
        require(found == wanted, "owner traversal preserves both exact ranges and complete absence");
        std::size_t visits = 0;
        stored.storage.visit_owner_coins_while(stored.chain, owner, [&](const OutPoint& point, const Coin& value) {
            ++visits;
            require(!wanted.empty() && *wanted.begin() == std::pair<const OutPoint, Coin>{point, value},
                    "early-stop owner traversal starts at the first canonical outpoint");
            return false;
        });
        require(visits == (wanted.empty() ? 0U : 1U), "owner early stop does not visit an additional coin");
    }
    stored.storage.require_usable();
}

struct Space {
    std::uint64_t nodes = 0, bytes = 0, reusable = 0;
};
Space space(sqlite3* handle, const char* table) {
    Database database(handle);
    return {static_cast<std::uint64_t>(database.scalar("SELECT count(*) FROM " + std::string(table))),
        static_cast<std::uint64_t>(database.scalar("PRAGMA page_count")) *
            static_cast<std::uint64_t>(database.scalar("PRAGMA page_size")),
        static_cast<std::uint64_t>(database.scalar("PRAGMA freelist_count")) *
            static_cast<std::uint64_t>(database.scalar("PRAGMA page_size"))};
}
void report_is(const IndexCollectionReport& report, const Space& before, const Space& after) {
    require(report.nodes_retained == after.nodes && report.nodes_removed <= before.nodes &&
            report.nodes_removed == before.nodes - after.nodes,
            "collection report exactly accounts for retained and removed private rows");
    require(report.file_bytes_before == before.bytes && report.file_bytes_after == after.bytes &&
            report.reusable_bytes_before == before.reusable && report.reusable_bytes_after == after.reusable &&
            before.reusable <= before.bytes && after.reusable <= after.bytes,
            "reported logical and reusable bytes agree with SQLite page accounting");
}

template<class Collect>
PrivateIndexCollectionReport collect_checked(Capture& capture, const Chain& selected, Collect collect) {
    auto* primary = capture.primary();
    auto* owner = capture.table("owner_nodes");
    auto* metadata = capture.table("metadata_nodes");
    const auto owner_before = owner ? space(owner, "owner_nodes") : Space{};
    const auto metadata_before = metadata ? space(metadata, "metadata_nodes") : Space{};
    const auto primary_changes = sqlite3_total_changes64(primary);
    const auto tip = Database(primary).tip();
    const auto report = collect();
    require(report.owner.has_value() == (owner != nullptr) && report.metadata.has_value() == (metadata != nullptr),
            "collection reports only the enabled private indexes");
    if (owner) {
        report_is(*report.owner, owner_before, space(owner, "owner_nodes"));
        const auto coins = selected.selected_counts().coins;
        require(report.owner->nodes_retained == (coins == 0 ? 0 : 2 * coins - 1),
                "one published owner tree retains precisely its canonical compact-tree node count");
    }
    if (metadata) {
        report_is(*report.metadata, metadata_before, space(metadata, "metadata_nodes"));
        require(report.metadata->roots_verified != 0 && report.metadata->nodes_retained != 0,
                "metadata collection authenticates live roots including the active genesis binding");
    }
    require(sqlite3_total_changes64(primary) == primary_changes && Database(primary).tip() == tip && tip == selected.tip(),
            "private collection leaves the primary tip and mutation counter unchanged");
    require_closed(primary);
    return report;
}

PrivateIndexCollectionReport collect_checked(Capture& capture, Stored& stored) {
    return collect_checked(capture, stored.chain, [&] { return stored.storage.collect_private_indexes(stored.chain); });
}
template<class Action> void refuse_without_sql(Capture& capture, std::string_view label, Action action) {
    const auto before = capture.sql_count();
    rejects(label, action);
    require(capture.sql_count() == before, "invalid collection request performs no SQL preparation or execution");
}
struct Pinned {
    Chain actual;
    Chain expected;
};
void pinned_are(const std::vector<Pinned>& copies) {
    for (const auto& copy : copies) metadata_is(copy.actual, copy.expected);
}

void node_owner_pages(Node& node, const Chain& expected, const std::function<void()>& between_pages = {}) {
    Hash absent{};
    absent.back() = 1;
    std::set<Hash> distinct{absent};
    std::map<WatchUtxoKey, Coin> wanted;
    for (const auto& [point, value] : expected.ledger().coins) {
        distinct.insert(value.output.owner);
        wanted.emplace(WatchUtxoKey{value.output.owner, point}, value);
    }
    const std::vector<Hash> values(distinct.begin(), distinct.end());
    const WatchOwners owners(values);
    auto next = wanted.begin();
    std::optional<WatchUtxoCursor> cursor;
    bool collected = false;
    std::size_t pages = 0;
    do {
        const auto page = node.watch_utxos(owners, 2, cursor);
        require(page.tip == expected.tip() && page.tip_height == expected.tip_header().height &&
                page.owner_set == owners.commitment(), "wallet owner page keeps its selected-state binding");
        for (const auto& entry : page.entries) {
            require(next != wanted.end() && entry.key == next->first && entry.amount == next->second.output.amount &&
                    entry.height == next->second.height && entry.coinbase == next->second.coinbase,
                    "wallet pagination preserves every independent owner/outpoint value in order");
            ++next;
        }
        cursor = page.cursor;
        require(++pages <= wanted.size() + 1, "wallet pagination makes bounded progress");
        if (cursor && !collected && between_pages) { between_pages(); collected = true; }
    } while (cursor);
    require(next == wanted.end(), "wallet pagination includes the complete selected owner range");
    if (between_pages) require(collected, "idle collection occurs between two reached owner pages");
}

void enabled_modes(const std::filesystem::path& root, const Forks& fixture) {
    for (const bool indexed : {false, true}) for (const bool disk : {false, true}) {
        const auto path = root / (std::string(indexed ? "metadata" : "resident") + (disk ? "-disk" : "-ledger"));
        activate(path);
        Capture capture;
        Stored stored(path, params, indexed ? ChainstateMode::indexed_metadata : ChainstateMode::normal, disk);
        if (!indexed && !disk) {
            refuse_without_sql(capture, "collection requires an enabled private index", [&] {
                (void)stored.storage.collect_private_indexes(stored.chain);
            });
            stored.storage.require_usable();
        } else {
            const auto empty = collect_checked(capture, stored);
            require(!empty.owner || empty.owner->nodes_retained == 0, "empty selected owner tree has no nodes");
            const auto again = collect_checked(capture, stored);
            require((!again.owner || again.owner->nodes_removed == 0) &&
                    (!again.metadata || again.metadata->nodes_removed == 0), "unchanged collection removes no nodes");
        }
        require(stored.add(fixture.funding).tip_changed, "each mode accepts after collection or clean refusal");
        Chain expected(params);
        expected.add(fixture.funding, now);
        store_is(stored, expected);
        if (indexed || disk) (void)collect_checked(capture, stored);
    }
}

void node_history(const std::filesystem::path& path, const Forks& fixture) {
    activate(path);
    Capture capture;
    std::optional<Chain> survivor;
    Chain expected(params), survived_reference(params);
    std::shared_ptr<const LedgerDelta> owned_delta;
    {
        Node node(path, params, ChainstateMode::indexed_metadata, {}, unix_time, {}, true);
        std::vector<Pinned> copies;
        for (const auto* block : fixture.order()) {
            const auto change = node.accept_block(*block, now);
            const auto reference_change = expected.add(*block, now);
            require(change.added == reference_change.added && change.tip_changed == reference_change.tip_changed &&
                    expected.ledger() == fixture.states.at(expected.tip()),
                    "public Node acceptance agrees with independently specified fork ledgers");
            copies.push_back({node.chain(), expected});
            metadata_is(node.chain(), expected);
            ledger_is(node.chain(), expected.ledger(), [&](const auto& coins, const auto& history) {
                return node.visit_selected_state(coins, history);
            });
        }
        Chain assigned(params);
        assigned = copies.at(3).actual;
        Chain moved(std::move(assigned));
        assigned = copies.front().actual;
        assigned = std::move(moved);
        metadata_is(assigned, copies.at(3).expected);
        assigned = node.chain();
        const auto held = collect_checked(capture, node.chain(), [&] { return node.collect_private_indexes(); });
        pinned_are(copies);
        node_owner_pages(node, expected, [&] { (void)node.collect_private_indexes(); });
        copies.erase(copies.begin() + 4);
        (void)collect_checked(capture, node.chain(), [&] { return node.collect_private_indexes(); });
        pinned_are(copies);
        copies.clear();
        const auto released = collect_checked(capture, node.chain(), [&] { return node.collect_private_indexes(); });
        require(released.metadata->nodes_retained < held.metadata->nodes_retained && released.metadata->nodes_removed != 0,
                "releasing historical Chain versions makes their obsolete metadata paths reclaimable");
        const auto unchanged = collect_checked(capture, node.chain(), [&] { return node.collect_private_indexes(); });
        require(unchanged.owner->nodes_removed == 0 && unchanged.metadata->nodes_removed == 0,
                "a second unchanged combined collection is idempotent");
        metadata_is(node.chain(), expected);
        node.compare_replayed_state(expected);
        survivor = node.chain();
        survived_reference = expected;
        owned_delta = node.chain().delta(id(fixture.funding));
    }
    metadata_is(*survivor, survived_reference);
    require(*owned_delta == fixture.deltas.at(id(fixture.funding)), "owned undo handle survives its original Node");
    rejects("new historical undo lookup still needs the original store", [&] { (void)survivor->delta(id(fixture.funding)); });
    {
        Node reopened(path, params, ChainstateMode::indexed_metadata, {}, unix_time, {}, true);
        metadata_is(reopened.chain(), expected);
        ledger_is(reopened.chain(), expected.ledger(), [&](const auto& coins, const auto& history) {
            return reopened.visit_selected_state(coins, history);
        });
        node_owner_pages(reopened, expected);
        reopened.compare_replayed_state(expected);
    }
    survivor.reset();
}

void refusals_and_retry(const std::filesystem::path& path, const std::filesystem::path& foreign_path,
                        const Forks& fixture, const Hash& owner) {
    seed(path, fixture, false);
    seed(foreign_path, fixture, false);
    Capture capture;
    Stored stored(path), foreign(foreign_path);
    Chain expected(params);
    for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.a3, &fixture.a4}) expected.add(*block, now);
    const Pinned stale{stored.chain, expected};
    require(!stored.add(fixture.b2).tip_changed && !foreign.add(fixture.b2).tip_changed,
            "same-tip generation fixture adds a losing block to each independently owned index");
    expected.add(fixture.b2, now);
    require(stale.actual.tip() == stored.chain.tip() && stale.actual.arrival_count() < stored.chain.arrival_count(),
            "stale request has the selected tip but an older metadata generation");
    metadata_is(foreign.chain, expected);
    refuse_without_sql(capture, "same-tip stale metadata cannot authorize collection", [&] {
        (void)stored.storage.collect_private_indexes(stale.actual);
    });
    refuse_without_sql(capture, "equal foreign roots do not establish index ownership", [&] {
        (void)stored.storage.collect_private_indexes(foreign.chain);
    });
    refuse_without_sql(capture, "resident reference is not the owning loaded Chain", [&] {
        (void)stored.storage.collect_private_indexes(expected);
    });
    foreign.storage.require_usable();
    stored.storage.require_usable();
    std::optional<Chain> callback_copy;
    std::size_t refusals = 0;
    const auto refuse = [&] {
        refuse_without_sql(capture, "borrowed callback cannot collect either private index", [&] {
            (void)stored.storage.collect_private_indexes(stored.chain);
        });
        ++refusals;
    };
    stored.storage.with_coin_view(stored.chain, [&](const CoinView& view) {
        refuse();
        fixture.view_is(view, expected.ledger());
    });
    bool selected_seen = false;
    stored.storage.visit_selected_state(stored.chain, [&](const OutPoint&, const Coin&) {
        if (!selected_seen) { selected_seen = true; refuse(); }
    }, [](const Hash&) {});
    bool owner_seen = false;
    stored.storage.for_owner_coins(stored.chain, owner, [&](const OutPoint&, const Coin&) {
        if (!owner_seen) { owner_seen = true; callback_copy = stored.chain; refuse(); }
    });
    const auto visit_arrivals = [&](const Chain& chain) {
        bool seen = false;
        chain.visit_arrivals([&](const Hash&) {
            if (!seen) { seen = true; refuse(); }
        });
        require(seen, "arrival refusal runs within a reached visitor");
    };
    visit_arrivals(stored.chain);
    visit_arrivals(stale.actual);
    require(selected_seen && owner_seen && refusals == 5 && callback_copy.has_value(),
            "current and copied metadata, coin, owner and selected-state callbacks all refuse reentry");
    metadata_is(*callback_copy, expected);
    struct VisitorRefusal {};
    bool caught = false;
    try {
        stored.storage.for_owner_coins(stored.chain, owner,
            [](const OutPoint&, const Coin&) { throw VisitorRefusal{}; });
    } catch (const VisitorRefusal&) { caught = true; }
    require(caught, "ordinary owner callback preserves its exception type");
    caught = false;
    try { stored.chain.visit_arrivals([](const Hash&) { throw VisitorRefusal{}; }); }
    catch (const VisitorRefusal&) { caught = true; }
    require(caught, "ordinary arrival callback preserves its exception type");
    store_is(stored, expected);
    for (const auto* block : {&fixture.b3, &fixture.b4}) {
        stored.add(*block);
        expected.add(*block, now);
    }
    (void)collect_checked(capture, stored);
    unsigned policy_calls = 0;
    rejects("policy refusal abandons prepared leases", [&] {
        stored.add(fixture.b5, [&](const ChainUpdate& update) {
            ++policy_calls;
            require(update.tip_changed && update.disconnect.size() == 3 && update.connect.size() == 3,
                    "policy refusal reaches prepared winning paths");
            const auto old_first = update.disconnect.at(0), new_first = update.connect.at(0);
            refuse();
            require(update.disconnect.at(0) == old_first && update.connect.at(0) == new_first,
                    "reentrant collection refusal preserves captured paths");
            fixture.view_is(update.selected_view, fixture.states.at(id(fixture.b5)));
            throw Error("deliberate collection policy refusal");
        });
    }, "deliberate collection policy refusal");
    require(policy_calls == 1 && !stored.chain.contains(id(fixture.b5)),
            "refused canonical block is not published");
    store_is(stored, expected);
    const auto abandoned = collect_checked(capture, stored);
    require(abandoned.metadata->nodes_removed != 0, "idle collection reclaims abandoned metadata preparation");
    {
        CommitReentry reentry(capture, stored);
        require(stored.add(fixture.b5).tip_changed, "identical canonical winner can retry after collection");
        require(reentry.calls == 1 && reentry.refused && !reentry.unexpected && !reentry.performed_sql,
                "primary persistence rejects collection reentry without poisoning its successful commit");
    }
    expected.add(fixture.b5, now);
    store_is(stored, expected);
    (void)collect_checked(capture, stored);
    for (const auto* block : {&fixture.a5, &fixture.a6}) {
        stored.add(*block);
        expected.add(*block, now);
    }
    (void)collect_checked(capture, stored);
    store_is(stored, expected);
    metadata_is(stale.actual, stale.expected);
    Chain callback_reference = stale.expected;
    callback_reference.add(fixture.b2, now);
    metadata_is(*callback_copy, callback_reference);
}

void shorter_collection(const std::filesystem::path& path) {
    auto rules = params;
    rules.no_retarget = false;
    rules.retarget_interval = 2;
    rules.target_spacing = 10;
    Hash slow_owner{}, fast_owner{};
    slow_owner.back() = 2;
    fast_owner.back() = 3;
    Chain expected(rules);
    const auto dated = [&](const Hash& parent, std::uint64_t timestamp, const Hash& owner) {
        auto block = candidate(expected.header(parent), owner, timestamp);
        block.header.timestamp = timestamp;
        block.header.bits = required_bits(expected.validation_ancestry(parent), rules);
        block.header.nonce = 0;
        mine_header(block.header, rules);
        return block;
    };
    {
        Node initial(path, rules, ChainstateMode::persistent_branches);
        for (std::uint64_t height = 1; height <= 3; ++height) {
            const auto block = dated(expected.tip(), rules.genesis_timestamp + height * 80, slow_owner);
            initial.accept_block(block, now);
            expected.add(block, now);
        }
    }
    {
        Capture capture;
        Stored stored(path, rules);
        std::optional<Pinned> old{Pinned{stored.chain, expected}};
        const auto first = dated(expected.genesis_id(), rules.genesis_timestamp + 1, fast_owner);
        require(!stored.add(first).tip_changed && !expected.add(first, now).tip_changed,
                "shorter candidate first imports a losing genesis-adjacent prefix");
        (void)collect_checked(capture, stored);
        const auto second = dated(id(first), rules.genesis_timestamp + 2, fast_owner);
        require(stored.add(second).tip_changed && expected.add(second, now).tip_changed &&
                stored.chain.tip_header().height == 2 && stored.chain.work() > old->actual.work(),
                "shorter higher-work branch wins through indexed preparation");
        const auto held = collect_checked(capture, stored);
        store_is(stored, expected);
        metadata_is(old->actual, old->expected);
        require(old->actual.active_id(3) == old->expected.tip(), "pinned old version retains the removed active height");
        rejects("current shorter version has no stale active height", [&] { (void)stored.chain.active_id(3); });
        old.reset();
        const auto released = collect_checked(capture, stored);
        require(released.metadata->nodes_removed != 0 && released.metadata->nodes_retained < held.metadata->nodes_retained,
                "removed-height bindings become collectible only after their last snapshot is released");
        store_is(stored, expected);
    }
    Stored reopened(path, rules);
    store_is(reopened, expected);
    reopened.storage.verify_branch_state(expected);
}

void private_failure(const std::filesystem::path& path, const Forks& fixture,
                     bool metadata_failure, bool commit_veto) {
    seed(path, fixture);
    Chain expected = fixture.before_win();
    {
        Capture capture;
        Stored stored(path);
        for (const auto* block : {&fixture.b5, &fixture.a5, &fixture.a6}) {
            stored.add(*block);
            expected.add(*block, now);
        }
        auto* primary = capture.primary();
        auto* owner = capture.table("owner_nodes");
        auto* target = metadata_failure ? capture.table("metadata_nodes") : owner;
        const auto* target_table = metadata_failure ? "metadata_nodes" : "owner_nodes";
        require(owner && target, "failure fixture captures the actual private collection connection");
        const auto before = space(target, target_table);
        const auto owner_before = space(owner, "owner_nodes");
        const auto primary_changes = sqlite3_total_changes64(primary);
        const auto compact_owner_nodes = 2 * expected.ledger().coins.size() - 1;
        require(owner_before.nodes > compact_owner_nodes, "live updates leave reached owner garbage before the injected fault");
        if (commit_veto) {
            CommitHook hook(target, true);
            rejects("private collection commit veto requires reopen", [&] {
                (void)stored.storage.collect_private_indexes(stored.chain);
            });
            require(hook.calls == 1, "private commit fault reaches the collection transaction's real commit");
        } else {
            capture.denied_database = target;
            capture.denied_table = target_table;
            rejects("private sweep SQL denial requires reopen", [&] {
                (void)stored.storage.collect_private_indexes(stored.chain);
            });
            capture.denied_database = nullptr;
            capture.denied_table = nullptr;
            require(capture.denials == 1, "SQL fault reaches deletion from the intended private node table");
        }
        require(space(target, target_table).nodes == before.nodes && sqlite3_get_autocommit(target) != 0,
                "failed private collection rolls back its sweep and closes its transaction");
        if (metadata_failure)
            require(space(owner, "owner_nodes").nodes == compact_owner_nodes,
                    "owner collection may commit before a separate metadata collection fails");
        require(sqlite3_total_changes64(primary) == primary_changes && Database(primary).tip() == expected.tip(),
                "private collection failure never mutates primary state");
        Database(primary).ledger(expected.ledger());
        require_closed(primary);
        rejects("collection failure leaves the owning store unavailable", [&] { stored.storage.require_usable(); });
        refuse_without_sql(capture, "failed collection cannot continue with guessed private authority", [&] {
            (void)stored.storage.collect_private_indexes(stored.chain);
        });
    }
    Stored reopened(path);
    store_is(reopened, expected);
    reopened.storage.verify_branch_state(expected);
}

class PublicationGuard {
public:
    PublicationGuard(Capture& capture, sqlite3* primary) : capture_(capture), primary_(primary) {
        sqlite3_wal_hook(primary_, committed, this);
    }
    ~PublicationGuard() { stop(); }
    void stop() noexcept {
        if (!primary_) return;
        capture_.after_ack = false;
        sqlite3_wal_hook(primary_, nullptr, nullptr);
        sqlite3_wal_autocheckpoint(primary_, 1000);
        primary_ = nullptr;
    }
    std::size_t calls = 0, guarded = 0;
private:
    static int committed(void* context, sqlite3*, const char*, int) noexcept {
        auto& self = *static_cast<PublicationGuard*>(context);
        ++self.calls;
        self.guarded = self.capture_.live_count();
        self.capture_.after_ack = true;
        allocation_fault::enabled = true;
        allocation_fault::remaining = 0;
        return SQLITE_OK;
    }
    Capture& capture_;
    sqlite3* primary_;
};

enum class Publication { extension, losing, batch, reorganization };
void publication_boundary(const std::filesystem::path& path, const Forks& fixture, Publication publication) {
    const bool reorganization = publication == Publication::reorganization;
    seed(path, fixture, reorganization);
    Capture capture;
    Stored stored(path);
    Chain expected(params);
    for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.a3, &fixture.a4}) expected.add(*block, now);
    if (reorganization) {
        for (const auto* block : {&fixture.b2, &fixture.b3, &fixture.b4}) expected.add(*block, now);
        rejects("abandoned plan precedes guarded publication", [&] {
            stored.add(fixture.b5, [](const ChainUpdate&) { throw Error("abandoned metadata lease"); });
        }, "abandoned metadata lease");
    }
    (void)collect_checked(capture, stored);
    const Block& candidate_block = reorganization ? fixture.b5 :
        publication == Publication::extension ? fixture.a5 : fixture.b2;
    const std::array batch{fixture.b2, fixture.b3};
    // No Chain copy pins the old version here: publication retires its last
    // owning lease while the WAL guard also covers any abandoned plan lifetime.
    PublicationGuard guard(capture, capture.primary());
    ChainChange result;
    std::size_t accepted = 0;
    {
        allocation_fault::Scope allocations;
        if (publication == Publication::batch)
            accepted = stored.storage.accept_losing_batch(stored.chain, batch, now);
        else result = stored.add(candidate_block);
    }
    const auto live = capture.live_count();
    guard.stop();
    require(guard.calls == 1 && guard.guarded == live && live >= 4 &&
            capture.late_sql == 0 && capture.late_statements == 0 && capture.late_closes == 0 && capture.late_opens == 0,
            "publication retires leases without allocation, SQL execution, opening or closing a connection after ACK");
    if (publication == Publication::batch) {
        require(accepted == batch.size(), "guarded losing batch publishes its complete prepared metadata version");
        for (const auto& block : batch) expected.add(block, now);
    } else {
        const auto reference_change = expected.add(candidate_block, now);
        require(result.added && result.tip_changed == reference_change.tip_changed,
                "guarded ordinary or fork publication matches the reference selection");
    }
    require(capture.table("metadata_nodes") && capture.table("owner_nodes") && capture.table("verified"),
            "WAL guard covers metadata, owner and root-authority connections");
    if (reorganization) require(capture.table("reorg_nodes"), "winning guard includes the retained reorganization workspace");
    store_is(stored, expected);
    (void)collect_checked(capture, stored);
}

void primary_outcome(const std::filesystem::path& path, const Forks& fixture, bool durable) {
    seed(path, fixture);
    Chain expected = fixture.before_win();
    {
        Capture capture;
        Stored stored(path);
        (void)collect_checked(capture, stored);
        const auto old_tip = stored.chain.tip();
        if (durable) {
            WalHook hook(capture.primary(), WalAction::fail_acknowledgement);
            rejects("lost primary acknowledgement follows successful private collection", [&] { stored.add(fixture.b5); });
            require(hook.calls == 1, "lost acknowledgement reaches an actual primary WAL commit");
        } else {
            CommitHook hook(capture.primary(), true);
            rejects("primary commit veto follows successful private collection", [&] { stored.add(fixture.b5); });
            require(hook.calls == 1, "primary commit veto reaches its intended boundary");
        }
        require(stored.chain.tip() == old_tip && !stored.chain.contains(id(fixture.b5)),
                "failed primary acknowledgement withholds the new Chain lease and selected tip");
        refuse_without_sql(capture, "collection cannot infer the outcome of failed primary acknowledgement", [&] {
            (void)stored.storage.collect_private_indexes(stored.chain);
        });
        require_closed(capture.primary());
    }
    if (durable) expected.add(fixture.b5, now);
    Stored reopened(path);
    store_is(reopened, expected);
    reopened.storage.verify_branch_state(expected);
}

} // namespace

int main() {
    try {
        require_crypto();
        TemporaryDirectory temporary;
        const auto alice = KeyPair::generate(), bob = KeyPair::generate();
        const Forks fixture(alice, bob);
        enabled_modes(temporary.path / "modes", fixture);
        node_history(temporary.path / "history", fixture);
        refusals_and_retry(temporary.path / "refusals", temporary.path / "foreign", fixture, alice.owner());
        shorter_collection(temporary.path / "shorter");
        for (const bool metadata : {false, true}) for (const bool commit : {false, true}) {
            const auto name = std::string(metadata ? "metadata" : "owner") + (commit ? "-commit" : "-sql");
            private_failure(temporary.path / name, fixture, metadata, commit);
        }
        unsigned publication = 0;
        for (const auto kind : {Publication::extension, Publication::losing, Publication::batch, Publication::reorganization})
            publication_boundary(temporary.path / ("publication-" + std::to_string(publication++)), fixture, kind);
        primary_outcome(temporary.path / "primary-veto", fixture, false);
        primary_outcome(temporary.path / "primary-lost-ack", fixture, true);
        std::cout << "private index collection: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
