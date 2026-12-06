// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/node.hpp"
#include <sqlite3.h>
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <new>
#include <source_location>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>

namespace {
using namespace cupid;
std::size_t checks = 0;
void require(bool condition, std::string_view label) {
    if (!condition) throw Error("test failed: " + std::string(label));
    ++checks;
}
template<class Function> void rejects(std::string_view label, Function function,
                                     std::string_view reason = {}) {
    try { function(); }
    catch (const Error& error) {
        if (!reason.empty() && std::string_view(error.what()).find(reason) == std::string_view::npos)
            throw Error("wrong rejection for " + std::string(label) + ": " + error.what());
        ++checks;
        return;
    }
    throw Error("accepted invalid case: " + std::string(label));
}
template<class Function> void operational_rejection(std::string_view label, Function function) {
    try { function(); }
    catch (const CoinViewError&) { ++checks; return; }
    catch (const Error& error) {
        throw Error("untyped storage failure for " + std::string(label) + ": " + error.what());
    }
    throw Error("accepted failed lookup: " + std::string(label));
}
template<class Function> void consensus_rejection(std::string_view label, Function function) {
    try { function(); }
    catch (const CoinViewError& error) {
        throw Error("invalidity became a storage failure for " + std::string(label) + ": " + error.what());
    }
    catch (const Error&) { ++checks; return; }
    throw Error("accepted invalid consensus case: " + std::string(label));
}
void append_integer(Bytes& bytes, std::uint64_t value, std::size_t width) {
    for (std::size_t i = 0; i < width; ++i) bytes.push_back(static_cast<Byte>(value >> (8 * i)));
}
Bytes stored_point(const OutPoint& point) {
    Bytes bytes(point.txid.begin(), point.txid.end());
    append_integer(bytes, point.index, 4);
    return bytes;
}
Bytes stored_coin(const Coin& coin) {
    Bytes bytes;
    append_integer(bytes, coin.output.amount, 8);
    append_integer(bytes, coin.output.scheme, 2);
    bytes.insert(bytes.end(), coin.output.owner.begin(), coin.output.owner.end());
    append_integer(bytes, coin.height, 8);
    append_integer(bytes, coin.coinbase ? 1 : 0, 1);
    return bytes;
}
class TemporaryDirectory {
public:
    TemporaryDirectory() {
        char name[] = "/tmp/cupidcoin-storage-XXXXXX";
        const auto* result = ::mkdtemp(name);
        if (!result) throw Error("cannot create storage test directory");
        path = result;
    }
    ~TemporaryDirectory() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    std::filesystem::path path;
};
class Database {
public:
    explicit Database(const std::filesystem::path& directory) {
        if (sqlite3_open_v2((directory / "chainstate.sqlite").c_str(), &handle,
                            SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK)
            throw Error("cannot open test database");
    }
    ~Database() { sqlite3_close(handle); }
    void execute(const char* sql) {
        if (sqlite3_exec(handle, sql, nullptr, nullptr, nullptr) != SQLITE_OK)
            throw Error("test SQL: " + std::string(sqlite3_errmsg(handle)));
    }
    sqlite3_int64 scalar(const char* sql) {
        sqlite3_stmt* statement = nullptr;
        if (sqlite3_prepare_v2(handle, sql, -1, &statement, nullptr) != SQLITE_OK)
            throw Error("cannot prepare test query");
        const auto status = sqlite3_step(statement);
        const auto value = sqlite3_column_int64(statement, 0);
        sqlite3_finalize(statement);
        if (status != SQLITE_ROW) throw Error("missing test query value");
        return value;
    }
    Bytes bytes(const std::string& sql) {
        sqlite3_stmt* statement = nullptr;
        if (sqlite3_prepare_v2(handle, sql.c_str(), -1, &statement, nullptr) != SQLITE_OK)
            throw Error("cannot prepare test byte query");
        const auto cleanup = [](sqlite3_stmt* value) { sqlite3_finalize(value); };
        const std::unique_ptr<sqlite3_stmt, decltype(cleanup)> owned(statement, cleanup);
        if (sqlite3_step(statement) != SQLITE_ROW || sqlite3_column_type(statement, 0) != SQLITE_BLOB)
            throw Error("missing test byte value");
        const auto size = sqlite3_column_bytes(statement, 0);
        const auto* value = static_cast<const Byte*>(sqlite3_column_blob(statement, 0));
        if (size == 0) return {};
        if (!value) throw Error("cannot read test byte value");
        return Bytes(value, value + size);
    }
    void replace_block(const Block& block) {
        const auto bytes = encode_block(block);
        const auto id = block_id(block.header);
        const auto checksum = tagged_hash("CupidCoin/chainstate-block/v1", bytes);
        sqlite3_stmt* statement = nullptr;
        const auto sql = "UPDATE blocks SET id=?1,body=?2,body_hash=?3 WHERE arrival=(SELECT max(arrival) FROM blocks)";
        if (sqlite3_prepare_v2(handle, sql, -1, &statement, nullptr) != SQLITE_OK)
            throw Error("cannot prepare corrupt block fixture");
        sqlite3_bind_blob(statement, 1, id.data(), static_cast<int>(id.size()), SQLITE_TRANSIENT);
        sqlite3_bind_blob(statement, 2, bytes.data(), static_cast<int>(bytes.size()), SQLITE_TRANSIENT);
        sqlite3_bind_blob(statement, 3, checksum.data(), static_cast<int>(checksum.size()), SQLITE_TRANSIENT);
        const auto result = sqlite3_step(statement);
        sqlite3_finalize(statement);
        if (result != SQLITE_DONE) throw Error("cannot store corrupt block fixture");
    }
    void replace_body(const Hash& id, const Block& block) {
        const auto bytes = encode_block(block);
        const auto checksum = tagged_hash("CupidCoin/chainstate-block/v1", bytes);
        sqlite3_stmt* statement = nullptr;
        if (sqlite3_prepare_v2(handle, "UPDATE blocks SET body=?1,body_hash=?2 WHERE id=?3", -1,
                               &statement, nullptr) != SQLITE_OK)
            throw Error("cannot prepare body fixture");
        sqlite3_bind_blob(statement, 1, bytes.data(), static_cast<int>(bytes.size()), SQLITE_TRANSIENT);
        sqlite3_bind_blob(statement, 2, checksum.data(), static_cast<int>(checksum.size()), SQLITE_TRANSIENT);
        sqlite3_bind_blob(statement, 3, id.data(), static_cast<int>(id.size()), SQLITE_TRANSIENT);
        const auto result = sqlite3_step(statement);
        sqlite3_finalize(statement);
        if (result != SQLITE_DONE || sqlite3_changes(handle) != 1) throw Error("cannot replace body fixture");
    }
    void put_coin_bytes(const OutPoint& point, std::span<const Byte> value) {
        const auto key = stored_point(point);
        Bytes committed = key;
        committed.insert(committed.end(), value.begin(), value.end());
        const auto checksum = tagged_hash("CupidCoin/chainstate-coin/v1", committed);
        const auto sql = "INSERT OR REPLACE INTO coins(outpoint,value,checksum) VALUES(X'" + hex(key) +
            "',X'" + hex(value) + "',X'" + hex(checksum) + "')";
        execute(sql.c_str());
    }
    void put_coin(const OutPoint& point, const Coin& coin) { put_coin_bytes(point, stored_coin(coin)); }
    void set_tip(const Hash& tip) {
        execute(("UPDATE metadata SET value=X'" + hex(tip) + "' WHERE key='tip'").c_str());
    }
    void checkpoint(bool blocked, const std::source_location& location = std::source_location::current()) {
        // A new connection must open its pager before the checkpoint API can
        // distinguish WAL from its initial, unopened journal mode.
        (void)scalar("SELECT count(*) FROM sqlite_schema");
        int frames = -1;
        int completed = -1;
        const auto result = sqlite3_wal_checkpoint_v2(handle, "main", SQLITE_CHECKPOINT_TRUNCATE,
                                                     &frames, &completed);
        const auto detail = " at line " + std::to_string(location.line()) +
            " (rc=" + std::to_string(result) + ", frames=" + std::to_string(frames) +
            ", completed=" + std::to_string(completed) + ")";
        if (blocked) require(result == SQLITE_BUSY && frames > 0,
                             "active view pins the earlier WAL snapshot" + detail);
        else require(result == SQLITE_OK && frames == 0 && completed == 0,
                     "finished view releases all WAL readers and statements" + detail);
    }
    sqlite3* handle = nullptr;
};

Block candidate(const Chain& chain, const Hash& parent, const Hash& owner,
                std::uint64_t extra_nonce, std::size_t outputs = 1) {
    Block block;
    const auto headers = chain.validation_ancestry(parent);
    block.header.network = chain.params().network;
    block.header.previous = parent;
    block.header.height = headers.back().height + 1;
    block.header.timestamp = std::max(headers.back().timestamp, median_time(headers)) + 1 + extra_nonce;
    block.header.bits = required_bits(headers, chain.params());
    Transaction reward;
    reward.network = chain.params().network;
    reward.coinbase = true;
    reward.coinbase_height = block.header.height;
    reward.coinbase_nonce = extra_nonce;
    const auto total = subsidy(block.header.height, chain.params());
    const auto portion = total / outputs;
    for (std::size_t index = 0; index < outputs; ++index)
        reward.outputs.push_back({index + 1 == outputs ? total - portion * (outputs - 1) : portion,
                                  ML_DSA_65, owner});
    block.transactions.push_back(reward);
    block.header.merkle = merkle_root(block.transactions);
    mine_header(block.header, chain.params());
    return block;
}

class StoredChain {
public:
    StoredChain(const std::filesystem::path& directory, const ConsensusParams& params)
        : chain(params), legacy(directory, chain.tip(), params.network), storage(directory, params) {
        storage.load(chain, legacy, ChainstateMode::normal);
    }
    void add(const Block& block, std::uint64_t now) {
        storage.accept_block(chain, block, now);
    }
    Chain chain;
    BlockLog legacy;
    Chainstate storage;
};

Transaction signed_spend(const OutPoint& point, const Coin& coin, const KeyPair& key,
                         const Hash& owner, Amount fee) {
    Transaction transaction;
    transaction.inputs.push_back({point, 0xffffffffU, key.public_key(), {}});
    transaction.outputs.push_back({coin.output.amount - fee, ML_DSA_65, owner});
    transaction.inputs.front().signature = key.sign(signing_message(transaction, 0, {coin.output}));
    return transaction;
}

void remine(Block& block, const ConsensusParams& params) {
    block.header.merkle = merkle_root(block.transactions);
    block.header.nonce = 0;
    mine_header(block.header, params);
}

void persistent_consensus_view(const std::filesystem::path& directory, const KeyPair& alice,
                               const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto now = params.genesis_timestamp + 100'000;
    std::optional<Coin> retained;
    Coin retained_expected;
    {
        StoredChain fixture(directory, params);
        fixture.storage.with_coin_view(fixture.chain.tip(), [&](const CoinView& view) {
            require(view.empty() && !view.coin({Hash{}, 0}) && !view.contains_transaction(Hash{}),
                    "fresh SQL view has neither coins nor historical identifiers");
            require(validate_block_delta(genesis_block(params), {}, view, params, now) == LedgerDelta{},
                    "configured genesis validates against an empty SQL view");
        });
        const auto funding = candidate(fixture.chain, fixture.chain.tip(), alice.owner(), 1, 2);
        fixture.add(funding, now);
        const auto funding_id = transaction_id(funding.transactions.front());
        const OutPoint spent{funding_id, 0};
        const OutPoint untouched{funding_id, 1};
        const Coin input{{25 * COIN, ML_DSA_65, alice.owner()}, 1, true};
        retained_expected = input;
        auto payment = signed_spend(spent, input, alice, bob.owner(), 1000);
        payment.outputs = {{10 * COIN, ML_DSA_65, bob.owner()},
                           {15 * COIN - 1000, ML_DSA_65, alice.owner()}};
        payment.inputs.front().signature = alice.sign(signing_message(payment, 0, {input.output}));
        const auto payment_id = transaction_id(payment);
        const OutPoint intermediate{payment_id, 0};
        const Coin intermediate_coin{{10 * COIN, ML_DSA_65, bob.owner()}, 2, false};
        const auto child = signed_spend(intermediate, intermediate_coin, bob, alice.owner(), 2000);
        const auto child_id = transaction_id(child);
        auto block = candidate(fixture.chain, fixture.chain.tip(), alice.owner(), 2);
        block.transactions.front().outputs.front().amount = 50 * COIN + 3000;
        block.transactions.push_back(payment);
        block.transactions.push_back(child);
        remine(block, params);
        const auto reward_id = transaction_id(block.transactions.front());
        LedgerDelta expected;
        expected.spent.emplace(spent, input);
        expected.created.emplace(OutPoint{reward_id, 0},
                                 Coin{{50 * COIN + 3000, ML_DSA_65, alice.owner()}, 2, true});
        expected.created.emplace(OutPoint{payment_id, 1},
                                 Coin{{15 * COIN - 1000, ML_DSA_65, alice.owner()}, 2, false});
        expected.created.emplace(OutPoint{child_id, 0},
                                 Coin{{10 * COIN - 2000, ML_DSA_65, alice.owner()}, 2, false});
        expected.transaction_ids = {reward_id, payment_id, child_id};
        const auto ancestry = fixture.chain.validation_ancestry(fixture.chain.tip());
        fixture.storage.with_coin_view(fixture.chain.tip(), [&](const CoinView& view) {
            retained = view.coin(untouched);
            require(retained == input && view.coin(spent) == input && !view.coin({funding_id, 2}),
                    "SQL coin lookup returns complete owned metadata and explicit absence");
            require(view.contains_transaction(funding_id) && !view.contains_transaction(payment_id) && !view.empty(),
                    "SQL history queries distinguish confirmed and new transactions");
            require(check_transaction(payment, view, 2, params) == 1000,
                    "real signed SQL-backed payment returns its independently specified fee");
            require(validate_block_delta(block, ancestry, view, params, now) == expected,
                    "SQL-backed chained spends produce the independently specified net delta");
            consensus_rejection("unconfirmed child has no confirmed parent", [&] {
                (void)check_transaction(child, view, 2, params);
            });
            auto reversed = block;
            std::swap(reversed.transactions[1], reversed.transactions[2]);
            remine(reversed, params);
            consensus_rejection("SQL-backed block rejects forward references", [&] {
                (void)validate_block_delta(reversed, ancestry, view, params, now);
            });
            auto invalid = block;
            invalid.transactions.back().inputs.front().signature.front() ^= 1;
            remine(invalid, params);
            consensus_rejection("SQL-backed block rejects a late invalid signature", [&] {
                (void)validate_block_delta(invalid, ancestry, view, params, now);
            });
            require(view.coin(spent) == input && !view.coin(intermediate) &&
                    !view.contains_transaction(child_id) && retained == input,
                    "successful and failed validation leave the SQL parent and owned result unchanged");
        });
        fixture.add(block, now);
        fixture.storage.with_coin_view(fixture.chain.tip(), [&](const CoinView& view) {
            require(!view.coin(spent) && !view.coin(intermediate) && view.coin(untouched) == input,
                    "persisted delta consumes only the parent input and cancels the in-block output");
            for (const auto& [point, coin] : expected.created)
                require(view.coin(point) == coin, "persisted SQL output matches the specified coin");
            for (const auto& id : expected.transaction_ids)
                require(view.contains_transaction(id), "persisted SQL history includes every block transaction");
            consensus_rejection("persisted transaction cannot be accepted twice", [&] {
                (void)check_transaction(payment, view, 3, params);
            });
        });
    }
    require(retained == retained_expected, "returned coin survives the view, store and database connection");
}

void history_only_view(const std::filesystem::path& directory, const KeyPair& alice) {
    ConsensusParams params;
    const auto now = params.genesis_timestamp + 100'000;
    StoredChain fixture(directory, params);
    auto block = candidate(fixture.chain, fixture.chain.tip(), alice.owner(), 1);
    block.transactions.front().outputs.clear();
    remine(block, params);
    fixture.add(block, now);
    const auto id = transaction_id(block.transactions.front());
    fixture.storage.with_coin_view(fixture.chain.tip(), [&](const CoinView& view) {
        require(!view.coin({id, 0}) && view.contains_transaction(id) && !view.empty(),
                "valid empty coinbase leaves history without coins and is not an empty ledger");
        consensus_rejection("history-only parent cannot masquerade as empty genesis state", [&] {
            (void)validate_block_delta(genesis_block(params), {}, view, params, now);
        });
    });
}

struct CallerFailure { const void* identity; };

void snapshot_view(const std::filesystem::path& directory, const KeyPair& alice) {
    ConsensusParams params;
    const auto now = params.genesis_timestamp + 100'000;
    StoredChain fixture(directory, params);
    const auto funding = candidate(fixture.chain, fixture.chain.tip(), alice.owner(), 1);
    fixture.add(funding, now);
    const auto tip = fixture.chain.tip();
    const auto id = transaction_id(funding.transactions.front());
    const OutPoint point{id, 0};
    const Coin original{funding.transactions.front().outputs.front(), 1, true};
    auto changed = original;
    --changed.output.amount;
    Hash later_tip = tip;
    later_tip.front() ^= 1;
    Hash later_id = id;
    later_id.front() ^= 1;
    Database writer(directory);
    writer.execute("PRAGMA wal_autocheckpoint=0");
    bool called = false;
    operational_rejection("wrong expected tip prevents a callback", [&] {
        fixture.storage.with_coin_view(later_tip, [&](const CoinView&) { called = true; });
    });
    require(!called, "tip mismatch is rejected before exposing a view");
    std::optional<Coin> retained;
    fixture.storage.with_coin_view(tip, [&](const CoinView& view) {
        // The first coin lookup follows an external commit: the metadata read
        // must already have established the snapshot before invoking this callback.
        writer.execute("BEGIN IMMEDIATE");
        writer.put_coin(point, changed);
        writer.execute(("DELETE FROM transaction_ids WHERE id=X'" + hex(id) + "'").c_str());
        writer.execute(("INSERT INTO transaction_ids(id) VALUES(X'" + hex(later_id) + "')").c_str());
        writer.set_tip(later_tip);
        writer.execute("COMMIT");
        retained = view.coin(point);
        require(retained == original && view.contains_transaction(id) &&
                !view.contains_transaction(later_id) && !view.empty(),
                "tip, coin and history reads share the snapshot established before the callback");
        --changed.output.amount;
        writer.put_coin(point, changed);
        require(view.coin(point) == original && retained == original,
                "further WAL commits cannot change a scoped view or its owned result");
        writer.checkpoint(true);
    });
    writer.checkpoint(false);
    operational_rejection("old expected tip is stale in a later scope", [&] {
        fixture.storage.with_coin_view(tip, [](const CoinView&) {});
    });
    fixture.storage.with_coin_view(later_tip, [&](const CoinView& view) {
        require(view.coin(point) == changed && !view.contains_transaction(id) &&
                view.contains_transaction(later_id),
                "a fresh scope observes the later committed coin, history and tip");
    });
    int marker = 0;
    try {
        fixture.storage.with_coin_view(later_tip, [&](const CoinView& view) {
            require(view.coin(point) == changed, "exception fixture starts in the current snapshot");
            --changed.output.amount;
            writer.put_coin(point, changed);
            writer.checkpoint(true);
            throw CallerFailure{&marker};
        });
        throw Error("callback exception was swallowed");
    } catch (const CallerFailure& error) {
        require(error.identity == &marker, "callback exception retains its type and identity");
    }
    writer.checkpoint(false);
    try {
        fixture.storage.with_coin_view(later_tip, [](const CoinView&) { throw std::bad_alloc(); });
        throw Error("allocation exception was swallowed");
    } catch (const std::bad_alloc&) { ++checks; }
    writer.checkpoint(false);
    writer.execute("BEGIN IMMEDIATE");
    writer.put_coin(point, original);
    writer.execute(("DELETE FROM transaction_ids WHERE id=X'" + hex(later_id) + "'").c_str());
    writer.execute(("INSERT INTO transaction_ids(id) VALUES(X'" + hex(id) + "')").c_str());
    writer.set_tip(tip);
    writer.execute("COMMIT");
    const auto next = candidate(fixture.chain, tip, alice.owner(), 2);
    fixture.storage.with_coin_view(tip, [&](const CoinView& view) {
        rejects("nested view is rejected", [&] {
            fixture.storage.with_coin_view(tip, [](const CoinView&) {});
        });
        rejects("commit cannot mutate an active view", [&] { fixture.add(next, now); });
        rejects("load cannot mutate an active view", [&] {
            fixture.storage.load(fixture.chain, fixture.legacy, ChainstateMode::normal);
        });
        require(view.coin(point) == original && view.contains_transaction(id) && fixture.chain.tip() == tip,
                "caught reentrant operations preserve the active snapshot and unpoisoned store");
    });
    fixture.add(next, now);
    require(fixture.chain.tip() == block_id(next.header), "normal commit succeeds after the read scope closes");
    writer.checkpoint(false);
}

void corrupt_coin_view(const std::filesystem::path& directory, const KeyPair& alice) {
    ConsensusParams params;
    const auto now = params.genesis_timestamp + 100'000;
    StoredChain fixture(directory, params);
    const auto funding = candidate(fixture.chain, fixture.chain.tip(), alice.owner(), 1);
    fixture.add(funding, now);
    const OutPoint point{transaction_id(funding.transactions.front()), 0};
    const Coin original{funding.transactions.front().outputs.front(), 1, true};
    Database writer(directory);
    writer.execute("PRAGMA ignore_check_constraints=ON");
    const auto lookup = [&] {
        fixture.storage.with_coin_view(fixture.chain.tip(), [&](const CoinView& view) { (void)view.coin(point); });
    };
    for (const char* sql : {"UPDATE coins SET checksum=zeroblob(48)",
                            "UPDATE coins SET checksum=zeroblob(47)",
                            "UPDATE coins SET checksum=printf('%048d',0)",
                            "UPDATE coins SET value=printf('%067d',0)",
                            "UPDATE coins SET value=1"}) {
        writer.execute(sql);
        operational_rejection("coin storage type, checksum and length are checked", lookup);
        writer.put_coin(point, original);
    }
    auto invalid = stored_coin(original);
    invalid.pop_back();
    writer.put_coin_bytes(point, invalid);
    operational_rejection("checksummed truncated coin encoding", lookup);
    invalid = stored_coin(original);
    invalid.push_back(0);
    writer.put_coin_bytes(point, invalid);
    operational_rejection("checksummed oversized coin encoding", lookup);
    for (const auto field : {0, 8, 10, 66}) {
        invalid = stored_coin(original);
        if (field == 0) std::fill_n(invalid.begin(), 8, Byte{0});
        else if (field == 10) std::fill_n(invalid.begin() + 10, 48, Byte{0});
        else invalid[static_cast<std::size_t>(field)] = 2;
        writer.put_coin_bytes(point, invalid);
        operational_rejection("checksummed invalid coin fields", lookup);
    }
    writer.put_coin(point, original);
    for (const char* sql : {"UPDATE metadata SET value=zeroblob(47) WHERE key='tip'",
                            "UPDATE metadata SET value=printf('%048d',0) WHERE key='tip'"}) {
        writer.execute(sql);
        bool called = false;
        operational_rejection("malformed persisted tip is operational", [&] {
            fixture.storage.with_coin_view(fixture.chain.tip(), [&](const CoinView&) { called = true; });
        });
        require(!called, "malformed tip is rejected before the callback");
        writer.set_tip(fixture.chain.tip());
    }
    fixture.storage.with_coin_view(fixture.chain.tip(), [&](const CoinView& view) {
        require(view.coin(point) == original, "corrected rows can be read after nonpoisoning failures");
    });
    writer.checkpoint(false);
}

void submission_view_failure(const std::filesystem::path& directory, const KeyPair& alice,
                             const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto now = params.genesis_timestamp + 100'000;
    Hash retry_id{};
    {
        Node node(directory, params);
        const auto first = node.mine(alice.owner(), now);
        const auto second = node.mine(alice.owner(), now + 1);
        const OutPoint first_point{transaction_id(first.transactions.front()), 0};
        const OutPoint second_point{transaction_id(second.transactions.front()), 0};
        const Coin first_coin{first.transactions.front().outputs.front(), 1, true};
        const Coin second_coin{second.transactions.front().outputs.front(), 2, true};
        const auto pending = signed_spend(first_point, first_coin, alice, bob.owner(), 1000);
        const auto retry = signed_spend(second_point, second_coin, alice, bob.owner(), 2000);
        node.submit(pending);
        const auto saved = read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES);
        const auto pending_bytes = encode_transaction(pending);
        const auto tip = node.chain().tip();
        const auto ledger = node.chain().ledger();
        Database writer(directory);
        const auto unchanged = [&] {
            require(node.pending().size() == 1 && encode_transaction(node.pending().front()) == pending_bytes &&
                    read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == saved &&
                    node.chain().tip() == tip && node.chain().ledger() == ledger,
                    "failed SQL-backed submission preserves memory, pending file and selected ledger");
        };
        writer.execute(("UPDATE coins SET checksum=zeroblob(48) WHERE outpoint=X'" +
                        hex(stored_point(second_point)) + "'").c_str());
        operational_rejection("submission reads persistent coin checksums", [&] { node.submit(retry); });
        unchanged();
        writer.put_coin(second_point, second_coin);
        writer.set_tip(Hash{});
        operational_rejection("submission rejects an unexpected persisted tip", [&] { node.submit(retry); });
        unchanged();
        writer.set_tip(tip);
        retry_id = node.submit(retry);
        require(retry_id == transaction_id(retry) && node.pending().size() == 2,
                "valid submission can be retried after a recoverable lookup failure");
        writer.checkpoint(false);
    }
    Node reopened(directory, params);
    require(reopened.pending().size() == 2 &&
            std::any_of(reopened.pending().begin(), reopened.pending().end(),
                        [&](const Transaction& tx) { return transaction_id(tx) == retry_id; }),
            "successful retry persists alongside the earlier pending payment");
    reopened.verify();
}

void restart_and_reorg(const std::filesystem::path& directory, const KeyPair& alice,
                      const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto now = params.genesis_timestamp + 100'000;
    Hash expected_tip{};
    Hash side_tip{};
    Ledger expected;
    Work expected_work{};
    std::size_t stored = 0;
    Bytes legacy;
    {
        Node node(directory, params);
        legacy = read_file(directory / "blocks.log", 1024);
        require(!node.loaded_chainstate() && node.replayed_blocks() == 0,
                "new database imports empty legacy source");
        require(!node.startup_storage_report(), "initial import has no cached scan report");
    }
    {
        Node node(directory, params);
        StartupStorageReport empty_report;
        empty_report.tip = node.chain().genesis_id();
        require(node.loaded_chainstate() && node.startup_storage_report() == empty_report,
                "genesis-only cached startup reports zero stored payloads and rows");
        for (std::uint64_t height = 0; height < 8; ++height) node.mine(alice.owner(), now + height);
        const auto fork = node.chain().tip();
        node.submit(node.payment(alice, bob.owner(), COIN, 1000));
        node.mine(alice.owner(), now + 8);
        node.mine(alice.owner(), now + 9);
        auto side = candidate(node.chain(), fork, bob.owner(), 100);
        node.accept_block(side, now);
        side_tip = block_id(side.header);
        expected_tip = node.chain().tip();
        expected = node.chain().ledger();
        expected_work = node.chain().work();
        stored = node.chain().arrival_order().size();
        node.verify();
    }
    require(read_file(directory / "blocks.log", 1024) == legacy,
            "accepted blocks have one authoritative store and leave legacy bytes unchanged");
    {
        Node node(directory, params);
        require(node.loaded_chainstate() && node.replayed_blocks() == 0,
                "ordinary startup skips historical consensus replay");
        require(node.chain().tip() == expected_tip && node.chain().ledger() == expected &&
                node.chain().work() == expected_work && node.chain().contains(side_tip),
                "startup restores active state and a side branch");
        const auto report = node.startup_storage_report();
        require(report && report->tip == expected_tip && report->block_records == stored &&
                report->block_records > node.chain().tip_header().height,
                "startup scan counts active and inactive blocks without genesis");
        {
            Database database(directory);
            require(report->body_bytes == static_cast<std::uint64_t>(
                        database.scalar("SELECT sum(length(body)) FROM blocks")) &&
                    report->undo_bytes == static_cast<std::uint64_t>(
                        database.scalar("SELECT sum(length(undo)) FROM blocks")) &&
                    report->largest_record_payload_bytes == static_cast<std::uint64_t>(
                        database.scalar("SELECT max(length(body)+length(undo)) FROM blocks")),
                    "startup report agrees with independently queried stored payload lengths");
            require(report->selected_coins == static_cast<std::uint64_t>(
                        database.scalar("SELECT count(*) FROM coins")) &&
                    report->selected_transaction_ids == static_cast<std::uint64_t>(
                        database.scalar("SELECT count(*) FROM transaction_ids")),
                    "startup report counts verified selected rows");
        }
        auto next = candidate(node.chain(), side_tip, bob.owner(), 101);
        node.accept_block(next, now);
        next = candidate(node.chain(), block_id(next.header), bob.owner(), 102);
        require(node.accept_block(next, now).tip_changed,
                "persisted side branch can reorganize after restart");
        require(node.pending().size() == 1, "reorg restores a disconnected signed payment");
        require(node.startup_storage_report() == report,
                "report remains bound to the original startup after a reorganization");
        node.verify();
        expected_tip = node.chain().tip();
        expected = node.chain().ledger();
        expected_work = node.chain().work();
        stored = node.chain().arrival_order().size();
    }
    {
        Node node(directory, params, ChainstateMode::reindex);
        require(!node.loaded_chainstate() && node.replayed_blocks() == stored,
                "explicit reindex fully validates every stored branch");
        require(!node.startup_storage_report(), "reindex has no cached scan report");
        require(node.chain().tip() == expected_tip && node.chain().ledger() == expected &&
                node.chain().work() == expected_work && node.pending().size() == 1,
                "reindex reproduces tip, work, ledger and pending payment");
        node.verify();
    }
    {
        Node node(directory, params);
        require(node.loaded_chainstate() && node.replayed_blocks() == 0 &&
                node.chain().tip() == expected_tip && node.chain().ledger() == expected,
                "reindexed state survives another cached restart");
        require(node.startup_storage_report() &&
                node.startup_storage_report()->tip == expected_tip &&
                node.startup_storage_report()->block_records == stored,
                "subsequent cached startup reports the new selected tip and stored history");
    }
    auto wrong = params;
    ++wrong.coinbase_maturity;
    rejects("complete consensus parameter binding", [&] { Node bad(directory, wrong); }, "parameter set");
    wrong = params;
    ++wrong.max_future_seconds;
    rejects("timestamp parameter binding", [&] { Node bad(directory, wrong); }, "parameter set");
    require(stored > 10, "fixture contains both active and inactive accepted blocks");
}

void owned_body_reads(const std::filesystem::path& directory, const KeyPair& alice,
                     const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto now = params.genesis_timestamp + 100'000;
    Block retained_payment;
    Block retained_side;
    Bytes payment_bytes;
    Bytes side_bytes;
    Hash payment_id{};
    Hash side_id{};
    {
        Node node(directory, params);
        node.mine(alice.owner(), now);
        const auto parent = node.mine(alice.owner(), now + 1);
        const auto parent_id = block_id(parent.header);
        node.submit(node.payment(alice, bob.owner(), COIN, 1000));
        const auto paid = node.mine(alice.owner(), now + 2);
        payment_id = block_id(paid.header);
        payment_bytes = encode_block(paid);
        require(paid.transactions.size() == 2 && !paid.transactions[1].inputs[0].signature.empty(),
                "body lifetime fixture contains a real signature");
        const auto side = candidate(node.chain(), parent_id, bob.owner(), 10);
        side_id = block_id(side.header);
        node.accept_block(side, now);
        side_bytes = encode_block(side);
        retained_payment = node.block(payment_id);
        retained_side = node.block(side_id);
        const auto& header = node.chain().header(payment_id);
        const auto encoded_header = encode_header(header);
        require(encode_block(node.block(node.chain().genesis_id())) == encode_block(genesis_block(params)),
                "genesis body is available without a database row");
        for (std::uint64_t i = 0; i < 4; ++i) {
            node.mine(alice.owner(), now + 20 + i);
            require(encode_block(node.block(side_id)) == side_bytes && encode_header(header) == encoded_header,
                    "later reads and additions preserve old bodies and header references");
        }
        require(encode_block(retained_payment) == payment_bytes && encode_block(retained_side) == side_bytes,
                "owned body values survive later reads");
        rejects("unknown body identifier", [&] { (void)node.block(Hash{}); }, "unknown block");
        node.verify();
    }
    require(encode_block(retained_payment) == payment_bytes && encode_block(retained_side) == side_bytes,
            "owned signed and side-branch bodies survive node destruction");
    {
        Node reopened(directory, params);
        require(reopened.loaded_chainstate() && reopened.replayed_blocks() == 0 &&
                encode_block(reopened.block(payment_id)) == payment_bytes &&
                encode_block(reopened.block(side_id)) == side_bytes,
                "cached startup retains body access for active and inactive branches");
        reopened.verify();
    }
}

void live_body_corruption(const std::filesystem::path& directory, const KeyPair& alice) {
    ConsensusParams params;
    const auto now = params.genesis_timestamp + 100'000;
    Node node(directory, params);
    const auto original = node.mine(alice.owner(), now);
    const auto id = block_id(original.header);
    const auto bytes = encode_block(original);
    const auto ledger = node.chain().ledger();
    Database database(directory);
    database.execute("UPDATE blocks SET body_hash=zeroblob(48)");
    rejects("on-demand body checksum", [&] { (void)node.block(id); }, "block checksum");
    database.replace_body(id, original);

    auto changed_body = original;
    ++changed_body.transactions.front().coinbase_nonce;
    database.replace_body(id, changed_body);
    rejects("coherent stored checksum still matches loaded index", [&] { (void)node.block(id); }, "loaded chain index");
    database.replace_body(id, original);

    auto changed_header = original;
    ++changed_header.header.nonce;
    database.replace_body(id, changed_header);
    rejects("on-demand body identity", [&] { (void)node.block(id); }, "identity");
    database.replace_body(id, original);

    database.execute("PRAGMA ignore_check_constraints=ON; UPDATE blocks SET body=zeroblob(4194305)");
    rejects("on-demand body size bound", [&] { (void)node.block(id); }, "exceeds byte limit");
    database.replace_body(id, original);
    database.execute("CREATE TEMP TABLE saved_blocks AS SELECT * FROM blocks; DELETE FROM blocks");
    rejects("missing body does not fall back to memory", [&] { (void)node.block(id); }, "body is missing");
    database.execute("INSERT INTO blocks SELECT * FROM saved_blocks; DROP TABLE saved_blocks");
    require(node.chain().tip() == id && node.chain().ledger() == ledger && encode_block(node.block(id)) == bytes,
            "body read failures leave the selected in-memory state unchanged");
    node.verify();
}

void reorg_body_failure(const std::filesystem::path& directory, const KeyPair& alice,
                       const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto now = params.genesis_timestamp + 100'000;
    Node node(directory, params);
    const auto first = node.mine(alice.owner(), now);
    const auto second = node.mine(alice.owner(), now + 1);
    const auto second_id = block_id(second.header);
    const auto alternative = candidate(node.chain(), block_id(first.header), bob.owner(), 10);
    node.accept_block(alternative, now);
    const auto extension = candidate(node.chain(), block_id(alternative.header), bob.owner(), 11);
    const auto extension_id = block_id(extension.header);
    node.submit(node.payment(alice, bob.owner(), COIN, 1000));
    const auto pending = encode_transaction(node.pending().front());
    const auto mempool = read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES);
    const auto old_ledger = node.chain().ledger();
    const auto arrivals = node.chain().arrival_order();
    Database database(directory);
    database.execute("UPDATE blocks SET body_hash=zeroblob(48) WHERE arrival=2");
    const auto row_count = database.scalar("SELECT count(*) FROM blocks");
    const auto tip_query = "SELECT count(*) FROM metadata WHERE key='tip' AND value=X'" + hex(second_id) + "'";
    rejects("reorg checks disconnected bodies before commit", [&] { node.accept_block(extension, now); },
            "block checksum");
    require(node.chain().tip() == second_id && node.chain().ledger() == old_ledger &&
            node.chain().arrival_order() == arrivals && !node.chain().contains(extension_id),
            "failed reorg body read publishes no block or ledger change");
    require(node.pending().size() == 1 && encode_transaction(node.pending().front()) == pending &&
            read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == mempool,
            "failed reorg body read preserves pending transactions and their file");
    require(database.scalar("SELECT count(*) FROM blocks") == row_count && database.scalar(tip_query.c_str()) == 1,
            "failed reorg body read does not start a durable chain update");
    database.replace_body(second_id, second);
    require(node.accept_block(extension, now).tip_changed && node.chain().tip() == extension_id,
            "reorg can be retried after restoring the disconnected body");
    node.verify();
}

