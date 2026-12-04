// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/node.hpp"
#include "private_index_collection_alloc.hpp"
#include <openssl/evp.h>
#include <sqlite3.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>

#ifndef CUPID_BENCH_BUILD_TYPE
#define CUPID_BENCH_BUILD_TYPE "unspecified"
#endif
#ifndef CUPID_BENCH_SANITIZERS
#define CUPID_BENCH_SANITIZERS 0
#endif

namespace {
using namespace cupid;
using Clock = std::chrono::steady_clock;
using Sha256 = std::array<Byte, 32>;
constexpr std::uint64_t MAX_BLOCKS = 10'000, MAX_INPUT_BYTES = 256 * 1024 * 1024;
constexpr std::uint32_t MAX_FRAME_BYTES = 64 * 1024;
constexpr std::size_t HEADER_BYTES = 184;
constexpr Amount FEE = 2000;
constexpr std::array<Byte, 8> MAGIC{'C', 'U', 'P', 'I', 'G', 'C', '0', '1'};
const ConsensusParams rules = [] {
    ConsensusParams value;
    value.coinbase_maturity = 1;
    return value;
}();
const auto validation_time = rules.genesis_timestamp + 1'000'000;

void require(bool condition, const char* reason) { if (!condition) throw Error(reason); }
std::uint64_t integer(std::string_view text) {
    std::uint64_t value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    require(!text.empty() && parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size(),
            "benchmark counts must be unsigned integers");
    return value;
}
void put(Bytes& out, std::uint64_t value, std::size_t width) {
    for (std::size_t index = 0; index < width; ++index) out.push_back(static_cast<Byte>(value >> (8 * index)));
}
template<class Range> void append(Bytes& out, const Range& value) { out.insert(out.end(), value.begin(), value.end()); }

class Digest {
public:
    Digest() : context_(EVP_MD_CTX_new(), EVP_MD_CTX_free) {
        require(context_ && EVP_DigestInit_ex(context_.get(), EVP_sha256(), nullptr) == 1, "cannot initialize input SHA-256");
    }
    void update(std::span<const Byte> bytes) {
        require(!finished_ && EVP_DigestUpdate(context_.get(), bytes.data(), bytes.size()) == 1, "cannot hash fixture bytes");
    }
    Sha256 finish() {
        Sha256 result{};
        unsigned length = 0;
        require(!finished_ && EVP_DigestFinal_ex(context_.get(), result.data(), &length) == 1 && length == result.size(),
                "cannot finish fixture SHA-256");
        finished_ = true;
        return result;
    }
private:
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context_;
    bool finished_ = false;
};

struct FileIdentity { Sha256 digest{}; std::uint64_t bytes = 0; };
FileIdentity file_identity(const std::filesystem::path& path) {
    require(std::filesystem::is_regular_file(path) && std::filesystem::file_size(path) <= MAX_INPUT_BYTES,
            "fixture must be a regular file within the input byte limit");
    std::ifstream input(path, std::ios::binary);
    require(input.is_open(), "cannot open signed fixture");
    Digest digest;
    std::array<Byte, 65'536> buffer{};
    std::uint64_t bytes = 0;
    for (;;) {
        input.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
        const auto count = input.gcount();
        require(count >= 0 && static_cast<std::uint64_t>(count) <= MAX_INPUT_BYTES - bytes, "fixture exceeds input byte limit");
        digest.update(std::span<const Byte>(buffer.data(), static_cast<std::size_t>(count)));
        bytes += static_cast<std::uint64_t>(count);
        if (input.eof()) break;
        require(static_cast<bool>(input), "cannot read fixture for SHA-256");
    }
    require(!input.bad() && bytes >= HEADER_BYTES, "fixture file is incomplete");
    return {digest.finish(), bytes};
}

struct FixtureHeader {
    std::uint64_t blocks = 0;
    std::array<Hash, 2> owners{};
};
Bytes encode_fixture_header(const FixtureHeader& value) {
    Bytes bytes(MAGIC.begin(), MAGIC.end());
    put(bytes, rules.network, 4);
    put(bytes, rules.pow_limit_bits, 4);
    put(bytes, rules.coinbase_maturity, 8);
    put(bytes, rules.halving_interval, 8);
    put(bytes, value.blocks, 8);
    append(bytes, block_id(genesis_block(rules).header));
    for (const auto& owner : value.owners) append(bytes, owner);
    require(bytes.size() == HEADER_BYTES, "fixture header size is inconsistent");
    return bytes;
}

class Input {
public:
    explicit Input(const std::filesystem::path& path) : identity(file_identity(path)), input_(path, std::ios::binary) {
        Bytes encoded(HEADER_BYTES);
        read(encoded);
        std::size_t position = 0;
        const auto take = [&](std::size_t width) {
            require(width <= encoded.size() - position, "fixture header field exceeds its frame");
            std::uint64_t result = 0;
            for (std::size_t index = 0; index < width; ++index)
                result |= static_cast<std::uint64_t>(encoded[position++]) << (8 * index);
            return result;
        };
        require(std::equal(MAGIC.begin(), MAGIC.end(), encoded.begin()), "unsupported collection fixture format");
        position = MAGIC.size();
        require(take(4) == rules.network && take(4) == rules.pow_limit_bits &&
                take(8) == rules.coinbase_maturity && take(8) == rules.halving_interval,
                "fixture parameters differ from this disposable regtest profile");
        header.blocks = take(8);
        require(header.blocks >= 2 && header.blocks <= MAX_BLOCKS, "fixture block count must be in 2..10000");
        const auto genesis = block_id(genesis_block(rules).header);
        require(std::equal(genesis.begin(), genesis.end(), encoded.begin() + static_cast<std::ptrdiff_t>(position)),
                "fixture genesis identity differs from this regtest profile");
        position += genesis.size();
        for (auto& owner : header.owners) {
            std::copy_n(encoded.begin() + static_cast<std::ptrdiff_t>(position), owner.size(), owner.begin());
            position += owner.size();
        }
        require(position == encoded.size() && !is_zero(header.owners[0]) && !is_zero(header.owners[1]) &&
                header.owners[0] != header.owners[1] && encode_fixture_header(header) == encoded,
                "fixture owner bindings or header encoding are invalid");
        commitment_ = tagged_hash("CupidCoin/private-index-fixture/start/v1", encoded);
    }
    Block next() {
        require(count_ < header.blocks, "fixture contains too many requested frames");
        std::array<Byte, 4> prefix{};
        read(prefix);
        std::uint32_t size = 0;
        for (unsigned index = 0; index < prefix.size(); ++index)
            size |= static_cast<std::uint32_t>(prefix[index]) << (8 * index);
        require(size != 0 && size <= MAX_FRAME_BYTES && size <= MAX_BLOCK_BYTES, "fixture block exceeds its byte limit");
        Bytes body(size);
        read(body);
        auto block = decode_block(body);
        require(encode_block(block) == body, "fixture block encoding is not canonical");
        const auto body_hash = block_body_checksum(body);
        commitment_ = tagged_hash_parts("CupidCoin/private-index-fixture/frame/v1", {commitment_, body_hash});
        ++count_;
        return block;
    }
    void finish() {
        require(count_ == header.blocks && bytes_ == identity.bytes && input_.peek() == std::char_traits<char>::eof() &&
                !input_.bad(), "fixture has a missing frame or trailing data");
        require(digest_.finish() == identity.digest, "consumed signed input changed after its initial SHA-256 pass");
    }
    const Hash& commitment() const noexcept { return commitment_; }
    FileIdentity identity;
    FixtureHeader header;
private:
    void read(std::span<Byte> bytes) {
        require(bytes.size() <= MAX_INPUT_BYTES - bytes_, "fixture read exceeds its total byte limit");
        input_.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        require(static_cast<bool>(input_), "cannot read complete signed fixture frame");
        digest_.update(bytes);
        bytes_ += bytes.size();
    }
    std::ifstream input_;
    Digest digest_;
    std::uint64_t bytes_ = 0, count_ = 0;
    Hash commitment_{};
};

class Output {
public:
    Output(const std::filesystem::path& path, const FixtureHeader& header) : expected_(header.blocks) {
        descriptor_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        require(descriptor_ >= 0, "cannot create fixture; the output must not already exist");
        try {
            const auto bytes = encode_fixture_header(header);
            write(bytes);
            commitment_ = tagged_hash("CupidCoin/private-index-fixture/start/v1", bytes);
        } catch (...) { ::close(descriptor_); descriptor_ = -1; throw; }
    }
    ~Output() { if (descriptor_ >= 0) ::close(descriptor_); }
    Output(const Output&) = delete;
    Output& operator=(const Output&) = delete;
    void block(const Block& value) {
        require(count_ < expected_, "record generated too many blocks");
        const auto body = encode_block(value);
        require(!body.empty() && body.size() <= MAX_FRAME_BYTES, "generated block exceeds fixture byte limit");
        Bytes frame;
        put(frame, body.size(), 4);
        write(frame);
        write(body);
        const auto body_hash = block_body_checksum(body);
        commitment_ = tagged_hash_parts("CupidCoin/private-index-fixture/frame/v1", {commitment_, body_hash});
        ++count_;
    }
    FileIdentity finish() {
        require(count_ == expected_, "record did not generate its declared block count");
        const auto descriptor = descriptor_;
        descriptor_ = -1;
        require(::close(descriptor) == 0, "cannot close recorded fixture");
        return {digest_.finish(), bytes_};
    }
    const Hash& commitment() const noexcept { return commitment_; }
private:
    void write(std::span<const Byte> bytes) {
        require(bytes.size() <= MAX_INPUT_BYTES - bytes_, "recorded fixture exceeds total byte limit");
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            const auto count = ::write(descriptor_, bytes.data() + offset, bytes.size() - offset);
            if (count < 0 && errno == EINTR) continue;
            require(count > 0, "cannot write complete signed fixture frame");
            offset += static_cast<std::size_t>(count);
        }
        digest_.update(bytes);
        bytes_ += bytes.size();
    }
    int descriptor_ = -1;
    Digest digest_;
    std::uint64_t expected_, count_ = 0, bytes_ = 0;
    Hash commitment_{};
};

