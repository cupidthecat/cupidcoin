// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/node.hpp"
#include "private_index_collection_alloc.hpp"
#include "private_index_collection_vfs.hpp"
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
#include "private_index_collection_timing.hpp"
#endif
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
    sqlite3_int64 cache = 0, writes = 0, ignored = 0;
    require(sqlite3_db_status64(database, SQLITE_DBSTATUS_CACHE_USED, &cache, &ignored, 0) == SQLITE_OK &&
            sqlite3_db_status64(database, SQLITE_DBSTATUS_CACHE_WRITE, &writes, &ignored, 0) == SQLITE_OK && cache >= 0 && writes >= 0,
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
struct SqliteCounter { std::uint64_t current = 0, peak = 0; };
using SqliteCounters = std::array<SqliteCounter, 3>;
SqliteCounters sqlite_counters(bool reset) {
    constexpr std::array operations{SQLITE_STATUS_MEMORY_USED, SQLITE_STATUS_PAGECACHE_OVERFLOW, SQLITE_STATUS_PAGECACHE_USED};
    SqliteCounters result{};
    for (std::size_t index = 0; index < operations.size(); ++index) {
        sqlite3_int64 current = -1, peak = -1;
        require(sqlite3_status64(operations[index], &current, &peak, reset ? 1 : 0) == SQLITE_OK && current >= 0 && peak >= current,
                "cannot read SQLite global allocation counters");
        result[index] = {static_cast<std::uint64_t>(current), static_cast<std::uint64_t>(peak)};
    }
    return result;
}
struct SqliteCounterProbe { std::uint64_t before = 0, allocated = 0, after_free = 0, allocation_size = 0; };
SqliteCounterProbe check_sqlite_counters() {
    require(sqlite3_initialize() == SQLITE_OK, "cannot initialize SQLite measurement counters");
    SqliteCounterProbe result;
    result.before = sqlite_counters(true)[0].current;
    std::unique_ptr<void, decltype(&sqlite3_free)> probe(sqlite3_malloc64(4096), sqlite3_free);
    require(probe != nullptr, "cannot allocate SQLite counter probe");
    result.allocation_size = sqlite3_msize(probe.get());
    const auto allocated = sqlite_counters(false);
    result.allocated = allocated[0].current;
    probe.reset();
    result.after_free = sqlite_counters(false)[0].current;
    require(result.allocation_size >= 4096 && result.allocated >= result.before &&
            result.allocated - result.before == result.allocation_size && result.after_free == result.before &&
            allocated[0].peak >= result.allocated, "SQLite memory counters are disabled or do not observe allocations");
    return result;
}
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
namespace PhaseTiming = private_index_timing;
constexpr std::array<std::string_view, 5> phase_names{"setup", "mark", "sweep", "rewalk", "finalization"};
struct TickRange {
    PhaseTiming::Duration minimum = std::numeric_limits<PhaseTiming::Duration>::max(), maximum = 0, total = 0;
    void add(PhaseTiming::Duration value) {
        require(value <= std::numeric_limits<PhaseTiming::Duration>::max() - total,
                "phase probe observation exceeds its tick counter");
        minimum = std::min(minimum, value);
        maximum = std::max(maximum, value);
        total += value;
    }
};
struct PhaseOverhead {
    static constexpr std::uint64_t warmup_samples = 32, measured_samples = 1024;
    TickRange complete, collectors, outside;
    private_index_alloc::Sample allocations;
};
PhaseTiming::Result empty_phase_sample() {
    PhaseTiming::Capture capture;
    const auto start = Clock::now();
    for (const auto index : {PhaseTiming::Index::owner, PhaseTiming::Index::metadata}) {
        PhaseTiming::CollectorScope scope(index);
        scope.next(PhaseTiming::Phase::mark);
        scope.next(PhaseTiming::Phase::sweep);
        scope.next(PhaseTiming::Phase::rewalk);
        scope.next(PhaseTiming::Phase::finalization);
        scope.success();
    }
    const auto finish = Clock::now();
    return capture.result(start, finish);
}
PhaseOverhead observe_phase_overhead() {
    PhaseOverhead value;
    for (std::uint64_t sample = 0; sample < PhaseOverhead::warmup_samples; ++sample)
        require(empty_phase_sample().successful(), "phase probe warmup did not record both complete spans");
    {
        private_index_alloc::Scope allocations;
        for (std::uint64_t sample = 0; sample < PhaseOverhead::measured_samples; ++sample) {
            const auto measured = empty_phase_sample();
            require(measured.successful(), "phase probe observation did not record both complete spans");
            value.complete.add(measured.call_ticks);
            value.collectors.add(measured.collector_ticks);
            value.outside.add(measured.outside_ticks);
        }
        value.allocations = allocations.result();
    }
    require(value.allocations.allocation_calls == 0 && value.allocations.peak_bytes == 0 &&
            value.allocations.requested_bytes == 0 && value.allocations.live_bytes_at_return == 0,
            "phase probe observation allocated C++ storage");
    return value;
}
#endif
struct Maintenance {
    PrivateIndexCollectionReport report;
    private_index_alloc::Sample allocations;
    private_index_vfs::Sample extents;
    SqliteCounters sqlite_before{}, sqlite_after{};
    std::uint64_t pause_ns = 0, process_peak_rss = 0;
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
    PhaseTiming::Result phases;
#endif
};
Maintenance collect(Node& node, private_index_vfs::Observer& observer) {
    require_one_thread();
    Maintenance value;
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
    PhaseTiming::Capture phase_capture;
    Clock::time_point phase_begin{}, phase_end{};
#endif
    observer.begin();
    value.sqlite_before = sqlite_counters(true);
    {
        private_index_alloc::Scope scope;
        const auto start = Clock::now();
        value.report = node.collect_private_indexes();
        const auto finish = Clock::now();
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
        phase_begin = start;
        phase_end = finish;
#else
        value.pause_ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(finish - start).count());
#endif
        value.allocations = scope.result();
    }
    value.sqlite_after = sqlite_counters(false);
    value.extents = observer.finish();
    observer.require_healthy();
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
    value.phases = phase_capture.result(phase_begin, phase_end);
    // Invalid timing rejects this observation after collection has returned.
    require(value.phases.successful(), "collection phase recording is incomplete or outside the call interval");
    require(PhaseTiming::ticks_to_nanoseconds(value.phases.call_ticks, value.pause_ns),
            "collection phase interval exceeds the nanosecond counter");
#endif
    for (std::size_t index = 0; index < value.sqlite_after.size(); ++index)
        require(value.sqlite_after[index].peak >= value.sqlite_before[index].current,
                "SQLite allocation peak omitted the collection baseline");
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
void vfs_current_json(const private_index_vfs::Current& value) {
    std::cout << '{';
    for (std::size_t index = 0; index < private_index_vfs::category_count; ++index) {
        if (index) std::cout << ',';
        json(private_index_vfs::category_names[index]);
        std::cout << ':' << value.bytes[index];
    }
    std::cout << '}';
}
void vfs_sample_json(const private_index_vfs::Sample& value) {
    std::cout << '{';
    for (std::size_t index = 0; index < private_index_vfs::category_count; ++index) {
        if (index) std::cout << ',';
        json(private_index_vfs::category_names[index]);
        std::cout << ":{\"before_bytes\":" << value.before.bytes[index] << ",\"after_bytes\":" << value.after.bytes[index]
                  << ",\"peak_bytes\":" << value.peak[index] << '}';
    }
    std::cout << ",\"observer_size_queries\":" << value.observer_size_queries
              << ",\"tracked_files_before\":" << value.before.tracked_files << ",\"tracked_files_after\":" << value.after.tracked_files
              << ",\"persisted_closed_files_before\":" << value.before.persisted_closed_files
              << ",\"persisted_closed_files_after\":" << value.after.persisted_closed_files << '}';
}
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
std::string_view phase_status_name(PhaseTiming::Status status) noexcept {
    switch (status) {
    case PhaseTiming::Status::missing: return "missing";
    case PhaseTiming::Status::running: return "running";
    case PhaseTiming::Status::succeeded: return "succeeded";
    case PhaseTiming::Status::unwound: return "unwound";
    case PhaseTiming::Status::incomplete: return "incomplete";
    }
    return "invalid";
}
void tick_range_json(const TickRange& value) {
    std::cout << "{\"minimum_ticks\":" << value.minimum << ",\"maximum_ticks\":" << value.maximum
              << ",\"total_ticks\":" << value.total << '}';
}
void phase_span_json(const PhaseTiming::Span& value) {
    std::cout << "{\"status\":"; json(phase_status_name(value.status));
    std::cout << ",\"boundary_count\":" << value.boundary_count << ",\"boundaries\":[";
    for (std::size_t index = 0; index < value.boundaries.size(); ++index) {
        if (index) std::cout << ',';
        std::cout << value.boundaries[index];
    }
    std::cout << "],\"intervals_ticks\":{";
    for (std::size_t index = 0; index < phase_names.size(); ++index) {
        if (index) std::cout << ',';
        json(phase_names[index]);
        std::cout << ':' << value.phase_ticks[index];
    }
    std::cout << "},\"total_ticks\":" << value.total_ticks << '}';
}
void phase_result_json(const PhaseTiming::Result& value) {
    std::cout << "{\"schema\":\"cupid.private-index-phases.v1\",\"enabled\":true,\"valid\":"
              << (value.valid() ? "true" : "false") << ",\"successful\":" << (value.successful() ? "true" : "false")
              << ",\"errors\":" << value.errors << ",\"call_begin_tick\":" << value.call_begin
              << ",\"call_end_tick\":" << value.call_end << ",\"call_ticks\":" << value.call_ticks
              << ",\"collector_ticks\":" << value.collector_ticks
              << ",\"outside_collectors_ticks\":" << value.outside_ticks << ",\"owner\":";
    phase_span_json(value.spans[0]);
    std::cout << ",\"metadata\":"; phase_span_json(value.spans[1]);
    std::cout << '}';
}
void phase_descriptor_json(const PhaseOverhead& value) {
    std::cout << "{\"schema\":\"cupid.private-index-phases.v1\",\"enabled\":true,\"clock\":\"std::chrono::steady_clock\""
              << ",\"clock_is_steady\":" << (PhaseTiming::Clock::is_steady ? "true" : "false")
              << ",\"clock_period_numerator\":" << PhaseTiming::clock_period_num
              << ",\"clock_period_denominator\":" << PhaseTiming::clock_period_den
              << ",\"clock_epoch\":\"unspecified\",\"phase_names\":[";
    for (std::size_t index = 0; index < phase_names.size(); ++index) {
        if (index) std::cout << ',';
        json(phase_names[index]);
    }
    std::cout << "],\"boundaries_per_collector\":6,\"probe_overhead\":{\"warmup_samples\":" << PhaseOverhead::warmup_samples
              << ",\"measured_samples\":" << PhaseOverhead::measured_samples
              << ",\"collectors_per_sample\":2,\"complete_sample\":";
    tick_range_json(value.complete);
    std::cout << ",\"collector_spans\":"; tick_range_json(value.collectors);
    std::cout << ",\"outside_collectors\":"; tick_range_json(value.outside);
    std::cout << ",\"cpp_allocation_calls\":" << value.allocations.allocation_calls
              << ",\"cpp_requested_bytes\":" << value.allocations.requested_bytes
              << ",\"peak_live_requested_cpp_bytes\":" << value.allocations.peak_bytes
              << ",\"own_cpp_bytes_live_at_return\":" << value.allocations.live_bytes_at_return
              << ",\"subtracted_from_collection\":false,\"sample_scope\":";
    json("Two empty collector scopes execute every source boundary. Capture construction and result validation are outside the timed interval.");
    std::cout << "},\"measurement_limits\":[";
    json("Native ticks measure complete source phases, including C++ checks and source probes. They are not SQL-only trace intervals.");
    std::cout << ',';
    json("The remaining call interval includes owning-store work outside both collector spans. The five phase intervals and collector totals do not replace the whole-call pause.");
    std::cout << ',';
    json("Bounded empty-probe observations run before replay and are not a latency bound. Their measured cost is reported without subtracting it from collection.");
    std::cout << ',';
    json("The dedicated profiling build changes instrumentation. Ordinary benchmark builds omit these probes and phase fields.");
    std::cout << "]}";
}
#endif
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
              << ",\"temp_file_peak_bytes\":" << value->extents.peak[private_index_vfs::temporary_database]
              << ",\"journal_peak_bytes\":" << value->extents.peak[private_index_vfs::rollback_journal]
              << ",\"sqlite_heap_bytes_before\":" << value->sqlite_before[0].current
              << ",\"sqlite_heap_bytes_after\":" << value->sqlite_after[0].current
              << ",\"sqlite_heap_peak_bytes\":" << value->sqlite_after[0].peak
              << ",\"sqlite_pagecache_overflow_bytes_before\":" << value->sqlite_before[1].current
              << ",\"sqlite_pagecache_overflow_bytes_after\":" << value->sqlite_after[1].current
              << ",\"sqlite_pagecache_overflow_peak_bytes\":" << value->sqlite_after[1].peak
              << ",\"sqlite_pagecache_used_pages_before\":" << value->sqlite_before[2].current
              << ",\"sqlite_pagecache_used_pages_after\":" << value->sqlite_after[2].current
              << ",\"sqlite_pagecache_used_peak_pages\":" << value->sqlite_after[2].peak
              << ",\"vfs_logical_extents\":";
    vfs_sample_json(value->extents);
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
    std::cout << ",\"phase_timing\":";
    phase_result_json(value->phases);
#endif
    std::cout << '}';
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
                     const Indexes& state, const Maintenance* maintenance, const std::optional<Indexes>& previous,
                     const private_index_vfs::Observer& observer) {
    observer.require_healthy();
    const auto extents = observer.current();
    if (maintenance) require(extents.bytes == maintenance->extents.after.bytes,
                             "read-only reconciliation changed observed collection file extents");
    std::cout << "{\"schema\":\"cupid.private-index-collection.v1\",\"kind\":\"checkpoint\",\"mode\":"; json(mode);
    std::cout << ",\"phase\":"; json(phase);
    std::cout << ",\"input_sha256\":\"" << hex(input.identity.digest)
              << "\",\"consumed_frame_commitment\":\"" << hex(input.commitment()) << "\",\"identity\":";
    identity_json(identity);
    std::cout << ",\"expected_current_owner_nodes\":" << 2 * identity.coin_count - 1
              << ",\"expected_current_metadata_nodes\":" << 6 * identity.arrival_count - 1 << ",\"indexes\":";
    indexes_json(state);
    std::cout << ",\"collection\":"; maintenance_json(maintenance);
    std::cout << ",\"vfs_current_logical_extents\":"; vfs_current_json(extents);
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
void start_json(const Input& input, std::string_view mode, std::uint64_t interval, const private_index_vfs::Observer& observer
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
                , const PhaseOverhead& phases
#endif
                ) {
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
    std::cout << ",\"vfs_observer\":{\"enabled\":true,\"underlying_name\":"; json(observer.underlying()->zName);
    std::cout << ",\"underlying_version\":" << observer.underlying()->iVersion
              << ",\"max_tracked_files\":" << private_index_vfs::Observer::max_files
              << ",\"max_path_bytes\":" << private_index_vfs::Observer::max_path_bytes
              << ",\"fixed_observer_bytes\":" << sizeof(private_index_vfs::Observer)
              << ",\"sqlite_counter_probe_verified\":true,\"mapped_fetches_allowed\":false,\"named_delete_on_close_allowed\":false}";
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
    std::cout << ",\"phase_timing\":";
    phase_descriptor_json(phases);
#endif
    std::cout << ",\"limits\":{\"max_blocks\":" << MAX_BLOCKS << ",\"max_frame_bytes\":" << MAX_FRAME_BYTES
              << ",\"max_input_bytes\":" << MAX_INPUT_BYTES << "},\"measurement_limits\":["
                 "\"The benchmark uses one process and one thread. Replay parsing, the resident Chain oracle, manual ledger reconciliation and observation queries are outside the measured collection call.\","
                 "\"The C++ counter covers successful ordinary and aligned requests made during one combined collection call. It excludes earlier retained buffers, allocation headers and padding, stack, and C malloc allocations in SQLite and OpenSSL.\","
                 "\"Process peak RSS is the approximate Linux getrusage ru_maxrss value times 1024. It spans the entire process, including fixture/input buffers, oracle, verification, allocator retention and reopening; it is not isolated Node RSS.\","
                 "\"SQLite CACHE_USED is an approximate current sum of pager caches on the connection. Its unused highwater field is not a peak. Cache-write counts are cumulative pager writes, not physical device bytes.\","
                 "\"Page count times page size describes logical main-database extent. Freelist pages can be reused; neither measure establishes filesystem allocation or physical file shrink.\","
                 "\"VFS counters track underlying logical file sizes after writes, truncates, syncs and file controls. Temporary databases include the private indexes opened with empty names and other file-backed temporary stores. Journals include main, temporary, statement and super journals; WAL and ordinary databases are separate. Named closed PERSIST journals remain counted until deletion.\","
                 "\"VFS peaks use simultaneous live extents, including files already present at collection entry; they are not sums of per-file maxima. RAM journals, shared-memory regions, filesystem allocated blocks, external writers and I/O bypassing this VFS are excluded. A mapped fetch, named DELETEONCLOSE file, tracker overflow or observation failure rejects the run.\","
                 "\"SQLite MEMORY_USED, PAGECACHE_OVERFLOW and PAGECACHE_USED are process-global current/highwater counters reset immediately before collection. MEMORY_USED includes allocation sizes reported by SQLite's allocator, including its internal overhead; it excludes external configured page-cache buffers and underlying system-allocator overhead. PAGECACHE_OVERFLOW counts cache bytes obtained through sqlite3_malloc, while PAGECACHE_USED counts pages from configured buffers. These counters cover all SQLite connections and their peaks must not be summed.\","
                 "\"Before each collection, full reconciliation and read-only observation queries warm the private indexes. No OS cache eviction is performed. Instrumentation contributes to the reported combined collection pause. Both replay modes use the same VFS observer. Its fixed storage is allocated before collection and contributes to process RSS.\","
                 "\"Only current public Node roots are retained in this workload. Copied historical Chains, fork preparation, concurrent access and automatic scheduling are outside this measurement.\","
                 "\"Fixed public test seeds do not make randomized signatures reproducible. Cross-mode comparisons must replay this exact recorded input SHA-256.\""
                 "]}\n";
}

class ProbeFilename {
public:
    explicit ProbeFilename(const std::filesystem::path& path) {
        const auto database = path.string(), journal = database + "-journal", wal = database + "-wal";
        value_ = sqlite3_create_filename(database.c_str(), journal.c_str(), wal.c_str(), 0, nullptr);
        require(value_ != nullptr, "cannot allocate VFS self-check filename");
    }
    ~ProbeFilename() { sqlite3_free_filename(value_); }
    ProbeFilename(const ProbeFilename&) = delete;
    ProbeFilename& operator=(const ProbeFilename&) = delete;
    sqlite3_filename database() const noexcept { return value_; }
    sqlite3_filename journal() const noexcept { return sqlite3_filename_journal(value_); }
    sqlite3_filename wal() const noexcept { return sqlite3_filename_wal(value_); }
private:
    sqlite3_filename value_ = nullptr;
};
class ProbeFile {
public:
    ProbeFile(sqlite3_vfs* vfs, sqlite3_filename name, int flags)
        : file_(static_cast<sqlite3_file*>(sqlite3_malloc64(static_cast<sqlite3_uint64>(vfs->szOsFile)))) {
        require(file_ != nullptr, "cannot allocate VFS self-check handle");
        std::memset(file_, 0, static_cast<std::size_t>(vfs->szOsFile));
        const auto result = vfs->xOpen(vfs, name, file_, flags, nullptr);
        if (result != SQLITE_OK || !file_->pMethods) {
            if (file_->pMethods) file_->pMethods->xClose(file_);
            sqlite3_free(file_);
            file_ = nullptr;
            throw Error("cannot open VFS self-check handle");
        }
    }
    ~ProbeFile() {
        if (file_ && file_->pMethods) file_->pMethods->xClose(file_);
        sqlite3_free(file_);
    }
    ProbeFile(const ProbeFile&) = delete;
    ProbeFile& operator=(const ProbeFile&) = delete;
    sqlite3_file* get() noexcept { return file_; }
    int close_result() noexcept { return file_->pMethods ? file_->pMethods->xClose(file_) : SQLITE_OK; }
    void close() { require(close_result() == SQLITE_OK, "VFS self-check close failed"); }
    int write_result(int count, sqlite3_int64 offset = 0) noexcept {
        std::array<Byte, 512> payload{};
        payload.fill(0x5a);
        return file_->pMethods->xWrite(file_, payload.data(), count, offset);
    }
    void write(int count, sqlite3_int64 offset = 0) {
        require(count >= 0 && count <= 512 && write_result(count, offset) == SQLITE_OK, "VFS self-check write failed");
    }
    sqlite3_int64 size() {
        sqlite3_int64 result = -1;
        require(file_->pMethods->xFileSize(file_, &result) == SQLITE_OK && result >= 0, "VFS self-check size failed");
        return result;
    }
private:
    sqlite3_file* file_ = nullptr;
};

// A synthetic version-1 backend exercises error observation without relying on
// OS failures. It is used only by vfs-self-check, never during Node replay.
class ProbeBackend {
public:
    enum class Fault { none, size, write, close, control, remove };
    Fault fault = Fault::none;
    ProbeBackend() : previous_(sqlite3_vfs_find(nullptr)) {
        methods_.iVersion = 1;
        methods_.xClose = close;
        methods_.xRead = read;
        methods_.xWrite = write;
        methods_.xTruncate = truncate;
        methods_.xSync = sync;
        methods_.xFileSize = size;
        methods_.xLock = lock;
        methods_.xUnlock = lock;
        methods_.xCheckReservedLock = reserved;
        methods_.xFileControl = control;
        methods_.xSectorSize = sector;
        methods_.xDeviceCharacteristics = characteristics;
        vfs_.iVersion = 1;
        vfs_.szOsFile = sizeof(File);
        vfs_.mxPathname = 256;
        vfs_.zName = "cupid-private-index-observer-probe";
        vfs_.pAppData = this;
        vfs_.xOpen = open;
        vfs_.xDelete = remove;
        require(previous_ && sqlite3_vfs_register(&vfs_, 1) == SQLITE_OK, "cannot install synthetic VFS self-check backend");
    }
    ~ProbeBackend() {
        sqlite3_vfs_unregister(&vfs_);
        sqlite3_vfs_register(previous_, 1);
    }
private:
    struct File { sqlite3_file public_file{}; ProbeBackend* owner = nullptr; sqlite3_int64 bytes = 0; };
    sqlite3_vfs* previous_ = nullptr;
    sqlite3_vfs vfs_{};
    sqlite3_io_methods methods_{};
    static File& file(sqlite3_file* value) noexcept { return *reinterpret_cast<File*>(value); }
    static int open(sqlite3_vfs* vfs, sqlite3_filename, sqlite3_file* storage, int flags, int* output) noexcept {
        auto& owner = *static_cast<ProbeBackend*>(vfs->pAppData);
        auto* value = ::new (static_cast<void*>(storage)) File{};
        value->public_file.pMethods = &owner.methods_;
        value->owner = &owner;
        if (output) *output = flags;
        return SQLITE_OK;
    }
    static int close(sqlite3_file* value) noexcept {
        const auto result = file(value).owner->fault == Fault::close ? SQLITE_IOERR_CLOSE : SQLITE_OK;
        value->pMethods = nullptr;
        return result;
    }
    static int read(sqlite3_file*, void* bytes, int count, sqlite3_int64) noexcept {
        std::memset(bytes, 0, static_cast<std::size_t>(count));
        return SQLITE_OK;
    }
    static int write(sqlite3_file* value, const void*, int count, sqlite3_int64 offset) noexcept {
        auto& state = file(value);
        const auto failed = state.owner->fault == Fault::write;
        state.bytes = std::max(state.bytes, offset + (failed ? count / 2 : count));
        return failed ? SQLITE_FULL : SQLITE_OK;
    }
    static int truncate(sqlite3_file* value, sqlite3_int64 count) noexcept { file(value).bytes = count; return SQLITE_OK; }
    static int sync(sqlite3_file*, int) noexcept { return SQLITE_OK; }
    static int size(sqlite3_file* value, sqlite3_int64* output) noexcept {
        if (file(value).owner->fault == Fault::size) return SQLITE_IOERR_FSTAT;
        *output = file(value).bytes;
        return SQLITE_OK;
    }
    static int lock(sqlite3_file*, int) noexcept { return SQLITE_OK; }
    static int reserved(sqlite3_file*, int* result) noexcept { *result = 0; return SQLITE_OK; }
    static int control(sqlite3_file* value, int, void*) noexcept {
        return file(value).owner->fault == Fault::control ? SQLITE_IOERR : SQLITE_NOTFOUND;
    }
    static int sector(sqlite3_file*) noexcept { return 4096; }
    static int characteristics(sqlite3_file*) noexcept { return 0; }
    static int remove(sqlite3_vfs* vfs, const char*, int) noexcept {
        return static_cast<ProbeBackend*>(vfs->pAppData)->fault == Fault::remove ? SQLITE_IOERR_DELETE : SQLITE_OK;
    }
};

std::uint64_t check_vfs_failures() {
    constexpr int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_EXCLUSIVE |
        SQLITE_OPEN_TEMP_DB | SQLITE_OPEN_DELETEONCLOSE;
    const auto* original = sqlite3_vfs_find(nullptr);
    std::uint64_t rejected = 0;
    for (const auto fault : {ProbeBackend::Fault::size, ProbeBackend::Fault::write, ProbeBackend::Fault::close,
                            ProbeBackend::Fault::control, ProbeBackend::Fault::remove}) {
        {
            ProbeBackend backend;
            auto observer = std::make_unique<private_index_vfs::Observer>();
            ProbeFile file(observer->interface(), nullptr, flags);
            require(observer->interface()->iVersion == 1 && file.get()->pMethods->iVersion == 1 &&
                    !file.get()->pMethods->xShmMap && !file.get()->pMethods->xFetch,
                    "VFS observer changed version-1 method capabilities");
            observer->begin();
            backend.fault = fault;
            int result = SQLITE_OK, expected = SQLITE_OK;
            if (fault == ProbeBackend::Fault::size || fault == ProbeBackend::Fault::write) {
                result = file.write_result(100);
                expected = fault == ProbeBackend::Fault::write ? SQLITE_FULL : SQLITE_OK;
            } else if (fault == ProbeBackend::Fault::close) {
                result = file.close_result();
                expected = SQLITE_IOERR_CLOSE;
            } else if (fault == ProbeBackend::Fault::control) {
                result = file.get()->pMethods->xFileControl(file.get(), SQLITE_FCNTL_SIZE_HINT, nullptr);
                expected = SQLITE_IOERR;
            } else {
                result = observer->interface()->xDelete(observer->interface(), "/synthetic-probe", 0);
                expected = SQLITE_IOERR_DELETE;
            }
            (void)observer->finish();
            bool failed = false;
            try { observer->require_healthy(); } catch (const std::exception&) { failed = true; }
            require(result == expected && failed, "VFS observer hid a failed observation or changed the underlying return code");
            ++rejected;
            backend.fault = ProbeBackend::Fault::none;
            file.close();
        }
        require(sqlite3_vfs_find(nullptr) == original, "VFS fault self-check did not restore the default backend");
    }
    {
        ProbeBackend backend;
        auto observer = std::make_unique<private_index_vfs::Observer>();
        std::array<std::optional<ProbeFile>, private_index_vfs::Observer::max_files + 1> handles;
        for (auto& handle : handles) handle.emplace(observer->interface(), nullptr, flags);
        bool failed = false;
        try { observer->require_healthy(); } catch (const std::exception&) { failed = true; }
        require(failed && observer->current().tracked_files == private_index_vfs::Observer::max_files,
                "VFS observer silently evicted a live record at capacity");
        ++rejected;
    }
    require(sqlite3_vfs_find(nullptr) == original, "VFS capacity self-check did not restore the default backend");
    {
        ProbeBackend backend;
        auto observer = std::make_unique<private_index_vfs::Observer>();
        ProbeFilename name("/synthetic-named-delete-on-close");
        ProbeFile file(observer->interface(), name.database(), flags);
        bool failed = false;
        try { observer->require_healthy(); } catch (const std::exception&) { failed = true; }
        require(failed, "VFS observer accepted ambiguous named DELETEONCLOSE identity");
        ++rejected;
    }
    require(sqlite3_vfs_find(nullptr) == original, "VFS identity self-check did not restore the default backend");
    return rejected;
}

void vfs_self_check() {
    using namespace private_index_vfs;
    require_one_thread();
    check_counter();
    const auto heap_probe = check_sqlite_counters();
    const auto* original = sqlite3_vfs_find(nullptr);
    auto observer = std::make_unique<Observer>();
    TemporaryDirectory directory;
    ProbeFilename names(directory.path / "raw-probe.db");
    auto* vfs = observer->interface();
    constexpr int temporary_flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_EXCLUSIVE |
        SQLITE_OPEN_TEMP_DB | SQLITE_OPEN_DELETEONCLOSE;
    constexpr int journal_flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_MAIN_JOURNAL;
    // Unix derives a new journal's permissions from its already-existing database.
    ProbeFile backing_database(vfs, names.database(), SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_MAIN_DB);
    ProbeFile temporary(vfs, nullptr, temporary_flags);
    ProbeFile journal(vfs, names.journal(), journal_flags);
    Sample overlap, reset, unlinked, growth;
    std::uint64_t cpp_calls = 0, hinted_size = 0, rounded_size = 0;
    observer->begin();
    {
        private_index_alloc::Scope allocations;
        temporary.write(100);
        journal.write(200);
        require(temporary.get()->pMethods->xTruncate(temporary.get(), 40) == SQLITE_OK, "VFS self-check truncate failed");
        journal.close();
        overlap = observer->finish();
        cpp_calls += allocations.result().allocation_calls;
    }
    observer->require_healthy();
    require(overlap.before.bytes[all_tracked] == 0 && overlap.after.bytes[temporary_database] == 40 &&
            overlap.after.bytes[rollback_journal] == 200 && overlap.peak[temporary_and_journal] == 300 &&
            overlap.after.persisted_closed_files == 1, "VFS observer missed overlapping files, truncation or a closed journal");
    observer->begin();
    {
        private_index_alloc::Scope allocations;
        ProbeFile reopened(vfs, names.journal(), journal_flags);
        reopened.write(100, 200);
        reopened.close();
        require(vfs->xDelete(vfs, names.journal(), 0) == SQLITE_OK, "VFS self-check journal delete failed");
        temporary.write(500);
        reset = observer->finish();
        cpp_calls += allocations.result().allocation_calls;
    }
    observer->require_healthy();
    require(reset.before.bytes[temporary_and_journal] == 240 && reset.peak[temporary_database] == 500 &&
            reset.peak[rollback_journal] == 300 && reset.peak[temporary_and_journal] == 500 &&
            reset.after.bytes[rollback_journal] == 0 && reset.after.bytes[temporary_database] == 500,
            "VFS observer reset lost its baseline, double-counted reopening or summed separate maxima");
    temporary.close();
    require(observer->current().bytes[all_tracked] == 0, "DELETEONCLOSE left a temporary extent retained");
    observer->begin();
    {
        private_index_alloc::Scope allocations;
        ProbeFile first(vfs, names.journal(), journal_flags);
        first.write(64);
        require(vfs->xDelete(vfs, names.journal(), 0) == SQLITE_OK &&
                observer->current().bytes[rollback_journal] == 64, "unlinking an open file lost its live extent");
        ProbeFile second(vfs, names.journal(), journal_flags);
        second.write(32);
        first.close();
        require(observer->current().bytes[rollback_journal] == 32, "same-name recreation lost file identity");
        second.close();
        require(vfs->xDelete(vfs, names.journal(), 0) == SQLITE_OK, "VFS self-check recreated journal delete failed");
        unlinked = observer->finish();
        cpp_calls += allocations.result().allocation_calls;
    }
    observer->require_healthy();
    require(unlinked.peak[rollback_journal] == 96 && unlinked.after.bytes[all_tracked] == 0,
            "VFS observer did not retain both distinct unlink/recreate files");
    backing_database.close();
    {
        ProbeFile database(vfs, names.database(), SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_MAIN_DB);
        ProbeFile wal_file(vfs, names.wal(), SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_WAL);
        observer->begin();
        {
            private_index_alloc::Scope allocations;
            database.write(100);
            wal_file.write(64);
            int chunk = 4096;
            sqlite3_int64 hint = 12345;
            require(database.get()->pMethods->xFileControl(database.get(), SQLITE_FCNTL_CHUNK_SIZE, &chunk) == SQLITE_OK &&
                    database.get()->pMethods->xFileControl(database.get(), SQLITE_FCNTL_SIZE_HINT, &hint) == SQLITE_OK,
                    "platform VFS does not support the size-hint/chunk self-check");
            hinted_size = static_cast<std::uint64_t>(database.size());
            require(observer->current().bytes[main_database] == hinted_size &&
                    database.get()->pMethods->xTruncate(database.get(), 17) == SQLITE_OK, "size-hint extent observation failed");
            rounded_size = static_cast<std::uint64_t>(database.size());
            require(observer->current().bytes[main_database] == rounded_size, "chunk-rounded extent observation failed");
            database.close();
            wal_file.close();
            growth = observer->finish();
            cpp_calls += allocations.result().allocation_calls;
        }
    }
    observer->require_healthy();
    require(hinted_size >= 12345 && rounded_size > 17 && rounded_size % 4096 == 0 &&
            growth.peak[main_database] == hinted_size && growth.peak[wal] == 64 &&
            growth.peak[all_tracked] == hinted_size + 64 && cpp_calls == 0,
            "VFS size hints, chunk rounding, category sums or callback allocation accounting failed");
    require(vfs->xDelete(vfs, names.database(), 0) == SQLITE_OK && vfs->xDelete(vfs, names.wal(), 0) == SQLITE_OK,
            "VFS self-check database/WAL cleanup failed");

    const auto database_path = (directory.path / "persistent.db").string();
    const auto journal_path = database_path + "-journal";
    const auto execute = [](sqlite3* database, const char* sql) {
        char* message = nullptr;
        const auto result = sqlite3_exec(database, sql, nullptr, nullptr, &message);
        sqlite3_free(message);
        require(result == SQLITE_OK, "SQLite PERSIST self-check statement failed");
    };
    const auto transaction = [&] {
        sqlite3* raw = nullptr;
        const auto opened = sqlite3_open_v2(database_path.c_str(), &raw, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, Observer::name);
        std::unique_ptr<sqlite3, decltype(&sqlite3_close)> database(raw, sqlite3_close);
        require(opened == SQLITE_OK, "cannot open SQLite PERSIST self-check database");
        execute(raw, "PRAGMA mmap_size=0; PRAGMA journal_mode=PERSIST; CREATE TABLE IF NOT EXISTS t(value BLOB);"
                     "DELETE FROM t; INSERT INTO t VALUES(zeroblob(8192)); UPDATE t SET value=zeroblob(16384);");
        require(scalar(raw, "SELECT count(*) FROM t") == 1, "SQLite PERSIST self-check lost its committed row");
        require(sqlite3_close(raw) == SQLITE_OK, "cannot close SQLite PERSIST self-check database");
        database.release();
    };
    transaction();
    const auto journal_bytes = std::filesystem::file_size(journal_path);
    require(journal_bytes != 0 && observer->current().bytes[rollback_journal] == journal_bytes &&
            observer->current().persisted_closed_files == 2, "closed SQL PERSIST journal was omitted from VFS accounting");
    observer->begin();
    transaction();
    const auto persisted = observer->finish();
    observer->require_healthy();
    require(persisted.before.bytes[rollback_journal] == journal_bytes &&
            persisted.after.bytes[rollback_journal] == std::filesystem::file_size(journal_path) &&
            persisted.after.tracked_files == 2, "SQL PERSIST reopen/reset changed retained file accounting");
    require(vfs->xDelete(vfs, journal_path.c_str(), 0) == SQLITE_OK && vfs->xDelete(vfs, database_path.c_str(), 0) == SQLITE_OK,
            "SQLite PERSIST self-check cleanup failed");
    observer->require_healthy();
    require(observer->current().tracked_files == 0 && observer->current().bytes[all_tracked] == 0,
            "VFS self-check left retained file records");
    observer.reset();
    require(sqlite3_vfs_find(nullptr) == original, "VFS self-check did not restore the platform backend");
    const auto failed_observations = check_vfs_failures();
    std::cout << "{\"schema\":\"cupid.private-index-collection.v1\",\"kind\":\"vfs-self-check\""
              << ",\"overlap_peak_bytes\":" << overlap.peak[temporary_and_journal]
              << ",\"closed_journal_bytes\":" << overlap.after.bytes[rollback_journal]
              << ",\"reset_baseline_bytes\":" << reset.before.bytes[temporary_and_journal]
              << ",\"separate_maxima_sum_bytes\":" << reset.peak[temporary_database] + reset.peak[rollback_journal]
              << ",\"simultaneous_peak_bytes\":" << reset.peak[temporary_and_journal]
              << ",\"unlink_recreate_peak_bytes\":" << unlinked.peak[rollback_journal]
              << ",\"size_hint_extent_bytes\":" << hinted_size << ",\"chunk_rounded_extent_bytes\":" << rounded_size
              << ",\"sql_persist_journal_bytes_after_close\":" << journal_bytes
              << ",\"cpp_allocations_in_observed_raw_operations\":" << cpp_calls
              << ",\"observation_failures_rejected_with_original_return_codes\":" << failed_observations
              << ",\"sqlite_heap_probe\":{\"before_bytes\":" << heap_probe.before
              << ",\"allocated_bytes\":" << heap_probe.allocated << ",\"after_free_bytes\":" << heap_probe.after_free
              << ",\"allocation_size_bytes\":" << heap_probe.allocation_size << "}}\n";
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
    (void)check_sqlite_counters();
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
    const auto phases = observe_phase_overhead();
#endif
    auto observer = std::make_unique<private_index_vfs::Observer>();
    start_json(input, mode, interval, *observer
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
               , phases
#endif
               );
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
            checkpoint_json(mode, "before", input, identity, before, nullptr, previous_checkpoint, *observer);
            if (mode == "collect") {
                const auto first = collect(node, *observer);
                require(reconcile(node, reference, ledger, input.header) == identity, "first collection changed a public identity");
                const auto after = indexes(capture);
                check_collection(first, before, after, identity);
                checkpoint_json(mode, "after", input, identity, after, &first, std::nullopt, *observer);
                const auto repeated = collect(node, *observer);
                require(reconcile(node, reference, ledger, input.header) == identity, "repeated collection changed a public identity");
                const auto after_repeat = indexes(capture);
                check_collection(repeated, after, after_repeat, identity);
                require(repeated.report.owner->nodes_removed == 0 && repeated.report.metadata->nodes_removed == 0,
                        "unchanged repeated collection removed additional nodes");
                checkpoint_json(mode, "repeat", input, identity, after_repeat, &repeated, std::nullopt, *observer);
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
    observer->require_healthy();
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
        if (argc < 2) throw Error("usage: private_index_collection_bench record FILE BLOCKS | replay FILE off|collect INTERVAL | vfs-self-check");
        require_crypto();
        if (std::string_view(argv[1]) == "record") {
            require(argc == 4, "usage: private_index_collection_bench record FILE BLOCKS (2..10000)");
            record(argv[2], integer(argv[3]));
        } else if (std::string_view(argv[1]) == "replay") {
            require(argc == 5, "usage: private_index_collection_bench replay FILE off|collect INTERVAL");
            replay(argv[2], argv[3], integer(argv[4]));
        } else if (std::string_view(argv[1]) == "vfs-self-check") {
            require(argc == 2, "usage: private_index_collection_bench vfs-self-check");
            vfs_self_check();
        } else throw Error("unknown collection benchmark mode");
        std::cout.flush();
        require(static_cast<bool>(std::cout), "cannot finish benchmark output");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "private index collection benchmark: " << error.what() << '\n';
        return 1;
    }
}
