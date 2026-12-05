// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/node.hpp"
#include <sqlite3.h>
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <new>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

// Only this executable replaces ordinary C++ allocation. SQLite and OpenSSL
// retain their C allocators, allowing a commit hook to arm the next Node allocation.
namespace allocation_fault {
thread_local bool enabled = false;
thread_local std::size_t remaining = 0;
// During one operation, count live ordinary allocations the size of a witness
// signature. Other C++ buffers of exactly that size also count toward the peak.
class SignatureAllocations {
public:
    SignatureAllocations() { active = this; }
    ~SignatureAllocations() { active = nullptr; }
    static thread_local SignatureAllocations* active;
    void record(void* pointer) noexcept {
        if (live == pointers.size()) std::abort();
        pointers[live++] = pointer;
        peak = std::max(peak, live);
    }
    void forget(void* pointer) noexcept {
        for (std::size_t i = 0; i < live; ++i) {
            if (pointers[i] == pointer) {
                pointers[i] = pointers[--live];
                break;
            }
        }
    }
    std::size_t peak = 0;
private:
    std::array<void*, 64> pointers{};
    std::size_t live = 0;
};
thread_local SignatureAllocations* SignatureAllocations::active = nullptr;

void* allocate(std::size_t size) {
    if (enabled) {
        if (remaining == 0) throw std::bad_alloc();
        --remaining;
    }
    if (auto* memory = std::malloc(size == 0 ? 1 : size)) {
        if (SignatureAllocations::active && size == cupid::SIGNATURE_BYTES)
            SignatureAllocations::active->record(memory);
        return memory;
    }
    throw std::bad_alloc();
}
void release(void* memory) noexcept {
    if (SignatureAllocations::active) SignatureAllocations::active->forget(memory);
    std::free(memory);
}
class Scope {
public:
    explicit Scope(std::size_t budget = std::numeric_limits<std::size_t>::max()) noexcept
        : previous_(enabled), previous_remaining_(remaining) {
        enabled = budget != std::numeric_limits<std::size_t>::max();
        remaining = budget;
    }
    ~Scope() { enabled = previous_; remaining = previous_remaining_; }
private:
    bool previous_;
    std::size_t previous_remaining_;
};
}
void* operator new(std::size_t size) { return allocation_fault::allocate(size); }
void* operator new[](std::size_t size) { return allocation_fault::allocate(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try { return allocation_fault::allocate(size); }
    catch (...) { return nullptr; }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    try { return allocation_fault::allocate(size); }
    catch (...) { return nullptr; }
}
void operator delete(void* memory) noexcept { allocation_fault::release(memory); }
void operator delete[](void* memory) noexcept { allocation_fault::release(memory); }
void operator delete(void* memory, std::size_t) noexcept { allocation_fault::release(memory); }
void operator delete[](void* memory, std::size_t) noexcept { allocation_fault::release(memory); }
void operator delete(void* memory, const std::nothrow_t&) noexcept { allocation_fault::release(memory); }
void operator delete[](void* memory, const std::nothrow_t&) noexcept { allocation_fault::release(memory); }

namespace directory_fault {
bool enabled = false;
bool fired = false;
unsigned skip = 0;
}
extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int descriptor) {
    struct stat info{};
    if (directory_fault::enabled && ::fstat(descriptor, &info) == 0 && S_ISDIR(info.st_mode)) {
        if (directory_fault::skip != 0) {
            --directory_fault::skip;
            return __real_fsync(descriptor);
        }
        directory_fault::fired = true;
        errno = EIO;
        return -1;
    }
    return __real_fsync(descriptor);
}

namespace {
using namespace cupid;
std::size_t checks = 0;
void require(bool condition, std::string_view label) {
    if (!condition) throw Error("test failed: " + std::string(label));
    ++checks;
}
template<class Action> void rejects(std::string_view label, Action action, std::string_view reason = {}) {
    try { action(); }
    catch (const Error& error) {
        if (!reason.empty() && std::string_view(error.what()).find(reason) == std::string_view::npos)
            throw Error("wrong rejection for " + std::string(label) + ": " + error.what());
        ++checks;
        return;
    }
    throw Error("accepted failed operation: " + std::string(label));
}
class TemporaryDirectory {
public:
    TemporaryDirectory() {
        char pattern[] = "/tmp/cupidcoin-mempool-XXXXXX";
        const auto* name = ::mkdtemp(pattern);
        if (!name) throw Error("cannot create mempool test directory");
        path = name;
    }
    ~TemporaryDirectory() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    std::filesystem::path path;
};

sqlite3* captured_connection = nullptr;
int capture_connection(sqlite3* database, char**, const sqlite3_api_routines*) {
    if (!captured_connection) captured_connection = database;
    return SQLITE_OK;
}
class ConnectionCapture {
public:
    ConnectionCapture() {
        if (captured_connection) throw Error("overlapping connection capture");
        if (sqlite3_auto_extension(reinterpret_cast<void (*)()>(capture_connection)) != SQLITE_OK)
            throw Error("cannot capture test SQLite connection");
    }
    ~ConnectionCapture() {
        sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(capture_connection));
        captured_connection = nullptr;
    }
    sqlite3* get() const {
        if (!captured_connection) throw Error("test SQLite connection was not captured");
        return captured_connection;
    }
};
enum class CommitFault { allocation, reject };
class CommitHook {
public:
    CommitHook(sqlite3* database, CommitFault fault) : database_(database), fault_(fault) {
        sqlite3_commit_hook(database_, invoke, this);
    }
    ~CommitHook() { stop(); }
    void stop() noexcept {
        if (database_) sqlite3_commit_hook(database_, nullptr, nullptr);
        database_ = nullptr;
    }
    bool fired = false;
private:
    static int invoke(void* context) noexcept {
        auto& self = *static_cast<CommitHook*>(context);
        self.fired = true;
        if (self.fault_ == CommitFault::allocation) {
            allocation_fault::enabled = true;
            allocation_fault::remaining = 0;
        }
        return self.fault_ == CommitFault::reject ? 1 : 0;
    }
    sqlite3* database_;
    CommitFault fault_;
};