Amount checked_total(const Utxos& coins) {
    Amount total = 0;
    for (const auto& [point, coin] : coins) {
        (void)point;
        require(coin.output.amount <= MAX_MONEY - total, "fixture monetary sum exceeds the protocol bound");
        total += coin.output.amount;
    }
    return total;
}
Amount expected_subsidy(std::uint64_t height) {
    const auto halves = height / rules.halving_interval;
    return halves >= 64 ? 0 : INITIAL_SUBSIDY >> halves;
}

// This ledger follows the fixture's explicit flow rather than applying a
// production LedgerDelta: every prior coin is consumed and exactly two remain.
void reconcile_block(Ledger& ledger, const Block& block, const FixtureHeader& fixture) {
    const auto height = block.header.height;
    require(height != 0 && height <= fixture.blocks && block.transactions.size() == (height == 1 ? 1U : 2U),
            "block does not have the declared consolidation shape");
    const auto& owner = fixture.owners[(height - 1) % 2];
    const auto fee = height == 1 ? 0 : FEE;
    const auto& reward = block.transactions.front();
    require(reward.coinbase && reward.inputs.empty() && reward.coinbase_height == height && reward.outputs.size() == 1 &&
            reward.outputs.front() == TxOutput{expected_subsidy(height) + fee, ML_DSA_65, owner},
            "fixture coinbase differs from the independently calculated subsidy and fee");
    if (height == 1) require(ledger.coins.empty() && ledger.transaction_ids.empty(), "funding starts with an empty ledger");
    else {
        const auto& payment = block.transactions.at(1);
        const auto total = checked_total(ledger.coins);
        require(!payment.coinbase && total > FEE && payment.inputs.size() == ledger.coins.size() &&
                payment.outputs.size() == 1 && payment.outputs.front() == TxOutput{total - FEE, ML_DSA_65, owner},
                "consolidation does not spend the entire prior state into its declared payment");
        auto previous = ledger.coins.begin();
        for (const auto& input : payment.inputs) {
            require(previous != ledger.coins.end() && input.previous == previous->first,
                    "consolidation input order differs from the complete previous UTXO set");
            ++previous;
        }
        require(previous == ledger.coins.end(), "consolidation omitted a previous coin");
        ledger.coins.clear();
        const auto id = transaction_id(payment);
        require(ledger.transaction_ids.insert(id).second &&
                ledger.coins.emplace(OutPoint{id, 0}, Coin{payment.outputs.front(), height, false}).second,
                "consolidation payment reuses a transaction or outpoint");
    }
    const auto reward_id = transaction_id(reward);
    require(ledger.transaction_ids.insert(reward_id).second &&
            ledger.coins.emplace(OutPoint{reward_id, 0}, Coin{reward.outputs.front(), height, true}).second,
            "fixture reward reuses a transaction or outpoint");
    require(ledger.coins.size() == (height == 1 ? 1U : 2U) && ledger.transaction_ids.size() == 2 * height - 1,
            "fixture live coins or growing transaction history differ from the independent shape");
}

