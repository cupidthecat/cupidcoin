// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "qt_wallet_controller.hpp"
#include "wallet_file.hpp"
#include "wallet_submission.hpp"
#include <algorithm>

namespace cupid::qt_wallet {
std::optional<Controller::Draft> Controller::read_submission(const std::filesystem::path& vault,
        const Hash& anchor, HdWalletState state, std::span<const Byte> passphrase) const {
    auto saved = TestHdWallet::submission_recovery(vault, passphrase, network());
    if (!saved) return std::nullopt;
    if (saved->anchor != anchor || saved->current != state || saved->genesis != block_id(genesis_block(params_).header))
        throw Error("Wallet submission record does not match this vault and network");
    const auto& tx = saved->transaction;
    const auto& recipient = tx.outputs.front();
    const auto change_amount = tx.outputs.size() == 2 ? tx.outputs.back().amount : 0;
    PaymentReview review{transaction_id(tx), saved->tip, recipient.owner, recipient.amount, saved->fee,
                         saved->change, change_amount, tx.inputs.size(), encode_transaction(tx).size()};
    review.replaced = saved->replaced;
    return Draft{review, std::move(saved->transaction), std::move(saved->record), saved->recorded};
}

void Controller::persist_submission(Draft& draft) {
    wallet_submission::require_envelope(vault_, vault_envelope_, network());
    auto record = wallet_submission::encode(vault_anchor_, block_id(genesis_block(params_).header),
        draft.review.tip, draft.review.change, draft.review.fee, state_, draft.transaction, draft.review.replaced);
    const auto path = wallet_submission::path(vault_, vault_anchor_);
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
    const wallet_file::Lock lock(vault_.parent_path());
    clear_submission_locked();
}

void Controller::clear_submission_locked() {
    if (state_ != minimum_recovery_counts())
        throw Error("Advance recovery counts to include saved issuance bounds before removing the record");
    wallet_submission::require_envelope(vault_, vault_envelope_, network());
    const auto path = wallet_submission::path(vault_, vault_anchor_);
    wallet_file::remove_private(path, draft_->record);
    draft_.reset();
}
} // namespace cupid::qt_wallet
