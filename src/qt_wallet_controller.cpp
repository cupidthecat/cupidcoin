// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "qt_wallet_controller.hpp"
#include "wallet_file.hpp"
#include <algorithm>
#include <utility>

namespace cupid::qt_wallet {
namespace {
std::filesystem::path explicit_file(const std::filesystem::path& path) {
    if (path.empty() || path.filename().empty() || path.filename() == "." || path.filename() == "..")
        throw Error("Choose an explicit file path");
    return std::filesystem::absolute(path).lexically_normal();
}

struct PublicVault {
    HdWalletState state;
    Hash anchor;
    Hash envelope;
    std::vector<HdWalletAddress> owners;
};

PublicVault read_public_vault(const std::filesystem::path& file, std::span<const Byte> passphrase,
                             std::uint32_t network) {
    const auto snapshot = TestHdWallet::snapshot(file, passphrase, network);
    PublicVault result{snapshot.state, snapshot.anchor, snapshot.envelope, {}};
    const auto count = result.state.receive_count + result.state.change_count;
    // Never materialize the entire owner set of a large vault. The user can
    // unlock a finite issued page for public inspection when needed.
    if (count <= MAX_WATCH_OWNERS) {
        result.owners.reserve(count);
        const auto append = [&](WalletPurpose purpose, std::uint32_t limit) {
            for (std::uint32_t start = 0; start < limit;) {
                const auto size = std::min(MAX_HD_EXPORT_PAGE, limit - start);
                auto page = TestHdWallet::export_owners(file, passphrase, purpose, start, size, network);
                result.owners.insert(result.owners.end(), page.begin(), page.end());
                start += size;
            }
        };
        append(WalletPurpose::receive, result.state.receive_count);
        append(WalletPurpose::change, result.state.change_count);
    }
    if (TestHdWallet::snapshot(file, passphrase, network) != snapshot)
        throw Error("Vault changed while opening; close other wallet tools and try again");
    if (!result.owners.empty()) {
        std::vector<Hash> hashes;
        for (const auto& entry : result.owners) hashes.push_back(entry.owner);
        (void)WatchOwners(hashes);
    }
    return result;
}
} // namespace

Controller::Controller(ConsensusParams params) : params_(std::move(params)) {
    if (!supported_test_network(network())) throw Error("Choose a supported test network");
}

void Controller::attach_node(const std::filesystem::path& directory) {
    if (has_node()) throw Error("Disconnect the current local node first");
    if (has_review() && !submission_uncertain())
        throw Error("Finish or discard the current payment review first");
    if (directory.empty() || !std::filesystem::is_directory(directory))
        throw Error("Choose an existing data directory for the selected network");
    auto path = std::filesystem::absolute(directory).lexically_normal();
    auto node = std::make_unique<Node>(path, params_);
    node_directory_ = std::move(path);
    node_ = std::move(node);
}

void Controller::attach_rpc(const std::filesystem::path& directory) {
    if (has_node()) throw Error("Disconnect the current local node first");
    if (has_review() && !submission_uncertain())
        throw Error("Finish or discard the current payment review first");
    if (directory.empty() || !std::filesystem::is_directory(directory))
        throw Error("Choose an existing data directory for the selected network");
    auto path = std::filesystem::absolute(directory).lexically_normal();
    auto client = std::make_unique<LocalRpcClient>(path, params_);
    (void)client->info();
    node_directory_ = std::move(path);
    rpc_ = std::move(client);
}

void Controller::require_resolved() const {
    if (submission_uncertain())
        throw Error("Submission outcome is unresolved; check its ID or explicitly abandon the review first");
}

void Controller::detach_node() {
    if (!submission_uncertain()) discard();
    node_.reset();
    rpc_.reset();
    node_directory_.clear();
}

const Node& Controller::node() const {
    if (!node_) throw Error("Connect to the local data directory first");
    return *node_;
}

const std::filesystem::path& Controller::node_directory() const {
    if (!has_node()) throw Error("Connect to the local node first");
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

void Controller::require_public_view() const {
    require_subject();
    if (!has_public_view())
        throw Error("Large vault: select an issued owner page before inspecting balances or history");
}

void Controller::verify_vault(std::span<const Byte> passphrase) const {
    require_vault();
    if (TestHdWallet::snapshot(vault_, passphrase, network()) != HdWalletSnapshot{state_, vault_anchor_, vault_envelope_})
        throw Error("Vault changed; close and reopen it");
}

void Controller::refresh_vault(HdWalletState expected, std::span<const Byte> passphrase) {
    auto snapshot = read_public_vault(vault_, passphrase, network());
    if (snapshot.state != expected || snapshot.anchor != vault_anchor_)
        throw Error("Vault changed during operation; preserve it and reopen");
    if (!snapshot.owners.empty()) {
        for (const auto& prior : owners_) {
            const auto offset = prior.purpose == WalletPurpose::receive ? prior.index :
                expected.receive_count + prior.index;
            if (snapshot.owners.at(offset) != prior)
                throw Error("Vault owner changed during operation; preserve it and reopen");
        }
    }
    state_ = snapshot.state;
    vault_envelope_ = snapshot.envelope;
    owners_ = std::move(snapshot.owners);
    view_page_.reset();
}

void Controller::create_vault(const std::filesystem::path& file, std::span<const Byte> passphrase) {
    if (has_subject()) throw Error("Close the current vault or watch-only set first");
    const auto path = explicit_file(file);
    TestHdWallet::create(path, passphrase, network());
    open_vault(path, passphrase);
}

void Controller::open_vault(const std::filesystem::path& file, std::span<const Byte> passphrase) {
    if (has_subject()) throw Error("Close the current vault or watch-only set first");
    const auto path = explicit_file(file);
    auto snapshot = read_public_vault(path, passphrase, network());
    auto submission = read_submission(path, snapshot.anchor, snapshot.state, passphrase);
    vault_ = path;
    state_ = snapshot.state;
    vault_anchor_ = snapshot.anchor;
    vault_envelope_ = snapshot.envelope;
    owners_ = std::move(snapshot.owners);
    draft_ = std::move(submission);
}

void Controller::close_vault() {
    draft_.reset();
    vault_.clear();
    state_ = {};
    vault_anchor_ = {};
    vault_envelope_ = {};
    owners_.clear();
    view_page_.reset();
}

HdWalletAddress Controller::receive(std::span<const Byte> passphrase) {
    return issue(WalletPurpose::receive, passphrase);
}

HdWalletAddress Controller::reserve_change(std::span<const Byte> passphrase) {
    return issue(WalletPurpose::change, passphrase);
}

HdWalletAddress Controller::issue(WalletPurpose purpose, std::span<const Byte> passphrase) {
    require_vault();
    if (state_.issuance_suspended) throw Error("Resume issuance before creating addresses");
    if (has_review()) throw Error("Finish or discard the current payment review first");
    verify_vault(passphrase);
    auto expected_state = state_;
    auto& next = purpose == WalletPurpose::receive ? expected_state.receive_count : expected_state.change_count;
    if (next >= MAX_HD_WALLET_COUNT) throw Error("Vault address issuance exhausted");
    const auto issued = next++;
    // Preserve the previous public snapshot if authentication fails. Once
    // issuance is attempted, any failure requires a fresh vault open.
    try {
        const auto entry = TestHdWallet::issue(vault_, passphrase, purpose, network(), vault_envelope_);
        refresh_vault(expected_state, passphrase);
        if (entry.purpose != purpose || entry.index != issued ||
            TestHdWallet::export_owners(vault_, passphrase, purpose, issued, 1, network()).front() != entry)
            throw Error("Vault changed during address issuance; preserve the vault and reopen it");
        verify_vault(passphrase);
        return entry;
    } catch (...) {
        close_vault();
        throw;
    }
}

void Controller::rotate_passphrase(std::span<const Byte> old_passphrase, std::span<const Byte> new_passphrase) {
    if (has_review() && !submission_uncertain()) throw Error("Finish or discard the current payment review first");
    verify_vault(old_passphrase);
    try {
        TestHdWallet::rotate_passphrase(vault_, old_passphrase, new_passphrase, network(), vault_envelope_);
        refresh_vault(state_, new_passphrase);
    } catch (...) {
        close_vault();
        throw;
    }
}

void Controller::backup(const std::filesystem::path& destination, std::span<const Byte> passphrase,
                        std::span<const Byte> destination_passphrase) const {
    require_vault();
    TestHdWallet::backup(vault_, passphrase, explicit_file(destination), destination_passphrase,
                         network(), vault_envelope_);
}

void Controller::restore(const std::filesystem::path& source, std::span<const Byte> passphrase,
                         const std::filesystem::path& destination,
                         std::span<const Byte> destination_passphrase) {
    if (has_subject()) throw Error("Close the current vault or watch-only set before restoring a backup");
    const auto path = explicit_file(destination);
    TestHdWallet::restore(explicit_file(source), passphrase, path, destination_passphrase, network());
    open_vault(path, destination_passphrase);
}

WatchOwners Controller::watch_owners() const {
    require_public_view();
    if (watch_only_) return *watch_only_;
    if (view_page_) return *view_page_;
    std::vector<Hash> hashes;
    hashes.reserve(owners_.size());
    for (const auto& owner : owners_) hashes.push_back(owner.owner);
    return WatchOwners(hashes);
}

void Controller::select_issued_page(WalletPurpose purpose, std::uint32_t start, std::uint32_t count,
                                    std::span<const Byte> passphrase) {
    verify_vault(passphrase);
    if (has_review()) throw Error("Finish or discard the current payment review first");
    const auto limit = purpose == WalletPurpose::receive ? state_.receive_count : state_.change_count;
    if (count == 0 || count > MAX_HD_EXPORT_PAGE || start >= limit || count > limit - start)
        throw Error("Invalid issued owner page range");
    const auto page = TestHdWallet::export_owners(vault_, passphrase, purpose, start, count, network());
    std::vector<Hash> hashes;
    hashes.reserve(page.size());
    for (const auto& entry : page) hashes.push_back(entry.owner);
    verify_vault(passphrase);
    view_page_ = WatchOwners(hashes);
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
    verify_vault(passphrase);
    auto result = TestHdWallet::recovery_owners(vault_, passphrase, purpose, start, count, network());
    verify_vault(passphrase);
    return result;
}

HdRecoveryScan Controller::scan_recovery(HdWalletState bounds, std::span<const Byte> passphrase,
        const std::function<void(const HdRecoveryPage&)>& visit) const {
    verify_vault(passphrase);
    if (has_review() && !submission_uncertain()) throw Error("Finish or discard the current payment review first");
    const auto selected = info();
    const auto result = rpc_ ? TestHdWallet::scan_recovery_rpc(vault_, passphrase, *rpc_, bounds, visit,
                                                             selected.tip, network())
        : TestHdWallet::scan_recovery(vault_, passphrase, node(), bounds, visit, selected.tip, network());
    verify_vault(passphrase);
    if (result.issued_at_start != state_) throw Error("Vault changed during recovery scan");
    return result;
}

void Controller::advance_recovery(HdWalletState counts, std::span<const Byte> passphrase) {
    persist_recovery(counts, passphrase, false);
}

void Controller::resume_issuance(HdWalletState counts, std::span<const Byte> passphrase) {
    persist_recovery(counts, passphrase, true);
}

void Controller::persist_recovery(HdWalletState counts, std::span<const Byte> passphrase, bool resume) {
    require_vault();
    if (has_review() && (resume || !submission_uncertain()))
        throw Error("Finish or discard the current payment review first");
    if (resume && !state_.issuance_suspended) throw Error("Vault issuance is already active");
    const auto minimum = minimum_recovery_counts();
    if (counts.receive_count < minimum.receive_count || counts.change_count < minimum.change_count ||
        counts.receive_count > MAX_HD_WALLET_COUNT ||
        counts.change_count > MAX_HD_WALLET_COUNT)
        throw Error("Recovery counts must include recorded issuance bounds and must not exceed the per-purpose vault limit");
    verify_vault(passphrase);
    try {
        counts.issuance_suspended = state_.issuance_suspended && !resume;
        if (resume) TestHdWallet::resume_issuance(vault_, passphrase, counts, network(), vault_envelope_);
        else TestHdWallet::advance_recovery(vault_, passphrase, counts, network(), vault_envelope_);
        refresh_vault(counts, passphrase);
    } catch (...) {
        close_vault();
        throw;
    }
}

WatchBalance Controller::inspect_owners(const WatchOwners& owners) const {
    return rpc_ ? rpc_->watch_balance(owners) : node().watch_balance(owners);
}

WatchBalance Controller::balance() const {
    require_public_view();
    if (view_owner_count() == 0) {
        const auto selected = info();
        return {selected.tip, selected.tip_height, 0, 0};
    }
    return inspect_owners(watch_owners());
}

HistoryPage Controller::history(std::uint64_t first, std::uint64_t count,
                                std::optional<Hash> expected_tip) const {
    require_public_view();
    if (first == 0 || count == 0 || count > MAX_HISTORY_BLOCKS)
        throw Error("Invalid history page range");
    if (view_owner_count() == 0) {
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
    require_public_view();
    if (view_owner_count() == 0) {
        const auto selected = info();
        return {selected.tip, selected.tip_height, {}};
    }
    const auto owners = watch_owners();
    return rpc_ ? rpc_->watch_pending(owners) : node().pending_history(owners);
}

WatchUtxoPage Controller::utxos(std::uint64_t count, std::optional<WatchUtxoCursor> cursor) const {
    require_public_view();
    if (count == 0 || count > MAX_WATCH_UTXOS) throw Error("Invalid UTXO page limit");
    if (view_owner_count() == 0) {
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

ConfirmationFeeEstimate Controller::estimate_fee(std::uint64_t target) const {
    const auto selected = info();
    return rpc_ ? rpc_->fee_estimate(target, selected.tip) : node().estimate_confirmation_fee(target, selected.tip);
}

PaymentReview Controller::prepare_offline(const PaymentRequest& request, const Hash& expected_txid,
        std::uint32_t change_index, const Hash& recipient, Amount amount, Amount fee,
        std::span<const Byte> passphrase) {
    require_vault();
    if (state_.issuance_suspended) throw Error("Resume issuance before signing payments");
    if (has_node()) throw Error("Disconnect the node before offline signing");
    if (has_review()) throw Error("Finish or discard the current payment review first");
    if (change_index >= state_.change_count) throw Error("Change index was not issued by this vault");
    const auto checked = inspect_payment_request(request, network());
    if (request.mode != PaymentRequestMode::multi_owner || checked.txid != expected_txid ||
        checked.intent.recipient != recipient || checked.intent.amount != amount || checked.intent.fee != fee)
        throw Error("Offline request does not match the independently reviewed payment intent");
    verify_vault(passphrase);
    const auto change = TestHdWallet::export_owners(vault_, passphrase,
        WalletPurpose::change, change_index, 1, network()).front();
    auto tx = TestHdWallet::sign_payment(vault_, passphrase, request, change_index,
        expected_txid, recipient, amount, fee, {}, network());
    verify_vault(passphrase);
    if (tx.outputs.size() == 2 && tx.outputs[1].owner != change.owner)
        throw Error("Signed change differs from the reviewed vault address");
    const PaymentReview review{transaction_id(tx), {}, recipient, amount, fee, change,
        checked.change, tx.inputs.size(), encode_transaction(tx).size(), true};
    draft_ = Draft{review, std::move(tx)};
    return review;
}

PaymentReview Controller::prepare(const Hash& recipient, Amount amount, Amount fee,
                                  std::span<const Byte> passphrase) {
    return *prepare_payment(recipient, amount, fee, passphrase, false, {});
}

std::optional<PaymentReview> Controller::prepare_at_rate(const Hash& recipient, Amount amount,
        Amount rate_per_kb, std::span<const Byte> passphrase,
        const std::function<bool(const PaymentReview&)>& approve) {
    if (!approve) throw Error("Rate preparation requires explicit approval of the exact fee");
    return prepare_payment(recipient, amount, rate_per_kb, passphrase, true, approve);
}

std::optional<PaymentReview> Controller::prepare_economical(const Hash& recipient, Amount amount,
        EconomicalPaymentPolicy policy, std::span<const Byte> passphrase,
        const std::function<bool(const PaymentReview&)>& approve) {
    if (!approve) throw Error("Economical payment requires explicit approval of the exact fee");
    return prepare_payment(recipient, amount, policy.rate_per_kb, passphrase, true, approve, &policy);
}

std::optional<PaymentReview> Controller::prepare_replacement(const Hash& original_id, std::uint32_t change_index,
        const Hash& recipient, Amount amount, Amount fee, std::span<const Byte> passphrase,
        const std::function<bool(const PaymentReview&)>& approve) {
    if (!can_prepare_replacement() || change_index >= state_.change_count)
        throw Error("Open an issuing vault and connected node and supply an existing change index");
    if (!approve) throw Error("Fee replacement requires approval of the exact fee");
    verify_vault(passphrase);
    const auto reviewed_vault = vault_;
    const HdWalletSnapshot reviewed_snapshot{state_, vault_anchor_, vault_envelope_};
    const auto reviewed_node = node_directory_;
    const bool reviewed_rpc = uses_rpc();
    const auto observe = [&] {
        return rpc_ ? rpc_->transaction_status(original_id) : node().transaction_status(original_id);
    };
    const auto selected = observe();
    if (selected.status != TransactionStatus::pending) throw Error("Original payment is no longer pending");
    const auto change = TestHdWallet::export_owners(vault_, passphrase, WalletPurpose::change,
        change_index, 1, network()).front();
    auto request = rpc_ ? rpc_->pending_payment_request(original_id) : node().pending_payment_request(original_id);
    const auto& outputs = request.transaction.outputs;
    if (outputs.size() != 2 || outputs[0].owner != recipient || outputs[0].amount != amount ||
        outputs[1].owner != change.owner)
        throw Error("Pending payment differs from the supplied recipient, amount or vault change index");
    const auto bump = prepare_fee_bump(request, original_id, fee, network());
    const auto checked = inspect_payment_request(request, network());
    PaymentReview review{checked.txid, selected.tip, recipient, amount, fee,
        change, checked.change, request.transaction.inputs.size(), bump.framed_bytes - 4};
    review.replaced = bump.original;
    if (!approve(review)) return std::nullopt;

    if (!can_prepare_replacement() || vault_ != reviewed_vault || node_directory_ != reviewed_node ||
        uses_rpc() != reviewed_rpc || HdWalletSnapshot{state_, vault_anchor_, vault_envelope_} != reviewed_snapshot)
        throw Error("Vault or node changed during fee replacement review");
    verify_vault(passphrase);
    const auto after = observe();
    if (after.tip != selected.tip || after.status != TransactionStatus::pending)
        throw Error("Pending payment or selected tip changed during review");
    auto tx = TestHdWallet::sign_payment(vault_, passphrase, request, change.index, review.txid,
                                        recipient, amount, fee, {}, network());
    verify_vault(passphrase);
    if (encode_transaction(tx).size() != review.bytes)
        throw Error("Signed size differs from the approved fee replacement");
    draft_ = Draft{review, std::move(tx)};
    return review;
}

std::optional<PaymentReview> Controller::prepare_payment(const Hash& recipient, Amount amount, Amount fee_or_rate,
        std::span<const Byte> passphrase, bool rate_based,
        const std::function<bool(const PaymentReview&)>& approve, const EconomicalPaymentPolicy* policy) {
    require_vault();
    if (state_.issuance_suspended) throw Error("Resume issuance before signing payments");
    const auto selected = info();
    if (has_review()) throw Error("Finish or discard the current payment review first");
    const auto minimum_fee = rate_based ? quote_fee(1, 1, fee_or_rate).fee : fee_or_rate;
    if (amount == 0 || amount > MAX_MONEY || minimum_fee > MAX_MONEY - amount || is_zero(recipient))
        throw Error("Invalid payment amount, fee or recipient");
    if (policy && (amount < wallet_fee_costs(*policy).dust_threshold || minimum_fee > policy->max_fee))
        throw Error("Payment amount is dust or exceeds the economical fee policy");
    if (owner_count() == 0) throw Error("Issue a receiving address before spending");
    if (rpc_ && owner_count() >= MAX_LOCAL_RPC_PAYMENT_OWNERS)
        throw Error("RPC payment preparation requires at most 1024 owners including fresh change; use Direct mode");
    if (state_.change_count == MAX_HD_WALLET_COUNT) throw Error("Vault change issuance exhausted");
    verify_vault(passphrase);
    const auto prior = state_;
    auto expected = prior;
    ++expected.change_count;
    HdWalletPreparedPayment prepared;
    try {
        if (rpc_) {
            prepared.change = reserve_change(passphrase);
            // reserve_change clears any inspected page. RPC preparation must
            // include every issued owner, not merely the displayed page.
            if (!rate_based && owner_count() <= MAX_WATCH_OWNERS) {
                prepared.request = rpc_->prepare_payment(watch_owners(), prepared.change.owner, recipient, amount, fee_or_rate);
            } else {
                static_assert(MAX_LOCAL_RPC_PAYMENT_OWNERS <= MAX_HD_MANIFEST_OWNERS);
                const auto manifest = TestHdWallet::export_issued_manifest(vault_, passphrase,
                    expected, vault_anchor_, network());
                std::vector<Hash> commitments;
                commitments.reserve(manifest.size());
                for (const auto& entry : manifest) commitments.push_back(entry.owner);
                prepared.request = policy ? rpc_->prepare_payment_batches_economical(commitments, selected.tip,
                    prepared.change.owner, recipient, amount, *policy) :
                    rate_based ? rpc_->prepare_payment_batches_at_rate(commitments, selected.tip,
                    prepared.change.owner, recipient, amount, fee_or_rate) : rpc_->prepare_payment_batches(
                    commitments, selected.tip, prepared.change.owner, recipient, amount, fee_or_rate);
                // Retain only the locators needed by the independently checked signer.
                const auto inspected = inspect_payment_request(prepared.request, network());
                for (const auto& entry : manifest) {
                    if (std::any_of(inspected.prevouts.begin(), inspected.prevouts.end(),
                            [&](const TxOutput& output) { return output.owner == entry.owner; }))
                        prepared.input_owners.push_back(entry);
                }
            }
        } else {
            prepared = policy ? TestHdWallet::prepare_payment_economical(vault_, passphrase, node(),
                recipient, amount, *policy, network(), vault_envelope_) :
                rate_based ? TestHdWallet::prepare_payment_at_rate(vault_, passphrase, node(),
                recipient, amount, fee_or_rate, network(), vault_envelope_) : TestHdWallet::prepare_payment(vault_, passphrase,
                node(), recipient, amount, fee_or_rate, network(), vault_envelope_);
            refresh_vault(expected, passphrase);
        }
        if (prepared.change.purpose != WalletPurpose::change || prepared.change.index != prior.change_count ||
            state_ != expected ||
            TestHdWallet::export_owners(vault_, passphrase, WalletPurpose::change,
                prior.change_count, 1, network()).front() != prepared.change)
            throw Error("Vault changed during preparation; reopen it");
        verify_vault(passphrase);
        const auto checked = inspect_payment_request(prepared.request, network());
        if (info().tip != selected.tip)
            throw Error("Selected tip changed during preparation; prepare again");
        const auto quote = rate_based ? std::optional(quote_fee(prepared.request.transaction.inputs.size(),
            prepared.request.transaction.outputs.size(), fee_or_rate)) : std::nullopt;
        const auto economical = policy ? std::optional(inspect_economical_payment(prepared.request, *policy, network()))
                                       : std::nullopt;
        const auto fee = economical ? economical->terms.fee : quote ? quote->fee : fee_or_rate;
        const auto excess = economical ? economical->terms.excess_fee : Amount{0};
        const auto reviewed_policy = policy ? std::optional(*policy) : std::nullopt;
        if (checked.intent.recipient != recipient || checked.intent.amount != amount || checked.intent.fee != fee ||
            (prepared.request.transaction.outputs.size() == 2 &&
                prepared.request.transaction.outputs[1].owner != prepared.change.owner))
            throw Error("Prepared payment differs from the reviewed intent");
        const auto rate = rate_based ? std::optional<Amount>(fee_or_rate) : std::nullopt;
        std::vector<std::pair<OutPoint, TxOutput>> policy_inputs;
        if (policy) {
            policy_inputs.reserve(checked.prevouts.size());
            for (std::size_t i = 0; i < checked.prevouts.size(); ++i)
                policy_inputs.emplace_back(prepared.request.transaction.inputs[i].previous, checked.prevouts[i]);
        }
        if (quote) {
            const PaymentReview unsigned_review{checked.txid, selected.tip, recipient, amount, fee,
                prepared.change, checked.change, prepared.request.transaction.inputs.size(), quote->bytes - 4, false, rate,
                reviewed_policy, excess, policy_inputs};
            if (!approve(unsigned_review)) return std::nullopt;
            verify_vault(passphrase);
            if (has_review() || info().tip != selected.tip || state_ != expected)
                throw Error("Wallet or selected tip changed during review; prepare again");
        }
        auto tx = TestHdWallet::sign_payment(vault_, passphrase, prepared.request,
            prepared.change.index, checked.txid, recipient, amount, fee, prepared.input_owners, network());
        verify_vault(passphrase);
        if (tx.outputs.size() == 2 && tx.outputs[1].owner != prepared.change.owner)
            throw Error("Signed change differs from the reviewed vault address");
        const auto signed_bytes = encode_transaction(tx).size();
        if (quote && signed_bytes + 4 != quote->bytes) throw Error("Signed size differs from the approved rate quote");
        const PaymentReview review{transaction_id(tx), selected.tip, recipient, amount, fee,
            prepared.change, checked.change,
            tx.inputs.size(), signed_bytes, false, rate, reviewed_policy, excess, std::move(policy_inputs)};
        draft_ = Draft{review, std::move(tx)};
        return review;
    } catch (const std::exception& error) {
        // Publication precedes selection in the direct backend. Refresh the
        // authenticated counters even when selection fails; never reuse change.
        // If the current vault cannot be verified, force a fresh open.
        if (has_vault()) {
            try {
                const auto current = TestHdWallet::load(vault_, passphrase, network());
                if (current != prior && current != expected)
                    throw Error("Unexpected issuance counters");
                refresh_vault(current, passphrase);
            } catch (...) { close_vault(); }
        }
        throw Error(std::string("Payment preparation failed; a change index may have been reserved. ") + error.what());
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
    clear_submission();
}

void Controller::export_payment(const Hash& expected_txid, const std::filesystem::path& destination) {
    const auto& draft = checked_draft(expected_txid);
    write_file_new(explicit_file(destination), encode_transaction(draft.transaction));
    if (!submission_uncertain()) discard();
}

Hash Controller::submit(const Hash& expected_txid) {
    require_resolved();
    const auto& draft = checked_draft(expected_txid);
    if (draft.review.offline) throw Error("Offline review can only be exported");
    if (const auto original = observe_replaced_payment()) {
        if (original->tip != draft.review.tip || original->status != TransactionStatus::pending)
            throw Error("Pending payment or selected tip changed; discard and prepare again");
    } else if (info().tip != draft.review.tip) {
        throw Error("Selected tip changed; discard and prepare again");
    }
    // Serialize publication, admission and cleanup with other wallet tools.
    const wallet_file::Lock lock(vault_.parent_path());
    try {
        persist_submission(*draft_);
    } catch (const Error& error) {
        throw Error(std::string("Submission stopped before sending the payment. ") + error.what());
    }
    Hash id{};
    try {
        if (draft.review.replaced) {
            const auto original_id = draft.review.replaced->txid;
            id = rpc_ ? rpc_->replace_pending(original_id, draft.transaction, expected_txid, draft.review.fee)
                      : node_->replace_pending(original_id, draft.transaction, expected_txid, draft.review.fee);
        } else {
            id = rpc_ ? rpc_->submit(draft.transaction, expected_txid) : node_->submit(draft.transaction);
        }
        if (id != expected_txid) throw Error("Submission returned an unexpected transaction ID");
    } catch (const std::exception& error) {
        throw Error(std::string("Submission outcome is unresolved. Check the saved transaction before another payment. ") +
                     error.what());
    }
    try {
        clear_submission_locked();
    } catch (const std::exception& error) {
        throw Error("The node accepted " + hex(id) + ". Could not clear the saved record. " + error.what());
    }
    return id;
}

PaymentObservation Controller::check_submission(const Hash& expected_txid) {
    const auto& draft = checked_draft(expected_txid);
    if (!submission_uncertain()) throw Error("No unresolved submission");
    const auto observation = rpc_ ? rpc_->payment_status(draft.transaction) : node().payment_status(draft.transaction);
    if (observation.transaction.status != TransactionStatus::unknown &&
        state_ == minimum_recovery_counts()) clear_submission();
    return observation;
}

std::optional<TransactionObservation> Controller::observe_replaced_payment() const {
    if (!draft_ || !draft_->review.replaced) return std::nullopt;
    const auto id = draft_->review.replaced->txid;
    return rpc_ ? rpc_->transaction_status(id) : node().transaction_status(id);
}
} // namespace cupid::qt_wallet