Block next_block(const Chain& reference, const Ledger& ledger, const std::array<KeyPair, 2>& keys) {
    const auto height = reference.tip_header().height + 1;
    const auto& recipient = keys[(height - 1) % 2];
    Block block;
    block.header.network = rules.network;
    block.header.previous = reference.tip();
    block.header.height = height;
    block.header.timestamp = rules.genesis_timestamp + height;
    block.header.bits = rules.pow_limit_bits;
    Transaction reward;
    reward.network = rules.network;
    reward.coinbase = true;
    reward.coinbase_height = height;
    reward.coinbase_nonce = height;
    reward.outputs = {{subsidy(height, rules) + (height == 1 ? 0 : FEE), ML_DSA_65, recipient.owner()}};
    block.transactions.push_back(std::move(reward));
    if (height != 1) {
        const auto& sender = keys[(height - 2) % 2];
        Transaction payment;
        payment.network = rules.network;
        const auto public_key = sender.public_key();
        std::vector<TxOutput> previous_outputs;
        for (const auto& [point, coin] : ledger.coins) {
            require(coin.output.owner == sender.owner(), "fixture consolidation selected a different signing owner");
            payment.inputs.push_back({point, 0xffffffffU, public_key, {}});
            previous_outputs.push_back(coin.output);
        }
        const auto total = checked_total(ledger.coins);
        require(total > FEE, "fixture consolidation cannot pay its fee");
        payment.outputs = {{total - FEE, ML_DSA_65, recipient.owner()}};
        for (std::size_t index = 0; index < payment.inputs.size(); ++index)
            payment.inputs[index].signature = sender.sign(signing_message(payment, index, previous_outputs));
        block.transactions.push_back(std::move(payment));
    }
    block.header.merkle = merkle_root(block.transactions);
    mine_header(block.header, rules);
    return block;
}

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        char name[] = "/tmp/cupid-private-collection-XXXXXX";
        const auto created = ::mkdtemp(name);
        require(created != nullptr, "cannot create disposable collection benchmark directory");
        path = created;
    }
    ~TemporaryDirectory() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;
    std::filesystem::path path;
};

std::int64_t scalar(sqlite3* database, const std::string& sql) {
    sqlite3_stmt* raw = nullptr;
    const auto prepared = sqlite3_prepare_v2(database, sql.c_str(), -1, &raw, nullptr);
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(raw, sqlite3_finalize);
    require(prepared == SQLITE_OK && sqlite3_stmt_readonly(raw) != 0, "benchmark observation must be a read-only statement");
    require(sqlite3_step(raw) == SQLITE_ROW && sqlite3_column_type(raw, 0) == SQLITE_INTEGER,
            "benchmark observation did not return an integer");
    const auto value = sqlite3_column_int64(raw, 0);
    require(sqlite3_step(raw) == SQLITE_DONE, "benchmark observation returned extra rows");
    return value;
}

class Capture {
public:
    Capture() {
        require(active_ == nullptr, "only one benchmark capture may be active");
        active_ = this;
        if (sqlite3_auto_extension(reinterpret_cast<void (*)()>(opened)) != SQLITE_OK) {
            active_ = nullptr;
            throw Error("cannot capture private index connections");
        }
    }
    ~Capture() {
        for (auto& entry : entries_) if (entry.database) sqlite3_trace_v2(entry.database, 0, nullptr, nullptr);
        sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(opened));
        active_ = nullptr;
    }
    Capture(const Capture&) = delete;
    Capture& operator=(const Capture&) = delete;
    sqlite3* table(std::string_view name) const {
        sqlite3* found = nullptr;
        for (const auto& entry : entries_) if (entry.database &&
            scalar(entry.database, "SELECT count(*) FROM sqlite_schema WHERE name='" + std::string(name) + "'") != 0) {
            require(found == nullptr, "more than one live private connection owns the observed table");
            found = entry.database;
        }
        require(found != nullptr, "expected private index connection was not captured");
        return found;
    }