void coordinated_body_validation(const std::filesystem::path& directory, const KeyPair& alice) {
    ConsensusParams params;
    const auto now = params.genesis_timestamp + 100'000;
    const auto genesis = block_id(genesis_block(params).header);
    Block next;
    {
        Chain chain(params);
        BlockLog legacy(directory, genesis, params.network);
        Chainstate storage(directory, params);
        storage.load(chain, legacy, ChainstateMode::normal);
        next = candidate(chain, chain.tip(), alice.owner(), 1);
        auto changed = next;
        --changed.transactions.front().outputs.front().amount;
        rejects("public acceptance validates the body before persistence", [&] {
            storage.accept_block(chain, changed, now);
        }, "commitment");
        require(chain.tip() == genesis && chain.arrival_order().empty() && chain.ledger().coins.empty(),
                "invalid body never publishes in-memory state");
        Database database(directory);
        require(database.scalar("SELECT count(*) FROM blocks") == 0 &&
                database.scalar("SELECT count(*) FROM coins") == 0,
                "invalid body never becomes durable");
        require(storage.accept_block(chain, next, now).added, "valid body remains retryable after rejection");
        const auto ledger = chain.ledger();
        rejects("known header cannot accept changed canonical bytes", [&] {
            storage.accept_block(chain, changed, now);
        });
        require(chain.tip() == block_id(next.header) && chain.ledger() == ledger &&
                    chain.arrival_order().size() == 1 && database.scalar("SELECT count(*) FROM blocks") == 1,
                "altered known body preserves complete live and durable state");
    }
    Node reopened(directory, params);
    require(reopened.chain().tip() == block_id(next.header) && !reopened.accept_block(next, now).added,
            "reopening retains the valid body and recognizes its idempotent retry");
    reopened.verify();
}

