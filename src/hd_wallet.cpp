// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/hd_wallet.hpp"
#ifndef CUPID_OFFLINE_WALLET
#include "cupid/fee_estimate.hpp"
#ifdef __linux__
#include "cupid/local_rpc.hpp"
#endif
#include "cupid/node.hpp"
#include "cupid/wallet_history_index.hpp"
#endif
#include "hd_wallet_envelope.hpp"
#include "wallet_file.hpp"
#include "wallet_submission.hpp"
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <algorithm>
#include <limits>
#include <set>
#include <utility>

namespace cupid {
namespace {
using namespace hd_wallet_envelope;
constexpr std::size_t receive_offset = REGTEST_WALLET_ROOT_BYTES;
constexpr std::size_t change_offset = receive_offset + 4;
constexpr std::size_t suspension_offset = payload_bytes;

struct Payload {
    std::array<Byte, private_payload_bytes + 1> data{};
    const std::uint32_t network;
    const std::size_t size;
    ~Payload() { OPENSSL_cleanse(data.data(), data.size()); }
    explicit Payload(std::uint32_t selected) : network(selected), size(payload_size(selected)) {}
    Payload(const Payload&) = delete;
    Payload& operator=(const Payload&) = delete;
    auto bytes() const { return std::span<const Byte>(data).first(size); }
    auto root() const { return bytes().first<REGTEST_WALLET_ROOT_BYTES>(); }
};

std::uint32_t read_count(const Payload& payload, std::size_t offset) {
    std::uint32_t result = 0;
    for (unsigned int i = 0; i < 4; ++i)
        result |= static_cast<std::uint32_t>(payload.data[offset + i]) << (8 * i);
    return result;
}

void write_count(Payload& payload, std::size_t offset, std::uint32_t count) {
    for (unsigned int i = 0; i < 4; ++i)
        payload.data[offset + i] = static_cast<Byte>(count >> (8 * i));
}

void validate(HdWalletState state) {
    if (state.receive_count > MAX_HD_WALLET_COUNT || state.change_count > MAX_HD_WALLET_COUNT)
        throw Error("Deterministic wallet issuance count exceeds the supported limit");
}

HdWalletState state_of(const Payload& payload) {
    HdWalletState state{read_count(payload, receive_offset), read_count(payload, change_offset)};
    if (supports_wallet_issuance_suspension(payload.network)) {
        if (payload.data[suspension_offset] > 1) throw Error("Invalid wallet issuance suspension flag");
        state.issuance_suspended = payload.data[suspension_offset] == 1;
    }
    validate(state);
    return state;
}

void set_state(Payload& payload, HdWalletState state) {
    validate(state);
    if (payload.network == REGTEST_NETWORK && state.issuance_suspended)
        throw Error("Regtest vault does not encode issuance suspension");
    write_count(payload, receive_offset, state.receive_count);
    write_count(payload, change_offset, state.change_count);
    if (supports_wallet_issuance_suspension(payload.network))
        payload.data[suspension_offset] = state.issuance_suspended ? 1 : 0;
}

void require_active(HdWalletState state) {
    if (state.issuance_suspended)
        throw Error("Wallet issuance is suspended; establish independent issuance bounds and resume explicitly");
}

std::size_t offset_for(WalletPurpose purpose) {
    switch (purpose) {
    case WalletPurpose::receive: return receive_offset;
    case WalletPurpose::change: return change_offset;
    }
    throw Error("Invalid deterministic wallet address purpose");
}

std::filesystem::path directory(const std::filesystem::path& file) {
#if !defined(__linux__) && !defined(__APPLE__) && !defined(_WIN32)
    throw Error("Deterministic wallet operations require platform-specific private publication");
#endif
    auto name = file.filename().u8string();
#ifdef _WIN32
    for (auto& c : name)
        if (c >= u8'A' && c <= u8'Z') c = static_cast<char8_t>(c - u8'A' + u8'a');
#endif
    if (name.empty() || name == u8"." || name == u8".." ||
        name == u8".wallet.lock" || name.starts_with(u8".cupid-wallet-"))
        throw Error("Invalid deterministic wallet filename");
    return file.parent_path().empty() ? std::filesystem::path(".") : file.parent_path();
}

Bytes read_ciphertext(const std::filesystem::path& file, std::uint32_t network) {
    const auto expected = file_size(network);
    Bytes bytes(expected + 1);
    const auto size = wallet_file::read_private(file, bytes, expected);
    if (size != expected) throw Error("Invalid deterministic wallet file size");
    bytes.resize(size);
    return bytes;
}

// Caller holds the source directory lock.
Bytes unlock(const std::filesystem::path& file, std::span<const Byte> passphrase, Payload& payload,
             std::optional<Hash> expected_envelope = std::nullopt) {
    auto original = read_ciphertext(file, payload.network);
    hd_wallet_envelope::open(original, passphrase, payload.data, payload.network);
    (void)state_of(payload);
    if (expected_envelope && wallet_submission::envelope_digest(original) != *expected_envelope)
        throw Error("Vault changed; close and reopen it");
    return original;
}

Bytes seal_checked(const Payload& payload, std::span<const Byte> passphrase) {
    auto ciphertext = seal(payload.bytes(), passphrase, payload.network);
    Payload verified(payload.network);
    hd_wallet_envelope::open(ciphertext, passphrase, verified.data, payload.network);
    if (CRYPTO_memcmp(payload.data.data(), verified.data.data(), payload.size) != 0)
        throw Error("Deterministic wallet encryption did not reproduce its payload");
    return ciphertext;
}

void publish_new(const std::filesystem::path& file, std::span<const Byte> passphrase,
                 const Payload& payload) {
    auto ciphertext = seal_checked(payload, passphrase);
    wallet_file::Lock lock(directory(file));
    wallet_file::write_private(file, ciphertext);
    try {
        if (read_ciphertext(file, payload.network) != ciphertext)
            throw Error("Published bytes differ from verified ciphertext");
    } catch (const std::exception& error) {
        throw Error(std::string("Deterministic wallet was published but verification failed; preserve the file: ") +
                    error.what());
    }
}

void replace(const std::filesystem::path& file, std::span<const Byte> passphrase,
             const Payload& payload, std::span<const Byte> original) {
    wallet_file::replace_private(file, original, seal_checked(payload, passphrase));
}

KeyPair derive(const RegtestWalletRoot& root, WalletPurpose purpose, std::uint32_t index) {
    return KeyPair::derive_from_seed(root.derive(0, purpose, index));
}

// All callers hold the same directory lock used by submission publication.
std::optional<HdWalletSubmission> saved_submission(const std::filesystem::path& file, const Payload& payload) {
    const TestWalletRoot root(payload.root(), payload.network);
    return wallet_submission::read(file, root, state_of(payload), payload.network);
}

void require_no_submission(const std::filesystem::path& file, const Payload& payload) {
    if (saved_submission(file, payload))
        throw Error("Wallet has an unresolved submission; inspect and reconcile it before issuing or signing");
}

std::uint32_t count_for(HdWalletState state, WalletPurpose purpose) {
    return offset_for(purpose) == receive_offset ? state.receive_count : state.change_count;
}

std::vector<HdWalletAddress> derive_owner_page(const RegtestWalletRoot& root, WalletPurpose purpose,
                                             std::uint32_t start, std::uint32_t count) {
    std::vector<HdWalletAddress> result;
    result.reserve(count);
    for (std::uint32_t index = start; index < start + count; ++index)
        result.push_back({purpose, index, derive(root, purpose, index).owner()});
    return result;
}

/** Walk the two derivation ranges without retaining a wallet-sized key set. */
class OwnerPages {
public:
    OwnerPages(const RegtestWalletRoot& root, HdWalletState bounds) : root_(root), bounds_(bounds) {}
    std::vector<HdWalletAddress> next() {
        if (purpose_ == WalletPurpose::receive && offset_ == bounds_.receive_count) {
            purpose_ = WalletPurpose::change;
            offset_ = 0;
        }
        const auto count = std::min(MAX_HD_EXPORT_PAGE, count_for(bounds_, purpose_) - offset_);
        auto page = derive_owner_page(root_, purpose_, offset_, count);
        offset_ += count;
        return page;
    }
private:
    const RegtestWalletRoot& root_;
    HdWalletState bounds_;
    WalletPurpose purpose_ = WalletPurpose::receive;
    std::uint32_t offset_ = 0;
};

#ifndef CUPID_OFFLINE_WALLET
WatchOwners watch_owners(std::span<const HdWalletAddress> addresses) {
    std::vector<Hash> commitments;
    commitments.reserve(addresses.size());
    for (const auto& address : addresses) commitments.push_back(address.owner);
    return WatchOwners(commitments);
}
#endif

std::set<Hash> selected_owners(const PaymentInspection& checked) {
    std::set<Hash> result;
    for (const auto& output : checked.prevouts) result.insert(output.owner);
    return result;
}

std::vector<HdWalletAddress> locate_owners(const RegtestWalletRoot& root, HdWalletState state,
                                         std::set<Hash> needed) {
    OwnerPages pages(root, state);
    std::vector<HdWalletAddress> result;
    while (!needed.empty()) {
        const auto page = pages.next();
        if (page.empty()) throw Error("payment input owner is not an issued deterministic address");
        for (const auto& address : page)
            if (needed.erase(address.owner) != 0) result.push_back(address);
    }
    return result;
}

HdWalletSpendSession derive_spend_session(const Payload& payload, HdWalletState state,
                                          std::uint32_t change_index) {
    require_active(state);
    if (state.receive_count + state.change_count > MAX_HD_SPEND_OWNERS || change_index >= state.change_count)
        throw Error("Invalid deterministic spend session or unissued change index");
    const TestWalletRoot root(payload.root(), payload.network);
    std::vector<HdWalletSpendKey> keys;
    keys.reserve(state.receive_count + state.change_count);
    std::set<Hash> owners;
    const auto append = [&](WalletPurpose purpose, std::uint32_t count) {
        for (std::uint32_t index = 0; index < count; ++index) {
            auto key = derive(root, purpose, index);
            const auto owner = key.owner();
            if (!owners.insert(owner).second)
                throw Error("Deterministic wallet spend session has duplicate owner commitments");
            keys.push_back({{purpose, index, owner}, std::move(key)});
        }
    };
    append(WalletPurpose::receive, state.receive_count);
    append(WalletPurpose::change, state.change_count);
    const auto change = keys[state.receive_count + change_index].address;
    return {std::move(keys), change};
}

std::vector<HdWalletAddress> owners(const std::filesystem::path& file,
    std::span<const Byte> passphrase, WalletPurpose purpose, std::uint32_t start,
    std::uint32_t count, bool recovery, std::uint32_t network) {
    const auto offset = offset_for(purpose);
    if (count > MAX_HD_EXPORT_PAGE || start > MAX_HD_WALLET_COUNT ||
        count > MAX_HD_WALLET_COUNT - start)
        throw Error("Invalid deterministic wallet owner export range");
    Payload payload(network);
    {
        wallet_file::Lock lock(directory(file));
        (void)unlock(file, passphrase, payload);
    }
    const auto limit = recovery ? MAX_HD_WALLET_COUNT : read_count(payload, offset);
    if (start > limit || count > limit - start)
        throw Error("Owner export range exceeds issued addresses");
    const TestWalletRoot root(payload.root(), network);
    return derive_owner_page(root, purpose, start, count);
}
} // namespace

void TestHdWallet::create(const std::filesystem::path& file, std::span<const Byte> passphrase,
                          std::uint32_t network) {
    Payload payload(network);
    if (RAND_priv_bytes(payload.data.data(), static_cast<int>(REGTEST_WALLET_ROOT_BYTES)) != 1)
        throw Error("Cannot generate deterministic wallet root");
    publish_new(file, passphrase, payload);
}

void TestHdWallet::recover(const std::filesystem::path& file, std::span<const Byte> passphrase,
                           std::span<const Byte> root, HdWalletState state, std::uint32_t network) {
    if (root.size() != REGTEST_WALLET_ROOT_BYTES)
        throw Error("Deterministic wallet root must contain exactly 48 bytes");
    Payload payload(network);
    std::copy(root.begin(), root.end(), payload.data.begin());
    if (supports_wallet_issuance_suspension(network)) state.issuance_suspended = true;
    set_state(payload, state);
    publish_new(file, passphrase, payload);
}

HdWalletState TestHdWallet::load(const std::filesystem::path& file, std::span<const Byte> passphrase,
                                std::uint32_t network) {
    Payload payload(network);
    wallet_file::Lock lock(directory(file));
    (void)unlock(file, passphrase, payload);
    return state_of(payload);
}

HdWalletSnapshot TestHdWallet::snapshot(const std::filesystem::path& file,
        std::span<const Byte> passphrase, std::uint32_t network) {
    Payload payload(network);
    wallet_file::Lock lock(directory(file));
    const auto ciphertext = unlock(file, passphrase, payload);
    const TestWalletRoot root(payload.root(), network);
    return {state_of(payload), derive(root, WalletPurpose::receive, 0).owner(),
            wallet_submission::envelope_digest(ciphertext)};
}

HdWalletState TestHdWallet::rotate_passphrase(const std::filesystem::path& file,
        std::span<const Byte> old_passphrase, std::span<const Byte> new_passphrase, std::uint32_t network,
        std::optional<Hash> expected_envelope) {
    Payload payload(network);
    wallet_file::Lock lock(directory(file));
    const auto original = unlock(file, old_passphrase, payload, expected_envelope);
    (void)saved_submission(file, payload);
    replace(file, new_passphrase, payload, original);
    return state_of(payload);
}

std::optional<HdWalletSubmission> TestHdWallet::submission_recovery(const std::filesystem::path& file,
        std::span<const Byte> passphrase, std::uint32_t network) {
    Payload payload(network);
    wallet_file::Lock lock(directory(file));
    (void)unlock(file, passphrase, payload);
    return saved_submission(file, payload);
}

void TestHdWallet::abandon_submission(const std::filesystem::path& file, std::span<const Byte> passphrase,
        const Hash& expected_txid, std::uint32_t network) {
    Payload payload(network);
    wallet_file::Lock lock(directory(file));
    (void)unlock(file, passphrase, payload);
    const auto submission = saved_submission(file, payload);
    if (!submission || transaction_id(submission->transaction) != expected_txid)
        throw Error("No saved submission matching the exact transaction ID");
    if (submission->current != submission->minimum_counts())
        throw Error("Advance recovery counts to include saved issuance bounds before removing the record");
    wallet_file::remove_private(wallet_submission::path(file, submission->anchor), submission->record);
}

HdWalletAddress TestHdWallet::issue(const std::filesystem::path& file,
                                    std::span<const Byte> passphrase, WalletPurpose purpose,
                                    std::uint32_t network, std::optional<Hash> expected_envelope) {
    const auto offset = offset_for(purpose);
    Payload payload(network);
    wallet_file::Lock lock(directory(file));
    const auto original = unlock(file, passphrase, payload, expected_envelope);
    require_active(state_of(payload));
    require_no_submission(file, payload);
    const auto index = read_count(payload, offset);
    if (index == MAX_HD_WALLET_COUNT)
        throw Error("Deterministic wallet address issuance exhausted");
    const TestWalletRoot root(payload.root(), network);
    const HdWalletAddress address{purpose, index, derive(root, purpose, index).owner()};
    write_count(payload, offset, index + 1);
    replace(file, passphrase, payload, original);
    return address;
}

KeyPair TestHdWallet::key(const std::filesystem::path& file, std::span<const Byte> passphrase,
                         WalletPurpose purpose, std::uint32_t index, std::uint32_t network) {
    const auto offset = offset_for(purpose);
    Payload payload(network);
    {
        wallet_file::Lock lock(directory(file));
        (void)unlock(file, passphrase, payload);
    }
    if (index >= read_count(payload, offset)) throw Error("Deterministic wallet address was not issued");
    const TestWalletRoot root(payload.root(), network);
    return derive(root, purpose, index);
}

HdWalletSpendSession TestHdWallet::begin_spend(const std::filesystem::path& file,
                                               std::span<const Byte> passphrase, std::uint32_t network) {
    Payload payload(network);
    wallet_file::Lock lock(directory(file));
    const auto original = unlock(file, passphrase, payload);
    const auto state = state_of(payload);
    require_active(state);
    require_no_submission(file, payload);
    // Both authenticated counters have already been bounded by state_of.
    const auto issued = state.receive_count + state.change_count;
    if (issued >= MAX_HD_SPEND_OWNERS)
        throw Error("Deterministic wallet spend session exceeds the 256-owner limit including fresh change");

    auto session = derive_spend_session(payload, {state.receive_count, state.change_count + 1}, state.change_count);
    write_count(payload, change_offset, state.change_count + 1);
    replace(file, passphrase, payload, original);
    return session;
}

HdWalletSpendSession TestHdWallet::resume_spend(const std::filesystem::path& file,
                                                std::span<const Byte> passphrase, std::uint32_t change_index,
                                                std::uint32_t network) {
    Payload payload(network);
    wallet_file::Lock lock(directory(file));
    (void)unlock(file, passphrase, payload);
    require_no_submission(file, payload);
    return derive_spend_session(payload, state_of(payload), change_index);
}

#ifndef CUPID_OFFLINE_WALLET
namespace {
// Caller holds the wallet lock and owns the authenticated snapshot.
HdWalletPreparedPayment prepare_hd_payment_locked(const std::filesystem::path& file,
    std::span<const Byte> passphrase, Payload& payload, std::span<const Byte> original,
    const Node& node, const Hash& recipient, Amount amount, Amount fee_or_rate, bool rate_based,
    const EconomicalPaymentPolicy* policy = nullptr) {
    const auto network = payload.network;
    auto state = state_of(payload);
    require_active(state);
    require_no_submission(file, payload);
    if (state.change_count == MAX_HD_WALLET_COUNT)
        throw Error("deterministic wallet change issuance exhausted");
    const TestWalletRoot root(payload.root(), network);
    const HdWalletAddress change{WalletPurpose::change, state.change_count,
                                 derive(root, WalletPurpose::change, state.change_count).owner()};
    ++state.change_count;
    set_state(payload, state);
    replace(file, passphrase, payload, original);

    OwnerPages pages(root, state);
    const auto next = [&]() -> std::optional<WatchOwners> {
        const auto page = pages.next();
        if (page.empty()) return std::nullopt;
        return watch_owners(page);
    };
    auto request = policy
        ? node.prepare_payment_batches_economical(next, change.owner, recipient, amount, *policy)
        : rate_based
        ? node.prepare_payment_batches_at_rate(next, change.owner, recipient, amount, fee_or_rate)
        : node.prepare_payment_batches(next, change.owner, recipient, amount, fee_or_rate);
    auto locators = locate_owners(root, state, selected_owners(inspect_payment_request(request, network)));
    return {std::move(request), change, std::move(locators)};
}

HdWalletPreparedPayment prepare_hd_payment(const std::filesystem::path& file,
    std::span<const Byte> passphrase, const Node& node, const Hash& recipient, Amount amount,
    Amount fee_or_rate, bool rate_based, std::uint32_t network,
    std::optional<Hash> expected_envelope,
    const EconomicalPaymentPolicy* policy = nullptr) {
    if (node.chain().params().network != network)
        throw Error("deterministic wallet and node networks differ");
    Payload payload(network);
    wallet_file::Lock lock(directory(file));
    const auto original = unlock(file, passphrase, payload, expected_envelope);
    return prepare_hd_payment_locked(file, passphrase, payload, original, node, recipient, amount,
                                     fee_or_rate, rate_based, policy);
}
} // namespace

HdWalletPreparedPayment TestHdWallet::prepare_payment(const std::filesystem::path& file,
    std::span<const Byte> passphrase, const Node& node, const Hash& recipient, Amount amount, Amount fee,
    std::uint32_t network, std::optional<Hash> expected_envelope) {
    return prepare_hd_payment(file, passphrase, node, recipient, amount, fee, false, network, expected_envelope);
}

HdWalletPreparedPayment TestHdWallet::prepare_payment_at_rate(const std::filesystem::path& file,
    std::span<const Byte> passphrase, const Node& node, const Hash& recipient, Amount amount,
    Amount rate_per_kb, std::uint32_t network, std::optional<Hash> expected_envelope) {
    if (amount == 0 || amount > MAX_MONEY || is_zero(recipient) ||
        quote_fee(1, 1, rate_per_kb).fee > MAX_MONEY - amount)
        throw Error("invalid payment amount, recipient or fee rate");
    return prepare_hd_payment(file, passphrase, node, recipient, amount, rate_per_kb, true, network, expected_envelope);
}

HdWalletPreparedPayment TestHdWallet::prepare_payment_economical(const std::filesystem::path& file,
    std::span<const Byte> passphrase, const Node& node, const Hash& recipient, Amount amount,
    const EconomicalPaymentPolicy& policy, std::uint32_t network, std::optional<Hash> expected_envelope) {
    const auto costs = wallet_fee_costs(policy);
    if (amount == 0 || amount > MAX_MONEY || amount < costs.dust_threshold || is_zero(recipient) ||
        quote_fee(1, 1, policy.rate_per_kb).fee > std::min(policy.max_fee, MAX_MONEY - amount))
        throw Error("invalid economical payment amount, recipient or fee policy");
    return prepare_hd_payment(file, passphrase, node, recipient, amount, policy.rate_per_kb, true, network,
                              expected_envelope, &policy);
}
#endif

namespace {
PaymentInspection check_hd_payment(const PaymentRequest& request, const Hash& expected_txid,
    const Hash& recipient, Amount amount, Amount fee, std::uint32_t network) {
    auto checked = inspect_payment_request(request, network);
    if (request.mode != PaymentRequestMode::multi_owner || checked.txid != expected_txid ||
        checked.intent.recipient != recipient || checked.intent.amount != amount || checked.intent.fee != fee)
        throw Error("payment does not match reviewed deterministic payment");
    return checked;
}

Transaction sign_hd_payment_locked(const std::filesystem::path& file, const Payload& payload,
    const PaymentRequest& request, const PaymentInspection& checked, std::uint32_t change_index,
    const Hash& recipient, Amount amount, Amount fee, std::span<const HdWalletAddress> input_owners,
    std::optional<Hash> expected_change_owner = std::nullopt) {
    const auto network = payload.network;
    const auto state = state_of(payload);
    require_active(state);
    require_no_submission(file, payload);
    if (change_index >= state.change_count) throw Error("deterministic wallet change address was not issued");
    const TestWalletRoot root(payload.root(), network);
    auto change_key = derive(root, WalletPurpose::change, change_index);
    const auto change_owner = change_key.owner();
    if ((expected_change_owner && *expected_change_owner != change_owner) ||
        (request.transaction.outputs.size() == 2 && request.transaction.outputs[1].owner != change_owner))
        throw Error("payment change does not match the designated deterministic address");
    auto needed = selected_owners(checked);
    std::vector<HdWalletAddress> located;
    if (input_owners.empty()) {
        located = locate_owners(root, state, needed);
        input_owners = located;
    }
    if (input_owners.size() != needed.size())
        throw Error("deterministic input locators must cover the exact input owners");
    std::vector<KeyPair> keys;
    keys.reserve(needed.size() + 1);
    for (const auto& address : input_owners) {
        if (address.index >= count_for(state, address.purpose) || needed.erase(address.owner) != 1)
            throw Error("invalid or duplicate deterministic input locator");
        if (address.owner == change_owner) {
            if (address.purpose != WalletPurpose::change || address.index != change_index)
                throw Error("deterministic input locator does not match designated change");
            continue;
        }
        keys.push_back(KeyPair::from_seed(root.derive(0, address.purpose, address.index), address.owner));
    }
    if (!needed.empty()) throw Error("missing deterministic input locator");
    keys.push_back(std::move(change_key));
    return sign_payment_request(request, keys, change_owner, checked.txid, recipient, amount, fee, network);
}
} // namespace

Transaction TestHdWallet::sign_payment(const std::filesystem::path& file,
    std::span<const Byte> passphrase, const PaymentRequest& request, std::uint32_t change_index,
    const Hash& expected_txid, const Hash& recipient, Amount amount, Amount fee,
    std::span<const HdWalletAddress> input_owners, std::uint32_t network) {
    // Validate the public request before unlocking the vault.
    const auto checked = check_hd_payment(request, expected_txid, recipient, amount, fee, network);
    Payload payload(network);
    wallet_file::Lock lock(directory(file));
    (void)unlock(file, passphrase, payload);
    return sign_hd_payment_locked(file, payload, request, checked, change_index, recipient, amount,
                                  fee, input_owners);
}

#ifndef CUPID_OFFLINE_WALLET
namespace {
struct PublishedSubmission {
    std::filesystem::path path;
    Bytes bytes;
};

Hash submission_genesis(const Node& node, std::uint32_t network) {
    if (node.chain().params().network != network)
        throw Error("deterministic wallet and node networks differ");
    const auto params = test_network_params(test_network_name(network));
    const auto genesis = node.chain().genesis_id();
    if (!params || genesis != block_id(genesis_block(*params).header))
        throw Error("wallet submission requires the selected network's canonical genesis");
    return genesis;
}

PublishedSubmission publish_submission_locked(const std::filesystem::path& file, const Payload& payload,
        const Hash& genesis, const Hash& tip, const HdWalletAddress& change, Amount fee, const Transaction& tx,
        std::optional<ReplacedPayment> replaced = std::nullopt) {
    const TestWalletRoot root(payload.root(), payload.network);
    const auto anchor = derive(root, WalletPurpose::receive, 0).owner();
    PublishedSubmission record{wallet_submission::path(file, anchor),
        wallet_submission::encode(anchor, genesis, tip, change, fee, state_of(payload), tx, replaced)};
    try {
        wallet_file::write_private(record.path, record.bytes);
    } catch (const std::exception& error) {
        throw Error(std::string("Submission stopped before sending the payment; inspect the saved record. ") +
                    error.what());
    }
    return record;
}

template <class Admit, class Acknowledge>
void finish_submission_locked(const PublishedSubmission& record, const Hash& id,
        Admit admit, Acknowledge acknowledge) {
    try {
        if (admit() != id) throw Error("Submission returned an unexpected transaction ID");
    } catch (const std::exception& error) {
        throw Error(std::string("Submission outcome is unresolved for ") + hex(id) +
                    "; inspect the saved transaction before another payment. " + error.what());
    }
    try {
        acknowledge();
        wallet_file::remove_private(record.path, record.bytes);
    } catch (const std::exception& error) {
        throw Error("The node accepted " + hex(id) + "; receipt or record cleanup failed. " + error.what());
    }
}
} // namespace

void TestHdWallet::submit_payment(const std::filesystem::path& file, std::span<const Byte> passphrase,
        Node& node, const Hash& recipient, Amount amount, Amount fee,
        const std::function<void(const Transaction&, const HdWalletAddress&)>& acknowledge,
        std::uint32_t network) {
    if (!acknowledge || amount == 0 || amount > MAX_MONEY || fee > MAX_MONEY - amount || is_zero(recipient))
        throw Error("invalid payment intent or receipt handler");
    const auto genesis = submission_genesis(node, network);
    const auto tip = node.chain().tip();
    wallet_file::Lock lock(directory(file));
    Transaction tx;
    HdWalletAddress change{};
    PublishedSubmission record;
    {
        Payload payload(network);
        const auto original = unlock(file, passphrase, payload);
        const auto prepared = prepare_hd_payment_locked(file, passphrase, payload, original, node, recipient,
                                                        amount, fee, false);
        change = prepared.change;
        const auto checked = check_hd_payment(prepared.request, transaction_id(prepared.request.transaction),
                                              recipient, amount, fee, network);
        tx = sign_hd_payment_locked(file, payload, prepared.request, checked, change.index,
                                    recipient, amount, fee, prepared.input_owners);
        record = publish_submission_locked(file, payload, genesis, tip, change, fee, tx);
    }
    finish_submission_locked(record, transaction_id(tx), [&] { return node.submit(tx); },
                             [&] { acknowledge(tx, change); });
}

void TestHdWallet::submit_replacement(const std::filesystem::path& file, std::span<const Byte> passphrase,
        Node& node, std::uint32_t change_index, const Hash& original_id, const Hash& expected_txid,
        PaymentIntent intent,
        const std::function<void(const Transaction&, const HdWalletAddress&, const ReplacedPayment&)>& acknowledge,
        std::uint32_t network) {
    if (!acknowledge || is_zero(expected_txid)) throw Error("Fee replacement requires a reviewed ID and a receipt handler");
    const auto genesis = submission_genesis(node, network);
    const auto tip = node.chain().tip();
    auto request = node.pending_payment_request(original_id);
    if (request.transaction.outputs.size() != 2) throw Error("Fee replacement requires an original change output");
    const auto change_owner = request.transaction.outputs[1].owner;
    const auto bump = prepare_fee_bump(request, original_id, intent.fee, network);
    const auto checked = check_hd_payment(request, expected_txid, intent.recipient, intent.amount, intent.fee, network);

    wallet_file::Lock lock(directory(file));
    Transaction tx;
    HdWalletAddress change{};
    PublishedSubmission record;
    {
        Payload payload(network);
        (void)unlock(file, passphrase, payload);
        tx = sign_hd_payment_locked(file, payload, request, checked, change_index,
            intent.recipient, intent.amount, intent.fee, {}, change_owner);
        if (encode_transaction(tx).size() + 4 != bump.framed_bytes)
            throw Error("Signed size differs from the reviewed fee replacement");
        change = {WalletPurpose::change, change_index, change_owner};
        record = publish_submission_locked(file, payload, genesis, tip, change, intent.fee, tx, bump.original);
    }
    finish_submission_locked(record, expected_txid,
        [&] { return node.replace_pending(original_id, tx, expected_txid, intent.fee); },
        [&] { acknowledge(tx, change, bump.original); });
}
#endif

std::vector<HdWalletAddress> TestHdWallet::export_owners(const std::filesystem::path& file,
    std::span<const Byte> passphrase, WalletPurpose purpose, std::uint32_t start, std::uint32_t count,
    std::uint32_t network) {
    return owners(file, passphrase, purpose, start, count, false, network);
}

std::vector<HdWalletAddress> TestHdWallet::export_issued_manifest(const std::filesystem::path& file,
    std::span<const Byte> passphrase, HdWalletState expected_state, const Hash& expected_anchor,
    std::uint32_t network) {
    Payload payload(network);
    wallet_file::Lock lock(directory(file));
    (void)unlock(file, passphrase, payload);
    const auto state = state_of(payload);
    const auto count = state.receive_count + state.change_count;
    if (state != expected_state) throw Error("Wallet issuance changed before manifest export");
    if (count > MAX_HD_MANIFEST_OWNERS) throw Error("Wallet exceeds the finite public manifest limit");
    const TestWalletRoot root(payload.root(), network);
    if (derive(root, WalletPurpose::receive, 0).owner() != expected_anchor)
        throw Error("Wallet identity changed before manifest export");
    OwnerPages pages(root, state);
    std::vector<HdWalletAddress> manifest;
    manifest.reserve(count);
    std::set<Hash> distinct;
    while (true) {
        auto page = pages.next();
        if (page.empty()) break;
        for (const auto& entry : page) {
            if (!distinct.insert(entry.owner).second)
                throw Error("Duplicate owner in deterministic wallet manifest");
            manifest.push_back(entry);
        }
    }
    if (manifest.size() != count) throw Error("Incomplete deterministic wallet manifest");
    return manifest;
}

std::vector<HdWalletAddress> TestHdWallet::recovery_owners(const std::filesystem::path& file,
    std::span<const Byte> passphrase, WalletPurpose purpose, std::uint32_t start, std::uint32_t count,
    std::uint32_t network) {
    return owners(file, passphrase, purpose, start, count, true, network);
}

#ifndef CUPID_OFFLINE_WALLET
namespace {
struct RecoveryTip {
    Hash tip;
    std::uint64_t tip_height;
};

template <class Source, class ReadReceipts, class CurrentTip>
HdRecoveryScan scan_recovery_impl(const std::filesystem::path& file,
    std::span<const Byte> passphrase, const Source& source, const RecoveryTip& selected, HdWalletState bounds,
    const std::function<void(const HdRecoveryPage&)>& visit, std::optional<Hash> expected_tip,
    std::uint32_t network, ReadReceipts read_receipts, CurrentTip current_tip) {
    validate(bounds);
    const auto tip = selected.tip;
    const auto tip_height = selected.tip_height;
    if (expected_tip && *expected_tip != tip) throw Error("recovery tip changed; restart the scan");
    if (tip_height == std::numeric_limits<std::uint64_t>::max()) throw Error("block height exhausted");
    Payload payload(network);
    wallet_file::Lock lock(directory(file));
    (void)unlock(file, passphrase, payload);
    const TestWalletRoot root(payload.root(), network);
    HdRecoveryScan result{tip, tip_height, state_of(payload), bounds, {}};
    OwnerPages pages(root, bounds);
    for (auto addresses = pages.next(); !addresses.empty(); addresses = pages.next()) {
        HdRecoveryPage page{tip, tip_height, {}};
        std::map<Hash, std::size_t> index;
        for (const auto& address : addresses) {
            if (!index.emplace(address.owner, page.addresses.size()).second)
                throw Error("duplicate deterministic recovery owner");
            page.addresses.push_back({address, std::nullopt, 0, 0});
        }
        const auto watch = watch_owners(addresses);
        const auto receipts = read_receipts(watch);
        if (receipts.tip != tip || receipts.tip_height != tip_height ||
            receipts.entries.size() != page.addresses.size())
            throw Error("wallet history receipt page is inconsistent");
        for (std::size_t i = 0; i < receipts.entries.size(); ++i) {
            const auto& receipt = receipts.entries[i];
            if (receipt.owner != watch.values()[i])
                throw Error("wallet history receipt owner mismatch");
            page.addresses[index.at(receipt.owner)].first_received_height = receipt.height;
        }
        // The watch query checks indexed results and omissions against the
        // resident selected ledger before returning each bounded page.
        std::optional<WatchUtxoCursor> cursor;
        do {
            auto utxos = source.watch_utxos(watch, MAX_WATCH_UTXOS, cursor);
            if (utxos.tip != tip || utxos.tip_height != tip_height)
                throw Error("recovery tip changed; restart the scan");
            for (const auto& coin : utxos.entries) {
                auto& entry = page.addresses[index.at(coin.key.owner)];
                if (!entry.first_received_height || *entry.first_received_height > coin.height ||
                    coin.amount > MAX_MONEY - entry.confirmed)
                    throw CoinViewError("recovery UTXO disagrees with selected history");
                entry.confirmed += coin.amount;
                if (coin.mature_next_block) entry.mature_next_block += coin.amount;
            }
            cursor = std::move(utxos.cursor);
        } while (cursor);
        for (const auto& entry : page.addresses) {
            if (!entry.first_received_height) continue;
            auto& count = entry.address.purpose == WalletPurpose::receive ?
                result.observed.receive_count : result.observed.change_count;
            count = std::max(count, entry.address.index + 1);
        }
        if (visit) visit(page);
        if (current_tip() != tip) throw Error("recovery tip changed; restart the scan");
    }
    return result;
}

HdRecoveryScan scan_node_recovery(const std::filesystem::path& file,
    std::span<const Byte> passphrase, const Node& node, HdWalletState bounds,
    const std::function<void(const HdRecoveryPage&)>& visit, std::optional<Hash> expected_tip,
    std::uint32_t network, const WalletHistoryIndex* history) {
    const auto& chain = node.chain();
    if (chain.params().network != network) throw Error("deterministic wallet and node networks differ");
    const RecoveryTip selected{chain.tip(), chain.tip_header().height};
    if (history && history->last_refresh().tip != selected.tip)
        throw Error("wallet history tip changed; refresh before recovery");
    const auto receipts = [&](const WatchOwners& watch) {
        return history ? history->first_receipts(watch, selected.tip)
            : confirmed_first_receipts(node, watch, 1, selected.tip_height, selected.tip);
    };
    return scan_recovery_impl(file, passphrase, node, selected, bounds, visit, expected_tip, network,
                              receipts, [&] { return node.chain().tip(); });
}
} // namespace

HdRecoveryScan TestHdWallet::scan_recovery(const std::filesystem::path& file,
    std::span<const Byte> passphrase, const Node& node, HdWalletState bounds,
    const std::function<void(const HdRecoveryPage&)>& visit, std::optional<Hash> expected_tip,
    std::uint32_t network) {
    return scan_node_recovery(file, passphrase, node, bounds, visit, expected_tip, network, nullptr);
}

HdRecoveryScan TestHdWallet::scan_recovery_indexed(const std::filesystem::path& file,
    std::span<const Byte> passphrase, const WalletHistoryIndex& history, HdWalletState bounds,
    const std::function<void(const HdRecoveryPage&)>& visit, std::optional<Hash> expected_tip,
    std::uint32_t network) {
    return scan_node_recovery(file, passphrase, history.node(), bounds, visit, expected_tip, network, &history);
}

#ifdef __linux__
HdRecoveryScan TestHdWallet::scan_recovery_rpc(const std::filesystem::path& file,
    std::span<const Byte> passphrase, const LocalRpcClient& rpc, HdWalletState bounds,
    const std::function<void(const HdRecoveryPage&)>& visit, std::optional<Hash> expected_tip,
    std::uint32_t network) {
    if (rpc.network() != network) throw Error("deterministic wallet and node networks differ");
    const auto observed = rpc.info();
    const RecoveryTip selected{observed.tip, observed.tip_height};
    const auto receipts = [&](const WatchOwners& watch) {
        OwnerFirstReceipts result{selected.tip, selected.tip_height, {}};
        result.entries.reserve(watch.values().size());
        for (const auto& owner : watch.values()) result.entries.push_back({owner, std::nullopt});
        for (std::uint64_t scanned = 0; scanned < selected.tip_height;) {
            const auto count = std::min(MAX_HISTORY_BLOCKS, selected.tip_height - scanned);
            const auto page = rpc.watch_first_receipts(watch, scanned + 1, count, selected.tip);
            if (page.tip_height != selected.tip_height)
                throw Error("wallet history receipt page is inconsistent");
            for (std::size_t i = 0; i < result.entries.size(); ++i)
                if (!result.entries[i].height) result.entries[i].height = page.entries[i].height;
            scanned += count;
        }
        return result;
    };
    return scan_recovery_impl(file, passphrase, rpc, selected, bounds, visit, expected_tip, network,
                              receipts, [&] { return rpc.info().tip; });
}
#endif
#endif

void TestHdWallet::advance_recovery(const std::filesystem::path& file,
                                   std::span<const Byte> passphrase, HdWalletState state,
                                   std::uint32_t network, std::optional<Hash> expected_envelope) {
    validate(state);
    Payload payload(network);
    wallet_file::Lock lock(directory(file));
    const auto original = unlock(file, passphrase, payload, expected_envelope);
    const auto prior = state_of(payload);
    if (state.receive_count < prior.receive_count || state.change_count < prior.change_count)
        throw Error("Deterministic wallet issuance counts cannot decrease");
    if (const auto submission = saved_submission(file, payload)) {
        const auto minimum = submission->minimum_counts();
        if (state.receive_count < minimum.receive_count || state.change_count < minimum.change_count)
            throw Error("Recovery counts must include saved submission issuance bounds");
    }
    state.issuance_suspended = prior.issuance_suspended;
    if (state == prior) return;
    set_state(payload, state);
    replace(file, passphrase, payload, original);
}

void TestHdWallet::resume_issuance(const std::filesystem::path& file, std::span<const Byte> passphrase,
                                  HdWalletState state, std::uint32_t network, std::optional<Hash> expected_envelope) {
    if (!supports_wallet_issuance_suspension(network) || state.issuance_suspended)
        throw Error("Explicit issuance resumption requires a supported network and confirmed bounds");
    validate(state);
    Payload payload(network);
    wallet_file::Lock lock(directory(file));
    const auto original = unlock(file, passphrase, payload, expected_envelope);
    const auto prior = state_of(payload);
    if (!prior.issuance_suspended) throw Error("Wallet issuance is already active");
    require_no_submission(file, payload);
    if (state.receive_count < prior.receive_count || state.change_count < prior.change_count)
        throw Error("Deterministic wallet issuance counts cannot decrease");
    set_state(payload, state);
    replace(file, passphrase, payload, original);
}

void TestHdWallet::backup(const std::filesystem::path& source, std::span<const Byte> source_passphrase,
                          const std::filesystem::path& destination,
                          std::span<const Byte> destination_passphrase, std::uint32_t network,
                          std::optional<Hash> expected_envelope) {
    Payload payload(network);
    {
        wallet_file::Lock lock(directory(source));
        (void)unlock(source, source_passphrase, payload, expected_envelope);
        if (saved_submission(source, payload)) {
            // Same-directory copies keep the identity-named recovery record.
            // A different directory would silently lose unresolved tracking.
            std::error_code error;
            if (!std::filesystem::equivalent(directory(source), directory(destination), error) || error)
                throw Error("Reconcile the saved submission before copying this vault to another directory");
        }
    }
    if (supports_wallet_issuance_suspension(network)) {
        auto state = state_of(payload);
        state.issuance_suspended = true;
        set_state(payload, state);
    }
    publish_new(destination, destination_passphrase, payload);
}

void TestHdWallet::restore(const std::filesystem::path& backup_file,
                           std::span<const Byte> backup_passphrase,
                           const std::filesystem::path& destination,
                           std::span<const Byte> destination_passphrase, std::uint32_t network) {
    backup(backup_file, backup_passphrase, destination, destination_passphrase, network);
}
} // namespace cupid