Hash persisted_tip(const std::filesystem::path& directory) {
    sqlite3* database = nullptr;
    if (sqlite3_open_v2((directory / "chainstate.sqlite").c_str(), &database, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        sqlite3_close(database);
        throw Error("cannot open committed-state probe");
    }
    struct Close { sqlite3* database; ~Close() { sqlite3_close(database); } } close{database};
    sqlite3_stmt* statement = nullptr;
    if (sqlite3_prepare_v2(database, "SELECT value FROM metadata WHERE key='tip'", -1, &statement, nullptr) != SQLITE_OK)
        throw Error("cannot prepare committed-state probe");
    struct Finalize { sqlite3_stmt* statement; ~Finalize() { sqlite3_finalize(statement); } } finalize{statement};
    if (sqlite3_step(statement) != SQLITE_ROW || sqlite3_column_type(statement, 0) != SQLITE_BLOB ||
        sqlite3_column_bytes(statement, 0) != 48)
        throw Error("invalid committed tip in probe");
    Hash result{};
    const auto* bytes = static_cast<const Byte*>(sqlite3_column_blob(statement, 0));
    if (!bytes) throw Error("cannot read committed tip");
    std::copy_n(bytes, result.size(), result.begin());
    if (sqlite3_step(statement) != SQLITE_DONE) throw Error("duplicate committed tip");
    return result;
}

Block candidate(const Chain& chain, const Hash& parent, const Hash& owner, std::uint64_t nonce,
                std::vector<Transaction> transactions = {}, Amount fees = 0) {
    const auto headers = chain.validation_ancestry(parent);
    Block block;
    block.header.network = chain.params().network;
    block.header.previous = parent;
    block.header.height = headers.back().height + 1;
    block.header.timestamp = std::max(headers.back().timestamp, median_time(headers)) + 1 + nonce;
    block.header.bits = required_bits(headers, chain.params());
    Transaction reward;
    reward.network = chain.params().network;
    reward.coinbase = true;
    reward.coinbase_height = block.header.height;
    reward.coinbase_nonce = nonce;
    reward.outputs = {{subsidy(block.header.height, chain.params()) + fees, ML_DSA_65, owner}};
    block.transactions.push_back(reward);
    block.transactions.insert(block.transactions.end(), transactions.begin(), transactions.end());
    block.header.merkle = merkle_root(block.transactions);
    mine_header(block.header, chain.params());
    return block;
}

Transaction payment(const Block& funding, const KeyPair& wallet, const Hash& recipient, Amount fee) {
    const auto& reward = funding.transactions.front();
    Transaction tx;
    tx.inputs = {{OutPoint{transaction_id(reward), 0}, 0xffffffffU, wallet.public_key(), {}}};
    tx.outputs = {{reward.outputs.front().amount - fee, ML_DSA_65, recipient}};
    tx.inputs.front().signature = wallet.sign(signing_message(tx, 0, {reward.outputs.front()}));
    return tx;
}

void require_pending(const std::vector<Transaction>& transactions, std::initializer_list<Hash> expected,
                     std::string_view label) {
    bool equal = transactions.size() == expected.size();
    if (equal) {
        auto id = expected.begin();
        for (const auto& tx : transactions) equal = equal && transaction_id(tx) == *id++;
    }
    require(equal, label);
}
bool includes(const Block& block, const Hash& id) {
    return std::any_of(block.transactions.begin(), block.transactions.end(),
                       [&](const Transaction& tx) { return transaction_id(tx) == id; });
}

void confirmation_allocation_boundary(const std::filesystem::path& directory,
                                      const KeyPair& alice, const KeyPair& bob, bool reopen_first) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto now = params.genesis_timestamp + 100'000;
    Hash confirmed{};
    Hash surviving{};
    Hash final_tip{};
    {
        ConnectionCapture capture;
        Node node(directory, params);
        const auto first = node.mine(alice.owner(), now);
        const auto second = node.mine(alice.owner(), now + 1);
        const auto p = payment(first, alice, bob.owner(), 1000);
        const auto q = payment(second, alice, bob.owner(), 2000);
        confirmed = node.submit(p);
        surviving = node.submit(q);
        const auto previous_file = read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES);
        const auto block = candidate(node.chain(), node.chain().tip(), alice.owner(), 2, {p}, 1000);
        const auto id = block_id(block.header);
        const auto& selected = node.chain();
        const auto& pending = node.pending();
        CommitHook hook(capture.get(), CommitFault::allocation);
        bool failed = false;
        {
            allocation_fault::Scope restore;
            try { node.accept_block(block, now); }
            catch (const std::bad_alloc&) { failed = true; }
        }
        hook.stop();
        require(hook.fired && failed, "commit hook reaches the first postcommit C++ allocation");
        require(selected.tip() == id && persisted_tip(directory) == id,
                "allocation boundary occurs after the selected block is committed and published");
        require_pending(pending, {surviving},
                        "committed confirmation leaves coherent pending state despite allocation failure");
        require(read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == previous_file,
                "failed postcommit serialization preserves the earlier mempool file");
        const auto retried = node.accept_block(block, now);
        require(!retried.added && !retried.tip_changed, "retry recognizes the committed block");
        require_pending(node.pending(), {surviving}, "known-block retry does not reintroduce confirmed payments");
        require(read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == previous_file,
                "known-block retry does not promise a second mempool-file write");
        final_tip = id;
        if (!reopen_first) {
            const auto mined = node.mine(alice.owner(), now + 10);
            require(includes(mined, surviving) && !includes(mined, confirmed),
                    "same node can mine the surviving payment after an allocation failure");
            require(node.pending().empty(), "subsequent successful confirmation clears the pending state");
            final_tip = node.chain().tip();
        }
    }
    Node reopened(directory, params);
    require(reopened.chain().tip() == final_tip, "reopen observes the block accepted before the reported failure");
    if (reopen_first) {
        require_pending(reopened.pending(), {surviving}, "restart filters confirmed payments from the older file");
        const auto mined = reopened.mine(alice.owner(), now + 10);
        require(includes(mined, surviving) && !includes(mined, confirmed),
                "restarted node can mine the surviving payment");
    } else {
        require(reopened.pending().empty(), "successful later file publication survives restart");
    }
    reopened.verify();
}