private:
    struct Entry { sqlite3* database = nullptr; };
    static int opened(sqlite3* database, char**, const sqlite3_api_routines*) noexcept {
        if (!active_ || active_->used_ == active_->entries_.size()) return SQLITE_ERROR;
        auto& entry = active_->entries_[active_->used_++];
        entry.database = database;
        return sqlite3_trace_v2(database, SQLITE_TRACE_CLOSE, closed, &entry);
    }
    static int closed(unsigned, void* context, void*, void*) noexcept {
        static_cast<Entry*>(context)->database = nullptr;
        return 0;
    }
    inline static Capture* active_ = nullptr;
    std::array<Entry, 16> entries_{};
    std::size_t used_ = 0;
};

struct IndexStats {
    std::uint64_t nodes = 0, pages = 0, page_size = 0, free_pages = 0, file_bytes = 0, reusable_bytes = 0;
    std::int64_t auto_vacuum = 0, cache_size_setting = 0;
    std::uint64_t current_cache_bytes = 0, cache_writes = 0;
};
IndexStats index_stats(sqlite3* database, const char* table) {
    const auto nodes = scalar(database, "SELECT count(*) FROM " + std::string(table));
    const auto pages = scalar(database, "PRAGMA main.page_count");
    const auto page_size = scalar(database, "PRAGMA main.page_size");
    const auto free_pages = scalar(database, "PRAGMA main.freelist_count");
    const auto auto_vacuum = scalar(database, "PRAGMA main.auto_vacuum");
    const auto cache_size = scalar(database, "PRAGMA main.cache_size");
    require(nodes >= 0 && pages >= 0 && page_size > 0 && free_pages >= 0 && free_pages <= pages &&
            auto_vacuum >= 0 && auto_vacuum <= 2 &&
            static_cast<std::uint64_t>(pages) <= std::numeric_limits<std::uint64_t>::max() / static_cast<std::uint64_t>(page_size),
            "private index page or node accounting is invalid");
    int cache = 0, writes = 0, ignored = 0;
    require(sqlite3_db_status(database, SQLITE_DBSTATUS_CACHE_USED, &cache, &ignored, 0) == SQLITE_OK &&
            sqlite3_db_status(database, SQLITE_DBSTATUS_CACHE_WRITE, &writes, &ignored, 0) == SQLITE_OK && cache >= 0 && writes >= 0,
            "cannot read private connection cache counters");
    const auto width = static_cast<std::uint64_t>(page_size);
    return {static_cast<std::uint64_t>(nodes), static_cast<std::uint64_t>(pages), width,
        static_cast<std::uint64_t>(free_pages), static_cast<std::uint64_t>(pages) * width,
        static_cast<std::uint64_t>(free_pages) * width, auto_vacuum, cache_size,
        static_cast<std::uint64_t>(cache), static_cast<std::uint64_t>(writes)};
}
struct Indexes { IndexStats owner, metadata; };
Indexes indexes(const Capture& capture) {
    return {index_stats(capture.table("owner_nodes"), "owner_nodes"),
            index_stats(capture.table("metadata_nodes"), "metadata_nodes")};
}

