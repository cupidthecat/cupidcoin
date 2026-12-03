// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "qt_wallet_controller.hpp"
#include <algorithm>

namespace cupid::qt_wallet {
namespace {
std::filesystem::path explicit_file(const std::filesystem::path& path) {
    if (path.empty() || path.filename().empty() || path.filename() == "." || path.filename() == "..")
        throw Error("Choose an explicit file path");
    return std::filesystem::absolute(path).lexically_normal();
}

struct PublicVault {
    HdWalletState state;
    std::vector<HdWalletAddress> owners;
};

PublicVault read_public_vault(const std::filesystem::path& file, std::span<const Byte> passphrase) {
    PublicVault result{RegtestHdWallet::load(file, passphrase), {}};
    const auto count = result.state.receive_count + result.state.change_count;
    if (count > MAX_WATCH_OWNERS)
        throw Error("This client supports at most 256 issued receive and change addresses");
    result.owners.reserve(count);
    const auto append = [&](WalletPurpose purpose, std::uint32_t limit) {
        for (std::uint32_t start = 0; start < limit;) {
            const auto size = std::min(MAX_HD_EXPORT_PAGE, limit - start);
            auto page = RegtestHdWallet::export_owners(file, passphrase, purpose, start, size);
            result.owners.insert(result.owners.end(), page.begin(), page.end());
            start += size;
        }
    };
    append(WalletPurpose::receive, result.state.receive_count);
    append(WalletPurpose::change, result.state.change_count);
    if (RegtestHdWallet::load(file, passphrase) != result.state)
        throw Error("Vault changed while opening; close other wallet tools and try again");
    if (!result.owners.empty()) {
        std::vector<Hash> hashes;
        for (const auto& entry : result.owners) hashes.push_back(entry.owner);
        (void)WatchOwners(hashes);
    }
    return result;
}
} // namespace

void Controller::attach_node(const std::filesystem::path& directory) {
    if (has_node()) throw Error("Disconnect the current local node first");
    if (has_review()) throw Error("Finish or discard the current payment review first");
    if (directory.empty() || !std::filesystem::is_directory(directory))
        throw Error("Choose an existing local regtest data directory");
    auto path = std::filesystem::absolute(directory).lexically_normal();
    auto node = std::make_unique<Node>(path);
    node_directory_ = std::move(path);
    node_ = std::move(node);
}

void Controller::attach_rpc(const std::filesystem::path& directory) {
    if (has_node()) throw Error("Disconnect the current local node first");
    if (has_review()) throw Error("Finish or discard the current payment review first");
    if (directory.empty() || !std::filesystem::is_directory(directory))
        throw Error("Choose an existing local regtest data directory");
    auto path = std::filesystem::absolute(directory).lexically_normal();
    auto client = std::make_unique<LocalRpcClient>(path);
    (void)client->info();
    node_directory_ = std::move(path);
    rpc_ = std::move(client);
}

void Controller::require_resolved() const {
    if (submission_uncertain())
        throw Error("Submission outcome is unresolved; check its ID or explicitly abandon the review first");
}

void Controller::detach_node() {
    require_resolved();
    discard();
    node_.reset();
    rpc_.reset();
    node_directory_.clear();
}

const Node& Controller::node() const {
    if (!node_) throw Error("Connect to the local regtest data directory first");
    return *node_;
}

const std::filesystem::path& Controller::node_directory() const {
    if (!has_node()) throw Error("Connect to the local regtest node first");
    return node_directory_;
}

LocalRpcInfo Controller::info() const {
    if (rpc_) return rpc_->info();
    const auto& local = node();
    return {local.chain().tip(), local.chain().tip_header().height, local.pending().size()};
}

void Controller::require_vault() const {
    if (!has_vault()) throw Error("Open a deterministic wallet vault first");
}

void Controller::require_subject() const {
    if (!has_subject()) throw Error("Open a vault or an explicit watch-only address set first");
}

void Controller::create_vault(const std::filesystem::path& file, std::span<const Byte> passphrase) {
    if (has_subject()) throw Error("Close the current vault or watch-only set first");
    const auto path = explicit_file(file);
    RegtestHdWallet::create(path, passphrase);
    open_vault(path, passphrase);
}

void Controller::open_vault(const std::filesystem::path& file, std::span<const Byte> passphrase) {
    if (has_subject()) throw Error("Close the current vault or watch-only set first");
    const auto path = explicit_file(file);
    auto snapshot = read_public_vault(path, passphrase);
    vault_ = path;
    state_ = snapshot.state;
    owners_ = std::move(snapshot.owners);
}

void Controller::close_vault() {
    require_resolved();
    discard();
    vault_.clear();
    state_ = {};
    owners_.clear();
}

HdWalletAddress Controller::receive(std::span<const Byte> passphrase) {
    return issue(WalletPurpose::receive, passphrase);
}

HdWalletAddress Controller::reserve_change(std::span<const Byte> passphrase) {
    return issue(WalletPurpose::change, passphrase);
}

HdWalletAddress Controller::issue(WalletPurpose purpose, std::span<const Byte> passphrase) {
    require_vault();
    if (has_review()) throw Error("Finish or discard the current payment review first");
    if (owners_.size() >= MAX_WATCH_OWNERS)
        throw Error("The client has reached its 256 issued address limit");
    if (RegtestHdWallet::load(vault_, passphrase) != state_)
        throw Error("Vault issuance changed; close and reopen the vault");
    // Preserve the previous public snapshot if authentication fails. Once
    // issuance is attempted, any failure requires a fresh vault open.
    try {
        const auto entry = RegtestHdWallet::issue(vault_, passphrase, purpose);
        auto expected = owners_;
        if (purpose == WalletPurpose::receive) expected.insert(expected.begin() + state_.receive_count, entry);
        else expected.push_back(entry);
        auto snapshot = read_public_vault(vault_, passphrase);
        auto expected_state = state_;
        auto& next = purpose == WalletPurpose::receive ? expected_state.receive_count : expected_state.change_count;
        const auto issued = next++;
        if (entry.index != issued || snapshot.state != expected_state ||
            snapshot.owners != expected)
            throw Error("Vault changed during address issuance; preserve the vault and reopen it");
        owners_ = std::move(snapshot.owners);
        state_ = snapshot.state;
        return entry;
    } catch (...) {
        close_vault();
        throw;
    }
}

void Controller::backup(const std::filesystem::path& destination, std::span<const Byte> passphrase,
                        std::span<const Byte> destination_passphrase) const {
    require_vault();
    RegtestHdWallet::backup(vault_, passphrase, explicit_file(destination), destination_passphrase);
}

void Controller::restore(const std::filesystem::path& source, std::span<const Byte> passphrase,
                         const std::filesystem::path& destination,
                         std::span<const Byte> destination_passphrase) {
    if (has_subject()) throw Error("Close the current vault or watch-only set before restoring a backup");
    const auto path = explicit_file(destination);
    RegtestHdWallet::restore(explicit_file(source), passphrase, path, destination_passphrase);
    open_vault(path, destination_passphrase);
}

WatchOwners Controller::watch_owners() const {
    if (watch_only_) return *watch_only_;
    std::vector<Hash> hashes;
    hashes.reserve(owners_.size());
    for (const auto& owner : owners_) hashes.push_back(owner.owner);
    return WatchOwners(hashes);
}

void Controller::open_watch_only(const WatchOwners& owners) {
    if (has_subject()) throw Error("Close the current vault or watch-only set first");
    watch_only_ = owners;
}

std::vector<HdWalletAddress> Controller::recovery_owners(WalletPurpose purpose, std::uint32_t start,
        std::uint32_t count, std::span<const Byte> passphrase) const {
    require_vault();
    if (count == 0 || count > MAX_HD_EXPORT_PAGE || start > MAX_HD_WALLET_COUNT ||
        count > MAX_HD_WALLET_COUNT - start)
        throw Error("Invalid recovery preview range");
    if (RegtestHdWallet::load(vault_, passphrase) != state_)
        throw Error("Vault issuance changed; close and reopen the vault");
    return RegtestHdWallet::recovery_owners(vault_, passphrase, purpose, start, count);
}

void Controller::advance_recovery(HdWalletState counts, std::span<const Byte> passphrase) {
    require_vault();
    if (has_review()) throw Error("Finish or discard the current payment review first");
    if (counts.receive_count < state_.receive_count || counts.change_count < state_.change_count ||
        counts.receive_count > MAX_WATCH_OWNERS ||
        counts.change_count > MAX_WATCH_OWNERS - counts.receive_count)
        throw Error("Recovery counts must not decrease and must fit the 256-owner client limit");
    if (RegtestHdWallet::load(vault_, passphrase) != state_)
        throw Error("Vault issuance changed; close and reopen the vault");
    try {
        RegtestHdWallet::advance_recovery(vault_, passphrase, counts);
        auto snapshot = read_public_vault(vault_, passphrase);
        if (snapshot.state != counts)
            throw Error("Vault changed during recovery; reopen it");
        for (const auto& prior : owners_) {
            const auto index = prior.purpose == WalletPurpose::receive ? prior.index :
                snapshot.state.receive_count + prior.index;
            if (snapshot.owners.at(index) != prior)
                throw Error("Vault owner changed during recovery; reopen it");
        }
        state_ = snapshot.state;
        owners_ = std::move(snapshot.owners);
    } catch (...) {
        close_vault();
        throw;
    }
}

WatchBalance Controller::inspect_owners(const WatchOwners& owners) const {
    return rpc_ ? rpc_->watch_balance(owners) : node().watch_balance(owners);
}

WatchBalance Controller::balance() const {
    require_subject();
    if (owner_count() == 0) {
        const auto selected = info();
        return {selected.tip, selected.tip_height, 0, 0};
    }
    return inspect_owners(watch_owners());
}

HistoryPage Controller::history(std::uint64_t first, std::uint64_t count,
                                std::optional<Hash> expected_tip) const {
    require_subject();
    if (first == 0 || count == 0 || count > MAX_HISTORY_BLOCKS)
        throw Error("Invalid history page range");
    if (owner_count() == 0) {
        const auto selected = info();
        if (expected_tip && *expected_tip != selected.tip) throw Error("Selected tip changed; refresh");
        return {selected.tip, selected.tip_height, first, std::nullopt, {}};
    }
    const auto owners = watch_owners();
    if (rpc_) return rpc_->watch_history(owners, first, count, expected_tip).history;
    if (expected_tip) return watch_history(node(), WatchHistoryCursor{owners, *expected_tip, first}, count).history;
    return watch_history(node(), owners, first, count).history;
}

PendingHistory Controller::pending() const {
    require_subject();
    if (owner_count() == 0) {
        const auto selected = info();
        return {selected.tip, selected.tip_height, {}};
    }
    const auto owners = watch_owners();
    return rpc_ ? rpc_->watch_pending(owners) : node().pending_history(owners);
}

WatchUtxoPage Controller::utxos(std::uint64_t count, std::optional<WatchUtxoCursor> cursor) const {
    require_subject();
    if (count == 0 || count > MAX_WATCH_UTXOS) throw Error("Invalid UTXO page limit");
    if (owner_count() == 0) {
        if (cursor) throw Error("No issued addresses for UTXO continuation");
        const auto selected = info();
        return {{}, selected.tip, selected.tip_height, std::nullopt, {}};
    }
    const auto owners = watch_owners();
    return rpc_ ? rpc_->watch_utxos(owners, count, cursor) : node().watch_utxos(owners, count, cursor);
}

FeeObservation Controller::observe_fees() const {
    return rpc_ ? rpc_->fee_observe() : observe_fee_rate(node());
}

PaymentReview Controller::prepare_offline(const PaymentRequest& request, const Hash& expected_txid,
        std::uint32_t change_index, const Hash& recipient, Amount amount, Amount fee,
        std::span<const Byte> passphrase) {
    require_vault();
    if (has_node()) throw Error("Disconnect the node before offline signing");
    if (has_review()) throw Error("Finish or discard the current payment review first");
    if (change_index >= state_.change_count) throw Error("Change index was not issued by this vault");
    const auto checked = inspect_payment_request(request);
    if (request.mode != PaymentRequestMode::multi_owner || checked.txid != expected_txid ||
        checked.intent.recipient != recipient || checked.intent.amount != amount || checked.intent.fee != fee)
        throw Error("Offline request does not match the independently reviewed payment intent");
    const auto session = RegtestHdWallet::resume_spend(vault_, passphrase, change_index);
    if (session.keys.size() != owners_.size() ||
        session.change.purpose != WalletPurpose::change || session.change.index != change_index ||
        !std::equal(owners_.begin(), owners_.end(), session.keys.begin(),
                    [](const auto& prior, const auto& key) { return prior == key.address; }))
        throw Error("Vault changed; reopen it before signing");
    std::vector<KeyPair> keys;
    keys.reserve(session.keys.size());
    for (const auto& key : session.keys) keys.push_back(key.key);
    auto tx = sign_payment_request(request, keys, session.change.owner, expected_txid, recipient, amount, fee);
    const PaymentReview review{transaction_id(tx), {}, recipient, amount, fee, session.change,
        checked.change, tx.inputs.size(), encode_transaction(tx).size(), true};
    draft_ = Draft{review, std::move(tx)};
    return review;
}

PaymentReview Controller::prepare(const Hash& recipient, Amount amount, Amount fee,
                                  std::span<const Byte> passphrase) {
    require_vault();
    const auto selected = info();
    if (has_review()) throw Error("Finish or discard the current payment review first");
    if (amount == 0 || amount > MAX_MONEY || fee > MAX_MONEY - amount || is_zero(recipient))
        throw Error("Invalid payment amount, fee or recipient");
    if (owners_.empty()) throw Error("Issue a receiving address before spending");
    if (owners_.size() >= MAX_HD_SPEND_OWNERS)
        throw Error("Spending requires room for a fresh change address within the 256-owner limit");
    if (RegtestHdWallet::load(vault_, passphrase) != state_)
        throw Error("Vault issuance changed; close and reopen the vault");
    const auto session = [&] {
        try { return RegtestHdWallet::begin_spend(vault_, passphrase); }
        catch (...) { close_vault(); throw; }
    }();
    if (session.keys.size() != owners_.size() + 1 ||
        session.change.purpose != WalletPurpose::change || session.change.index != state_.change_count ||
        session.keys.back().address != session.change ||
        !std::equal(owners_.begin(), owners_.end(), session.keys.begin(),
                    [](const auto& prior, const auto& key) { return prior == key.address; })) {
        close_vault();
        throw Error("Vault changed during preparation; no payment signed. Reopen it; change may have been reserved");
    }
    try {
        owners_.push_back(session.change);
        ++state_.change_count;
    } catch (...) {
        close_vault();
        throw;
    }
    try {
        std::vector<KeyPair> keys;
        keys.reserve(session.keys.size());
        for (const auto& key : session.keys) keys.push_back(key.key);
        const auto owners = watch_owners();
        const auto request = rpc_ ? rpc_->prepare_payment(owners, session.change.owner, recipient, amount, fee) :
            node().prepare_payment(owners, session.change.owner, recipient, amount, fee);
        const auto checked = inspect_payment_request(request);
        if (info().tip != selected.tip)
            throw Error("Selected tip changed during preparation; prepare again");
        auto tx = sign_payment_request(request, keys, session.change.owner, checked.txid, recipient, amount, fee);
        const PaymentReview review{transaction_id(tx), selected.tip, recipient, amount, fee,
            session.change, checked.change,
            tx.inputs.size(), encode_transaction(tx).size()};
        draft_ = Draft{review, std::move(tx)};
        return review;
    } catch (const std::exception& error) {
        throw Error(std::string("Change address reserved; payment preparation failed: ") + error.what());
    }
}

const Controller::Draft& Controller::checked_draft(const Hash& expected_txid) const {
    if (!draft_ || draft_->review.txid != expected_txid || transaction_id(draft_->transaction) != expected_txid)
        throw Error("The payment does not match the current review");
    return *draft_;
}

void Controller::discard() {
    require_resolved();
    draft_.reset();
}

void Controller::forget_uncertain() {
    if (!submission_uncertain()) throw Error("No unresolved submission");
    draft_.reset();
}

void Controller::export_payment(const Hash& expected_txid, const std::filesystem::path& destination) {
    const auto& draft = checked_draft(expected_txid);
    write_file_new(explicit_file(destination), encode_transaction(draft.transaction));
    if (!draft.uncertain) discard();
}

Hash Controller::submit(const Hash& expected_txid) {
    require_resolved();
    const auto& draft = checked_draft(expected_txid);
    if (draft.review.offline) throw Error("Offline review can only be exported");
    if (info().tip != draft.review.tip) throw Error("Selected tip changed; discard and prepare again");
    // A failed exchange can happen after durable admission. Keep exact bytes,
    // block new payments, and never retry automatically.
    draft_->uncertain = true;
    try {
        const auto id = rpc_ ? rpc_->submit(draft.transaction, expected_txid) : node_->submit(draft.transaction);
        if (id != expected_txid) throw Error("Submission returned an unexpected transaction ID");
        draft_.reset();
        return id;
    } catch (const std::exception& error) {
        throw Error(std::string("Submission not acknowledged; check the exact transaction ID before another payment: ") +
                    error.what());
    }
}

SubmissionStatus Controller::check_submission(const Hash& expected_txid) {
    (void)checked_draft(expected_txid);
    if (!submission_uncertain()) throw Error("No unresolved submission");
    const auto activity = pending();
    if (std::any_of(activity.entries.begin(), activity.entries.end(), [&](const auto& entry) {
            return entry.txid == expected_txid;
        })) {
        draft_.reset();
        return SubmissionStatus::pending;
    }
    if (activity.tip_height != 0) {
        const auto first = activity.tip_height > MAX_HISTORY_BLOCKS ?
            activity.tip_height - MAX_HISTORY_BLOCKS + 1 : 1;
        const auto confirmed = history(first, MAX_HISTORY_BLOCKS, activity.tip);
        if (std::any_of(confirmed.entries.begin(), confirmed.entries.end(), [&](const auto& entry) {
                return entry.txid == expected_txid;
            })) {
            draft_.reset();
            return SubmissionStatus::confirmed;
        }
    }
    return SubmissionStatus::unknown;
}
} // namespace cupid::qt_wallet