void precommit_allocation_sweep(const std::filesystem::path& base, const KeyPair& alice, const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto now = params.genesis_timestamp + 100'000;
    const auto source = base / "closed-source";
    Hash old_tip{};
    Hash confirmed{};
    Hash surviving{};
    Block next;
    Bytes previous_file;
    {
        Node node(source, params);
        const auto first = node.mine(alice.owner(), now);
        const auto second = node.mine(alice.owner(), now + 1);
        const auto p = payment(first, alice, bob.owner(), 1000);
        confirmed = node.submit(p);
        surviving = node.submit(payment(second, alice, bob.owner(), 2000));
        old_tip = node.chain().tip();
        next = candidate(node.chain(), old_tip, alice.owner(), 2, {p}, 1000);
        previous_file = read_file(source / "mempool.dat", MAX_MEMPOOL_BYTES);
    }
    std::size_t failures = 0;
    bool reached_commit = false;
    for (std::size_t budget = 0; budget < 2048 && !reached_commit; ++budget) {
        const auto trial = base / ("allocation-" + std::to_string(budget));
        std::filesystem::copy(source, trial, std::filesystem::copy_options::recursive);
        {
            ConnectionCapture capture;
            Node node(trial, params);
            const auto& selected = node.chain();
            const auto& pending = node.pending();
            const auto old_ledger = selected.ledger();
            const auto old_arrivals = selected.arrival_order();
            CommitHook hook(capture.get(), CommitFault::allocation);
            bool failed = false;
            {
                allocation_fault::Scope restore(budget);
                try { node.accept_block(next, now); }
                catch (const std::bad_alloc&) { failed = true; }
            }
            hook.stop();
            require(failed, "allocation sweep reaches its enabled fault");
            reached_commit = hook.fired;
            if (reached_commit) {
                require(selected.tip() == block_id(next.header) && persisted_tip(trial) == selected.tip(),
                        "first boundary-reaching allocation trial commits the complete selected state");
                require_pending(pending, {surviving}, "boundary-reaching trial has its prepared pending state");
            } else {
                ++failures;
                require(selected.tip() == old_tip && persisted_tip(trial) == old_tip &&
                        !selected.contains(block_id(next.header)) && selected.ledger() == old_ledger &&
                        selected.arrival_order() == old_arrivals,
                        "precommit allocation failure leaves selected and durable state unchanged");
                require_pending(pending, {confirmed, surviving},
                                "partial pending preparation does not publish or discard candidates");
            }
            require(read_file(trial / "mempool.dat", MAX_MEMPOOL_BYTES) == previous_file,
                    "allocation sweep preserves the earlier file on either side of commit");
        }
        {
            Node reopened(trial, params);
            require(reopened.chain().tip() == (reached_commit ? block_id(next.header) : old_tip),
                    "allocation-failed store reopens at its complete committed tip");
            if (reached_commit) require_pending(reopened.pending(), {surviving}, "restart filters the committed payment");
            else require_pending(reopened.pending(), {confirmed, surviving}, "restart retains precommit pending state");
        }
        std::filesystem::remove_all(trial);
    }
    require(reached_commit && failures != 0, "bounded sweep covers preparation failures and stops at commit");
    std::cout << "mempool: " << failures << " precommit allocation failures checked\n";
}