struct Identity {
    Hash tip{}, entries{}, arrivals{}, active{}, coins{}, history{}, state{};
    Work work{};
    std::uint64_t height = 0, entry_count = 0, arrival_count = 0, active_count = 0, coin_count = 0, history_count = 0;
    bool operator==(const Identity&) const = default;
};
void fold(Hash& commitment, std::string_view tag, std::span<const Byte> value) {
    commitment = tagged_hash_parts(tag, {commitment, value});
}
Identity metadata_identity(const Chain& chain, const Chain* reference = nullptr) {
    Identity value;
    value.tip = chain.tip();
    value.work = chain.work();
    value.height = chain.tip_header().height;
    value.entry_count = value.arrival_count = chain.arrival_count();
    value.active_count = value.height + 1;
    value.entries = tagged_hash("CupidCoin/private-index-bench/entries/v1", {});
    value.arrivals = tagged_hash("CupidCoin/private-index-bench/arrivals/v1", {});
    value.active = tagged_hash("CupidCoin/private-index-bench/active/v1", {});
    value.coins = tagged_hash("CupidCoin/private-index-bench/coins/v1", {});
    value.history = tagged_hash("CupidCoin/private-index-bench/history/v1", {});
    if (reference)
        require(chain.tip() == reference->tip() && chain.work() == reference->work() &&
                chain.genesis_id() == reference->genesis_id() && chain.arrival_count() == reference->arrival_count() &&
                value.height == reference->tip_header().height,
                "stored tip, cumulative work, height or accepted count differs from the resident oracle");
    for (std::size_t ordinal = 0; ordinal < chain.arrival_count(); ++ordinal) {
        const auto id = chain.arrival_id(ordinal);
        const auto entry = chain.entry(id);
        const auto header = encode_header(entry.header);
        if (reference) {
            const auto expected_id = reference->arrival_id(ordinal);
            const auto expected = reference->entry(expected_id);
            require(id == expected_id && header == encode_header(expected.header) && entry.body_hash == expected.body_hash &&
                    entry.work == expected.work && chain.is_active(id) == reference->is_active(id),
                    "stored arrival or accepted entry differs from the independently validated record");
        }
        Bytes encoded;
        put(encoded, ordinal, 8);
        append(encoded, id);
        fold(value.arrivals, "CupidCoin/private-index-bench/arrival-step/v1", encoded);
        append(encoded, header);
        append(encoded, entry.body_hash);
        append(encoded, entry.work);
        fold(value.entries, "CupidCoin/private-index-bench/entry-step/v1", encoded);
    }
    for (std::uint64_t height = 0; height <= value.height; ++height) {
        const auto id = chain.active_id(height);
        if (reference) require(id == reference->active_id(height), "stored active-height binding differs from the oracle");
        Bytes encoded;
        put(encoded, height, 8);
        append(encoded, id);
        fold(value.active, "CupidCoin/private-index-bench/active-step/v1", encoded);
    }
    return value;
}
void coin_identity(Identity& identity, const OutPoint& point, const Coin& coin) {
    Bytes encoded;
    append(encoded, point.txid);
    put(encoded, point.index, 4);
    put(encoded, coin.output.amount, 8);
    put(encoded, coin.output.scheme, 2);
    append(encoded, coin.output.owner);
    put(encoded, coin.height, 8);
    put(encoded, coin.coinbase ? 1 : 0, 1);
    fold(identity.coins, "CupidCoin/private-index-bench/coin-step/v1", encoded);
    ++identity.coin_count;
}
void history_identity(Identity& identity, const Hash& transaction) {
    fold(identity.history, "CupidCoin/private-index-bench/history-step/v1", transaction);
    ++identity.history_count;
}
void finish_state(Identity& identity) {
    Bytes counts;
    put(counts, identity.coin_count, 8);
    put(counts, identity.history_count, 8);
    identity.state = tagged_hash_parts("CupidCoin/private-index-bench/state/v1", {counts, identity.coins, identity.history});
}
Identity reference_identity(const Chain& reference, const Ledger& ledger) {
    auto identity = metadata_identity(reference);
    for (const auto& [point, coin] : ledger.coins) coin_identity(identity, point, coin);
    for (const auto& transaction : ledger.transaction_ids) history_identity(identity, transaction);
    finish_state(identity);
    return identity;
}
Identity reconcile(Node& node, const Chain& reference, const Ledger& ledger, const FixtureHeader& fixture) {
    require(reference.ledger() == ledger && node.chain().disk_selected() && node.chain().indexed_metadata(),
            "fixture oracle disagrees with its manual ledger or the Node is not in combined mode");
    auto identity = metadata_identity(node.chain(), &reference);
    auto coin = ledger.coins.begin();
    auto transaction = ledger.transaction_ids.begin();
    const auto counts = node.visit_selected_state([&](const OutPoint& point, const Coin& value) {
        require(coin != ledger.coins.end() && coin->first == point && coin->second == value,
                "stored selected coin differs from the independent complete ledger");
        coin_identity(identity, point, value);
        ++coin;
    }, [&](const Hash& id) {
        require(transaction != ledger.transaction_ids.end() && *transaction == id,
                "stored selected history differs from the independent complete ledger");
        history_identity(identity, id);
        ++transaction;
    });
    require(coin == ledger.coins.end() && transaction == ledger.transaction_ids.end() &&
            counts == SelectedStateCounts{ledger.coins.size(), ledger.transaction_ids.size()} &&
            counts == node.chain().selected_counts() && node.pending().empty(),
            "stored selected counts, complete ranges or pending state differ from the fixture");
    finish_state(identity);
    const WatchOwners owners(fixture.owners);
    const auto owner_page = node.watch_utxos(owners, MAX_WATCH_UTXOS);
    std::set<OutPoint> seen;
    require(!owner_page.cursor && owner_page.entries.size() == ledger.coins.size() && owner_page.tip == reference.tip(),
            "owner query does not cover the fixture's complete selected range");
    for (const auto& entry : owner_page.entries) {
        const auto expected = ledger.coins.find(entry.key.point);
        require(expected != ledger.coins.end() && seen.insert(entry.key.point).second &&
                entry.key.owner == expected->second.output.owner && entry.amount == expected->second.output.amount &&
                entry.height == expected->second.height && entry.coinbase == expected->second.coinbase,
                "owner query differs from the independent selected coin");
    }
    return identity;
}

