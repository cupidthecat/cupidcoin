// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/hd_wallet.hpp"
#include "cupid/node.hpp"
#include "cupid/wallet_history_index.hpp"
#include "hd_wallet_envelope.hpp"
#include "wallet_file.hpp"
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <algorithm>
#include <limits>
#include <utility>

namespace cupid {
namespace {
using namespace hd_wallet_envelope;
constexpr std::size_t receive_offset = REGTEST_WALLET_ROOT_BYTES;
constexpr std::size_t change_offset = receive_offset + 4;

struct Payload {
    std::array<Byte, payload_bytes + 1> data{};
    ~Payload() { OPENSSL_cleanse(data.data(), data.size()); }
    Payload() = default;
    Payload(const Payload&) = delete;
    Payload& operator=(const Payload&) = delete;
    auto bytes() const { return std::span<const Byte, payload_bytes + 1>(data).first<payload_bytes>(); }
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
    validate(state);
    return state;
}

void set_state(Payload& payload, HdWalletState state) {
    validate(state);
    write_count(payload, receive_offset, state.receive_count);
    write_count(payload, change_offset, state.change_count);
}

std::size_t offset_for(WalletPurpose purpose) {
    switch (purpose) {
    case WalletPurpose::receive: return receive_offset;
    case WalletPurpose::change: return change_offset;
    }
    throw Error("Invalid deterministic wallet address purpose");
}

std::filesystem::path directory(const std::filesystem::path& file) {
#ifndef __linux__
    throw Error("Deterministic wallet operations require validated Linux publication");
#endif
    const auto name = file.filename().string();
    if (name.empty() || name == "." || name == ".." ||
        name == ".wallet.lock" || name.starts_with(".cupid-wallet-"))
        throw Error("Invalid deterministic wallet filename");
    return file.parent_path().empty() ? std::filesystem::path(".") : file.parent_path();
}

Bytes read_ciphertext(const std::filesystem::path& file) {
    Bytes bytes(file_bytes + 1);
    const auto size = wallet_file::read_private(file, bytes, file_bytes);
    if (size != file_bytes) throw Error("Invalid deterministic wallet file size");
    bytes.resize(size);
    return bytes;
}

Bytes unlock(const std::filesystem::path& file, std::span<const Byte> passphrase, Payload& payload) {
    auto original = read_ciphertext(file);
    hd_wallet_envelope::open(original, passphrase, payload.data);
    (void)state_of(payload);
    return original;
}

Bytes seal_checked(const Payload& payload, std::span<const Byte> passphrase) {
    auto ciphertext = seal(payload.bytes(), passphrase);
    Payload verified;
    hd_wallet_envelope::open(ciphertext, passphrase, verified.data);
    if (CRYPTO_memcmp(payload.data.data(), verified.data.data(), payload_bytes) != 0)
        throw Error("Deterministic wallet encryption did not reproduce its payload");
    return ciphertext;
}

void publish_new(const std::filesystem::path& file, std::span<const Byte> passphrase,
                 const Payload& payload) {
    auto ciphertext = seal_checked(payload, passphrase);
    wallet_file::Lock lock(directory(file));
    wallet_file::write_private(file, ciphertext);
    try {
        if (read_ciphertext(file) != ciphertext)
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

WatchOwners watch_owners(std::span<const HdWalletAddress> addresses) {
    std::vector<Hash> commitments;
    commitments.reserve(addresses.size());
    for (const auto& address : addresses) commitments.push_back(address.owner);
    return WatchOwners(commitments);
}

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
    if (state.receive_count + state.change_count > MAX_HD_SPEND_OWNERS || change_index >= state.change_count)
        throw Error("Invalid deterministic spend session or unissued change index");
    const RegtestWalletRoot root(payload.root());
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
    std::uint32_t count, bool recovery) {
    const auto offset = offset_for(purpose);
    if (count > MAX_HD_EXPORT_PAGE || start > MAX_HD_WALLET_COUNT ||
        count > MAX_HD_WALLET_COUNT - start)
        throw Error("Invalid deterministic wallet owner export range");
    Payload payload;
    {
        wallet_file::Lock lock(directory(file));
        (void)unlock(file, passphrase, payload);
    }
    const auto limit = recovery ? MAX_HD_WALLET_COUNT : read_count(payload, offset);
    if (start > limit || count > limit - start)
        throw Error("Owner export range exceeds issued addresses");
    const RegtestWalletRoot root(payload.root());
    return derive_owner_page(root, purpose, start, count);
}
} // namespace

void RegtestHdWallet::create(const std::filesystem::path& file, std::span<const Byte> passphrase) {
    Payload payload;
    if (RAND_priv_bytes(payload.data.data(), static_cast<int>(REGTEST_WALLET_ROOT_BYTES)) != 1)
        throw Error("Cannot generate deterministic wallet root");
    publish_new(file, passphrase, payload);
}

void RegtestHdWallet::recover(const std::filesystem::path& file, std::span<const Byte> passphrase,
                              std::span<const Byte> root, HdWalletState state) {
    if (root.size() != REGTEST_WALLET_ROOT_BYTES)
        throw Error("Deterministic wallet root must contain exactly 48 bytes");
    Payload payload;
    std::copy(root.begin(), root.end(), payload.data.begin());
    set_state(payload, state);
    publish_new(file, passphrase, payload);
}

HdWalletState RegtestHdWallet::load(const std::filesystem::path& file, std::span<const Byte> passphrase) {
    wallet_file::Lock lock(directory(file));
    Payload payload;
    (void)unlock(file, passphrase, payload);
    return state_of(payload);
}

HdWalletAddress RegtestHdWallet::issue(const std::filesystem::path& file,
                                       std::span<const Byte> passphrase, WalletPurpose purpose) {
    const auto offset = offset_for(purpose);
    wallet_file::Lock lock(directory(file));
    Payload payload;
    const auto original = unlock(file, passphrase, payload);
    const auto index = read_count(payload, offset);
    if (index == MAX_HD_WALLET_COUNT)
        throw Error("Deterministic wallet address issuance exhausted");
    const RegtestWalletRoot root(payload.root());
    const HdWalletAddress address{purpose, index, derive(root, purpose, index).owner()};
    write_count(payload, offset, index + 1);
    replace(file, passphrase, payload, original);
    return address;
}

KeyPair RegtestHdWallet::key(const std::filesystem::path& file, std::span<const Byte> passphrase,
                            WalletPurpose purpose, std::uint32_t index) {
    const auto offset = offset_for(purpose);
    Payload payload;
    {
        wallet_file::Lock lock(directory(file));
        (void)unlock(file, passphrase, payload);
    }
    if (index >= read_count(payload, offset)) throw Error("Deterministic wallet address was not issued");
    const RegtestWalletRoot root(payload.root());
    return derive(root, purpose, index);
}

HdWalletSpendSession RegtestHdWallet::begin_spend(const std::filesystem::path& file,
                                                  std::span<const Byte> passphrase) {
    wallet_file::Lock lock(directory(file));
    Payload payload;
    const auto original = unlock(file, passphrase, payload);
    const auto state = state_of(payload);
    // Both authenticated counters have already been bounded by state_of.
    const auto issued = state.receive_count + state.change_count;
    if (issued >= MAX_HD_SPEND_OWNERS)
        throw Error("Deterministic wallet spend session exceeds the 256-owner limit including fresh change");

    auto session = derive_spend_session(payload, {state.receive_count, state.change_count + 1}, state.change_count);
    write_count(payload, change_offset, state.change_count + 1);
    replace(file, passphrase, payload, original);
    return session;
}

HdWalletSpendSession RegtestHdWallet::resume_spend(const std::filesystem::path& file,
                                                   std::span<const Byte> passphrase, std::uint32_t change_index) {
    Payload payload;
    {
        wallet_file::Lock lock(directory(file));
        (void)unlock(file, passphrase, payload);
    }
    return derive_spend_session(payload, state_of(payload), change_index);
}

HdWalletPreparedPayment RegtestHdWallet::prepare_payment(const std::filesystem::path& file,
    std::span<const Byte> passphrase, const Node& node, const Hash& recipient, Amount amount, Amount fee) {
    if (node.chain().params().network != REGTEST_NETWORK)
        throw Error("deterministic wallet payments are regtest only");
    wallet_file::Lock lock(directory(file));
    Payload payload;
    const auto original = unlock(file, passphrase, payload);
    auto state = state_of(payload);
    if (state.change_count == MAX_HD_WALLET_COUNT)
        throw Error("deterministic wallet change issuance exhausted");
    const RegtestWalletRoot root(payload.root());
    const HdWalletAddress change{WalletPurpose::change, state.change_count,
                                 derive(root, WalletPurpose::change, state.change_count).owner()};
    ++state.change_count;
    set_state(payload, state);
    replace(file, passphrase, payload, original);

    OwnerPages pages(root, state);
    auto request = node.prepare_payment_batches([&]() -> std::optional<WatchOwners> {
        const auto page = pages.next();
        if (page.empty()) return std::nullopt;
        return watch_owners(page);
    }, change.owner, recipient, amount, fee);
    auto locators = locate_owners(root, state, selected_owners(inspect_payment_request(request)));
    return {std::move(request), change, std::move(locators)};
}

Transaction RegtestHdWallet::sign_payment(const std::filesystem::path& file,
    std::span<const Byte> passphrase, const PaymentRequest& request, std::uint32_t change_index,
    const Hash& expected_txid, const Hash& recipient, Amount amount, Amount fee,
    std::span<const HdWalletAddress> input_owners) {
    const auto checked = inspect_payment_request(request);
    if (request.mode != PaymentRequestMode::multi_owner || checked.txid != expected_txid ||
        checked.intent.recipient != recipient || checked.intent.amount != amount || checked.intent.fee != fee)
        throw Error("payment does not match reviewed deterministic payment");
    wallet_file::Lock lock(directory(file));
    Payload payload;
    (void)unlock(file, passphrase, payload);
    const auto state = state_of(payload);
    if (change_index >= state.change_count) throw Error("deterministic wallet change address was not issued");
    const RegtestWalletRoot root(payload.root());
    auto change_key = derive(root, WalletPurpose::change, change_index);
    const auto change_owner = change_key.owner();
    if (request.transaction.outputs.size() == 2 && request.transaction.outputs[1].owner != change_owner)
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
    return sign_payment_request(request, keys, change_owner, expected_txid, recipient, amount, fee);
}

std::vector<HdWalletAddress> RegtestHdWallet::export_owners(const std::filesystem::path& file,
    std::span<const Byte> passphrase, WalletPurpose purpose, std::uint32_t start, std::uint32_t count) {
    return owners(file, passphrase, purpose, start, count, false);
}

std::vector<HdWalletAddress> RegtestHdWallet::recovery_owners(const std::filesystem::path& file,
    std::span<const Byte> passphrase, WalletPurpose purpose, std::uint32_t start, std::uint32_t count) {
    return owners(file, passphrase, purpose, start, count, true);
}

namespace {
HdRecoveryScan scan_recovery_impl(const std::filesystem::path& file,
    std::span<const Byte> passphrase, const Node& node, HdWalletState bounds,
    const std::function<void(const HdRecoveryPage&)>& visit, std::optional<Hash> expected_tip,
    const WalletHistoryIndex* history) {
    validate(bounds);
    const auto& chain = node.chain();
    if (chain.params().network != REGTEST_NETWORK) throw Error("deterministic recovery is regtest only");
    const auto tip = chain.tip();
    const auto tip_height = chain.tip_header().height;
    if (expected_tip && *expected_tip != tip) throw Error("recovery tip changed; restart the scan");
    if (history && history->last_refresh().tip != tip)
        throw Error("wallet history tip changed; refresh before recovery");
    if (tip_height == std::numeric_limits<std::uint64_t>::max()) throw Error("block height exhausted");
    wallet_file::Lock lock(directory(file));
    Payload payload;
    (void)unlock(file, passphrase, payload);
    const RegtestWalletRoot root(payload.root());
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
        if (history) {
            const auto receipts = history->first_receipts(watch, tip);
            if (receipts.tip != tip || receipts.tip_height != tip_height ||
                receipts.entries.size() != page.addresses.size())
                throw Error("wallet history receipt page is inconsistent");
            for (const auto& receipt : receipts.entries)
                page.addresses[index.at(receipt.owner)].first_received_height = receipt.height;
        } else {
            // Scan every selected body, including outputs that were later spent.
            // Genesis contains no spendable outputs.
            for (std::uint64_t height = 1; height <= tip_height; ++height) {
                const auto block = node.block(chain.active_id(height));
                for (const auto& tx : block.transactions) {
                    for (const auto& output : tx.outputs) {
                        const auto found = index.find(output.owner);
                        if (found == index.end()) continue;
                        auto& entry = page.addresses[found->second];
                        if (!entry.first_received_height) entry.first_received_height = height;
                    }
                }
            }
        }
        // The watch query checks indexed results and omissions against the
        // resident selected ledger before returning each bounded page.
        std::optional<WatchUtxoCursor> cursor;
        do {
            auto utxos = node.watch_utxos(watch, MAX_WATCH_UTXOS, cursor);
            if (utxos.tip != tip) throw Error("recovery tip changed; restart the scan");
            for (const auto& coin : utxos.entries) {
                auto& entry = page.addresses[index.at(coin.key.owner)];
                if (!entry.first_received_height || coin.amount > MAX_MONEY - entry.confirmed)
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
        if (node.chain().tip() != tip) throw Error("recovery tip changed; restart the scan");
    }
    return result;
}
} // namespace

HdRecoveryScan RegtestHdWallet::scan_recovery(const std::filesystem::path& file,
    std::span<const Byte> passphrase, const Node& node, HdWalletState bounds,
    const std::function<void(const HdRecoveryPage&)>& visit, std::optional<Hash> expected_tip) {
    return scan_recovery_impl(file, passphrase, node, bounds, visit, expected_tip, nullptr);
}

HdRecoveryScan RegtestHdWallet::scan_recovery_indexed(const std::filesystem::path& file,
    std::span<const Byte> passphrase, const WalletHistoryIndex& history, HdWalletState bounds,
    const std::function<void(const HdRecoveryPage&)>& visit, std::optional<Hash> expected_tip) {
    return scan_recovery_impl(file, passphrase, history.node(), bounds, visit, expected_tip, &history);
}

void RegtestHdWallet::advance_recovery(const std::filesystem::path& file,
                                      std::span<const Byte> passphrase, HdWalletState state) {
    validate(state);
    wallet_file::Lock lock(directory(file));
    Payload payload;
    const auto original = unlock(file, passphrase, payload);
    const auto prior = state_of(payload);
    if (state.receive_count < prior.receive_count || state.change_count < prior.change_count)
        throw Error("Deterministic wallet issuance counts cannot decrease");
    if (state == prior) return;
    set_state(payload, state);
    replace(file, passphrase, payload, original);
}

void RegtestHdWallet::backup(const std::filesystem::path& source, std::span<const Byte> source_passphrase,
                             const std::filesystem::path& destination,
                             std::span<const Byte> destination_passphrase) {
    Payload payload;
    {
        wallet_file::Lock lock(directory(source));
        (void)unlock(source, source_passphrase, payload);
    }
    publish_new(destination, destination_passphrase, payload);
}

void RegtestHdWallet::restore(const std::filesystem::path& backup_file,
                              std::span<const Byte> backup_passphrase,
                              const std::filesystem::path& destination,
                              std::span<const Byte> destination_passphrase) {
    backup(backup_file, backup_passphrase, destination, destination_passphrase);
}
} // namespace cupid