void rejected_commit(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto now = params.genesis_timestamp + 100'000;
    Hash old_tip{};
    Hash pending_id{};
    Block block;
    Bytes previous_file;
    {
        ConnectionCapture capture;
        Node node(directory, params);
        const auto first = node.mine(alice.owner(), now);
        const auto p = payment(first, alice, bob.owner(), 1000);
        pending_id = node.submit(p);
        old_tip = node.chain().tip();
        previous_file = read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES);
        block = candidate(node.chain(), old_tip, alice.owner(), 2, {p}, 1000);
        const auto& selected = node.chain();
        const auto& pending = node.pending();
        CommitHook hook(capture.get(), CommitFault::reject);
        rejects("SQLite commit veto propagates", [&] { node.accept_block(block, now); });
        hook.stop();
        require(hook.fired && selected.tip() == old_tip && persisted_tip(directory) == old_tip &&
                !selected.contains(block_id(block.header)),
                "rejected commit publishes neither the prepared chain nor the pending state");
        require_pending(pending, {pending_id}, "failed commit preserves the original pending payment");
        require(read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == previous_file,
                "failed chain commit preserves the existing pending file");
        rejects("failed commit keeps the reopen requirement", [&] { (void)node.chain(); }, "reopen");
    }
    Node reopened(directory, params);
    require(reopened.chain().tip() == old_tip, "reopen recovers the precommit selected state");
    require_pending(reopened.pending(), {pending_id}, "reopen retains a payment from a rejected commit");
    require(reopened.accept_block(block, now).tip_changed && reopened.pending().empty(),
            "valid retry after reopen publishes the prepared confirmation");
    reopened.verify();
}

void reorg_allocation_boundary(const std::filesystem::path& directory,
                               const KeyPair& alice, const KeyPair& bob, bool reopen_first) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto now = params.genesis_timestamp + 100'000;
    Transaction recovered_payment;
    Hash recovered_id{};
    Hash surviving_id{};
    Hash selected_id{};
    {
        ConnectionCapture capture;
        Node node(directory, params);
        const auto first = node.mine(alice.owner(), now);
        const auto second = node.mine(alice.owner(), now + 1);
        const auto fork = node.chain().tip();
        recovered_payment = payment(first, alice, bob.owner(), 1000);
        recovered_id = transaction_id(recovered_payment);
        const auto q = payment(second, alice, bob.owner(), 2000);
        surviving_id = transaction_id(q);
        node.accept_block(candidate(node.chain(), fork, alice.owner(), 2, {recovered_payment}, 1000), now);
        require(node.transaction_status(recovered_id).status == TransactionStatus::confirmed,
                "exact status sees the payment on the original selected chain");
        node.submit(q);
        const auto old_tip = node.chain().tip();
        const auto previous_file = read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES);
        const auto side = candidate(node.chain(), fork, bob.owner(), 3);
        require(!node.accept_block(side, now).tip_changed && node.chain().tip() == old_tip,
                "equal-work side branch leaves the selected chain unchanged");
        require_pending(node.pending(), {surviving_id}, "losing branch preserves pending priority and membership");
        require(read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == previous_file,
                "losing branch does not rewrite the pending file");
        const auto winner = candidate(node.chain(), block_id(side.header), bob.owner(), 4);
        selected_id = block_id(winner.header);
        const auto& selected = node.chain();
        const auto& pending = node.pending();
        CommitHook hook(capture.get(), CommitFault::allocation);
        bool failed = false;
        {
            allocation_fault::Scope restore;
            try { node.accept_block(winner, now); }
            catch (const std::bad_alloc&) { failed = true; }
        }
        hook.stop();
        require(hook.fired && failed && selected.tip() == selected_id && persisted_tip(directory) == selected_id,
                "reorganization is committed before the injected allocation failure");
        require_pending(pending, {surviving_id, recovered_id},
                        "committed reorganization publishes pending priority and recovered payments before allocation");
        require(!selected.ledger().transaction_ids.contains(recovered_id),
                "prospective selected history permits the disconnected payment again");
        require(node.transaction_status(recovered_id).status == TransactionStatus::pending,
                "exact status follows the selected chain and pending pool after a reorganization");
        require(read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == previous_file,
                "failed reorg mempool serialization leaves the earlier file intact");
        require(!node.accept_block(winner, now).added, "reorganization retry recognizes its committed block");
        require_pending(node.pending(), {surviving_id, recovered_id},
                        "reorganization retry keeps the already coherent pending state");
        if (!reopen_first) {
            const auto mined = node.mine(alice.owner(), now + 20);
            require(includes(mined, surviving_id) && includes(mined, recovered_id),
                    "same node mines both surviving and recovered payments after the failure");
            selected_id = node.chain().tip();
        }
    }
    Node reopened(directory, params);
    require(reopened.chain().tip() == selected_id, "reopen retains the selected reorganization");
    if (reopen_first) {
        // The mempool file is a separate best-effort publication. A committed
        // block does not make an unsaved recovered payment durable across restart.
        require_pending(reopened.pending(), {surviving_id},
                        "restart reflects the older file when reorg mempool persistence failed");
        require(reopened.submit(recovered_payment) == recovered_id,
                "a disconnected payment can be rebroadcast after an unsaved restart");
        const auto mined = reopened.mine(alice.owner(), now + 20);
        require(includes(mined, surviving_id) && includes(mined, recovered_id),
                "rebroadcast and restart preserve the ability to confirm both payments");
    } else {
        require(reopened.pending().empty(), "later successful reorg mempool publication survives restart");
    }
    reopened.verify();
}