std::uint64_t peak_rss() {
    rusage usage{};
    require(::getrusage(RUSAGE_SELF, &usage) == 0 && usage.ru_maxrss >= 0 &&
            static_cast<std::uint64_t>(usage.ru_maxrss) <= std::numeric_limits<std::uint64_t>::max() / 1024,
            "cannot read process-lifetime peak RSS");
    return static_cast<std::uint64_t>(usage.ru_maxrss) * 1024;
}
void require_one_thread() {
    std::size_t count = 0;
    for (const auto& task : std::filesystem::directory_iterator("/proc/self/task")) { (void)task; ++count; }
    require(count == 1, "allocation measurement requires one benchmark thread");
}
void check_counter() {
    auto* earlier = ::operator new(32);
    private_index_alloc::Sample sample;
    bool alignment = false;
    {
        private_index_alloc::Scope scope;
        auto* scalar = ::operator new(7);
        auto* array = ::operator new[](11);
        auto* aligned = ::operator new(64, std::align_val_t{64});
        auto* zero = ::operator new(0, std::nothrow);
        alignment = reinterpret_cast<std::uintptr_t>(aligned) % 64 == 0;
        ::operator delete(earlier);
        ::operator delete(scalar);
        ::operator delete[](array);
        ::operator delete(aligned, std::align_val_t{64});
        ::operator delete(zero, std::nothrow);
        sample = scope.result();
    }
    require(alignment && sample.peak_bytes == 82 && sample.requested_bytes == 82 && sample.allocation_calls == 4 &&
            sample.live_bytes_at_return == 0, "scoped C++ allocation accounting self-check failed");
}
struct Maintenance {
    PrivateIndexCollectionReport report;
    private_index_alloc::Sample allocations;
    std::uint64_t pause_ns = 0, process_peak_rss = 0;
};
Maintenance collect(Node& node) {
    require_one_thread();
    Maintenance value;
    {
        private_index_alloc::Scope scope;
        const auto start = Clock::now();
        value.report = node.collect_private_indexes();
        const auto finish = Clock::now();
        value.pause_ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(finish - start).count());
        value.allocations = scope.result();
    }
    value.process_peak_rss = peak_rss();
    return value;
}
void check_report(const IndexCollectionReport& report, const IndexStats& before, const IndexStats& after) {
    require(report.roots_verified != 0 && after.nodes <= before.nodes && report.nodes_retained == after.nodes &&
            report.nodes_removed == before.nodes - after.nodes && report.file_bytes_before == before.file_bytes &&
            report.file_bytes_after == after.file_bytes && report.reusable_bytes_before == before.reusable_bytes &&
            report.reusable_bytes_after == after.reusable_bytes, "collection report disagrees with independent SQL observations");
}
void check_collection(const Maintenance& value, const Indexes& before, const Indexes& after, const Identity& identity) {
    require(value.report.owner && value.report.metadata, "combined Node collection omitted a private index");
    check_report(*value.report.owner, before.owner, after.owner);
    check_report(*value.report.metadata, before.metadata, after.metadata);
    require(after.owner.nodes == 2 * identity.coin_count - 1 && after.metadata.nodes == 6 * identity.arrival_count - 1,
            "collection retained nodes outside the three current metadata trees or the compact owner tree");
}