void corruption_and_reindex(const std::filesystem::path& directory, const KeyPair& alice) {
    ConsensusParams params;
    const auto now = params.genesis_timestamp + 100'000;
    Hash expected_tip{};
    Ledger expected;
    Block last;
    {
        Node node(directory, params);
        node.mine(alice.owner(), now);
        last = node.mine(alice.owner(), now + 1);
        expected_tip = node.chain().tip();
        expected = node.chain().ledger();
    }
    {
        Database database(directory);
        database.execute("PRAGMA ignore_check_constraints=ON; UPDATE coins SET value=X'00'");
    }
    rejects("derived CHECK constraint corruption is rejected", [&] { Node bad(directory, params); }, "integrity");
    {
        Node repaired(directory, params, ChainstateMode::reindex);
        require(repaired.chain().ledger() == expected, "reindex repairs derived rows before its final integrity check");
        repaired.verify();
    }
    {
        Database database(directory);
        database.execute("UPDATE blocks SET undo=zeroblob(length(undo)) WHERE arrival=1");
    }
    rejects("corrupt undo is rejected on startup", [&] { Node bad(directory, params); }, "undo checksum");
    {
        Node repaired(directory, params, ChainstateMode::reindex);
        require(repaired.chain().tip() == expected_tip && repaired.chain().ledger() == expected,
                "reindex repairs derived undo from independently checked block bodies");
        repaired.verify();
    }
    {
        Database database(directory);
        database.execute("DELETE FROM coins WHERE outpoint=(SELECT min(outpoint) FROM coins)");
    }
    rejects("missing UTXO is rejected", [&] { Node bad(directory, params); }, "UTXO");
    {
        Node repaired(directory, params, ChainstateMode::reindex);
        require(repaired.chain().ledger() == expected, "reindex restores missing UTXO");
    }
    {
        Database database(directory);
        database.execute("UPDATE coins SET checksum=zeroblob(48)");
    }
    rejects("coin checksum is checked", [&] { Node bad(directory, params); }, "coin checksum");
    { Node repaired(directory, params, ChainstateMode::reindex); repaired.verify(); }
    {
        Database database(directory);
        database.execute("DELETE FROM transaction_ids WHERE id=(SELECT min(id) FROM transaction_ids)");
    }
    rejects("missing transaction history is rejected", [&] { Node bad(directory, params); }, "transaction history");
    { Node repaired(directory, params, ChainstateMode::reindex); repaired.verify(); }
    {
        Database database(directory);
        database.execute("UPDATE metadata SET value=zeroblob(48) WHERE key='tip'");
    }
    rejects("corrupt selected tip is rejected", [&] { Node bad(directory, params); }, "selected tip");
    { Node repaired(directory, params, ChainstateMode::reindex); repaired.verify(); }
    {
        Database database(directory);
        database.execute("PRAGMA user_version=999");
    }
    rejects("unknown schema version is rejected", [&] { Node bad(directory, params); }, "version");
    { Database database(directory); database.execute("PRAGMA user_version=2"); }
    {
        Database database(directory);
        database.execute("UPDATE blocks SET body_hash=zeroblob(48) WHERE arrival=2");
    }
    rejects("body corruption is rejected", [&] { Node bad(directory, params); }, "block checksum");
    rejects("reindex cannot trust a corrupt canonical body", [&] {
        Node bad(directory, params, ChainstateMode::reindex);
    }, "block checksum");
    {
        Database database(directory);
        database.replace_block(last);
    }
    { Node restored(directory, params); restored.verify(); }
    ++last.transactions.front().outputs.front().amount;
    last.header.merkle = merkle_root(last.transactions);
    last.header.nonce = 0;
    mine_header(last.header, params);
    { Database database(directory); database.replace_block(last); }
    rejects("checksummed source cannot bypass reindex consensus", [&] {
        Node bad(directory, params, ChainstateMode::reindex);
    }, "exceeds subsidy");
}

void atomic_legacy_import(const std::filesystem::path& directory, const KeyPair& alice) {
    ConsensusParams params;
    const auto now = params.genesis_timestamp + 100'000;
    Chain fixture(params);
    const auto first = candidate(fixture, fixture.tip(), alice.owner(), 1);
    fixture.add(first, now);
    auto invalid = candidate(fixture, fixture.tip(), alice.owner(), 2);
    ++invalid.transactions.front().outputs.front().amount;
    invalid.header.merkle = merkle_root(invalid.transactions);
    mine_header(invalid.header, params);
    {
        BlockLog log(directory, block_id(genesis_block(params).header), params.network);
        log.append(first);
        log.append(invalid);
    }
    const auto source = read_file(directory / "blocks.log", MAX_BLOCK_BYTES);
    rejects("legacy import validates all records", [&] { Node bad(directory, params); }, "exceeds subsidy");
    {
        Database database(directory);
        require(database.scalar("SELECT count(*) FROM blocks") == 0 &&
                database.scalar("SELECT count(*) FROM coins") == 0 &&
                database.scalar("SELECT count(*) FROM transaction_ids") == 0,
                "failed migration rolls back every imported row");
    }
    require(read_file(directory / "blocks.log", MAX_BLOCK_BYTES) == source,
            "failed import preserves complete source records");
    rejects("failed migration remains retryable and refuses same invalid record",
            [&] { Node bad(directory, params); }, "exceeds subsidy");
}

void rejects_unchanged_store(const std::filesystem::path& directory, const ConsensusParams& params,
                            std::string_view label, std::string_view reason) {
    const auto file = directory / "chainstate.sqlite";
    const auto original = read_file(file, MAX_BLOCK_BYTES);
    const auto legacy = read_file(directory / "blocks.log", MAX_BLOCK_BYTES);
    const auto marker = directory / "chainstate.required";
    const bool marked = std::filesystem::exists(marker);
    const auto marker_bytes = marked ? read_file(marker, 1024) : Bytes{};
    const auto wal = directory / "chainstate.sqlite-wal";
    const bool wal_present = std::filesystem::exists(wal);
    const auto wal_bytes = wal_present ? read_file(wal, MAX_BLOCK_BYTES) : Bytes{};
    for (const auto mode : {ChainstateMode::normal, ChainstateMode::reindex}) {
        rejects(label, [&] { Node rejected(directory, params, mode); }, reason);
        require(read_file(file, MAX_BLOCK_BYTES) == original,
                "rejected format leaves database bytes unchanged");
        require(std::filesystem::exists(wal) == wal_present &&
                    (!wal_present || read_file(wal, MAX_BLOCK_BYTES) == wal_bytes),
                "rejected format preserves existing WAL bytes");
        require(read_file(directory / "blocks.log", MAX_BLOCK_BYTES) == legacy,
                "rejected format leaves the legacy journal unchanged");
        require(std::filesystem::exists(marker) == marked &&
                    (!marked || read_file(marker, 1024) == marker_bytes),
                "rejected format preserves marker state");
    }
}

void missing_authoritative_store(const std::filesystem::path& directory, const KeyPair& alice) {
    ConsensusParams params;
    Hash tip{};
    {
        Node node(directory, params);
        node.mine(alice.owner(), params.genesis_timestamp + 1);
        tip = node.chain().tip();
    }
    const auto database = directory / "chainstate.sqlite";
    const auto backup = directory / "closed-database-backup";
    std::filesystem::rename(database, backup);
    rejects("missing database cannot silently replay a frozen legacy source", [&] {
        Node missing(directory, params);
    }, "missing or empty");
    require(!std::filesystem::exists(database), "missing required database is not recreated");
    write_file_new(database, {});
    rejects("empty database cannot reset a migrated node", [&] {
        Node empty(directory, params, ChainstateMode::reindex);
    }, "missing or empty");
    require(std::filesystem::file_size(database) == 0, "invalid authoritative file stays available for investigation");
    {
        Database empty(directory);
        empty.execute("VACUUM");
    }
    require(std::filesystem::file_size(database) != 0, "empty SQLite fixture contains a valid database header");
    rejects_unchanged_store(directory, params, "empty SQLite schema cannot reset authoritative history", "schema");
    {
        Database malformed(directory);
        malformed.execute("CREATE TABLE unrelated(value INTEGER)");
    }
    rejects_unchanged_store(directory, params, "unrecognized schema cannot replace authoritative history", "schema");
    std::filesystem::remove(database);
    std::filesystem::copy_file(backup, database);
    {
        Database malformed(directory);
        malformed.execute("PRAGMA journal_mode=DELETE; DROP TABLE blocks; CREATE TABLE blocks(unrelated INTEGER)");
    }
    rejects_unchanged_store(directory, params, "recognized version still requires the complete block schema", "arrival");
    std::filesystem::remove(database);
    for (const auto* sql : {
            "PRAGMA journal_mode=DELETE; UPDATE metadata SET value=X'00' WHERE key='legacy_size'",
            "PRAGMA journal_mode=DELETE; UPDATE metadata SET value=zeroblob(8) WHERE key='legacy_size'"}) {
        std::filesystem::copy_file(backup, database);
        { Database malformed(directory); malformed.execute(sql); }
        rejects_unchanged_store(directory, params, "frozen journal metadata is required before opening the store", "legacy journal length");
        std::filesystem::remove(database);
    }
    std::filesystem::copy_file(backup, database);
    {
        Database unfinished(directory);
        unfinished.execute("PRAGMA journal_mode=DELETE; DELETE FROM blocks; DELETE FROM coins;"
                           "DELETE FROM transaction_ids;"
                           "UPDATE metadata SET value=(SELECT value FROM metadata WHERE key='genesis') WHERE key='tip';"
                           "UPDATE metadata SET value=X'00' WHERE key='ready';"
                           "UPDATE metadata SET value=zeroblob(8) WHERE key='legacy_size'");
    }
    rejects_unchanged_store(directory, params, "authoritative marker cannot return to an unfinished import", "completed import");
    std::filesystem::remove(database);
    std::filesystem::rename(backup, database);
    Node restored(directory, params);
    require(restored.chain().tip() == tip, "restoring complete closed database recovers accepted history");
    restored.verify();
}

void rejected_wal_metadata(const std::filesystem::path& directory, const KeyPair& alice) {
    ConsensusParams params;
    Hash tip{};
    {
        Node node(directory, params);
        node.mine(alice.owner(), params.genesis_timestamp + 1);
        tip = node.chain().tip();
    }
    const auto child = ::fork();
    if (child < 0) throw Error("cannot fork invalid WAL metadata test");
    if (child == 0) {
        try {
            Database database(directory);
            database.execute("PRAGMA synchronous=FULL; UPDATE metadata SET value=X'00' WHERE key='ready'");
            ::_exit(88);
        } catch (...) { ::_exit(90); }
    }
    int status = 0;
    if (::waitpid(child, &status, 0) != child) throw Error("cannot wait for invalid WAL metadata test");
    require(WIFEXITED(status) && WEXITSTATUS(status) == 88,
            "invalid import metadata commits to WAL before the process exits");
    require(std::filesystem::file_size(directory / "chainstate.sqlite-wal") != 0,
            "invalid metadata fixture retains an uncheckpointed WAL");
    rejects_unchanged_store(directory, params, "invalid import in WAL is rejected before checkpointing", "completed import");
    { Database repaired(directory); repaired.execute("UPDATE metadata SET value=X'01' WHERE key='ready'"); }
    Node restored(directory, params);
    require(restored.chain().tip() == tip, "repairing the fixture metadata preserves its accepted history");
    restored.verify();
}