void disconnected_witness_residency(const std::filesystem::path& path,
                                    const KeyPair& alice, const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto now = params.genesis_timestamp + 100'000;
    Node node(path, params, ChainstateMode::normal, {2, MAX_MEMPOOL_BYTES});
    std::vector<Transaction> payments;
    for (std::size_t i = 0; i < 16; ++i) {
        const auto funding = node.mine(alice.owner(), now + i);
        payments.push_back(payment(funding, alice, bob.owner(), 1000 + i));
    }
    auto alternate = node.chain().tip();
    for (std::size_t i = 0; i < payments.size(); ++i) {
        node.accept_block(candidate(node.chain(), node.chain().tip(), alice.owner(), i,
                                    {payments[i]}, 1000 + i), now + 1000);
    }
    for (std::size_t i = 0; i < payments.size(); ++i) {
        const auto block = candidate(node.chain(), alternate, bob.owner(), i);
        require(!node.accept_block(block, now + 1000).tip_changed, "equal or lower work side branch");
        alternate = block_id(block.header);
    }
    const auto winner = candidate(node.chain(), alternate, bob.owner(), 0);
    std::size_t peak;
    {
        allocation_fault::SignatureAllocations measured;
        require(node.accept_block(winner, now + 1000).tip_changed, "long fork wins");
        peak = measured.peak;
    }
    require_pending(node.pending(), {transaction_id(payments[14]), transaction_id(payments[15])},
                    "last two disconnected payments displace earlier lower fee rates");
    std::cout << "peak live signature-sized allocations during 16-block recovery: " << peak << '\n';
    require(peak > 0 && peak <= 6, "disconnected witnesses outlive their source blocks");
}

void restart_witness_residency(const std::filesystem::path& path,
                              const KeyPair& alice, const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto now = params.genesis_timestamp + 100'000;
    std::vector<Transaction> payments;
    {
        Node node(path, params);
        for (unsigned i = 0; i < 16; ++i)
            payments.push_back(payment(node.mine(alice.owner(), now + i), alice, bob.owner(), 1000 + i));
        for (const auto& tx : payments) node.submit(tx);
    }
    const auto file = path / "mempool.dat";
    const auto original = read_file(file, MAX_MEMPOOL_BYTES);
    const MempoolLimits limits{2, MAX_MEMPOOL_BYTES};
    auto damaged = original;
    damaged[damaged.size() - encode_transaction(payments.back()).size()] = 2; // Version of last record.
    write_file_atomic(file, damaged);
    rejects("late decode failure", [&] { Node node(path, params, ChainstateMode::normal, limits); },
            "unsupported transaction version");
    require(read_file(file, MAX_MEMPOOL_BYTES) == damaged, "late decode failure preserves the whole input");
    write_file_atomic(file, original);
    const auto first = transaction_id(payments[14]);
    const auto second = transaction_id(payments[15]);
    {
        allocation_fault::SignatureAllocations measured;
        Node node(path, params, ChainstateMode::normal, limits);
        const auto peak = measured.peak;
        require_pending(node.pending(), {first, second}, "restart keeps the two highest fee rates");
        std::cout << "peak live signature-sized allocations during 16-payment restart: " << peak << '\n';
        require(peak > 0 && peak <= 3, "restart retains witnesses beyond the admitted set and current record");
    }
    Node retry(path, params);
    require_pending(retry.pending(), {first, second}, "a second restart reads only the retained payments");
    const auto block = retry.mine(alice.owner(), now + 20);
    require(includes(block, first) && includes(block, second), "recovered payments can both confirm");
}

void mempool_file_errors(const std::filesystem::path& base, const KeyPair& alice, const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto now = params.genesis_timestamp + 100'000;
    for (const bool after_rename : {false, true}) {
        const auto directory = base / (after_rename ? "after-rename" : "before-rename");
        Hash surviving{};
        {
            Node node(directory, params);
            const auto first = node.mine(alice.owner(), now);
            const auto second = node.mine(alice.owner(), now + 1);
            const auto p = payment(first, alice, bob.owner(), 1000);
            const auto q = payment(second, alice, bob.owner(), 2000);
            node.submit(p);
            surviving = node.submit(q);
            const auto file = directory / "mempool.dat";
            const auto original = read_file(file, MAX_MEMPOOL_BYTES);
            const auto preserved = directory / "preserved-mempool.dat";
            if (!after_rename) {
                std::filesystem::rename(file, preserved);
                std::filesystem::create_directory(file);
            }
            // This different payment conflicts with P's input. It must evict P
            // through prospective validation while leaving independent Q pending.
            const auto conflict = payment(first, alice, alice.owner(), 3000);
            const auto block = candidate(node.chain(), node.chain().tip(), bob.owner(), 2, {conflict}, 3000);
            directory_fault::fired = false;
            directory_fault::enabled = after_rename;
            // The age file is synchronized first. Exercise the original pool
            // publication boundary here; expiry tests cover the first sync.
            directory_fault::skip = after_rename ? 1 : 0;
            struct Disable { ~Disable() { directory_fault::enabled = false; } } disable;
            rejects("mempool file failure reports the already saved block", [&] {
                node.accept_block(block, now);
            }, "block was saved, but mempool persistence failed");
            directory_fault::enabled = false;
            require(node.chain().tip() == block_id(block.header) && persisted_tip(directory) == node.chain().tip(),
                    "mempool file error leaves the accepted block durably selected");
            require_pending(node.pending(), {surviving}, "file errors leave coherent pending state after a conflict");
            if (after_rename) {
                require(directory_fault::fired && read_file(file, MAX_MEMPOOL_BYTES) != original,
                        "directory-sync fault occurs after complete new mempool bytes are published");
            } else {
                require(std::filesystem::is_directory(file) &&
                        read_file(preserved, MAX_MEMPOOL_BYTES) == original,
                        "failed rename preserves the occupied target and earlier file");
                std::filesystem::remove(file);
                std::filesystem::rename(preserved, file);
            }
            require(!node.accept_block(block, now).added, "file-error retry recognizes the committed block");
            require_pending(node.pending(), {surviving}, "known-block retry preserves current in-memory policy");
            if (!after_rename)
                require(read_file(file, MAX_MEMPOOL_BYTES) == original,
                        "known-block retry does not claim to repair the separate pending file");
        }
        Node reopened(directory, params);
        require_pending(reopened.pending(), {surviving},
                        "restart reads or reconstructs the coherent pending set after either file boundary");
        const auto mined = reopened.mine(alice.owner(), now + 10);
        require(includes(mined, surviving), "mining remains usable after mempool-file failure and restart");
        reopened.verify();
    }
}

