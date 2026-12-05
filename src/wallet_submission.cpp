// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "wallet_submission.hpp"
#include "hd_wallet_envelope.hpp"
#include "wallet_file.hpp"
#include "cupid/consensus.hpp"
#include <algorithm>

namespace cupid {
HdWalletState HdWalletSubmission::minimum_counts() const noexcept {
    return {std::max(current.receive_count, recorded.receive_count),
            std::max(current.change_count, recorded.change_count), current.issuance_suspended};
}

namespace wallet_submission {
namespace {
constexpr std::array<Byte, 8> magic_v1{'C', 'U', 'P', 'S', 'U', 'B', 1, 0};
constexpr std::array<Byte, 8> magic_v2{'C', 'U', 'P', 'S', 'U', 'B', 2, 0};
constexpr std::array<Byte, 8> magic_v3{'C', 'U', 'P', 'S', 'U', 'B', 3, 0};
constexpr std::string_view checksum_domain_v1 = "CupidCoin/wallet-submission/v1";
constexpr std::string_view checksum_domain_v2 = "CupidCoin/wallet-submission/v2";
constexpr std::string_view checksum_domain_v3 = "CupidCoin/wallet-submission/v3";
constexpr auto header_size_v1 = magic_v1.size() + 4 * Hash{}.size() + sizeof(std::uint32_t) + sizeof(Amount);
constexpr auto header_size_v2 = header_size_v1 + 2 * sizeof(std::uint32_t);
constexpr auto header_size_v3 = header_size_v2 + Hash{}.size() + sizeof(Amount);
constexpr auto max_record_size = header_size_v3 + MAX_TX_BYTES + Hash{}.size();

template<class UInt>
void append_integer(Bytes& output, UInt value) {
    for (std::size_t i = 0; i < sizeof(UInt); ++i)
        output.push_back(static_cast<Byte>(value >> (8 * i)));
}

template<class UInt>
UInt read_integer(std::span<const Byte>& input) {
    UInt value = 0;
    for (std::size_t i = 0; i < sizeof(UInt); ++i)
        value |= static_cast<UInt>(input[i]) << (8 * i);
    input = input.subspan(sizeof(UInt));
    return value;
}

Hash read_hash(std::span<const Byte>& input) {
    Hash value{};
    std::copy_n(input.begin(), value.size(), value.begin());
    input = input.subspan(value.size());
    return value;
}

void check_replacement(const ReplacedPayment& replaced, const Transaction& tx, Amount fee) {
    if (is_zero(replaced.txid) || replaced.txid == transaction_id(tx) || replaced.fee >= fee)
        throw Error("Invalid original payment in wallet replacement record");
}
} // namespace

std::filesystem::path path(const std::filesystem::path& vault, const Hash& anchor) {
    return vault.parent_path() / (".cupid-submission-" + hex(anchor));
}

Hash envelope_digest(std::span<const Byte> ciphertext) {
    return tagged_hash("CupidCoin/wallet-envelope-binding/v1", ciphertext);
}

void require_envelope(const std::filesystem::path& vault, const Hash& expected, std::uint32_t network) {
    const auto length = hd_wallet_envelope::file_size(network);
    std::array<Byte, hd_wallet_envelope::max_file_bytes + 1> bytes{};
    const auto size = wallet_file::read_private(vault, bytes, length);
    if (size != length || envelope_digest(std::span<const Byte>(bytes).first(size)) != expected)
        throw Error("Vault changed; close and reopen it before submitting or removing a recovery record");
}

std::optional<HdWalletSubmission> read(const std::filesystem::path& vault, const TestWalletRoot& root,
        HdWalletState current, std::uint32_t network) {
    const auto anchor = KeyPair::derive_from_seed(root.derive(0, WalletPurpose::receive, 0)).owner();
    Bytes record(max_record_size + 1);
    const auto size = wallet_file::read_private_if_exists(path(vault, anchor), record, max_record_size);
    if (!size) return std::nullopt;
    record.resize(*size);
    if (record.size() <= header_size_v1 + Hash{}.size())
        throw Error("Invalid wallet submission record");
    const bool legacy = std::equal(magic_v1.begin(), magic_v1.end(), record.begin());
    const bool replacement = std::equal(magic_v3.begin(), magic_v3.end(), record.begin());
    const auto header_size = legacy ? header_size_v1 : replacement ? header_size_v3 : header_size_v2;
    if ((!legacy && !replacement && !std::equal(magic_v2.begin(), magic_v2.end(), record.begin())) ||
        record.size() <= header_size + Hash{}.size() || record.size() > header_size + MAX_TX_BYTES + Hash{}.size())
        throw Error("Invalid wallet submission record");
    auto body = std::span<const Byte>(record).first(record.size() - Hash{}.size());
    const auto domain = legacy ? checksum_domain_v1 : replacement ? checksum_domain_v3 : checksum_domain_v2;
    const auto checksum = tagged_hash(domain, body);
    if (!std::equal(checksum.begin(), checksum.end(), std::span<const Byte>(record).last(checksum.size()).begin()))
        throw Error("Wallet submission record checksum mismatch");
    body = body.subspan(magic_v1.size());
    const auto record_anchor = read_hash(body);
    const auto genesis = read_hash(body);
    const auto tip = read_hash(body);
    const auto change_owner = read_hash(body);
    const auto change_index = read_integer<std::uint32_t>(body);
    const auto fee = read_integer<Amount>(body);
    const auto params = test_network_params(test_network_name(network));
    if (!params || record_anchor != anchor || genesis != block_id(genesis_block(*params).header) ||
        is_zero(tip) || change_index >= MAX_HD_WALLET_COUNT)
        throw Error("Wallet submission record does not match this vault and network");
    HdWalletState issued{0, change_index + 1};
    if (!legacy) {
        issued.receive_count = read_integer<std::uint32_t>(body);
        issued.change_count = read_integer<std::uint32_t>(body);
        if (issued.receive_count > MAX_HD_WALLET_COUNT || issued.change_count > MAX_HD_WALLET_COUNT ||
            issued.change_count <= change_index)
            throw Error("Invalid issuance bounds in wallet submission record");
    }
    std::optional<ReplacedPayment> replaced;
    if (replacement) replaced = ReplacedPayment{read_hash(body), read_integer<Amount>(body)};
    auto tx = decode_transaction(body);
    if (tx.network != network || tx.version != 1 || tx.coinbase || tx.inputs.empty() ||
        tx.outputs.empty() || tx.outputs.size() > 2)
        throw Error("Invalid signed transaction in wallet submission record");
    const auto& recipient = tx.outputs.front();
    const auto change_amount = tx.outputs.size() == 2 ? tx.outputs.back().amount : 0;
    if (is_zero(recipient.owner) || recipient.amount == 0 || recipient.amount > MAX_MONEY ||
        fee > MAX_MONEY - recipient.amount || change_amount > MAX_MONEY - recipient.amount - fee ||
        (tx.outputs.size() == 2 && (change_amount == 0 || tx.outputs.back().owner != change_owner)))
        throw Error("Wallet submission record has invalid payment outputs");
    const auto owner = KeyPair::derive_from_seed(root.derive(0, WalletPurpose::change, change_index)).owner();
    if (owner != change_owner) throw Error("Wallet submission record has foreign change");
    if (replaced) check_replacement(*replaced, tx, fee);
    return HdWalletSubmission{anchor, genesis, tip, {WalletPurpose::change, change_index, owner}, fee,
                              issued, current, std::move(tx), std::move(record), replaced};
}

Bytes encode(const Hash& anchor, const Hash& genesis, const Hash& tip, const HdWalletAddress& change,
        Amount fee, HdWalletState issued, const Transaction& tx, std::optional<ReplacedPayment> replaced) {
    if (issued.issuance_suspended || issued.change_count <= change.index)
        throw Error("Vault issuance state does not include the reviewed change reservation");
    if (replaced) check_replacement(*replaced, tx, fee);
    const auto signed_bytes = encode_transaction(tx);
    const auto& magic = replaced ? magic_v3 : magic_v2;
    const auto header_size = replaced ? header_size_v3 : header_size_v2;
    Bytes record;
    record.reserve(header_size + signed_bytes.size() + Hash{}.size());
    record.insert(record.end(), magic.begin(), magic.end());
    for (const auto* hash : std::array<const Hash*, 4>{&anchor, &genesis, &tip, &change.owner})
        record.insert(record.end(), hash->begin(), hash->end());
    append_integer(record, change.index);
    append_integer(record, fee);
    append_integer(record, issued.receive_count);
    append_integer(record, issued.change_count);
    if (replaced) {
        record.insert(record.end(), replaced->txid.begin(), replaced->txid.end());
        append_integer(record, replaced->fee);
    }
    record.insert(record.end(), signed_bytes.begin(), signed_bytes.end());
    const auto checksum = tagged_hash(replaced ? checksum_domain_v3 : checksum_domain_v2, record);
    record.insert(record.end(), checksum.begin(), checksum.end());
    return record;
}
} // namespace wallet_submission
} // namespace cupid