void migration_boundary_recovery(const std::filesystem::path& base, const KeyPair& alice) {
    ConsensusParams params;
    Chain fixture(params);
    const auto first = candidate(fixture, fixture.tip(), alice.owner(), 1);
    const auto tip = block_id(first.header);
    unsigned index = 0;
    for (const auto mode : {ChainstateMode::normal, ChainstateMode::reindex}) {
        const auto directory = base / ("migration-boundary-" + std::to_string(index++));
        {
            BlockLog legacy(directory, block_id(genesis_block(params).header), params.network);
            legacy.append(first);
        }
        const auto child = ::fork();
        if (child < 0) throw Error("cannot fork migration boundary test");
        if (child == 0) {
            try {
                BlockLog lock(directory, block_id(genesis_block(params).header), params.network);
                Chainstate initialized(directory, params);
                ::_exit(88); // Leave the schema commit in WAL without a closing checkpoint.
            } catch (...) { ::_exit(90); }
        }
        int status = 0;
        if (::waitpid(child, &status, 0) != child) throw Error("cannot wait for migration boundary test");
        require(WIFEXITED(status) && WEXITSTATUS(status) == 88,
                "process exits after schema commit before beginning legacy import");
        require(std::filesystem::file_size(directory / "chainstate.sqlite-wal") != 0,
                "schema recovery fixture retains an uncheckpointed WAL");
        require(!std::filesystem::exists(directory / "chainstate.required"),
                "schema-only fixture has no completed migration marker");
        {
            Node resumed(directory, params, mode);
            require(resumed.chain().tip() == tip && resumed.replayed_blocks() == 1,
                    "schema-only interrupted import replays its intact source");
            resumed.verify();
        }
        const auto legacy = read_file(directory / "blocks.log", MAX_BLOCK_BYTES);
        std::filesystem::remove(directory / "chainstate.required");
        {
            Node committed(directory, params, mode);
            require(committed.chain().tip() == tip && committed.chain().arrival_order().size() == 1,
                    "committed import survives interruption before marker publication");
            require(committed.replayed_blocks() == (mode == ChainstateMode::reindex ? 1U : 0U),
                    "committed import follows the requested validation mode");
            committed.verify();
        }
        require(std::filesystem::exists(directory / "chainstate.required") &&
                    read_file(directory / "blocks.log", MAX_BLOCK_BYTES) == legacy,
                "completed import republishes its marker and preserves its source");
        std::filesystem::remove(directory / "chainstate.required");
        {
            Database inconsistent(directory);
            inconsistent.execute("PRAGMA journal_mode=DELETE; UPDATE metadata SET value=X'00' WHERE key='ready'");
        }
        rejects_unchanged_store(directory, params, "unfinished import cannot contain committed rows", "incomplete chainstate import");
    }
    const auto unknown = base / "unknown-unmarked-schema";
    {
        BlockLog legacy(unknown, block_id(genesis_block(params).header), params.network);
        write_file_new(unknown / "chainstate.sqlite", {});
        Database malformed(unknown);
        malformed.execute("CREATE TABLE unrelated(value INTEGER)");
    }
    rejects_unchanged_store(unknown, params, "unmarked foreign schema is not initialized", "schema");
}

void frozen_legacy_source(const std::filesystem::path& base, const KeyPair& alice) {
    ConsensusParams params;
    const auto now = params.genesis_timestamp + 100'000;
    const auto directory = base / "frozen";
    Hash tip{};
    {
        Node node(directory, params);
        node.mine(alice.owner(), now);
        tip = node.chain().tip();
    }
    const auto legacy_file = directory / "blocks.log";
    auto bytes = cupid::read_file(legacy_file, MAX_BLOCK_BYTES);
    const auto original = bytes;
    bytes[0] ^= 1;
    write_file_atomic(legacy_file, bytes);
    {
        Node node(directory, params);
        require(node.chain().tip() == tip, "obsolete legacy prologue damage does not block authoritative state");
        node.verify();
    }
    { Node reindexed(directory, params, ChainstateMode::reindex); reindexed.verify(); }
    require(cupid::read_file(legacy_file, MAX_BLOCK_BYTES) == bytes,
            "authoritative open preserves obsolete source bytes");
    write_file_atomic(legacy_file, original);
    Chain old_chain(params);
    const auto old_block = candidate(old_chain, old_chain.tip(), alice.owner(), 2);
    {
        BlockLog old_writer(directory, block_id(genesis_block(params).header), params.network);
        old_writer.append(old_block);
    }
    const auto appended = cupid::read_file(legacy_file, MAX_BLOCK_BYTES);
    rejects("older writes cannot be silently ignored", [&] { Node stale(directory, params); }, "legacy journal changed");
    rejects("reindex cannot silently discard older writes", [&] {
        Node stale(directory, params, ChainstateMode::reindex);
    }, "legacy journal changed");
    // Simulate a crash after the SQL import committed but before marker publication.
    std::filesystem::remove(directory / "chainstate.required");
    rejects("SQL metadata binds the source before marker publication", [&] {
        Node stale(directory, params);
    }, "legacy journal changed");
    require(cupid::read_file(legacy_file, MAX_BLOCK_BYTES) == appended,
            "downgrade refusal preserves the newly appended legacy blocks");
    {
        Database database(directory);
        require(database.scalar("SELECT count(*) FROM blocks") == 1,
                "downgrade refusal leaves authoritative SQL history unchanged");
    }
}

// A test VFS forwards SQLite operations except a selected read or WAL write/sync.
// This exercises actual pager failures, rollback and crash recovery.
enum class Fault { none, disk_full, sync_error, crash_write, crash_sync, read_error };
struct FaultState {
    Fault fault = Fault::none;
    std::size_t target = 0;
    std::size_t calls = 0;
    bool active = false;
    bool fired = false;
    sqlite3_int64 read_offset = -1;
} injection;
sqlite3_vfs* base_vfs = nullptr;
struct WrappedFile {
    sqlite3_file file;
    sqlite3_file* real = nullptr;
    bool wal = false;
};
WrappedFile* wrap(sqlite3_file* file) { return reinterpret_cast<WrappedFile*>(file); }
int close_file(sqlite3_file* file) { return wrap(file)->real->pMethods->xClose(wrap(file)->real); }
int read_file(sqlite3_file* file, void* bytes, int size, sqlite3_int64 offset) {
    if (injection.active && injection.fault == Fault::read_error &&
        (injection.read_offset < 0 || (!wrap(file)->wal && offset == injection.read_offset)) &&
        ++injection.calls == injection.target) {
        injection.fired = true;
        return SQLITE_IOERR_READ;
    }
    return wrap(file)->real->pMethods->xRead(wrap(file)->real, bytes, size, offset);
}
bool fault(sqlite3_file* file, bool sync) {
    if (!injection.active || injection.fault == Fault::read_error || !wrap(file)->wal) return false;
    const bool wants_sync = injection.fault == Fault::sync_error || injection.fault == Fault::crash_sync;
    if (sync != wants_sync) return false;
    if (++injection.calls != injection.target) return false;
    injection.fired = true;
    if (injection.fault == Fault::crash_write || injection.fault == Fault::crash_sync) ::_exit(88);
    return true;
}
int write_file(sqlite3_file* file, const void* bytes, int size, sqlite3_int64 offset) {
    if (fault(file, false)) return SQLITE_FULL;
    return wrap(file)->real->pMethods->xWrite(wrap(file)->real, bytes, size, offset);
}
int truncate_file(sqlite3_file* file, sqlite3_int64 size) {
    return wrap(file)->real->pMethods->xTruncate(wrap(file)->real, size);
}
int sync_file(sqlite3_file* file, int flags) {
    if (fault(file, true)) return SQLITE_IOERR_FSYNC;
    return wrap(file)->real->pMethods->xSync(wrap(file)->real, flags);
}
int size_file(sqlite3_file* file, sqlite3_int64* size) {
    return wrap(file)->real->pMethods->xFileSize(wrap(file)->real, size);
}
int lock_file(sqlite3_file* file, int level) { return wrap(file)->real->pMethods->xLock(wrap(file)->real, level); }
int unlock_file(sqlite3_file* file, int level) { return wrap(file)->real->pMethods->xUnlock(wrap(file)->real, level); }
int reserved_file(sqlite3_file* file, int* result) {
    return wrap(file)->real->pMethods->xCheckReservedLock(wrap(file)->real, result);
}
int control_file(sqlite3_file* file, int operation, void* value) {
    return wrap(file)->real->pMethods->xFileControl(wrap(file)->real, operation, value);
}
int sector_file(sqlite3_file* file) { return wrap(file)->real->pMethods->xSectorSize(wrap(file)->real); }
int characteristics_file(sqlite3_file* file) { return wrap(file)->real->pMethods->xDeviceCharacteristics(wrap(file)->real); }
int map_file(sqlite3_file* file, int page, int size, int extend, void volatile** value) {
    return wrap(file)->real->pMethods->xShmMap(wrap(file)->real, page, size, extend, value);
}
int shm_lock_file(sqlite3_file* file, int offset, int count, int flags) {
    return wrap(file)->real->pMethods->xShmLock(wrap(file)->real, offset, count, flags);
}
void barrier_file(sqlite3_file* file) { wrap(file)->real->pMethods->xShmBarrier(wrap(file)->real); }
int unmap_file(sqlite3_file* file, int remove) { return wrap(file)->real->pMethods->xShmUnmap(wrap(file)->real, remove); }
int fetch_file(sqlite3_file* file, sqlite3_int64 offset, int size, void** value) {
    return wrap(file)->real->pMethods->xFetch(wrap(file)->real, offset, size, value);
}
int unfetch_file(sqlite3_file* file, sqlite3_int64 offset, void* value) {
    return wrap(file)->real->pMethods->xUnfetch(wrap(file)->real, offset, value);
}
const sqlite3_io_methods methods{3, close_file, read_file, write_file, truncate_file, sync_file,
    size_file, lock_file, unlock_file, reserved_file, control_file, sector_file, characteristics_file,
    map_file, shm_lock_file, barrier_file, unmap_file, fetch_file, unfetch_file};
int open_file(sqlite3_vfs*, const char* name, sqlite3_file* file, int flags, int* output) {
    auto* wrapper = wrap(file);
    wrapper->file.pMethods = nullptr;
    wrapper->real = reinterpret_cast<sqlite3_file*>(reinterpret_cast<Byte*>(file) + sizeof(WrappedFile));
    wrapper->wal = (flags & SQLITE_OPEN_WAL) != 0;
    const auto status = base_vfs->xOpen(base_vfs, name, wrapper->real, flags, output);
    if (status == SQLITE_OK) wrapper->file.pMethods = &methods;
    return status;
}
class FaultVfs {
public:
    FaultVfs() {
        base_vfs = sqlite3_vfs_find(nullptr);
        if (!base_vfs) throw Error("missing default SQLite VFS");
        vfs_ = *base_vfs;
        vfs_.zName = "cupid-storage-faults";
        vfs_.szOsFile += static_cast<int>(sizeof(WrappedFile));
        vfs_.xOpen = open_file;
        if (sqlite3_vfs_register(&vfs_, 1) != SQLITE_OK) throw Error("cannot install fault VFS");
    }
    ~FaultVfs() {
        injection.active = false;
        sqlite3_vfs_unregister(&vfs_);
        sqlite3_vfs_register(base_vfs, 1);
    }
private:
    sqlite3_vfs vfs_{};
};

// SQLite invokes an auto-extension for new connections. Capture only the first
// fixture connection; production code exposes no raw handle or fault controls.
sqlite3* captured_connection = nullptr;
int capture_connection(sqlite3* database, char**, const sqlite3_api_routines*) {
    if (!captured_connection) captured_connection = database;
    return SQLITE_OK;
}
class ConnectionCapture {
public:
    ConnectionCapture() {
        if (captured_connection) throw Error("overlapping test connection captures");
        if (sqlite3_auto_extension(reinterpret_cast<void (*)()>(capture_connection)) != SQLITE_OK)
            throw Error("cannot register test connection capture");
    }
    ~ConnectionCapture() {
        sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(capture_connection));
        captured_connection = nullptr;
    }
    sqlite3* get() const {
        if (!captured_connection) throw Error("test database connection was not captured");
        return captured_connection;
    }
};
struct DisableInjection {
    ~DisableInjection() { injection.active = false; }
};
struct CleanupDenial {
    bool active = false;
    std::size_t attempts = 0;
};
int deny_transaction_end(void* context, int action, const char* first,
                         const char*, const char*, const char*) {
    auto& denial = *static_cast<CleanupDenial*>(context);
    if (denial.active && action == SQLITE_TRANSACTION && first &&
        (std::string_view(first) == "ROLLBACK" || std::string_view(first) == "COMMIT")) {
        ++denial.attempts;
        return SQLITE_DENY;
    }
    return SQLITE_OK;
}
void require_closed(sqlite3* database) {
    require(sqlite3_get_autocommit(database) != 0 &&
            sqlite3_txn_state(database, nullptr) == SQLITE_TXN_NONE,
            "read scope leaves neither an explicit transaction nor an active schema snapshot");
}

void cached_ledger_snapshot(const std::filesystem::path& directory, const KeyPair& key) {
    ConsensusParams params;
    Ledger expected;
    Hash tip;
    {
        StoredChain initial(directory, params);
        const auto block = candidate(initial.chain, initial.chain.tip(), key.owner(), 0, MAX_OUTPUTS);
        initial.add(block, block.header.timestamp);
        expected = initial.chain.ledger();
        tip = initial.chain.tip();
    }
    Database writer(directory);
    {
        ConnectionCapture capture;
        Chain chain(params);
        BlockLog log(directory, chain.tip(), params.network);
        Chainstate store(directory, params);
        struct Observation {
            sqlite3* writer;
            int write_result = SQLITE_ERROR;
            bool pinned = false;
        } observation{writer.handle};
        const auto observe = [](unsigned, void* context, void* statement, void*) noexcept -> int {
            const auto* sql = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
            if (sql && std::string_view(sql) == "SELECT id FROM transaction_ids ORDER BY id") {
                auto& observation = *static_cast<Observation*>(context);
                auto* reader = sqlite3_db_handle(static_cast<sqlite3_stmt*>(statement));
                observation.pinned = sqlite3_get_autocommit(reader) == 0 &&
                                     sqlite3_txn_state(reader, "main") == SQLITE_TXN_READ;
                observation.write_result = sqlite3_exec(observation.writer, "DELETE FROM transaction_ids",
                                                        nullptr, nullptr, nullptr);
            }
            return 0;
        };
        require(sqlite3_trace_v2(capture.get(), SQLITE_TRACE_STMT, observe, &observation) == SQLITE_OK,
                "observe the transition from cached coins to history");
        store.load(chain, log, ChainstateMode::normal);
        sqlite3_trace_v2(capture.get(), 0, nullptr, nullptr);
        require(observation.pinned && observation.write_result == SQLITE_OK && chain.tip() == tip &&
                    chain.ledger() == expected && expected.coins.size() == MAX_OUTPUTS && store.loaded_cache(),
                "cached open reads every valid output index and the original history in one WAL snapshot");
        require_closed(capture.get());
    }
    Chain checking(params);
    BlockLog log(directory, checking.tip(), params.network);
    Chainstate store(directory, params);
    auto mismatched_params = params;
    ++mismatched_params.coinbase_maturity;
    Chain mismatched(mismatched_params);
    rejects("a different maturity rule cannot load the same cached genesis", [&] {
        store.load(mismatched, log, ChainstateMode::normal);
    }, "consensus parameters");
    const auto require_rejection = [&](std::string_view reason) {
        rejects("damaged cache rejects ordinary startup", [&] { store.load(checking, log, ChainstateMode::normal); },
                reason);
        require(checking.arrival_order().empty() && checking.ledger() == Ledger{} && !store.loaded_cache(),
                "no candidate state is published after a failed comparison");
    };
    require_rejection("transaction history");
    writer.execute("INSERT INTO transaction_ids VALUES(zeroblob(48))");
    require_rejection("transaction history");
    writer.execute("DELETE FROM transaction_ids");
    writer.execute(("INSERT INTO transaction_ids VALUES(X'" + hex(*expected.transaction_ids.begin()) + "')").c_str());
    const auto& [last_point, last_value] = *expected.coins.rbegin();
    auto different = last_value;
    --different.output.amount;
    writer.put_coin(last_point, different);
    require_rejection("UTXO");
    writer.put_coin(last_point, last_value);
    const OutPoint extra{Hash{}, 0};
    writer.put_coin(extra, last_value);
    require_rejection("UTXO");
    writer.execute(("DELETE FROM coins WHERE outpoint=X'" + hex(stored_point(extra)) + "'").c_str());
    writer.execute("DROP INDEX coins_by_owner");
    require_rejection("owner index");
    writer.execute("CREATE INDEX coins_by_owner ON coins(substr(value,11,48))");
    store.load(checking, log, ChainstateMode::normal);
    require(checking.ledger() == expected && checking.tip() == tip && store.replayed_blocks() == 0,
            "retry publishes the independently checked ledger after repair");
}