void expiry_lifecycle(const std::filesystem::path& path, const KeyPair& alice, const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto block_time = params.genesis_timestamp + 100'000;
    const MempoolLimits limits{2, MAX_MEMPOOL_BYTES, 10};
    std::uint64_t wall = 1000;
    const auto clock = [&] { return wall; };
    Transaction p, q, replacement;
    Hash first{}, second{}, third{};
    {
        Node node(path, params, ChainstateMode::normal, limits, clock);
        const auto a = node.mine(alice.owner(), block_time);
        const auto b = node.mine(alice.owner(), block_time + 1);
        p = payment(a, alice, bob.owner(), 2000);
        q = payment(b, alice, bob.owner(), 1000);
        replacement = payment(a, alice, alice.owner(), 100);
        first = node.submit(p);
        wall = 1005;
        second = node.submit(q);
        require(node.pending_admitted_at(0) == 1000 && node.pending_admitted_at(1) == 1005,
                "admission time comes from the local clock independently of block timestamps");
        const auto age_file = read_file(path / "mempool.age", 8192);
        const auto pool_file = read_file(path / "mempool.dat", MAX_MEMPOOL_BYTES);
        wall = 1009;
        require(node.submit(p) == first && read_file(path / "mempool.age", 8192) == age_file &&
                read_file(path / "mempool.dat", MAX_MEMPOOL_BYTES) == pool_file,
                "a duplicate does not refresh admission age");
        require(node.expire_pending() == 0, "payment survives until the exact age boundary");
    }
    {
        Node node(path, params, ChainstateMode::normal, limits, clock);
        require_pending(node.pending(), {first, second}, "restart preserves original admission ages");
        require(node.pending_admitted_at(0) == 1000 && node.pending_admitted_at(1) == 1005,
                "recovered age records follow their original transaction order");
        wall = 1010;
        const auto mining = node.mining_template(alice.owner(), block_time + 10);
        require(!includes(mining, first) && includes(mining, second),
                "mining omits expired payments before an explicit sweep");
        rejects("pending fee preparation rejects an expired admission before the sweep", [&] {
            (void)node.pending_payment_request(first);
        }, "unexpired pending payment");
        require_pending(node.pending(), {first, second}, "fee preparation does not sweep pending payments");
        require(node.expire_pending() == 1 && !node.pending_transaction(first) &&
                node.transaction_status(first).status == TransactionStatus::unknown,
                "expiry publishes removal and releases exact pending status");
        third = node.submit(replacement);
        require_pending(node.pending(), {second, third},
                        "expiry releases conflicting inputs and capacity regardless of fee rate");
    }
    wall = 1015;
    {
        Node node(path, params, ChainstateMode::normal, limits, clock);
        require_pending(node.pending(), {third}, "restart expires only the older surviving record");
        wall = 1020;
        require(node.expire_pending() == 1 && node.pending().empty(), "replacement has its own admission age");
        require(node.submit(p) == first, "expired transaction may be admitted afresh");
        wall = 1030;
        require(node.submit(p) == first && node.pending().size() == 1,
                "valid submission after expiry may start a new admission even with identical bytes");
    }
    wall = 1039;
    {
        Node node(path, params, ChainstateMode::normal, limits, clock);
        require_pending(node.pending(), {first}, "same-file fresh admission is durable");
        wall = 1040;
        // Local expiry cannot change validity of a received block.
        const auto block = candidate(node.chain(), node.chain().tip(), alice.owner(), 0, {p}, 2000);
        require(node.accept_block(block, block_time + 100).tip_changed && node.pending().empty() &&
                node.transaction_status(first).status == TransactionStatus::confirmed,
                "a locally expired transaction may still confirm in a valid block");
    }
}