void json(std::string_view text) {
    static constexpr char digits[] = "0123456789abcdef";
    std::cout << '"';
    for (const unsigned char character : text) {
        if (character == '"' || character == '\\') std::cout << '\\' << static_cast<char>(character);
        else if (character < 32) std::cout << "\\u00" << digits[character >> 4] << digits[character & 15];
        else std::cout << static_cast<char>(character);
    }
    std::cout << '"';
}
void identity_json(const Identity& value) {
    std::cout << "{\"tip\":\"" << hex(value.tip) << "\",\"work\":\"" << hex(value.work)
              << "\",\"height\":" << value.height << ",\"entry_count\":" << value.entry_count
              << ",\"arrival_count\":" << value.arrival_count << ",\"active_count\":" << value.active_count
              << ",\"selected_coins\":" << value.coin_count << ",\"selected_history\":" << value.history_count
              << ",\"entries_commitment\":\"" << hex(value.entries) << "\",\"arrivals_commitment\":\"" << hex(value.arrivals)
              << "\",\"active_commitment\":\"" << hex(value.active) << "\",\"coins_commitment\":\"" << hex(value.coins)
              << "\",\"history_commitment\":\"" << hex(value.history) << "\",\"state_commitment\":\"" << hex(value.state) << "\"}";
}
void index_json(const IndexStats& value) {
    std::cout << "{\"nodes\":" << value.nodes << ",\"page_count\":" << value.pages << ",\"page_size\":" << value.page_size
              << ",\"freelist_count\":" << value.free_pages << ",\"logical_file_bytes\":" << value.file_bytes
              << ",\"reusable_bytes\":" << value.reusable_bytes << ",\"auto_vacuum\":" << value.auto_vacuum
              << ",\"main_cache_size_setting\":" << value.cache_size_setting
              << ",\"connection_cache_bytes_current\":" << value.current_cache_bytes
              << ",\"connection_cache_writes_cumulative\":" << value.cache_writes << '}';
}
void indexes_json(const Indexes& value) {
    std::cout << "{\"owner\":"; index_json(value.owner);
    std::cout << ",\"metadata\":"; index_json(value.metadata);
    std::cout << '}';
}
void report_json(const std::optional<IndexCollectionReport>& value) {
    if (!value) { std::cout << "null"; return; }
    std::cout << "{\"roots_verified\":" << value->roots_verified << ",\"nodes_retained\":" << value->nodes_retained
              << ",\"nodes_removed\":" << value->nodes_removed << ",\"file_bytes_before\":" << value->file_bytes_before
              << ",\"file_bytes_after\":" << value->file_bytes_after << ",\"reusable_bytes_before\":" << value->reusable_bytes_before
              << ",\"reusable_bytes_after\":" << value->reusable_bytes_after << '}';
}
void maintenance_json(const Maintenance* value) {
    if (!value) { std::cout << "null"; return; }
    std::cout << "{\"owner\":"; report_json(value->report.owner);
    std::cout << ",\"metadata\":"; report_json(value->report.metadata);
    std::cout << ",\"combined_pause_ns\":" << value->pause_ns
              << ",\"peak_live_requested_cpp_bytes\":" << value->allocations.peak_bytes
              << ",\"cpp_allocation_calls\":" << value->allocations.allocation_calls
              << ",\"cpp_requested_bytes\":" << value->allocations.requested_bytes
              << ",\"own_cpp_bytes_live_at_return\":" << value->allocations.live_bytes_at_return
              << ",\"process_lifetime_peak_rss_bytes_after_call\":" << value->process_peak_rss
              << ",\"temp_file_peak_bytes\":null,\"journal_peak_bytes\":null}";
}
std::int64_t difference(std::uint64_t current, std::uint64_t previous) {
    const auto magnitude = current >= previous ? current - previous : previous - current;
    require(magnitude <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()), "page-count difference exceeds signed range");
    return current >= previous ? static_cast<std::int64_t>(magnitude) : -static_cast<std::int64_t>(magnitude);
}
void growth_json(const IndexStats& current, const IndexStats& previous) {
    std::cout << "{\"page_count_change\":" << difference(current.pages, previous.pages)
              << ",\"freelist_count_change\":" << difference(current.free_pages, previous.free_pages)
              << ",\"reusable_pages_decrease\":" << (previous.free_pages > current.free_pages ? previous.free_pages - current.free_pages : 0)
              << '}';
}
void checkpoint_json(std::string_view mode, std::string_view phase, const Input& input, const Identity& identity,
                     const Indexes& state, const Maintenance* maintenance, const std::optional<Indexes>& previous) {
    std::cout << "{\"schema\":\"cupid.private-index-collection.v1\",\"kind\":\"checkpoint\",\"mode\":"; json(mode);
    std::cout << ",\"phase\":"; json(phase);
    std::cout << ",\"input_sha256\":\"" << hex(input.identity.digest)
              << "\",\"consumed_frame_commitment\":\"" << hex(input.commitment()) << "\",\"identity\":";
    identity_json(identity);
    std::cout << ",\"expected_current_owner_nodes\":" << 2 * identity.coin_count - 1
              << ",\"expected_current_metadata_nodes\":" << 6 * identity.arrival_count - 1 << ",\"indexes\":";
    indexes_json(state);
    std::cout << ",\"collection\":"; maintenance_json(maintenance);
    std::cout << ",\"process_lifetime_peak_rss_bytes\":" << peak_rss() << ",\"since_previous_checkpoint\":";
    if (!previous) std::cout << "null";
    else {
        std::cout << "{\"owner\":"; growth_json(state.owner, previous->owner);
        std::cout << ",\"metadata\":"; growth_json(state.metadata, previous->metadata);
        std::cout << '}';
    }
    std::cout << ",\"independent_state_verified\":true}\n";
    std::cout.flush();
    require(static_cast<bool>(std::cout), "cannot write benchmark checkpoint");
}
void start_json(const Input& input, std::string_view mode, std::uint64_t interval) {
    std::cout << "{\"schema\":\"cupid.private-index-collection.v1\",\"kind\":\"start\",\"mode\":"; json(mode);
    std::cout << ",\"blocks\":" << input.header.blocks << ",\"interval\":" << interval
              << ",\"input_sha256\":\"" << hex(input.identity.digest) << "\",\"input_bytes\":" << input.identity.bytes
              << ",\"network\":" << rules.network << ",\"genesis\":\"" << hex(block_id(genesis_block(rules).header))
              << "\",\"coinbase_maturity\":" << rules.coinbase_maturity << ",\"halving_interval\":" << rules.halving_interval
              << ",\"fee_atomic_units\":" << FEE << ",\"selected_coins_after_height_two\":2,\"compiler\":";
    json(__VERSION__);
    std::cout << ",\"build_type\":"; json(CUPID_BENCH_BUILD_TYPE);
    std::cout << ",\"sanitizers_enabled\":" << (CUPID_BENCH_SANITIZERS ? "true" : "false");
    std::cout << ",\"openssl\":"; json(crypto_version());
    std::cout << ",\"sqlite\":"; json(sqlite3_libversion());
    std::cout << ",\"limits\":{\"max_blocks\":" << MAX_BLOCKS << ",\"max_frame_bytes\":" << MAX_FRAME_BYTES
              << ",\"max_input_bytes\":" << MAX_INPUT_BYTES << "},\"measurement_limits\":["
                 "\"The benchmark uses one process and one thread. Replay parsing, the resident Chain oracle, manual ledger reconciliation and observation queries are outside the measured collection call.\","
                 "\"The C++ counter covers successful ordinary and aligned requests made during one combined collection call. It excludes earlier retained buffers, allocation headers and padding, stack, and C malloc allocations in SQLite and OpenSSL.\","
                 "\"Process peak RSS is the approximate Linux getrusage ru_maxrss value times 1024. It spans the entire process, including fixture/input buffers, oracle, verification, allocator retention and reopening; it is not isolated Node RSS.\","
                 "\"SQLite CACHE_USED is an approximate current sum of pager caches on the connection. Its unused highwater field is not a peak. Cache-write counts are cumulative pager writes, not physical device bytes.\","
                 "\"Page count times page size describes logical main-database extent. Freelist pages can be reused; neither measure establishes filesystem allocation or physical file shrink.\","
                 "\"Temporary and rollback-journal peak footprints are not observed. Completed-call cache/page snapshots cannot reconstruct those peaks; their fields remain null.\","
                 "\"Before each collection, full reconciliation and read-only observation queries warm the private indexes. No OS cache eviction is performed. Allocation instrumentation contributes to the reported combined pause.\","
                 "\"Only current public Node roots are retained in this workload. Copied historical Chains, fork preparation, concurrent access and automatic scheduling are outside this measurement.\","
                 "\"Fixed public test seeds do not make randomized signatures reproducible. Cross-mode comparisons must replay this exact recorded input SHA-256.\""
                 "]}\n";
}

