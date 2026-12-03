// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "qt_wallet_controller.hpp"
#include "wallet_file.hpp"
#include <algorithm>

namespace cupid::qt_wallet {
namespace {
constexpr std::array<Byte, 8> magic_v1{'C', 'U', 'P', 'S', 'U', 'B', 1, 0};
constexpr std::array<Byte, 8> magic_v2{'C', 'U', 'P', 'S', 'U', 'B', 2, 0};
constexpr std::string_view checksum_domain_v1 = "CupidCoin/wallet-submission/v1";
constexpr std::string_view checksum_domain_v2 = "CupidCoin/wallet-submission/v2";
constexpr auto header_size_v1 = magic_v1.size() + 4 * Hash{}.size() + sizeof(std::uint32_t) + sizeof(Amount);
constexpr auto header_size = header_size_v1 + 2 * sizeof(std::uint32_t);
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
    if (record.size() <= header_size_v1 + Hash{}.size())
        throw Error("Invalid wallet submission record");
    const bool legacy = std::equal(magic_v1.begin(), magic_v1.end(), record.begin());
    if (!legacy && (!std::equal(magic_v2.begin(), magic_v2.end(), record.begin()) ||
                    record.size() <= header_size + Hash{}.size()))
        throw Error("Invalid wallet submission record");
    auto body = std::span<const Byte>(record).first(record.size() - Hash{}.size());
    const auto checksum = tagged_hash(legacy ? checksum_domain_v1 : checksum_domain_v2, body);
    if (!std::equal(checksum.begin(), checksum.end(), std::span<const Byte>(record).last(checksum.size()).begin()))
        throw Error("Wallet submission record checksum mismatch");
    body = body.subspan(magic_v1.size());
    const auto record_anchor = read_hash(body);
    const auto genesis = read_hash(body);
    const auto tip = read_hash(body);
    const auto change_owner = read_hash(body);
    const auto change_index = read_integer<std::uint32_t>(body);
    const auto fee = read_integer<Amount>(body);
    if (record_anchor != anchor || genesis != block_id(genesis_block(params_).header) ||
        is_zero(tip) || change_index >= MAX_HD_WALLET_COUNT)
        throw Error("Wallet submission record does not match this vault and network");
    // Version one only recorded the reserved change index.
    HdWalletState issued{0, change_index + 1};
    if (!legacy) {
        issued.receive_count = read_integer<std::uint32_t>(body);
        issued.change_count = read_integer<std::uint32_t>(body);
        if (issued.receive_count > MAX_HD_WALLET_COUNT || issued.change_count > MAX_HD_WALLET_COUNT ||
            issued.change_count <= change_index)
            throw Error("Invalid issuance bounds in wallet submission record");
    }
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
    return Draft{review, std::move(tx), std::move(record), issued};
}

void Controller::persist_submission(Draft& draft) {
    if (state_.issuance_suspended || state_.change_count <= draft.review.change.index)
        throw Error("Vault issuance state does not include the reviewed change reservation");
    const auto signed_bytes = encode_transaction(draft.transaction);
    Bytes record;
    record.reserve(header_size + signed_bytes.size() + Hash{}.size());
    record.insert(record.end(), magic_v2.begin(), magic_v2.end());
    const auto genesis = block_id(genesis_block(params_).header);
    for (const auto* hash : std::array<const Hash*, 4>{&vault_anchor_, &genesis,
                                                      &draft.review.tip, &draft.review.change.owner})
        record.insert(record.end(), hash->begin(), hash->end());
    append_integer(record, draft.review.change.index);
    append_integer(record, draft.review.fee);
    append_integer(record, state_.receive_count);
    append_integer(record, state_.change_count);
    record.insert(record.end(), signed_bytes.begin(), signed_bytes.end());
    const auto checksum = tagged_hash(checksum_domain_v2, record);
    record.insert(record.end(), checksum.begin(), checksum.end());
    const auto path = submission_path(vault_, vault_anchor_);
    const wallet_file::Lock lock(path.parent_path());
    wallet_file::write_private(path, record);
    draft.record = std::move(record);
    draft.issued_at_submission = state_;
}

HdWalletState Controller::minimum_recovery_counts() const noexcept {
    auto minimum = state_;
    if (submission_uncertain()) {
        minimum.receive_count = std::max(minimum.receive_count, draft_->issued_at_submission.receive_count);
        minimum.change_count = std::max(minimum.change_count, draft_->issued_at_submission.change_count);
    }
    return minimum;
}

void Controller::clear_submission() {
    if (state_ != minimum_recovery_counts())
        throw Error("Advance recovery counts to include saved issuance bounds before removing the record");
    const auto path = submission_path(vault_, vault_anchor_);
    const wallet_file::Lock lock(path.parent_path());
    wallet_file::remove_private(path, draft_->record);
    draft_.reset();
}
} // namespace cupid::qt_wallet
