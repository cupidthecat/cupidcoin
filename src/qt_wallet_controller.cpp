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
    if (directory.empty() || !std::filesystem::is_directory(directory))
        throw Error("Choose an existing local regtest data directory");
    node_ = std::make_unique<Node>(std::filesystem::absolute(directory).lexically_normal());
}

void Controller::detach_node() noexcept {
    discard();
    node_.reset();
}

const Node& Controller::node() const {
    if (!node_) throw Error("Connect to the local regtest data directory first");
    return *node_;
}

const std::filesystem::path& Controller::node_directory() const { return node().directory(); }
const Chain& Controller::chain() const { return node().chain(); }

void Controller::require_vault() const {
    if (!has_vault()) throw Error("Open a deterministic wallet vault first");
}

void Controller::create_vault(const std::filesystem::path& file, std::span<const Byte> passphrase) {
    if (has_vault()) throw Error("Close the current vault first");
    const auto path = explicit_file(file);
    RegtestHdWallet::create(path, passphrase);
    open_vault(path, passphrase);
}

void Controller::open_vault(const std::filesystem::path& file, std::span<const Byte> passphrase) {
    if (has_vault()) throw Error("Close the current vault first");
    const auto path = explicit_file(file);
    auto snapshot = read_public_vault(path, passphrase);
    vault_ = path;
    state_ = snapshot.state;
    owners_ = std::move(snapshot.owners);
}

void Controller::close_vault() noexcept {
    discard();
    vault_.clear();
    state_ = {};
    owners_.clear();
}

HdWalletAddress Controller::receive(std::span<const Byte> passphrase) {
    require_vault();
    if (has_review()) throw Error("Finish or discard the current payment review first");
    if (owners_.size() >= MAX_WATCH_OWNERS)
        throw Error("The client has reached its 256 issued address limit");
    if (RegtestHdWallet::load(vault_, passphrase) != state_)
        throw Error("Vault issuance changed; close and reopen the vault");
    // Preserve the previous public snapshot if authentication fails. Once
    // issuance is attempted, any failure requires a fresh vault open.
    try {
        const auto entry = RegtestHdWallet::issue(vault_, passphrase, WalletPurpose::receive);
        auto expected = owners_;
        expected.insert(expected.begin() + state_.receive_count, entry);
        auto snapshot = read_public_vault(vault_, passphrase);
        auto expected_state = state_;
        ++expected_state.receive_count;
        if (entry.index != state_.receive_count || snapshot.state != expected_state ||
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
    if (has_vault()) throw Error("Close the current vault before restoring a backup");
    const auto path = explicit_file(destination);
    RegtestHdWallet::restore(explicit_file(source), passphrase, path, destination_passphrase);
    open_vault(path, destination_passphrase);
}

WatchOwners Controller::watch_owners() const {
    std::vector<Hash> hashes;
    hashes.reserve(owners_.size());
    for (const auto& owner : owners_) hashes.push_back(owner.owner);
    return WatchOwners(hashes);
}

WatchBalance Controller::balance() const {
    require_vault();
    const auto& selected = chain();
    if (owners_.empty()) return {selected.tip(), selected.tip_header().height, 0, 0};
    return node().watch_balance(watch_owners());
}

HistoryPage Controller::history(std::uint64_t first, std::uint64_t count) const {
    require_vault();
    const auto& selected = chain();
    if (owners_.empty()) return {selected.tip(), selected.tip_header().height, first, std::nullopt, {}};
    return watch_history(node(), watch_owners(), first, count).history;
}

PendingHistory Controller::pending() const {
    require_vault();
    const auto& selected = chain();
    if (owners_.empty()) return {selected.tip(), selected.tip_header().height, {}};
    return node().pending_history(watch_owners());
}

WatchUtxoPage Controller::utxos(std::uint64_t count, std::optional<WatchUtxoCursor> cursor) const {
    require_vault();
    const auto& selected = chain();
    if (owners_.empty()) {
        if (cursor) throw Error("No issued addresses for UTXO continuation");
        return {{}, selected.tip(), selected.tip_header().height, std::nullopt, {}};
    }
    return node().watch_utxos(watch_owners(), count, cursor);
}

FeeObservation Controller::observe_fees() const { return observe_fee_rate(node()); }

PaymentReview Controller::prepare(const Hash& recipient, Amount amount, Amount fee,
                                  std::span<const Byte> passphrase) {
    require_vault();
    const auto& local = node();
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
        auto tx = local.payment(keys, session.change.owner, recipient, amount, fee);
        const PaymentReview review{transaction_id(tx), local.chain().tip(), recipient, amount, fee,
            session.change, tx.outputs.size() == 2 ? tx.outputs[1].amount : 0,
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
    if (chain().tip() != draft_->review.tip) throw Error("Selected tip changed; discard and prepare again");
    return *draft_;
}

void Controller::export_payment(const Hash& expected_txid, const std::filesystem::path& destination) {
    const auto& draft = checked_draft(expected_txid);
    write_file_new(explicit_file(destination), encode_transaction(draft.transaction));
    discard();
}

Hash Controller::submit(const Hash& expected_txid) {
    (void)checked_draft(expected_txid);
    auto transaction = std::move(draft_->transaction);
    discard();
    // Discard even on an uncertain publication failure. Inspect local state
    // before attempting a new payment.
    return node_->submit(transaction);
}
} // namespace cupid::qt_wallet
