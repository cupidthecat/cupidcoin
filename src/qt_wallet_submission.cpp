// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "qt_wallet_controller.hpp"
#include "wallet_file.hpp"
#include <algorithm>

namespace cupid::qt_wallet {
namespace {
constexpr std::array<Byte, 8> magic{'C', 'U', 'P', 'S', 'U', 'B', 1, 0};
constexpr std::string_view checksum_domain = "CupidCoin/wallet-submission/v1";
constexpr auto header_size = magic.size() + 4 * Hash{}.size() + sizeof(std::uint32_t) + sizeof(Amount);
constexpr auto max_record_size = header_size + MAX_TX_BYTES + Hash{}.size();

std::filesystem::path submission_path(const std::filesystem::path& vault, const Hash& anchor) {
    return vault.parent_path() / (".cupid-submission-" + hex(anchor));
}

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
} // namespace

std::optional<Controller::Draft> Controller::read_submission(const std::filesystem::path& vault,
        const Hash& anchor, std::span<const Byte> passphrase) const {
    Bytes record(max_record_size + 1);
    const auto size = wallet_file::read_private_if_exists(submission_path(vault, anchor),
                                                         record, max_record_size);
    if (!size) return std::nullopt;
    record.resize(*size);
    if (record.size() <= header_size + Hash{}.size() ||
        !std::equal(magic.begin(), magic.end(), record.begin()))
        throw Error("Invalid wallet submission record");
    auto body = std::span<const Byte>(record).first(record.size() - Hash{}.size());
    const auto checksum = tagged_hash(checksum_domain, body);
    if (!std::equal(checksum.begin(), checksum.end(), std::span<const Byte>(record).last(checksum.size()).begin()))
        throw Error("Wallet submission record checksum mismatch");
    body = body.subspan(magic.size());
    const auto record_anchor = read_hash(body);
    const auto genesis = read_hash(body);
    const auto tip = read_hash(body);
    const auto change_owner = read_hash(body);
    const auto change_index = read_integer<std::uint32_t>(body);
    const auto fee = read_integer<Amount>(body);
    if (record_anchor != anchor || genesis != block_id(genesis_block(params_).header) ||
        is_zero(tip) || change_index >= MAX_HD_WALLET_COUNT)
        throw Error("Wallet submission record does not match this vault and network");
    auto tx = decode_transaction(body);
    if (tx.network != network() || tx.version != 1 || tx.coinbase || tx.inputs.empty() ||
        tx.outputs.empty() || tx.outputs.size() > 2)
        throw Error("Invalid signed transaction in wallet submission record");
    const auto& recipient = tx.outputs.front();
    const auto change_amount = tx.outputs.size() == 2 ? tx.outputs.back().amount : 0;
    if (is_zero(recipient.owner) || recipient.amount == 0 || recipient.amount > MAX_MONEY ||
        fee > MAX_MONEY - recipient.amount || change_amount > MAX_MONEY - recipient.amount - fee ||
        (tx.outputs.size() == 2 && (change_amount == 0 || tx.outputs.back().owner != change_owner)))
        throw Error("Wallet submission record has invalid payment outputs");
    // A restored backup can have older counters. Verify the recorded change
    // address against the root without issuing it or modifying the vault.
    const auto change = TestHdWallet::recovery_owners(vault, passphrase, WalletPurpose::change,
                                                     change_index, 1, network()).front();
    if (change.owner != change_owner) throw Error("Wallet submission record has foreign change");
    const PaymentReview review{transaction_id(tx), tip, recipient.owner, recipient.amount, fee,
                               change, change_amount, tx.inputs.size(), body.size()};
    return Draft{review, std::move(tx), std::move(record)};
}

void Controller::persist_submission(Draft& draft) {
    const auto signed_bytes = encode_transaction(draft.transaction);
    Bytes record;
    record.reserve(header_size + signed_bytes.size() + Hash{}.size());
    record.insert(record.end(), magic.begin(), magic.end());
    const auto genesis = block_id(genesis_block(params_).header);
    for (const auto* hash : std::array<const Hash*, 4>{&vault_anchor_, &genesis,
                                                      &draft.review.tip, &draft.review.change.owner})
        record.insert(record.end(), hash->begin(), hash->end());
    append_integer(record, draft.review.change.index);
    append_integer(record, draft.review.fee);
    record.insert(record.end(), signed_bytes.begin(), signed_bytes.end());
    const auto checksum = tagged_hash(checksum_domain, record);
    record.insert(record.end(), checksum.begin(), checksum.end());
    const auto path = submission_path(vault_, vault_anchor_);
    const wallet_file::Lock lock(path.parent_path());
    wallet_file::write_private(path, record);
    draft.record = std::move(record);
}

void Controller::clear_submission() {
    const auto path = submission_path(vault_, vault_anchor_);
    const wallet_file::Lock lock(path.parent_path());
    wallet_file::remove_private(path, draft_->record);
    draft_.reset();
}
} // namespace cupid::qt_wallet