void view_read_errors(const std::filesystem::path& directory, const KeyPair& alice) {
    ConsensusParams params;
    const auto now = params.genesis_timestamp + 100'000;
    FaultVfs faults;
    ConnectionCapture capture;
    StoredChain fixture(directory, params);
    const auto funding = candidate(fixture.chain, fixture.chain.tip(), alice.owner(), 1);
    fixture.add(funding, now);
    const auto id = transaction_id(funding.transactions.front());
    const OutPoint point{id, 0};
    const Coin expected{funding.transactions.front().outputs.front(), 1, true};
    const auto query = [&](const CoinView& view, int kind) {
        if (kind == 0) (void)view.coin(point);
        else if (kind == 1) (void)view.contains_transaction(id);
        else (void)view.empty();
    };
    for (int kind = 0; kind < 3; ++kind) {
        operational_rejection("actual pager read failure is not coin or history absence", [&] {
            fixture.storage.with_coin_view(fixture.chain.tip(), [&](const CoinView& view) {
                require(sqlite3_db_release_memory(capture.get()) == SQLITE_OK,
                        "read-fault fixture releases idle cached pages");
                injection = {Fault::read_error, 1, 0, true, false};
                DisableInjection reset;
                query(view, kind);
            });
        });
        require(injection.fired, "lookup reaches the injected SQLite xRead failure");
        require_closed(capture.get());
        fixture.storage.with_coin_view(fixture.chain.tip(), [&](const CoinView& view) {
            require(view.coin(point) == expected && view.contains_transaction(id) && !view.empty(),
                    "rolled-back read failure permits a new valid snapshot");
        });
    }
    for (int kind = 0; kind < 3; ++kind) {
        operational_rejection("lost snapshot cannot silently start a fresh lookup transaction", [&] {
            fixture.storage.with_coin_view(fixture.chain.tip(), [&](const CoinView& view) {
                require(sqlite3_exec(capture.get(), "ROLLBACK", nullptr, nullptr, nullptr) == SQLITE_OK,
                        "lost-snapshot fixture ends its transaction");
                query(view, kind);
            });
        });
        require_closed(capture.get());
    }
    operational_rejection("swallowed lookup failure cannot make an ended snapshot successful", [&] {
        fixture.storage.with_coin_view(fixture.chain.tip(), [&](const CoinView& view) {
            require(sqlite3_exec(capture.get(), "ROLLBACK", nullptr, nullptr, nullptr) == SQLITE_OK,
                    "swallowed-error fixture ends its transaction");
            operational_rejection("ended snapshot reports an operational error", [&] { query(view, 0); });
        });
    });
    require_closed(capture.get());
    fixture.storage.with_coin_view(fixture.chain.tip(), [&](const CoinView& view) {
        require(view.coin(point) == expected, "known closed snapshots do not poison the store");
    });
    Database writer(directory);
    writer.checkpoint(false);
}

void view_cleanup_errors(const std::filesystem::path& base) {
    ConsensusParams params;
    for (const bool callback_fails : {false, true}) {
        const auto directory = base / (callback_fails ? "throwing-callback" : "successful-callback");
        {
            ConnectionCapture capture;
            CleanupDenial denial;
            StoredChain fixture(directory, params);
            require(sqlite3_set_authorizer(capture.get(), deny_transaction_end, &denial) == SQLITE_OK,
                    "cleanup fixture installs the SQLite authorizer");
            int marker = 0;
            const auto consume = [&](const CoinView& view) {
                require(view.empty(), "cleanup fixture observes its valid empty ledger");
                denial.active = true;
                if (callback_fails) throw CallerFailure{&marker};
            };
            if (callback_fails) {
                try {
                    fixture.storage.with_coin_view(fixture.chain.tip(), consume);
                    throw Error("cleanup failure swallowed the caller exception");
                } catch (const CallerFailure& error) {
                    require(error.identity == &marker, "cleanup failure preserves a pending caller exception");
                }
            } else {
                operational_rejection("successful callback cannot hide failed transaction cleanup", [&] {
                    fixture.storage.with_coin_view(fixture.chain.tip(), consume);
                });
            }
            require(denial.attempts > 0 && sqlite3_get_autocommit(capture.get()) == 0 &&
                    sqlite3_txn_state(capture.get(), "main") == SQLITE_TXN_READ,
                    "denied cleanup leaves a real unresolved SQLite read transaction");
            rejects("unresolved cleanup poisons ordinary store operations", [&] {
                fixture.storage.require_usable();
            }, "reopen");
            operational_rejection("unresolved cleanup refuses another view", [&] {
                fixture.storage.with_coin_view(fixture.chain.tip(), [](const CoinView&) {});
            });
            require(sqlite3_set_authorizer(capture.get(), nullptr, nullptr) == SQLITE_OK &&
                    sqlite3_exec(capture.get(), "ROLLBACK", nullptr, nullptr, nullptr) == SQLITE_OK,
                    "test removes its denial and releases the unresolved transaction");
            require_closed(capture.get());
            rejects("manual test cleanup does not clear the poisoned-store flag", [&] {
                fixture.storage.require_usable();
            }, "reopen");
        }
        Node reopened(directory, params);
        require(reopened.chain().tip() == block_id(genesis_block(params).header),
                "reopen recovers the unchanged selected state after failed read cleanup");
        reopened.verify();
    }
}

void submission_cleanup_error(const std::filesystem::path& directory, const KeyPair& alice,
                              const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto now = params.genesis_timestamp + 100'000;
    {
        ConnectionCapture capture;
        CleanupDenial denial;
        Node node(directory, params);
        const auto first = node.mine(alice.owner(), now);
        const auto second = node.mine(alice.owner(), now + 1);
        const Coin first_coin{first.transactions.front().outputs.front(), 1, true};
        const Coin second_coin{second.transactions.front().outputs.front(), 2, true};
        const auto pending = signed_spend({transaction_id(first.transactions.front()), 0},
                                          first_coin, alice, bob.owner(), 1000);
        const auto proposed = signed_spend({transaction_id(second.transactions.front()), 0},
                                           second_coin, alice, bob.owner(), 2000);
        node.submit(pending);
        const auto& held_pending = node.pending();
        const auto pending_bytes = encode_transaction(pending);
        const auto saved = cupid::read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES);
        require(sqlite3_set_authorizer(capture.get(), deny_transaction_end, &denial) == SQLITE_OK,
                "submission fixture installs the SQLite cleanup denial");
        denial.active = true;
        operational_rejection("completed validation still requires successful snapshot cleanup", [&] {
            node.submit(proposed);
        });
        require(denial.attempts > 0 && held_pending.size() == 1 &&
                encode_transaction(held_pending.front()) == pending_bytes &&
                cupid::read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == saved,
                "failed cleanup happens before pending memory or file publication");
        rejects("node refuses use after unresolved read cleanup", [&] { (void)node.chain(); }, "reopen");
        require(sqlite3_set_authorizer(capture.get(), nullptr, nullptr) == SQLITE_OK &&
                sqlite3_exec(capture.get(), "ROLLBACK", nullptr, nullptr, nullptr) == SQLITE_OK,
                "submission fixture releases its denied read transaction");
    }
    Node reopened(directory, params);
    require(reopened.pending().size() == 1, "reopen retains only the payment published before cleanup failure");
    reopened.verify();
}

void mining_view_failures(const std::filesystem::path& base, const KeyPair& alice, const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto now = params.genesis_timestamp + 100'000;
    for (const bool has_pending : {false, true}) {
        const auto directory = base / (has_pending ? "payment" : "empty-pool");
        Hash accepted{};
        {
            Node node(directory, params);
            const auto funding = node.mine(alice.owner(), now);
            const OutPoint point{transaction_id(funding.transactions.front()), 0};
            const Coin coin{funding.transactions.front().outputs.front(), 1, true};
            const auto payment = signed_spend(point, coin, alice, bob.owner(), 1000);
            if (has_pending) node.submit(payment);
            const auto pending = node.pending();
            const auto saved = cupid::read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES);
            const auto tip = node.chain().tip();
            const auto ledger = node.chain().ledger();
            const auto arrivals = node.chain().arrival_order();
            Database writer(directory);
            const auto blocks = writer.scalar("SELECT count(*) FROM blocks");
            const auto unchanged = [&] {
                require(node.chain().tip() == tip && node.chain().ledger() == ledger &&
                            node.chain().arrival_order() == arrivals && node.pending().size() == pending.size() &&
                            (!has_pending || encode_transaction(node.pending().front()) == encode_transaction(payment)) &&
                            cupid::read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == saved &&
                            writer.scalar("SELECT count(*) FROM blocks") == blocks,
                        "failed persistent mining view preserves selected, pending, file and stored block state");
            };
            if (has_pending) {
                writer.execute("UPDATE coins SET checksum=zeroblob(48)");
                operational_rejection("mining rechecks the persistent coin after admission", [&] {
                    (void)node.mine(alice.owner(), now + 1);
                });
                unchanged();
                writer.put_coin(point, coin);
                writer.checkpoint(false);
            }
            writer.set_tip(Hash{});
            operational_rejection("mining requires its exact persisted tip even for an empty pool", [&] {
                (void)node.mine(alice.owner(), now + 1);
            });
            unchanged();
            writer.set_tip(tip);
            writer.execute("UPDATE metadata SET value=printf('%048d',0) WHERE key='tip'");
            operational_rejection("mining refuses a malformed persisted tip", [&] {
                (void)node.mine(alice.owner(), now + 1);
            });
            unchanged();
            writer.set_tip(tip);
            writer.checkpoint(false);
            const auto mined = node.mine(alice.owner(), now + 1);
            require(mined.transactions.size() == (has_pending ? 2U : 1U) &&
                        (!has_pending || transaction_id(mined.transactions[1]) == transaction_id(payment)) &&
                        node.pending().empty(),
                    "corrected persistent rows permit an ordinary mining retry");
            accepted = node.chain().tip();
        }
        Node reopened(directory, params);
        require(reopened.chain().tip() == accepted && reopened.pending().empty(),
                "mining retry after persistent-view failure survives restart");
        reopened.verify();
    }
}

void mining_read_error(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto now = params.genesis_timestamp + 100'000;
    Hash accepted{};
    {
        FaultVfs faults;
        ConnectionCapture capture;
        Node node(directory, params);
        const auto funding = node.mine(alice.owner(), now);
        const OutPoint point{transaction_id(funding.transactions.front()), 0};
        const Coin coin{funding.transactions.front().outputs.front(), 1, true};
        const auto payment = signed_spend(point, coin, alice, bob.owner(), 1000);
        node.submit(payment);
        const auto tip = node.chain().tip();
        const auto ledger = node.chain().ledger();
        const auto arrivals = node.chain().arrival_order();
        const auto saved = cupid::read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES);
        Database writer(directory);
        const auto blocks = writer.scalar("SELECT count(*) FROM blocks");
        const auto root = writer.scalar("SELECT rootpage FROM sqlite_schema WHERE name='coins'");
        const auto page_size = writer.scalar("PRAGMA page_size");
        require(root > 1 && page_size > 0, "read-fault fixture locates the persisted coins page");
        writer.checkpoint(false);
        require(sqlite3_db_release_memory(capture.get()) == SQLITE_OK,
                "mining read-fault fixture releases cached database pages");
        {
            // Checkpointing places the selected coin in this main-database page;
            // the fault cannot be consumed by the earlier metadata-tip lookup.
            injection = {Fault::read_error, 1, 0, true, false, (root - 1) * page_size};
            DisableInjection reset;
            operational_rejection("mining propagates a real coin-page read failure", [&] {
                (void)node.mine(alice.owner(), now + 1);
            });
        }
        require(injection.fired, "mining reaches the selected SQLite xRead fault");
        require_closed(capture.get());
        require(node.chain().tip() == tip && node.chain().ledger() == ledger &&
                    node.chain().arrival_order() == arrivals && node.pending().size() == 1 &&
                    encode_transaction(node.pending().front()) == encode_transaction(payment) &&
                    cupid::read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == saved &&
                    writer.scalar("SELECT count(*) FROM blocks") == blocks,
                "coin-page failure leaves no selected, stored-block or pending publication");
        writer.checkpoint(false);
        const auto mined = node.mine(alice.owner(), now + 1);
        require(mined.transactions.size() == 2 && transaction_id(mined.transactions[1]) == transaction_id(payment),
                "mining retries after the recoverable pager failure");
        accepted = node.chain().tip();
    }
    Node reopened(directory, params);
    require(reopened.chain().tip() == accepted && reopened.pending().empty(),
            "successful mining after pager failure persists across reopen");
    reopened.verify();
}

void mining_cleanup_error(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto now = params.genesis_timestamp + 100'000;
    Hash tip{};
    Hash payment_id{};
    {
        ConnectionCapture capture;
        CleanupDenial denial;
        Node node(directory, params);
        const auto funding = node.mine(alice.owner(), now);
        const Coin coin{funding.transactions.front().outputs.front(), 1, true};
        const auto payment = signed_spend({transaction_id(funding.transactions.front()), 0}, coin,
                                          alice, bob.owner(), 1000);
        payment_id = node.submit(payment);
        const auto& held_chain = node.chain();
        const auto& held_pending = node.pending();
        tip = held_chain.tip();
        const auto ledger = held_chain.ledger();
        const auto arrivals = held_chain.arrival_order();
        const auto saved = cupid::read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES);
        Database writer(directory);
        const auto blocks = writer.scalar("SELECT count(*) FROM blocks");
        require(sqlite3_set_authorizer(capture.get(), deny_transaction_end, &denial) == SQLITE_OK,
                "mining fixture installs the snapshot cleanup denial");
        denial.active = true;
        operational_rejection("validated mining candidates require successful snapshot cleanup", [&] {
            (void)node.mine(alice.owner(), now + 1);
        });
        require(denial.attempts > 0 && sqlite3_get_autocommit(capture.get()) == 0 &&
                    sqlite3_txn_state(capture.get(), "main") == SQLITE_TXN_READ,
                "mining cleanup denial leaves a reached unresolved read snapshot");
        require(held_chain.tip() == tip && held_chain.ledger() == ledger && held_chain.arrival_order() == arrivals &&
                    held_pending.size() == 1 && encode_transaction(held_pending.front()) == encode_transaction(payment) &&
                    cupid::read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == saved &&
                    writer.scalar("SELECT count(*) FROM blocks") == blocks,
                "failed snapshot cleanup precedes chain acceptance and pending publication");
        rejects("unresolved mining snapshot requires reopen", [&] { (void)node.chain(); }, "reopen");
        require(sqlite3_set_authorizer(capture.get(), nullptr, nullptr) == SQLITE_OK &&
                    sqlite3_exec(capture.get(), "ROLLBACK", nullptr, nullptr, nullptr) == SQLITE_OK,
                "mining fixture releases its denied snapshot");
        require_closed(capture.get());
        writer.checkpoint(false);
        rejects("manual rollback does not unpoison the mining node", [&] {
            (void)node.mine(alice.owner(), now + 1);
        }, "reopen");
    }
    Node reopened(directory, params);
    require(reopened.chain().tip() == tip && reopened.pending().size() == 1 &&
                transaction_id(reopened.pending().front()) == payment_id,
            "reopen restores the unchanged selected chain and pending payment");
    const auto mined = reopened.mine(alice.owner(), now + 1);
    require(mined.transactions.size() == 2 && transaction_id(mined.transactions[1]) == payment_id,
            "mining succeeds after reopening a store with failed snapshot cleanup");
    reopened.verify();
}