void expiry_legacy_and_clock(const std::filesystem::path& path, const KeyPair& alice, const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto block_time = params.genesis_timestamp + 100'000;
    const MempoolLimits limits{2, MAX_MEMPOOL_BYTES, 10};
    std::uint64_t wall = 2000;
    const auto clock = [&] { return wall; };
    Hash id{};
    Bytes legacy;
    {
        Node node(path, params, ChainstateMode::normal, limits, clock);
        const auto tx = payment(node.mine(alice.owner(), block_time), alice, bob.owner(), 1000);
        id = node.submit(tx);
        const auto encoded = encode_transaction(tx);
        legacy = {1, 0, 0, 0};
        for (unsigned i = 0; i < 4; ++i)
            legacy.push_back(static_cast<Byte>(encoded.size() >> (8 * i)));
        legacy.insert(legacy.end(), encoded.begin(), encoded.end());
        require(read_file(path / "mempool.dat", MAX_MEMPOOL_BYTES) == legacy,
                "timestamp metadata preserves the exact legacy pool bytes");
    }
    const auto age_file = path / "mempool.age";
    std::filesystem::remove(age_file);
    wall = 3000;
    {
        Node node(path, params, ChainstateMode::normal, limits, clock);
        require_pending(node.pending(), {id}, "legacy payments start aging when first observed");
        require(read_file(path / "mempool.dat", MAX_MEMPOOL_BYTES) == legacy &&
                std::filesystem::exists(age_file), "legacy migration publishes ages without changing the pool format");
    }
    const auto valid_age = read_file(age_file, 8192);
    auto damaged = valid_age;
    damaged.back() ^= 1;
    write_file_atomic(age_file, damaged);
    rejects("corrupt age file", [&] { Node node(path, params, ChainstateMode::normal, limits, clock); },
            "mempool age checksum mismatch");
    require(read_file(age_file, 8192) == damaged &&
            read_file(path / "mempool.dat", MAX_MEMPOOL_BYTES) == legacy,
            "corrupt age metadata cannot silently rewrite pending payments");
    for (const auto offset : {8U, 12U}) {
        damaged = valid_age;
        damaged[offset] ^= 1;
        const auto checksum = tagged_hash("CupidCoin/mempool-age/v1",
            std::span<const Byte>(damaged).first(damaged.size() - Hash{}.size()));
        std::copy(checksum.begin(), checksum.end(), damaged.end() - static_cast<std::ptrdiff_t>(checksum.size()));
        write_file_atomic(age_file, damaged);
        rejects("foreign age metadata", [&] { Node node(path, params, ChainstateMode::normal, limits, clock); },
                "another network or genesis");
        require(read_file(path / "mempool.dat", MAX_MEMPOOL_BYTES) == legacy,
                "foreign metadata cannot change the original pool");
    }
    write_file_atomic(age_file, valid_age);
    wall = 3009;
    {
        Node node(path, params, ChainstateMode::normal, limits, clock);
        require_pending(node.pending(), {id}, "legacy first-observation age survives restart");
        wall = 100;
        require(node.expire_pending() == 0, "a backward clock correction never underflows age");
        require(read_file(age_file, 8192) != valid_age &&
                read_file(path / "mempool.dat", MAX_MEMPOOL_BYTES) == legacy,
                "a future admission time is clamped durably without changing the pool");
    }
    wall = 110;
    Node reopened(path, params, ChainstateMode::normal, limits, clock);
    require(reopened.pending().empty(), "clamped admission expires at the new clock's age boundary");
}

void expiry_reorganization(const std::filesystem::path& path, const KeyPair& alice, const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto block_time = params.genesis_timestamp + 100'000;
    const MempoolLimits limits{2, MAX_MEMPOOL_BYTES, 10};
    std::uint64_t wall = 4000;
    const auto clock = [&] { return wall; };
    Hash retained{}, disconnected{};
    {
        Node node(path, params, ChainstateMode::normal, limits, clock);
        const auto first = node.mine(alice.owner(), block_time);
        const auto second = node.mine(alice.owner(), block_time + 1);
        const auto p = payment(first, alice, bob.owner(), 1000);
        const auto q = payment(second, alice, bob.owner(), 2000);
        retained = node.submit(p);
        disconnected = node.submit(q);
        const auto fork = node.chain().tip();
        const auto confirmed = candidate(node.chain(), fork, alice.owner(), 0, {q}, 2000);
        node.accept_block(confirmed, block_time + 100);
        wall = 4007;
        const auto age_before = read_file(path / "mempool.age", 8192);
        const auto alternate = candidate(node.chain(), fork, bob.owner(), 1);
        require(!node.accept_block(alternate, block_time + 100).tip_changed &&
                read_file(path / "mempool.age", 8192) == age_before,
                "losing side branch does not change admission ages");
        const auto winner = candidate(node.chain(), block_id(alternate.header), bob.owner(), 0);
        require(node.accept_block(winner, block_time + 100).tip_changed, "winning fork disconnects a payment");
        require_pending(node.pending(), {retained, disconnected}, "existing admission precedes disconnected payment");
        require(node.pending_admitted_at(0) == 4000 && node.pending_admitted_at(1) == 4007,
                "a winning reorganization preserves the retained age and timestamps new admissions");
        wall = 4010;
        require(node.expire_pending() == 1, "winning reorganization preserves existing pending age");
        require_pending(node.pending(), {disconnected}, "disconnected payment starts a fresh admission");
    }
    wall = 4017;
    Node reopened(path, params, ChainstateMode::normal, limits, clock);
    require(reopened.pending().empty(), "new admission of disconnected payment expires across restart");
}