void record(const std::filesystem::path& path, std::uint64_t blocks) {
    require(blocks >= 2 && blocks <= MAX_BLOCKS, "record block count must be in 2..10000");
    std::array<Byte, MLDSA_SEED_BYTES> first{}, second{};
    first.fill(0x43);
    second.fill(0x44);
    const std::array keys{KeyPair::derive_from_seed(MldsaSeed(first)), KeyPair::derive_from_seed(MldsaSeed(second))};
    const FixtureHeader header{blocks, {keys[0].owner(), keys[1].owner()}};
    Output output(path, header);
    Chain reference(rules);
    Ledger ledger;
    for (std::uint64_t height = 1; height <= blocks; ++height) {
        const auto block = next_block(reference, ledger, keys);
        require(block.header.height == height && reference.add(block, validation_time).tip_changed,
                "recorded block did not validate as the next reference extension");
        reconcile_block(ledger, block, header);
        require(reference.ledger() == ledger, "recorded consolidation disagrees with the manual ledger");
        output.block(block);
    }
    const auto written = output.finish();
    const auto reread = file_identity(path);
    require(written.digest == reread.digest && written.bytes == reread.bytes, "recorded file differs from the written signed bytes");
    std::cout << "{\"schema\":\"cupid.private-index-collection.v1\",\"kind\":\"recorded\",\"blocks\":" << blocks
              << ",\"input_sha256\":\"" << hex(written.digest) << "\",\"input_bytes\":" << written.bytes
              << ",\"frame_commitment\":\"" << hex(output.commitment()) << "\",\"identity\":";
    identity_json(reference_identity(reference, ledger));
    std::cout << ",\"independent_state_verified\":true}\n";
}

void replay(const std::filesystem::path& path, std::string_view mode, std::uint64_t interval) {
    require(mode == "off" || mode == "collect", "replay mode must be off or collect");
    Input input(path);
    require(interval >= 1 && interval <= input.header.blocks, "collection interval must be in 1..BLOCKS");
    require_one_thread();
    check_counter();
    start_json(input, mode, interval);
    TemporaryDirectory directory;
    {
        Node activate(directory.path, rules, ChainstateMode::persistent_branches);
    }
    Capture capture;
    Chain reference(rules);
    Ledger ledger;
    Identity final_identity;
    std::optional<Indexes> previous_checkpoint;
    std::uint64_t checkpoints = 0, collections = 0;
    {
        Node node(directory.path, rules, ChainstateMode::indexed_metadata, {}, unix_time, {}, true);
        for (std::uint64_t height = 1; height <= input.header.blocks; ++height) {
            const auto block = input.next();
            require(block.header.height == height && reference.add(block, validation_time).tip_changed,
                    "replayed block is not the next independently valid extension");
            reconcile_block(ledger, block, input.header);
            require(reference.ledger() == ledger && node.accept_block(block, validation_time).tip_changed,
                    "combined Node acceptance differs from the independent signed fixture");
            if (height != 1 && height % interval != 0 && height != input.header.blocks) continue;
            ++checkpoints;
            const auto identity = reconcile(node, reference, ledger, input.header);
            const auto before = indexes(capture);
            checkpoint_json(mode, "before", input, identity, before, nullptr, previous_checkpoint);
            if (mode == "collect") {
                const auto first = collect(node);
                require(reconcile(node, reference, ledger, input.header) == identity, "first collection changed a public identity");
                const auto after = indexes(capture);
                check_collection(first, before, after, identity);
                checkpoint_json(mode, "after", input, identity, after, &first, std::nullopt);
                const auto repeated = collect(node);
                require(reconcile(node, reference, ledger, input.header) == identity, "repeated collection changed a public identity");
                const auto after_repeat = indexes(capture);
                check_collection(repeated, after, after_repeat, identity);
                require(repeated.report.owner->nodes_removed == 0 && repeated.report.metadata->nodes_removed == 0,
                        "unchanged repeated collection removed additional nodes");
                checkpoint_json(mode, "repeat", input, identity, after_repeat, &repeated, std::nullopt);
                previous_checkpoint = after_repeat;
                collections += 2;
            } else previous_checkpoint = before;
            final_identity = identity;
        }
        input.finish();
        require(final_identity == reference_identity(reference, ledger), "final stored identity differs from the independent reference");
    }
    {
        Node reopened(directory.path, rules, ChainstateMode::indexed_metadata, {}, unix_time, {}, true);
        require(reconcile(reopened, reference, ledger, input.header) == final_identity,
                "reopened Node differs from the same complete validated input state");
    }
    std::cout << "{\"schema\":\"cupid.private-index-collection.v1\",\"kind\":\"complete\",\"mode\":"; json(mode);
    std::cout << ",\"input_sha256\":\"" << hex(input.identity.digest) << "\",\"input_bytes\":" << input.identity.bytes
              << ",\"frame_commitment\":\"" << hex(input.commitment()) << "\",\"blocks\":" << input.header.blocks
              << ",\"checkpoints\":" << checkpoints << ",\"collections\":" << collections << ",\"identity\":";
    identity_json(final_identity);
    std::cout << ",\"process_lifetime_peak_rss_bytes\":" << peak_rss()
              << ",\"independent_state_verified\":true,\"reopened_state_verified\":true}\n";
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc < 2) throw Error("usage: private_index_collection_bench record FILE BLOCKS | replay FILE off|collect INTERVAL");
        require_crypto();
        if (std::string_view(argv[1]) == "record") {
            require(argc == 4, "usage: private_index_collection_bench record FILE BLOCKS (2..10000)");
            record(argv[2], integer(argv[3]));
        } else if (std::string_view(argv[1]) == "replay") {
            require(argc == 5, "usage: private_index_collection_bench replay FILE off|collect INTERVAL");
            replay(argv[2], argv[3], integer(argv[4]));
        } else throw Error("unknown collection benchmark mode");
        std::cout.flush();
        require(static_cast<bool>(std::cout), "cannot finish benchmark output");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "private index collection benchmark: " << error.what() << '\n';
        return 1;
    }
}