void storage_faults(const std::filesystem::path& base, const KeyPair& alice) {
    ConsensusParams params;
    const auto now = params.genesis_timestamp + 100'000;
    for (const auto kind : {Fault::disk_full, Fault::sync_error, Fault::crash_write, Fault::crash_sync}) {
        const auto directory = base / ("fault-" + std::to_string(static_cast<int>(kind)));
        Hash old_tip{};
        Ledger old_ledger;
        Block next;
        Ledger new_ledger;
        {
            Node node(directory, params);
            node.mine(alice.owner(), now);
            old_tip = node.chain().tip();
            old_ledger = node.chain().ledger();
            next = candidate(node.chain(), old_tip, alice.owner(), 10, 128);
            new_ledger = validate_block(next, node.chain().ancestry(old_tip), old_ledger, params, now);
        }
        const bool crash = kind == Fault::crash_write || kind == Fault::crash_sync;
        if (crash) {
            const auto child = ::fork();
            if (child < 0) throw Error("cannot fork crash test");
            if (child == 0) {
                try {
                    FaultVfs vfs;
                    Node node(directory, params);
                    injection = {kind, kind == Fault::crash_write ? 3U : 1U, 0, true, false};
                    node.accept_block(next, now);
                } catch (...) { ::_exit(90); }
                ::_exit(89);
            }
            int status = 0;
            if (::waitpid(child, &status, 0) != child) throw Error("cannot wait for crash test");
            require(WIFEXITED(status) && WEXITSTATUS(status) == 88,
                    "process exits inside an actual uncommitted WAL operation");
        } else {
            FaultVfs vfs;
            {
                Node node(directory, params);
                const Chain& before = node.chain();
                injection = {kind, kind == Fault::disk_full ? 3U : 1U, 0, true, false};
                rejects("injected pager failure surfaces to caller", [&] { node.accept_block(next, now); });
                injection.active = false;
                require(injection.fired && before.tip() == old_tip && before.ledger() == old_ledger,
                        "failed durable commit leaves the in-memory chain unchanged");
                rejects("node requires reopening after storage failure", [&] { (void)node.chain(); }, "reopen");
                rejects("body reads require reopening after storage failure", [&] { (void)node.block(old_tip); }, "reopen");
                rejects("genesis reads require reopening after storage failure", [&] {
                    (void)node.block(block_id(genesis_block(params).header));
                }, "reopen");
            }
        }
        {
            Node recovered(directory, params);
            const bool old_state = recovered.chain().tip() == old_tip && recovered.chain().ledger() == old_ledger;
            const bool new_state = recovered.chain().tip() == block_id(next.header) && recovered.chain().ledger() == new_ledger;
            require(old_state || new_state, "recovery exposes one complete committed state");
            if (kind == Fault::disk_full) require(old_state, "disk-full rollback preserves the previous committed state");
            require(recovered.loaded_chainstate() && recovered.replayed_blocks() == 0,
                    "SQLite recovers without a history replay");
            recovered.verify();
            if (old_state) recovered.accept_block(next, now);
            require(recovered.chain().tip() == block_id(next.header), "storage remains usable after reopening");
        }
    }
}

void durable_block_metadata(const std::filesystem::path& directory, const KeyPair& alice,
                            const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto now = params.genesis_timestamp + 100'000;
    Chain expected(params);
    std::vector<Block> history;
    RestartAnchor prefix, latest;
    const auto remember = [&](const Block& block) { expected.add(block, now); history.push_back(block); };
    const auto compare = [&](const Node& node) {
        require(node.chain().same_arrivals(expected) && node.chain().tip() == expected.tip() &&
                node.chain().work() == expected.work() && node.chain().selected_counts() == expected.selected_counts(),
                "durable metadata retains every arrival, cumulative work and selected state");
        if (!node.chain().disk_selected()) require(node.chain().ledger() == expected.ledger(), "selected ledger agrees");
        for (const auto& block : history) {
            const auto id = block_id(block.header);
            require(encode_block(node.block(id)) == encode_block(block) &&
                    node.chain().entry(id).body_hash == expected.entry(id).body_hash &&
                    *node.chain().delta(id) == *expected.delta(id), "body and undo survive durable metadata migration");
        }
        node.verify();
    };
    const auto rows = [&](sqlite3_int64 version) {
        Database db(directory);
        require(db.scalar("PRAGMA user_version") == version, "block metadata version is explicit");
        require(db.scalar("SELECT count(*) FROM blocks") == static_cast<sqlite3_int64>(history.size()),
                "all canonical bodies remain stored");
        if (version == 4) {
            const auto count = static_cast<sqlite3_int64>(history.size());
            require(db.scalar("SELECT count(*) FROM block_metadata") == count &&
                    db.scalar("SELECT count(*) FROM blocks b JOIN block_metadata m ON b.arrival=m.arrival "
                              "WHERE b.id=m.id AND substr(b.body,1,132)=m.header AND b.body_hash=m.body_hash") == count,
                    "each retained body has exactly one matching metadata record");
        } else require(db.scalar("SELECT count(*) FROM sqlite_schema WHERE name='block_metadata'") == 0,
                       "older schema has no block metadata table");
    };
    rejects("missing metadata migration source", [&] { Node bad(directory, params, ChainstateMode::block_metadata); });
    require(!std::filesystem::exists(directory), "metadata activation cannot create a source directory");
    {
        Node node(directory, params);
        remember(node.mine(alice.owner(), now));
        node.submit(node.payment(alice, bob.owner(), COIN, 1000));
        remember(node.mine(alice.owner(), now + 1));
        remember(node.mine(alice.owner(), now + 2));
        remember(node.mine(alice.owner(), now + 3));
        const auto side = candidate(node.chain(), block_id(history.front().header), bob.owner(), 10);
        node.accept_block(side, now);
        remember(side);
        require(!node.chain().is_active(block_id(side.header)) && history[1].transactions.size() == 2,
                "migration fixture contains an inactive branch and signed spend");
    }
    rejects("v2 cannot skip branch activation", [&] { Node bad(directory, params, ChainstateMode::block_metadata); });
    rows(2);
    { Node node(directory, params, ChainstateMode::persistent_branches); compare(node); prefix = node.restart_anchor(); }
    rows(3);
    { Database db(directory); db.execute("UPDATE blocks SET body_hash=zeroblob(48) WHERE arrival=1"); }
    rejects("migration rejects corrupt canonical history", [&] { Node bad(directory, params, ChainstateMode::block_metadata); });
    rows(3);
    { Database db(directory); db.replace_body(block_id(history.front().header), history.front()); }
    {
        Node node(directory, params, ChainstateMode::block_metadata);
        compare(node);
        require(node.restart_anchor() == prefix, "migration preserves independently retained restart commitment");
    }
    rows(4);
    { Node node(directory, params, ChainstateMode::block_metadata); compare(node); }
    {
        Node node(directory, params, ChainstateMode::indexed_metadata, {}, unix_time, prefix, true);
        compare(node);
        auto parent = block_id(history.back().header);
        std::vector<Block> batch;
        for (std::uint64_t nonce = 20; nonce < 22; ++nonce) {
            auto next = candidate(expected, parent, bob.owner(), nonce);
            parent = block_id(next.header);
            remember(next);
            batch.push_back(std::move(next));
        }
        require(node.try_accept_losing_batch(batch, now) == batch.size(), "v4 persists complete staged losing fork");
        const auto next = candidate(expected, parent, bob.owner(), 22);
        require(node.accept_block(next, now).tip_changed, "v4 allows winning reorganization");
        remember(next);
        require(node.pending().size() == 1, "winning fork reconsiders disconnected signed payment");
        compare(node);
        latest = node.restart_anchor();
    }
    rows(4);
    { Node node(directory, params, ChainstateMode::indexed_metadata, {}, unix_time, prefix, true);
      compare(node); require(node.restart_anchor() == latest, "v4 stale anchor validates the suffix"); }
    { Node node(directory, params, ChainstateMode::reindex); compare(node); }
    { Node node(directory, params); compare(node);
      require(node.collect_branch_garbage().roots_verified == history.size(), "v4 garbage collection revalidates all bodies"); }
    rows(4);
    const auto repair_id = block_id(history[1].header);
    const auto replacement = encode_block(history[1]);
    const auto repair_hash = block_body_checksum(replacement);
    const auto repair = [&] { Chainstate::repair_block_body(directory, params, repair_id, repair_hash, replacement); };
    {
        Node node(directory, params);
        require(!node.chain().is_active(repair_id), "repair target is an inactive signed block");
        rejects("repair respects the offline lock", repair, "already open");
    }
    {
        Database db(directory);
        db.execute("UPDATE blocks SET body=zeroblob(136) WHERE arrival IN (1,2)");
    }
    rejects("ordinary startup still rejects the damaged body", [&] { Node bad(directory, params); });
    rejects("repair rolls back when another body fails validation", repair, "checksum");
    {
        Database db(directory);
        require(db.scalar("SELECT body=zeroblob(136) FROM blocks WHERE arrival=2") == 1,
                "failed repair leaves the target body as it was");
        db.replace_body(block_id(history.front().header), history.front());
        db.execute("UPDATE block_metadata SET body_hash=zeroblob(48) WHERE arrival=2");
    }
    rejects("repair refuses a conflicting metadata commitment", repair, "metadata");
    {
        Database db(directory);
        db.execute("UPDATE block_metadata SET body_hash=(SELECT body_hash FROM blocks WHERE arrival=2) WHERE arrival=2");
    }
    repair();
    repair();
    {
        Node node(directory, params);
        compare(node);
        require(node.restart_anchor() == latest && node.pending().size() == 1,
                "body repair preserves the accepted history commitment and pending payment");
    }
    const auto corrupt = [&](const char* mutation, const char* repair) {
        { Database db(directory); db.execute(mutation); }
        rejects("v4 startup rejects metadata corruption", [&] { Node bad(directory, params); });
        rejects("v4 reindex rejects metadata corruption", [&] { Node bad(directory, params, ChainstateMode::reindex); });
        rejects("v4 anchor rejects metadata corruption", [&] {
            Node bad(directory, params, ChainstateMode::indexed_metadata, {}, unix_time, latest, true);
        });
        { Database db(directory); db.execute(repair); }
    };
    corrupt("UPDATE block_metadata SET header=zeroblob(132) WHERE arrival=1",
            "UPDATE block_metadata SET header=(SELECT substr(body,1,132) FROM blocks WHERE arrival=1) WHERE arrival=1");
    corrupt("UPDATE block_metadata SET body_hash=zeroblob(48) WHERE arrival=1",
            "UPDATE block_metadata SET body_hash=(SELECT body_hash FROM blocks WHERE arrival=1) WHERE arrival=1");
    corrupt("UPDATE block_metadata SET id=zeroblob(48) WHERE arrival=1",
            "UPDATE block_metadata SET id=(SELECT id FROM blocks WHERE arrival=1) WHERE arrival=1");
    corrupt("DELETE FROM block_metadata WHERE arrival=1",
            "INSERT INTO block_metadata SELECT arrival,id,substr(body,1,132),body_hash FROM blocks WHERE arrival=1");
    corrupt("UPDATE block_metadata SET arrival=999 WHERE arrival=1", "UPDATE block_metadata SET arrival=1 WHERE arrival=999");
    corrupt("INSERT INTO block_metadata VALUES(999,zeroblob(48),zeroblob(132),zeroblob(48))",
            "DELETE FROM block_metadata WHERE arrival=999");
    corrupt("PRAGMA user_version=3", "PRAGMA user_version=4");
    {
        Node node(directory, params);
        Database db(directory);
        db.execute("UPDATE block_metadata SET body_hash=zeroblob(48) WHERE arrival=1");
        rejects("live body read rejects metadata disagreement", [&] { (void)node.block(block_id(history.front().header)); });
        rejects("live duplicate acceptance rejects metadata disagreement", [&] { node.accept_block(history.front(), now); });
        rejects("live verification rejects metadata disagreement", [&] { node.verify(); });
        rejects("live branch collection rejects metadata disagreement", [&] { node.collect_branch_garbage(); });
        rejects("live restart anchor rejects metadata disagreement", [&] { node.restart_anchor(); });
        db.execute("UPDATE block_metadata SET body_hash=(SELECT body_hash FROM blocks WHERE arrival=1) WHERE arrival=1");
        compare(node);
        db.execute("ALTER TABLE block_metadata ADD COLUMN unwanted BLOB");
        rejects("live verification rejects malformed metadata schema", [&] { node.verify(); }, "table definition");
    }
    rejects("v4 rejects an unexpected metadata schema", [&] { Node bad(directory, params); }, "table definition");
    { Database db(directory); db.execute("DROP TABLE block_metadata"); }
    rejects("v4 rejects missing metadata table", [&] { Node bad(directory, params); }, "table definition");
}

void block_metadata_migration_faults(const std::filesystem::path& base, const KeyPair& alice) {
    ConsensusParams params;
    for (const auto kind : {Fault::disk_full, Fault::sync_error, Fault::crash_sync}) {
        const auto path = base / ("block-metadata-fault-" + std::to_string(static_cast<int>(kind)));
        RestartAnchor anchor;
        {
            Node node(path, params, ChainstateMode::persistent_branches);
            node.mine(alice.owner(), params.genesis_timestamp + 1);
            anchor = node.restart_anchor();
        }
        if (kind == Fault::crash_sync) {
            const auto child = ::fork();
            if (child < 0) throw Error("cannot fork block metadata migration test");
            if (child == 0) {
                try {
                    FaultVfs vfs;
                    injection = {kind, 1, 0, true, false};
                    Node node(path, params, ChainstateMode::block_metadata);
                } catch (...) { ::_exit(90); }
                ::_exit(89);
            }
            int status = 0;
            require(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 88,
                    "migration interruption reaches a WAL sync");
        } else {
            FaultVfs vfs;
            injection = {kind, 1, 0, true, false};
            rejects("migration WAL write failure", [&] { Node node(path, params, ChainstateMode::block_metadata); });
            injection.active = false;
            require(injection.fired, "migration reaches injected WAL write failure");
        }
        {
            Database db(path);
            const auto version = db.scalar("PRAGMA user_version");
            require(version == 3 || (kind != Fault::disk_full && version == 4), "migration recovers one complete schema");
            require(db.scalar("SELECT count(*) FROM sqlite_schema WHERE name='block_metadata'") == (version == 4 ? 1 : 0),
                    "migration schema and version publish together");
        }
        { Node node(path, params); require(node.restart_anchor() == anchor, "migration fault preserves history"); node.verify(); }
        { Node node(path, params, ChainstateMode::block_metadata);
          require(node.restart_anchor() == anchor, "migration can be retried after recovery"); node.verify(); }
    }
}

void block_body_repair_faults(const std::filesystem::path& directory, const KeyPair& owner) {
    const ConsensusParams params;
    RestartAnchor anchor;
    Block block;
    {
        Node node(directory, params, ChainstateMode::persistent_branches);
        block = node.mine(owner.owner(), params.genesis_timestamp + 1);
        anchor = node.restart_anchor();
    }
    { Node node(directory, params, ChainstateMode::block_metadata); }
    const auto id = block_id(block.header);
    const auto body = encode_block(block);
    const auto checksum = block_body_checksum(body);
    const auto repair = [&] { Chainstate::repair_block_body(directory, params, id, checksum, body); };
    for (const auto kind : {Fault::disk_full, Fault::sync_error, Fault::crash_sync}) {
        { Database db(directory); db.execute("UPDATE blocks SET body=zeroblob(136) WHERE arrival=1"); }
        if (kind == Fault::crash_sync) {
            const auto child = ::fork();
            if (child < 0) throw Error("cannot fork body repair test");
            if (child == 0) {
                try {
                    FaultVfs vfs;
                    injection = {kind, 1, 0, true, false};
                    repair();
                } catch (...) { ::_exit(90); }
                ::_exit(89);
            }
            int status = 0;
            require(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 88,
                    "body repair interruption reaches a WAL sync");
        } else {
            FaultVfs vfs;
            injection = {kind, 1, 0, true, false};
            rejects("body repair WAL write failure", repair);
            require(injection.fired, "body repair reaches injected WAL failure");
        }
        {
            Database db(directory);
            const auto size = db.scalar("SELECT length(body) FROM blocks WHERE arrival=1");
            require(size == 136 || (kind != Fault::disk_full && size == static_cast<sqlite3_int64>(body.size())),
                    "WAL recovery sees either the old body or the complete replacement");
        }
        repair();
        Node node(directory, params);
        require(node.restart_anchor() == anchor && encode_block(node.block(id)) == body,
                "body repair retries without changing accepted history");
        node.verify();
    }
}

std::string omit_body_sql(std::uint64_t arrival, const Hash& id, const Hash& checksum) {
    Bytes binding;
    append_integer(binding, arrival, 8);
    binding.insert(binding.end(), id.begin(), id.end());
    binding.insert(binding.end(), checksum.begin(), checksum.end());
    const auto omission = tagged_hash("CupidCoin/chainstate-body-omission/v1", binding);
    return "UPDATE block_bodies SET body=NULL,omitted=X'" + hex(omission) +
        "' WHERE arrival=" + std::to_string(arrival);
}