void expiry_publication_boundaries(const std::filesystem::path& base, const KeyPair& alice, const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto block_time = params.genesis_timestamp + 100'000;
    const MempoolLimits limits{2, MAX_MEMPOOL_BYTES, 10};
    for (unsigned scenario : {0U, 1U, 2U}) {
        const auto skipped_syncs = std::min(scenario, 1U);
        const auto path = base / std::to_string(scenario);
        std::uint64_t wall = 5000;
        const auto clock = [&] { return wall; };
        Hash first{}, second{};
        Bytes before;
        {
            Node node(path, params, ChainstateMode::normal, limits, clock);
            const auto a = node.mine(alice.owner(), block_time);
            const auto b = node.mine(alice.owner(), block_time + 1);
            first = node.submit(payment(a, alice, bob.owner(), 1000));
            wall = 5005;
            second = node.submit(payment(b, alice, bob.owner(), 2000));
            before = read_file(path / "mempool.dat", MAX_MEMPOOL_BYTES);
            wall = 5010;
            {
                allocation_fault::Scope fault(0);
                bool failed = false;
                try { (void)node.expire_pending(); }
                catch (const std::bad_alloc&) { failed = true; }
                if (!failed) std::abort();
            }
            require_pending(node.pending(), {first, second}, "allocation failure leaves live pending state intact");
            require(read_file(path / "mempool.dat", MAX_MEMPOOL_BYTES) == before,
                    "allocation failure leaves published pending bytes intact");
            directory_fault::skip = skipped_syncs;
            directory_fault::enabled = true;
            directory_fault::fired = false;
            struct Disable { ~Disable() { directory_fault::enabled = false; } } disable;
            rejects("expiry directory synchronization failure", [&] { (void)node.expire_pending(); });
            directory_fault::enabled = false;
            require(directory_fault::fired, "expiry publication reaches injected boundary");
            require_pending(node.pending(), {first, second}, "failed expiry does not publish live removal");
            const auto after = read_file(path / "mempool.dat", MAX_MEMPOOL_BYTES);
            require((after == before) == (skipped_syncs == 0),
                    "first sync failure preserves prior pool, second follows complete replacement");
            if (scenario == 2) {
                const auto ages = read_file(path / "mempool.age", 8192);
                directory_fault::enabled = true;
                directory_fault::skip = 0;
                directory_fault::fired = false;
                rejects("retry must stabilize the prior directory", [&] { (void)node.expire_pending(); },
                        "sync pending directory");
                directory_fault::enabled = false;
                require(directory_fault::fired && read_file(path / "mempool.age", 8192) == ages,
                        "failed stabilization cannot replace the prior age snapshots");
                require_pending(node.pending(), {first, second}, "uncertain publication does not alter live membership");
                require(node.expire_pending() == 1, "successful retry stabilizes the same already renamed pool");
                require_pending(node.pending(), {second}, "successful retry releases the expired reservation");
            }
        }
        // At the first boundary the old file still needs its old ages. At the
        // second, the new file needs the unchanged age of the surviving payment.
        wall = skipped_syncs == 0 ? 5009 : 5010;
        {
            Node node(path, params, ChainstateMode::normal, limits, clock);
            if (skipped_syncs == 0) {
                require_pending(node.pending(), {first, second}, "interrupted sidecar publication recovers old pool");
                wall = 5010;
                require(node.expire_pending() == 1, "old-file snapshot retains the first admission age");
            }
            require_pending(node.pending(), {second}, "surviving payment recovers with original age");
        }
        wall = 5015;
        Node reopened(path, params, ChainstateMode::normal, limits, clock);
        require(reopened.pending().empty(), "surviving age remains correct after either publication boundary");
    }
}
}

int main() {
    try {
        require_crypto();
        TemporaryDirectory temporary;
        const auto alice = KeyPair::generate();
        const auto bob = KeyPair::generate();
        confirmation_allocation_boundary(temporary.path / "confirm-in-process", alice, bob, false);
        confirmation_allocation_boundary(temporary.path / "confirm-restart", alice, bob, true);
        precommit_allocation_sweep(temporary.path / "precommit-sweep", alice, bob);
        rejected_commit(temporary.path / "rejected-commit", alice, bob);
        reorg_allocation_boundary(temporary.path / "reorg-in-process", alice, bob, false);
        reorg_allocation_boundary(temporary.path / "reorg-restart", alice, bob, true);
        mempool_file_errors(temporary.path / "file-errors", alice, bob);
        disconnected_witness_residency(temporary.path / "witness-residency", alice, bob);
        restart_witness_residency(temporary.path / "restart-witnesses", alice, bob);
        expiry_lifecycle(temporary.path / "expiry-lifecycle", alice, bob);
        expiry_legacy_and_clock(temporary.path / "expiry-legacy", alice, bob);
        expiry_reorganization(temporary.path / "expiry-reorg", alice, bob);
        expiry_publication_boundaries(temporary.path / "expiry-publication", alice, bob);
        std::cout << "mempool: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