void separate_block_bodies(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto now = params.genesis_timestamp + 100'000;
    rejects("body separation cannot initialize a directory", [&] {
        Node node(directory, params, ChainstateMode::separate_bodies);
    });
    require(!std::filesystem::exists(directory), "body separation leaves a missing source absent");
    Block base, signed_block;
    {
        Node node(directory, params, ChainstateMode::persistent_branches);
        base = node.mine(alice.owner(), now);
        node.submit(node.payment(alice, bob.owner(), COIN, 1000));
        signed_block = node.mine(alice.owner(), now + 1);
        node.mine(alice.owner(), now + 2);
    }
    rejects("body separation requires v4 metadata", [&] {
        Node node(directory, params, ChainstateMode::separate_bodies);
    }, "existing v4 or later");
    RestartAnchor prefix, latest;
    {
        Node node(directory, params, ChainstateMode::block_metadata);
        prefix = node.restart_anchor();
    }
    const auto id = block_id(signed_block.header);
    const auto canonical = encode_block(signed_block);
    const auto checksum = block_body_checksum(canonical);
    {
        Node node(directory, params, ChainstateMode::separate_bodies);
        require(node.restart_anchor() == prefix && encode_block(node.block(id)) == canonical,
                "migration keeps the restart commitment and exact signed bytes");
        Chain fork(params);
        fork.add(base, now);
        const auto side = candidate(fork, block_id(base.header), bob.owner(), 31);
        fork.add(side, now);
        const auto tied = candidate(fork, block_id(side.header), bob.owner(), 32);
        fork.add(tied, now);
        const std::array losing{side, tied};
        require(node.try_accept_losing_batch(losing, now) == losing.size(), "v5 publishes staged detached bodies");
        const auto winner = candidate(fork, block_id(tied.header), bob.owner(), 33);
        require(node.accept_block(winner, now).tip_changed && !node.chain().is_active(id) &&
                node.pending().size() == 1, "v5 reorganization reads detached bodies and preserves the losing payment");
        latest = node.restart_anchor();
        node.verify();
    }
    {
        Node node(directory, params, ChainstateMode::separate_bodies);
        require(node.restart_anchor() == latest, "body separation is idempotent");
    }
    {
        Node node(directory, params, ChainstateMode::indexed_metadata, {}, unix_time, prefix, true);
        require(node.restart_anchor() == latest && node.chain().disk_selected(),
                "anchored indexed open reads detached prefix bodies");
        node.verify();
    }
    {
        Node node(directory, params, ChainstateMode::reindex);
        require(node.restart_anchor() == latest, "v5 reindex preserves accepted history");
        require(node.collect_branch_garbage().roots_verified == latest.blocks, "v5 collection verifies every branch");
    }
    {
        Database db(directory);
        require(db.scalar("PRAGMA user_version") == 5 &&
                db.scalar("SELECT count(*) FROM pragma_table_info('blocks') WHERE name='body'") == 0 &&
                db.scalar("SELECT count(*) FROM block_bodies WHERE body IS NOT NULL AND omitted IS NULL") ==
                    static_cast<sqlite3_int64>(latest.blocks),
                "schema v5 stores exactly one physical row per body");
    }
    const auto mark_omitted = [&] {
        Database db(directory);
        db.execute(omit_body_sql(2, id, checksum).c_str());
    };
    const auto repair = [&] { Chainstate::repair_block_body(directory, params, id, checksum, canonical); };
    {
        Database db(directory);
        db.execute("DELETE FROM block_bodies WHERE arrival=2");
    }
    rejects("absent physical row is corruption", [&] { Node node(directory, params); }, "record count");
    rejects("repair cannot recreate a missing storage row", repair, "record is missing");
    {
        Database db(directory);
        db.execute("INSERT INTO block_bodies(arrival,omitted) VALUES(999,zeroblob(48))");
    }
    rejects("matching row counts cannot hide an orphan body record", [&] { Node node(directory, params); },
            "no matching accepted block");
    {
        Database db(directory);
        db.execute("DELETE FROM block_bodies WHERE arrival=999");
        db.execute("INSERT INTO block_bodies(arrival,omitted) VALUES(2,zeroblob(48))");
    }
    rejects("fake omission is corruption", [&] { Node node(directory, params); }, "omission does not match");
    rejects("repair cannot accept a fake omission", repair, "omission does not match");
    mark_omitted();
    const auto unavailable = [&](ChainstateMode mode, std::optional<RestartAnchor> anchor = std::nullopt) {
        try {
            Node node(directory, params, mode, {}, unix_time, anchor);
        } catch (const BlockBodyUnavailable& e) {
            require(e.id == id, "unavailability identifies the expected inactive block");
            return;
        }
        throw Error("body omission did not stop full-history open");
    };
    unavailable(ChainstateMode::normal);
    unavailable(ChainstateMode::reindex);
    unavailable(ChainstateMode::normal, prefix);
    {
        Database db(directory);
        db.execute("UPDATE block_metadata SET body_hash=zeroblob(48) WHERE arrival=2");
    }
    rejects("a valid omission cannot mask corrupt metadata", [&] { Node node(directory, params); }, "omitted body identity");
    {
        Database db(directory);
        db.execute("UPDATE block_metadata SET body_hash=(SELECT body_hash FROM blocks WHERE arrival=2) WHERE arrival=2");
    }
    {
        FaultVfs vfs;
        injection = {Fault::disk_full, 1, 0, true, false};
        rejects("v5 restore rolls back on a full WAL", repair);
        require(injection.fired, "restore reaches the injected write fault");
    }
    unavailable(ChainstateMode::normal);
    repair();
    repair();
    {
        Node node(directory, params);
        require(node.restart_anchor() == latest && encode_block(node.block(id)) == canonical &&
                node.pending().size() == 1, "restoring an omission preserves settled and pending state");
        node.verify();
    }
}

void block_body_separation_faults(const std::filesystem::path& base, const KeyPair& owner) {
    const ConsensusParams params;
    for (const auto kind : {Fault::disk_full, Fault::sync_error, Fault::crash_sync}) {
        const auto directory = base / ("separate-bodies-" + std::to_string(static_cast<int>(kind)));
        RestartAnchor anchor;
        {
            Node node(directory, params, ChainstateMode::persistent_branches);
            node.mine(owner.owner(), params.genesis_timestamp + 1);
            anchor = node.restart_anchor();
        }
        { Node node(directory, params, ChainstateMode::block_metadata); }
        const auto migrate = [&] { Node node(directory, params, ChainstateMode::separate_bodies); };
        if (kind == Fault::crash_sync) {
            const auto child = ::fork();
            if (child < 0) throw Error("cannot fork body separation test");
            if (child == 0) {
                try {
                    FaultVfs vfs;
                    injection = {kind, 1, 0, true, false};
                    migrate();
                } catch (...) { ::_exit(90); }
                ::_exit(89);
            }
            int status = 0;
            require(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 88,
                    "body separation interruption reaches a WAL sync");
        } else {
            FaultVfs vfs;
            injection = {kind, 1, 0, true, false};
            rejects("body separation WAL failure", migrate);
            require(injection.fired, "body separation reaches the injected WAL failure");
        }
        {
            Database db(directory);
            const auto version = db.scalar("PRAGMA user_version");
            const auto inline_body = db.scalar("SELECT count(*) FROM pragma_table_info('blocks') WHERE name='body'");
            const auto body_table = db.scalar("SELECT count(*) FROM sqlite_schema WHERE name='block_bodies'");
            require((version == 4 && inline_body == 1 && body_table == 0) ||
                    (kind != Fault::disk_full && version == 5 && inline_body == 0 && body_table == 1),
                    "WAL recovery opens exactly one complete body layout");
        }
        { Node node(directory, params); require(node.restart_anchor() == anchor, "migration fault retains the same history"); node.verify(); }
        migrate();
        { Node node(directory, params); require(node.restart_anchor() == anchor, "migration retry retains the same history"); node.verify(); }
    }
}

void bulk_body_recovery_faults(const std::filesystem::path& directory, const KeyPair& owner,
                               HistoryRecoveryMode mode = HistoryRecoveryMode::verify) {
    const ConsensusParams params;
    std::array<Block, 2> blocks;
    RestartAnchor anchor;
    {
        Node node(directory, params, ChainstateMode::persistent_branches);
        blocks[0] = node.mine(owner.owner(), params.genesis_timestamp + 1);
        blocks[1] = node.mine(owner.owner(), params.genesis_timestamp + 2);
        anchor = node.restart_anchor();
    }
    { Node node(directory, params, ChainstateMode::block_metadata); }
    { Node node(directory, params, ChainstateMode::separate_bodies); }
    const auto recover = [&] {
        return Chainstate::restore_omitted_bodies(directory, params, [&](const Chainstate::BodyConsumer& consume) {
            for (const auto& block : blocks) consume(block, block_body_checksum(encode_block(block)));
        }, mode);
    };
    for (const auto kind : {Fault::disk_full, Fault::sync_error, Fault::crash_sync}) {
        {
            Database db(directory);
            std::uint64_t arrival = 0;
            for (const auto& block : blocks)
                db.execute(omit_body_sql(++arrival, block_id(block.header),
                                         block_body_checksum(encode_block(block))).c_str());
            if (mode == HistoryRecoveryMode::reindex) {
                db.execute("UPDATE blocks SET state_hash=zeroblob(48) WHERE arrival=1");
                db.execute("UPDATE metadata SET value=X'01' WHERE key='tip'");
            }
        }
        if (kind == Fault::crash_sync) {
            const auto child = ::fork();
            if (child < 0) throw Error("cannot fork bulk recovery test");
            if (child == 0) {
                try {
                    FaultVfs vfs;
                    injection = {kind, 1, 0, true, false};
                    (void)recover();
                } catch (...) { ::_exit(90); }
                ::_exit(89);
            }
            int status = 0;
            require(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 88,
                    "bulk recovery interruption reaches a WAL sync");
        } else {
            FaultVfs vfs;
            injection = {kind, 1, 0, true, false};
            rejects("bulk recovery WAL failure", [&] { (void)recover(); });
            require(injection.fired, "bulk recovery reaches the injected WAL fault");
        }
        sqlite3_int64 absent = 0;
        {
            Database db(directory);
            absent = db.scalar("SELECT count(*) FROM block_bodies WHERE body IS NULL AND omitted IS NOT NULL");
            if (mode == HistoryRecoveryMode::reindex) {
                const auto damaged = absent != 0 ? 1 : 0;
                require(db.scalar("SELECT count(*) FROM blocks WHERE state_hash=zeroblob(48)") == damaged &&
                        db.scalar("SELECT length(value) FROM metadata WHERE key='tip'") == (damaged ? 1 : 48),
                        "body replacement and derived-state rebuild have the same durable outcome");
            }
        }
        require(absent == 2 || (kind != Fault::disk_full && absent == 0),
                "WAL recovery publishes both replacements or keeps both omissions");
        require(recover() == static_cast<std::uint64_t>(absent) && recover() == 0,
                "bulk recovery can retry either durable outcome");
        Node node(directory, params);
        require(node.restart_anchor() == anchor, "bulk recovery preserves the complete accepted history");
        node.verify();
    }
}

enum class OmissionFixture { bodies, undo, history };

void stopped_omission_faults(const std::filesystem::path& directory, const KeyPair& owner, OmissionFixture mode) {
    const ConsensusParams params;
    const bool bodies = mode != OmissionFixture::undo;
    const bool history = mode == OmissionFixture::history;
    std::array<Block, 2> blocks;
    RestartAnchor anchor;
    {
        Node node(directory, params, ChainstateMode::persistent_branches);
        blocks[0] = node.mine(owner.owner(), params.genesis_timestamp + 1);
        blocks[1] = node.mine(owner.owner(), params.genesis_timestamp + 2);
        if (history) node.mine(owner.owner(), params.genesis_timestamp + 3);
        anchor = node.restart_anchor();
    }
    { Node node(directory, params, ChainstateMode::block_metadata); }
    { Node node(directory, params, ChainstateMode::separate_bodies); }
    if (mode != OmissionFixture::bodies) { Node node(directory, params, ChainstateMode::undo_omissions); }
    const std::array ids{block_id(blocks[0].header), block_id(blocks[1].header)};
    const auto supply = [&](const Chainstate::BodyConsumer& consume) {
        for (const auto& block : blocks) consume(block, block_body_checksum(encode_block(block)));
    };
    const auto omit = [&] {
        if (history) {
            const auto report = Chainstate::prune_history(directory, params, anchor, 1, supply);
            require(report.omitted_bodies == report.omitted_undo, "combined pruning reports matching replacements");
            return report.omitted_bodies;
        }
        return bodies ? Chainstate::omit_block_bodies(directory, params, anchor, ids, supply)
                      : Chainstate::omit_undo(directory, params, anchor, ids);
    };
    for (const auto kind : {Fault::disk_full, Fault::sync_error, Fault::crash_sync}) {
        if (kind == Fault::crash_sync) {
            const auto child = ::fork();
            if (child < 0) throw Error("cannot fork stopped omission test");
            if (child == 0) {
                try {
                    FaultVfs vfs;
                    injection = {kind, 1, 0, true, false};
                    (void)omit();
                } catch (...) { ::_exit(90); }
                ::_exit(89);
            }
            int status = 0;
            require(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 88,
                    "stopped omission interruption reaches a WAL sync");
        } else {
            FaultVfs vfs;
            injection = {kind, 1, 0, true, false};
            rejects("stopped omission WAL failure", [&] { (void)omit(); });
            require(injection.fired, "stopped omission reaches the injected WAL fault");
        }
        sqlite3_int64 omitted;
        {
            Database db(directory);
            omitted = db.scalar(bodies ? "SELECT count(*) FROM block_bodies WHERE body IS NULL AND omitted IS NOT NULL"
                                       : "SELECT count(*) FROM blocks WHERE length(undo)=60");
            if (history)
                require(db.scalar("SELECT count(*) FROM blocks WHERE length(undo)=60") == omitted,
                        "body and undo omissions share the same durable outcome");
        }
        require(omitted == 0 || (kind != Fault::disk_full && omitted == 2),
                "WAL recovery exposes either every omission or none");
        require(omit() == static_cast<std::size_t>(2 - omitted) && omit() == 0,
                "stopped omission retries either durable outcome");
        {
            const auto policy = bodies ? OmittedBodyPolicy::allow_anchored : OmittedBodyPolicy::require_all;
            Node node(directory, params, ChainstateMode::normal, {}, unix_time, anchor, false, policy);
            require(node.restart_anchor() == anchor, "stopped omission preserves the full restart anchor");
            if (!bodies) node.verify();
        }
        if (bodies) {
            const auto recovery = history ? HistoryRecoveryMode::reindex : HistoryRecoveryMode::verify;
            require(Chainstate::restore_omitted_bodies(directory, params, supply, recovery) == ids.size(),
                    "both bodies restore after an interrupted omission");
        }
        { Node node(directory, params, ChainstateMode::reindex); node.verify(); }
    }
}

void branch_restore_faults(const std::filesystem::path& directory, const KeyPair& owner) {
    const ConsensusParams params;
    std::array<Block, 2> blocks;
    RestartAnchor anchor;
    Hash genesis;
    {
        Node node(directory, params, ChainstateMode::persistent_branches);
        genesis = node.chain().genesis_id();
        blocks[0] = node.mine(owner.owner(), params.genesis_timestamp + 1);
        blocks[1] = node.mine(owner.owner(), params.genesis_timestamp + 2);
        node.mine(owner.owner(), params.genesis_timestamp + 3);
        anchor = node.restart_anchor();
    }
    { Node node(directory, params, ChainstateMode::block_metadata); }
    { Node node(directory, params, ChainstateMode::separate_bodies); }
    { Node node(directory, params, ChainstateMode::undo_omissions); }
    const std::array ids{block_id(blocks[0].header), block_id(blocks[1].header)};
    std::array<Bytes, 2> canonical;
    {
        Database db(directory);
        for (std::size_t index = 0; index < ids.size(); ++index)
            canonical[index] = db.bytes("SELECT undo FROM blocks WHERE id=X'" + hex(ids[index]) + "'");
    }
    constexpr auto historical =
        " FROM branch_nodes WHERE hash IN (SELECT root FROM branch_roots WHERE block_id != "
        "(SELECT value FROM metadata WHERE key='tip'))";
    const auto recovered_rows = [&] {
        Database db(directory);
        const auto sql = std::string("SELECT count(*)") + historical;
        return db.scalar(sql.c_str());
    };
    const auto repair = [&] {
        return Chainstate::restore_branch_nodes(directory, params, anchor, genesis,
            block_id(blocks[1].header), [&](const Chainstate::BodyConsumer& consume) {
                // The provider can acquire the main writer before passing the
                // staged bodies. Replay subsequently owns it to publish nodes.
                Database probe(directory);
                probe.execute("BEGIN IMMEDIATE");
                probe.execute("ROLLBACK");
                for (const auto& block : blocks) consume(block, block_body_checksum(encode_block(block)));
            });
    };
    for (const auto kind : {Fault::disk_full, Fault::sync_error, Fault::crash_sync}) {
        require(Chainstate::omit_undo(directory, params, anchor, ids) == ids.size(),
                "each recovery fault starts with genuine undo omissions");
        std::array<Bytes, 2> markers;
        {
            Database db(directory);
            for (std::size_t index = 0; index < ids.size(); ++index)
                markers[index] = db.bytes("SELECT undo FROM blocks WHERE id=X'" + hex(ids[index]) + "'");
            const auto sql = std::string("DELETE") + historical;
            db.execute(sql.c_str());
        }
        if (kind == Fault::crash_sync) {
            const auto child = ::fork();
            if (child < 0) throw Error("cannot fork branch recovery test");
            if (child == 0) {
                try {
                    FaultVfs vfs;
                    injection = {kind, 1, 0, true, false};
                    (void)repair();
                } catch (...) { ::_exit(90); }
                ::_exit(89);
            }
            int status = 0;
            require(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 88,
                    "branch recovery interruption reaches a WAL sync");
        } else {
            FaultVfs vfs;
            injection = {kind, 1, 0, true, false};
            rejects("branch recovery WAL failure", [&] { (void)repair(); });
            require(injection.fired, "branch recovery reaches the injected WAL fault");
        }
        const auto actual = recovered_rows();
        require(actual == 0 || (kind != Fault::disk_full && actual == 2),
                "WAL recovery publishes both historical roots or neither");
        {
            Database db(directory);
            for (std::size_t index = 0; index < ids.size(); ++index)
                require(db.bytes("SELECT undo FROM blocks WHERE id=X'" + hex(ids[index]) + "'") ==
                            (actual == 2 ? canonical[index] : markers[index]),
                        "undo and tree recovery share the same exact durable outcome");
        }
        const auto recovered = repair();
        const auto retried = repair();
        require(recovered.restored_nodes == static_cast<std::size_t>(2 - actual) &&
                    recovered.restored_undos == static_cast<std::size_t>(2 - actual) &&
                    recovered.restored_undo_bytes == (actual == 0 ? canonical[0].size() + canonical[1].size() : 0) &&
                    retried.restored_nodes == 0 && retried.restored_undos == 0 && retried.restored_undo_bytes == 0,
                "branch recovery retries either durable outcome with exact undo accounting");
        {
            Database db(directory);
            for (std::size_t index = 0; index < ids.size(); ++index)
                require(db.bytes("SELECT undo FROM blocks WHERE id=X'" + hex(ids[index]) + "'") == canonical[index],
                        "retry restores the original canonical undo bytes");
        }
        Node node(directory, params);
        require(node.restart_anchor() == anchor, "branch recovery preserves the complete restart anchor");
        node.verify();
    }
}

void branch_restore_undo_budget(const std::filesystem::path& directory, const KeyPair& owner) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto now = params.genesis_timestamp + 100'000;
    std::array<Block, 4> blocks;
    std::array<LedgerDelta, 4> deltas;
    RestartAnchor anchor;
    Hash genesis, tip;
    {
        Node node(directory, params, ChainstateMode::persistent_branches);
        genesis = node.chain().genesis_id();
        blocks[0] = candidate(node.chain(), node.chain().tip(), owner.owner(), 1, 18);
        node.accept_block(blocks[0], now);
        const auto& funding = blocks[0].transactions.front();
        for (std::size_t batch = 0; batch < 2; ++batch) {
            auto block = candidate(node.chain(), node.chain().tip(), owner.owner(), batch + 2);
            constexpr Amount fee = 1000;
            for (std::size_t index = 0; index < 9; ++index) {
                const auto output = static_cast<std::uint32_t>(batch * 9 + index);
                Transaction payment;
                payment.network = params.network;
                payment.inputs.push_back({{transaction_id(funding), output}, 0xffffffffU, owner.public_key(), {}});
                const auto amount = funding.outputs.at(output).amount - fee;
                const auto portion = amount / MAX_OUTPUTS;
                for (std::size_t part = 0; part < MAX_OUTPUTS; ++part)
                    payment.outputs.push_back({part + 1 == MAX_OUTPUTS ? amount - portion * (MAX_OUTPUTS - 1) : portion,
                                               ML_DSA_65, owner.owner()});
                payment.inputs.front().signature = owner.sign(signing_message(payment, 0, {funding.outputs.at(output)}));
                block.transactions.push_back(std::move(payment));
            }
            block.transactions.front().outputs.front().amount += 9 * fee;
            remine(block, params);
            node.accept_block(block, now);
            blocks[batch + 1] = std::move(block);
        }
        blocks[3] = candidate(node.chain(), node.chain().tip(), owner.owner(), 4);
        node.accept_block(blocks[3], now);
        node.accept_block(candidate(node.chain(), node.chain().tip(), owner.owner(), 5), now);
        tip = node.chain().tip();
        anchor = node.restart_anchor();
        for (std::size_t index = 0; index < blocks.size(); ++index)
            deltas[index] = *node.chain().delta(block_id(blocks[index].header));
    }
    { Node node(directory, params, ChainstateMode::block_metadata); }
    { Node node(directory, params, ChainstateMode::separate_bodies); }
    { Node node(directory, params, ChainstateMode::undo_omissions); }
    std::array<Hash, 4> ids;
    std::array<Bytes, 4> canonical, markers;
    {
        Database db(directory);
        for (std::size_t index = 0; index < blocks.size(); ++index) {
            ids[index] = block_id(blocks[index].header);
            canonical[index] = db.bytes("SELECT undo FROM blocks WHERE id=X'" + hex(ids[index]) + "'");
        }
    }
    require(canonical[1].size() > MAX_BRANCH_RESTORED_UNDO_BYTES / 2 &&
                canonical[1].size() < MAX_BRANCH_RESTORED_UNDO_BYTES &&
                canonical[2].size() > MAX_BRANCH_RESTORED_UNDO_BYTES / 2,
            "two valid signed multi-output blocks exceed one transaction's undo budget");
    require(Chainstate::omit_undo(directory, params, anchor, ids) == ids.size(),
            "budget fixture omits exact independently replayed undo");
    {
        Database db(directory);
        for (std::size_t index = 0; index < ids.size(); ++index)
            markers[index] = db.bytes("SELECT undo FROM blocks WHERE id=X'" + hex(ids[index]) + "'");
    }
    const auto repair = [&](const std::function<void()>& before_write = {}) {
        return Chainstate::restore_branch_nodes(directory, params, anchor, genesis, ids.back(),
            [&](const Chainstate::BodyConsumer& consume) {
                for (const auto& block : blocks) consume(block, block_body_checksum(encode_block(block)));
                if (before_write) before_write();
            });
    };
    const auto restored_bytes = canonical[0].size() + canonical[1].size() + canonical[3].size();
    require(restored_bytes <= MAX_BRANCH_RESTORED_UNDO_BYTES &&
                restored_bytes + canonical[2].size() > MAX_BRANCH_RESTORED_UNDO_BYTES,
            "the small tail still fits after the second large undo is skipped");
    auto damaged = markers[2];
    damaged.back() ^= 1;
    operational_rejection("an over-budget omission is still authenticated after load", [&] {
        (void)repair([&] {
            Database db(directory);
            db.execute(("UPDATE blocks SET undo=X'" + hex(damaged) + "' WHERE id=X'" + hex(ids[2]) + "'").c_str());
        });
    });
    {
        Database db(directory);
        for (std::size_t index = 0; index < ids.size(); ++index)
            require(db.bytes("SELECT undo FROM blocks WHERE id=X'" + hex(ids[index]) + "'") ==
                        (index == 2 ? damaged : markers[index]),
                    "a bad over-budget marker rolls back earlier undo replacements");
        db.execute(("UPDATE blocks SET undo=X'" + hex(markers[2]) + "' WHERE id=X'" + hex(ids[2]) + "'").c_str());
    }
    Bytes tail_root;
    {
        Database db(directory);
        tail_root = db.bytes("SELECT root FROM branch_roots WHERE block_id=X'" + hex(ids.back()) + "'");
    }
    operational_rejection("a later root mismatch rolls back earlier undo retention", [&] {
        (void)repair([&] {
            Database db(directory);
            db.execute(("UPDATE branch_roots SET root=zeroblob(48) WHERE block_id=X'" + hex(ids.back()) + "'").c_str());
        });
    });
    {
        Database db(directory);
        for (std::size_t index = 0; index < ids.size(); ++index)
            require(db.bytes("SELECT undo FROM blocks WHERE id=X'" + hex(ids[index]) + "'") == markers[index],
                    "root authentication failure retains every original omission");
        require(db.bytes("SELECT root FROM branch_roots WHERE block_id=X'" + hex(ids.back()) + "'") == Bytes(48),
                "recovery does not replace a corrupted root with a computed value");
        db.execute(("UPDATE branch_roots SET root=X'" + hex(tail_root) + "' WHERE block_id=X'" +
                    hex(ids.back()) + "'").c_str());
    }
    const auto first = repair();
    require(first.replayed_blocks == blocks.size() && first.restored_nodes == 0 && first.restored_roots == 0 &&
                first.restored_undos == 3 && first.restored_undo_bytes == restored_bytes,
            "undo-only recovery commits exactly the records that fit its byte budget");
    {
        Node node(directory, params, ChainstateMode::indexed_metadata, {}, unix_time, anchor);
        Database db(directory);
        for (std::size_t index = 0; index < ids.size(); ++index) {
            require(db.bytes("SELECT undo FROM blocks WHERE id=X'" + hex(ids[index]) + "'") ==
                        (index == 2 ? markers[index] : canonical[index]),
                    "retention preserves exact canonical bytes or the unchanged over-budget marker");
            require(*node.chain().delta(ids[index]) == deltas[index],
                    "retained and skipped undo reproduce the same validated delta");
        }
        require(node.chain().tip() == tip && node.restart_anchor() == anchor &&
                    db.bytes("SELECT undo FROM blocks WHERE id=X'" + hex(ids[2]) + "'") == markers[2],
                "fallback replay changes neither the marker nor the selected history");
    }
    const auto second = repair();
    require(second.restored_nodes == 0 && second.restored_roots == 0 && second.restored_undos == 1 &&
                second.restored_undo_bytes == canonical[2].size(),
            "a new repair transaction can retain the previously skipped undo");
    const auto retried = repair();
    require(retried.restored_undos == 0 && retried.restored_undo_bytes == 0,
            "an exact retry neither rewrites nor charges retained undo");
    {
        Database db(directory);
        for (std::size_t index = 0; index < ids.size(); ++index)
            require(db.bytes("SELECT undo FROM blocks WHERE id=X'" + hex(ids[index]) + "'") == canonical[index],
                    "successive bounded repairs recover all original undo bytes");
    }
    require(Chainstate::omit_undo(directory, params, anchor, ids) == ids.size(),
            "materialized undo can be independently pruned again");
    const auto repruned = repair();
    require(repruned.restored_undos == first.restored_undos && repruned.restored_undo_bytes == restored_bytes,
            "repeat pruning and recovery use a fresh bounded retention budget");
}

void branch_pruning_faults(const std::filesystem::path& base, const KeyPair& owner) {
    const ConsensusParams params;
    for (const auto kind : {Fault::disk_full, Fault::sync_error, Fault::crash_sync}) {
        const auto directory = base / std::to_string(static_cast<int>(kind));
        std::array<Block, 4> blocks;
        RestartAnchor anchor;
        {
            Node node(directory, params, ChainstateMode::persistent_branches);
            for (std::size_t index = 0; index < blocks.size(); ++index)
                blocks[index] = node.mine(owner.owner(), params.genesis_timestamp + index + 1);
            anchor = node.restart_anchor();
        }
        { Node node(directory, params, ChainstateMode::block_metadata); }
        { Node node(directory, params, ChainstateMode::separate_bodies); }
        { Node node(directory, params, ChainstateMode::undo_omissions); }
        const auto supply = [&](const Chainstate::BodyConsumer& consume) {
            for (const auto& block : blocks) consume(block, block_body_checksum(encode_block(block)));
        };
        const auto prune = [&] {
            return Chainstate::prune_branch_state(directory, params, anchor, 1, 2, supply);
        };
        if (kind == Fault::crash_sync) {
            const auto child = ::fork();
            if (child < 0) throw Error("cannot fork branch pruning test");
            if (child == 0) {
                try {
                    FaultVfs vfs;
                    injection = {kind, 1, 0, true, false};
                    (void)prune();
                } catch (...) { ::_exit(90); }
                ::_exit(89);
            }
            int status = 0;
            require(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 88,
                    "branch pruning interruption reaches a WAL sync");
        } else {
            FaultVfs vfs;
            injection = {kind, 1, 0, true, false};
            rejects("branch pruning WAL failure", [&] { (void)prune(); });
            require(injection.fired, "branch pruning reaches the injected WAL failure");
        }
        sqlite3_int64 version, markers, absent;
        {
            Database db(directory);
            version = db.scalar("PRAGMA user_version");
            markers = version == 7 ? db.scalar("SELECT count(*) FROM branch_omissions") : 0;
            absent = db.scalar("SELECT count(*) FROM branch_roots r WHERE NOT EXISTS "
                               "(SELECT 1 FROM branch_nodes n WHERE n.hash=r.root)");
            require(db.scalar("SELECT count(*) FROM sqlite_schema WHERE name='branch_omissions'") ==
                    (version == 7 ? 1 : 0), "branch omission schema commits with the version");
        }
        require((version == 6 && absent == 0) ||
                (kind != Fault::disk_full && version == 7 && markers == 2 && absent == 2),
                "WAL recovery publishes the marks and sweep together");
        require(prune().omitted_roots == static_cast<std::uint64_t>(2 - markers) && prune().omitted_roots == 0,
                "branch pruning retries either durable outcome");
        const auto omitted = block_id(blocks[0].header);
        auto losing = blocks[1];
        ++losing.transactions.front().coinbase_nonce;
        losing.header.merkle = merkle_root(losing.transactions);
        mine_header(losing.header, params);
        const auto accept = [&](bool available) {
            Node node(directory, params, ChainstateMode::indexed_metadata, {}, unix_time, anchor, true);
            try {
                const auto result = node.accept_block(losing, unix_time());
                require(available && result.added && !result.tip_changed,
                        "a losing child can extend its recovered historical parent");
            } catch (const BranchStateUnavailable& error) {
                require(!available && error.id == omitted && node.restart_anchor() == anchor,
                        "only a checked missing parent reports operational unavailability");
            }
        };
        accept(false);
        const auto repair = Chainstate::restore_branch_nodes(directory, params, anchor,
            block_id(genesis_block(params).header), omitted, supply);
        require(repair.restored_roots == 1 && repair.restored_nodes > 0, "restoring a range clears only its own marker");
        accept(true);
        Node rebuilt(directory, params, ChainstateMode::reindex);
        require(rebuilt.chain().arrival_count() == 5, "ordinary growth survives branch pruning and full reindex");
        rebuilt.verify();
    }
}
}

int main() {
    try {
        require_crypto();
        TemporaryDirectory temporary;
        const auto alice = KeyPair::generate();
        const auto bob = KeyPair::generate();
        persistent_consensus_view(temporary.path / "persistent-consensus", alice, bob);
        history_only_view(temporary.path / "history-only", alice);
        cached_ledger_snapshot(temporary.path / "cached-ledger", alice);
        snapshot_view(temporary.path / "snapshot", alice);
        corrupt_coin_view(temporary.path / "corrupt-coins", alice);
        submission_view_failure(temporary.path / "submission-failure", alice, bob);
        view_read_errors(temporary.path / "read-faults", alice);
        view_cleanup_errors(temporary.path / "cleanup-faults");
        submission_cleanup_error(temporary.path / "submission-cleanup", alice, bob);
        mining_view_failures(temporary.path / "mining-view", alice, bob);
        mining_read_error(temporary.path / "mining-read", alice, bob);
        mining_cleanup_error(temporary.path / "mining-cleanup", alice, bob);
        restart_and_reorg(temporary.path / "restart", alice, bob);
        owned_body_reads(temporary.path / "owned-bodies", alice, bob);
        live_body_corruption(temporary.path / "live-corruption", alice);
        reorg_body_failure(temporary.path / "reorg-read-failure", alice, bob);
        coordinated_body_validation(temporary.path / "coordinated-body", alice);
        corruption_and_reindex(temporary.path / "corruption", alice);
        atomic_legacy_import(temporary.path / "legacy", alice);
        missing_authoritative_store(temporary.path / "missing", alice);
        rejected_wal_metadata(temporary.path / "invalid-wal", alice);
        migration_boundary_recovery(temporary.path, alice);
        frozen_legacy_source(temporary.path, alice);
        storage_faults(temporary.path, alice);
        durable_block_metadata(temporary.path / "durable-block-metadata", alice, bob);
        block_metadata_migration_faults(temporary.path, alice);
        block_body_repair_faults(temporary.path / "body-repair-faults", alice);
        separate_block_bodies(temporary.path / "separate-bodies", alice, bob);
        block_body_separation_faults(temporary.path, alice);
        bulk_body_recovery_faults(temporary.path / "bulk-body-recovery", alice);
        bulk_body_recovery_faults(temporary.path / "bulk-body-recovery-reindex", alice, HistoryRecoveryMode::reindex);
        stopped_omission_faults(temporary.path / "undo-omission-faults", alice, OmissionFixture::undo);
        stopped_omission_faults(temporary.path / "body-omission-faults", alice, OmissionFixture::bodies);
        stopped_omission_faults(temporary.path / "history-prune-faults", alice, OmissionFixture::history);
        branch_restore_faults(temporary.path / "branch-restore-faults", alice);
        branch_restore_undo_budget(temporary.path / "branch-restore-undo-budget", alice);
        branch_pruning_faults(temporary.path / "branch-pruning-faults", alice);
        std::cout << "storage: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
