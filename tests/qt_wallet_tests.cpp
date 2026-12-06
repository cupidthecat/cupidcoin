// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include "cupid/amount.hpp"
#include "network_runtime_support.hpp"
#include "qt_wallet_controller.hpp"
#include "qt_wallet_window.hpp"
#include <QApplication>
#include <QDialog>
#include <QInputDialog>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProcess>
#include <QPushButton>
#include <QSpinBox>
#include <QTableWidget>
#include <QTimer>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <future>
#include <iostream>
#include <thread>
#include <sys/socket.h>
#include <sys/stat.h>

namespace {
std::atomic<bool> drop_submit_ack{false};
std::atomic<bool> drop_replacement_ack{false};
std::atomic<pid_t> interrupt_submitter{0};
thread_local bool server_thread = false;
}

extern "C" ssize_t __real_send(int, const void*, size_t, int);
extern "C" ssize_t __wrap_send(int fd, const void* data, size_t size, int flags) {
    const auto* bytes = static_cast<const unsigned char*>(data);
    // The real service has already dispatched the submit before writing the
    // success payload. Drop just that payload, leaving its frame prefix intact.
    const bool legacy_reply = size == 3 + cupid::Hash{}.size() && bytes[0] == 1;
    const bool scoped_reply = size == 3 + sizeof(std::uint32_t) + 2 * cupid::Hash{}.size() && bytes[0] == 2;
    if (server_thread && (legacy_reply || scoped_reply) && bytes[1] == 23 && bytes[2] == 0 &&
        drop_replacement_ack.exchange(false)) {
        errno = EPIPE;
        return -1;
    }
    if (server_thread && (legacy_reply || scoped_reply) && bytes[1] == 6 && bytes[2] == 0) {
        const auto submitter = interrupt_submitter.exchange(0);
        if (submitter > 0) {
            if (::kill(submitter, SIGKILL) != 0) interrupt_submitter = -1;
            errno = EPIPE;
            return -1;
        }
        if (drop_submit_ack.exchange(false)) {
            errno = EPIPE;
            return -1;
        }
    }
    return __real_send(fd, data, size, flags);
}

namespace {
using namespace branch_test;
using namespace cupid::qt_wallet;
using namespace std::chrono_literals;

std::span<const Byte> bytes(std::string_view value) {
    return {reinterpret_cast<const Byte*>(value.data()), value.size()};
}

constexpr std::string_view pass = "test-vault-passphrase";
constexpr std::string_view replacement = "test-backup-passphrase";

void check_amounts() {
    require(parse_amount("0.00000001") == 1 && parse_amount("2.25") == 225000000 &&
            parse_amount("21000000.00000000") == MAX_MONEY &&
            format_amount(1) == "0.00000001" && format_amount(MAX_MONEY) == "21000000.00000000",
            "CLI and GUI share exact decimal amount conversion");
    for (const auto invalid : {"", "-1", "+1", "1e-8", "1.", ".1", "0.000000001", "21000000.00000001"})
        rejects("invalid decimal amount", [&] { (void)parse_amount(invalid); });
}

void check_controller(const std::filesystem::path& root) {
    const auto vault = root / "original.hd";
    const auto backup = root / "backup.hd";
    const auto restored = root / "restored.hd";
    const auto directory = root / "node";
    const auto transaction_file = root / "reviewed.tx";
    Controller controller;
    controller.create_vault(vault, bytes(pass));
    require(controller.has_vault() && !controller.has_node() &&
            controller.state() == HdWalletState{} && controller.owners().empty(),
            "new vault is empty and can be used offline");
    rejects("occupied vault", [&] { controller.create_vault(vault, bytes(pass)); });
    const auto first = controller.receive(bytes(pass));
    const auto second = controller.receive(bytes(pass));
    const auto third = controller.receive(bytes(pass));
    require(first.index == 0 && second.index == 1 && third.index == 2 &&
            first.owner != second.owner && second.owner != third.owner &&
            RegtestHdWallet::load(vault, bytes(pass)).receive_count == 3,
            "new receive addresses are unique and durably issued");
    rejects("wrong passphrase", [&] { controller.receive(bytes("incorrect")); });
    require(controller.has_vault() && controller.state().receive_count == 3,
            "failed authentication did not change issuance");
    const auto outsider = KeyPair::generate().owner();
    {
        Node miner(directory);
        miner.mine(first.owner, now);
        miner.mine(second.owner, now + 1);
        miner.mine(third.owner, now + 2);
        for (std::uint64_t height = 4; height <= 102; ++height) miner.mine(outsider, now + height);
        rejects("active node lock", [&] { controller.attach_node(directory); }, "already open");
        require(!controller.has_node(), "failed attach retains no node");
    }
    controller.attach_node(directory);
    rejects("exclusive controller node", [&] { Node duplicate(directory); }, "already open");
    const auto initial = controller.balance();
    require(initial.confirmed == 150 * COIN && initial.mature_next_block == 150 * COIN &&
            initial.tip_height == 102, "finite issued owners produce exact mature balance");
    const auto history = controller.history(1, 4);
    require(history.entries.size() == 3 && history.entries.front().height == 1 &&
            history.entries.front().confirmations == 102, "confirmed history uses selected tip");
    const auto page = controller.utxos(2);
    require(page.entries.size() == 2 && page.cursor && controller.utxos(2, page.cursor).entries.size() == 1,
            "controller exposes bounded UTXO pagination");
    require(controller.pending().entries.empty() && !controller.observe_fees().rate_per_kb,
            "no pending activity or observed fees before payments");

    rejects("invalid payment before change reservation", [&] {
        controller.prepare(outsider, 0, 1000, bytes(pass));
    });
    require(controller.state().change_count == 0, "invalid payment did not consume change");
    const auto review = controller.prepare(outsider, 60 * COIN, 1000, bytes(pass));
    require(controller.has_review() && review.amount == 60 * COIN && review.fee == 1000 &&
            review.recipient == outsider && review.change_amount == 40 * COIN - 1000 &&
            review.input_count == 2 && review.tip == initial.tip &&
            controller.state().change_count == 1 && controller.pending().entries.empty(),
            "prepared multi-owner payment is signed, reviewed and not queued");
    auto wrong = review.txid;
    wrong[0] ^= 1;
    rejects("wrong review identity", [&] { controller.submit(wrong); }, "review");
    require(controller.has_review() && controller.pending().entries.empty(), "wrong review cannot submit");
    require(controller.submit(review.txid) == review.txid && !controller.has_review(),
            "explicit submission queues exactly the reviewed transaction");
    const auto pending = controller.pending();
    require(pending.entries.size() == 1 && pending.entries[0].txid == review.txid &&
            pending.entries[0].received == review.change_amount && pending.entries[0].spent == 100 * COIN,
            "submitted payment appears once in pending history with exact amounts");
    const auto coins = controller.utxos(128);
    require(coins.entries.size() == 3 &&
            std::count_if(coins.entries.begin(), coins.entries.end(), [](const auto& coin) { return coin.reserved; }) == 2,
            "pending input reservations are visible without altering confirmed balance");

    const auto discarded = controller.prepare(outsider, COIN, 1000, bytes(pass));
    controller.discard();
    require(!controller.has_review() && controller.state().change_count == 2,
            "discard consumes change index without queuing");
    rejects("discarded review", [&] { controller.submit(discarded.txid); });
    const auto exported = controller.prepare(outsider, 10 * COIN, 3000, bytes(pass));
    write_file_new(root / "occupied.tx", Bytes{1});
    rejects("occupied signed export", [&] { controller.export_payment(exported.txid, root / "occupied.tx"); });
    require(controller.has_review(), "failed export preserves reviewed transaction");
    controller.export_payment(exported.txid, transaction_file);
    const auto tx = decode_transaction(read_file(transaction_file, MAX_TX_BYTES));
    require(!controller.has_review() && transaction_id(tx) == exported.txid &&
            tx.outputs[0].owner == outsider && tx.outputs[0].amount == 10 * COIN &&
            tx.outputs[1].owner == exported.change.owner && tx.outputs[1].amount == 40 * COIN - 3000 &&
            controller.pending().entries.size() == 1,
            "export preserves exact reviewed transaction and leaves local mempool unchanged");
    const auto before_rate = controller.state().change_count;
    const auto sparse = controller.estimate_fee(6);
    require(sparse.target == 6 && !sparse.rate_per_kb && sparse.status != ConfirmationFeeStatus::estimated &&
            controller.state().change_count == before_rate, "direct fee evidence is read-only and sparse-safe");
    const Amount rate = 1000;
    const auto quote = quote_fee(1, 2, rate);
    rejects("rate preparation requires approval callback", [&] {
        controller.prepare_at_rate(outsider, COIN, rate, bytes(pass), {});
    });
    require(controller.state().change_count == before_rate, "missing approval reserves no change");
    bool reviewed = false;
    const auto declined = controller.prepare_at_rate(outsider, COIN, rate, bytes(pass), [&](const PaymentReview& preview) {
        reviewed = true;
        require(preview.fee == quote.fee && preview.bytes + 4 == quote.bytes && preview.rate_per_kb == rate &&
                preview.recipient == outsider && preview.amount == COIN && preview.change.index == before_rate,
                "unsigned rate review exposes the exact authenticated fee and change");
        return false;
    });
    require(reviewed && !declined && !controller.has_review() && controller.state().change_count == before_rate + 1 &&
            controller.pending().entries.size() == 1, "declining exact fee consumes only the reserved index");
    std::optional<PaymentReview> preview;
    const auto approved = controller.prepare_at_rate(outsider, COIN, rate, bytes(pass), [&](const PaymentReview& value) {
        preview = value;
        return true;
    });
    require(approved && preview && approved->txid == preview->txid && approved->fee == preview->fee &&
            approved->bytes == preview->bytes && approved->change == preview->change && controller.has_review(),
            "local signature matches the exact approved rate quote");
    controller.discard();
    const EconomicalPaymentPolicy policy{1000, 2000, 100000, 0, 2, false};
    const auto before_policy = controller.state().change_count;
    rejects("economical preparation requires approval", [&] {
        controller.prepare_economical(outsider, COIN, policy, bytes(pass), {});
    });
    require(controller.state().change_count == before_policy, "missing policy approval reserves no change");
    const auto policy_declined = controller.prepare_economical(outsider, COIN, policy, bytes(pass),
        [&](const PaymentReview& value) {
            require(value.policy == policy && value.fee == quote.fee && value.excess_fee == 0 &&
                    value.change_amount >= wallet_fee_costs(policy).minimum_change &&
                    value.change.index == before_policy, "economical approval exposes exact policy fee and change");
            return false;
        });
    require(!policy_declined && !controller.has_review() &&
            controller.state().change_count == before_policy + 1, "declined policy only consumes its change index");
    const auto policy_signed = controller.prepare_economical(outsider, COIN, policy, bytes(pass),
        [&](const PaymentReview& value) { preview = value; return true; });
    require(policy_signed && preview && policy_signed->txid == preview->txid &&
            policy_signed->fee == preview->fee && policy_signed->policy == policy,
            "signed economical review matches explicit approval");
    controller.discard();
    controller.backup(backup, bytes(pass), bytes(replacement));
    const auto saved_state = controller.state();
    const std::vector<HdWalletAddress> saved_owners(controller.owners().begin(), controller.owners().end());
    controller.close_vault();
    require(!controller.has_vault() && controller.has_node(), "vault closes independently of node");
    rejects("wrong backup passphrase", [&] { controller.restore(backup, bytes(pass), restored, bytes(pass)); });
    controller.restore(backup, bytes(replacement), restored, bytes(pass));
    require(controller.state() == saved_state &&
            std::equal(controller.owners().begin(), controller.owners().end(), saved_owners.begin(), saved_owners.end()),
            "restored vault has identical public owners and issuance state");
    controller.close_vault();
    controller.detach_node();
    {
        Node reopened(directory);
        require(reopened.pending().size() == 1 && transaction_id(reopened.pending()[0]) == review.txid,
                "queued transaction survives node reopen");
        require(reopened.submit(tx) == exported.txid, "exported transaction validates independently");
    }
}

class Service {
public:
    explicit Service(std::filesystem::path directory, ConsensusParams consensus = params)
        : thread_([this, directory = std::move(directory), consensus](std::stop_token stop) {
            server_thread = true;
            try {
                LocalRpcServer server(directory, consensus);
                ready_.set_value();
                while (!stop.stop_requested()) server.serve_one(25ms);
            } catch (...) {
                failure_ = std::current_exception();
                try { ready_.set_exception(failure_); } catch (...) {}
            }
        }) {
        ready_.get_future().get();
    }
    ~Service() { thread_.request_stop(); if (thread_.joinable()) thread_.join(); }
    void stop() {
        thread_.request_stop();
        thread_.join();
        if (failure_) std::rethrow_exception(failure_);
    }
private:
    std::promise<void> ready_;
    std::exception_ptr failure_;
    std::jthread thread_;
};

void check_rpc_controller(const std::filesystem::path& root) {
    const auto vault = root / "rpc.hd";
    const auto directory = root / "rpc-node";
    const auto recipient = KeyPair::generate().owner();
    Controller controller;
    controller.create_vault(vault, bytes(pass));
    const auto alice = controller.receive(bytes(pass));
    const auto bob = controller.receive(bytes(pass));
    const auto third = controller.receive(bytes(pass));
    const auto preview = controller.recovery_owners(WalletPurpose::receive, 3, 2, bytes(pass));
    require(preview.size() == 2 && preview[0].index == 3 && controller.state().receive_count == 3,
            "recovery preview does not issue candidates");
    controller.advance_recovery({4, 0}, bytes(pass));
    require(controller.owners().back() == preview.front(), "advancing counters preserves derived owner identity");
    rejects("recovery count rollback", [&] { controller.advance_recovery({3, 0}, bytes(pass)); });
    {
        Node node(directory, params);
        node.mine(alice.owner, now);
        node.mine(bob.owner, now + 1);
        node.mine(third.owner, now + 2);
    }
    require(::chmod(directory.c_str(), 0700) == 0, "private RPC fixture directory");
    rejects("RPC connect without service", [&] { controller.attach_rpc(directory); });
    require(!controller.has_node(), "failed RPC connect does not fall back to direct mode");
    Hash accepted{};
    Transaction copy;
    {
        Service server(directory);
        rejects("direct mode conflicts with running service", [&] { controller.attach_node(directory); }, "already open");
        controller.attach_rpc(directory);
        require(controller.uses_rpc() && controller.info().tip_height == 3 &&
                controller.balance().confirmed == 150 * COIN, "RPC queries use the separately owned node");
        require(controller.history(1, 3).entries.size() == 3 && controller.utxos(2).cursor &&
                controller.pending().entries.empty() && !controller.observe_fees().rate_per_kb,
                "RPC history, UTXOs, pending and fee observation");
        std::size_t recovered = 0;
        const auto recovery = controller.scan_recovery({5, 0}, bytes(pass), [&](const HdRecoveryPage& page) {
            for (const auto& entry : page.addresses) {
                const auto index = entry.address.index;
                require(entry.first_received_height ==
                            (index < 3 ? std::optional<std::uint64_t>{index + 1} : std::nullopt) &&
                        entry.confirmed == (index < 3 ? 50 * COIN : 0),
                        "RPC recovery reports exact histories and balances for issued and unissued owners");
                ++recovered;
            }
        });
        require(recovered == 5 && recovery.observed == HdWalletState{3, 0} &&
                recovery.issued_at_start == HdWalletState{4, 0} && controller.state() == HdWalletState{4, 0},
                "RPC recovery visits explicit bounds without changing issuance");
        const auto review = controller.prepare(recipient, 60 * COIN, 1000, bytes(pass));
        accepted = review.txid;
        require(review.change_amount == 40 * COIN - 1000 && review.input_count == 2 &&
                controller.pending().entries.empty(), "RPC unsigned request authenticated and signed locally");
        const auto anchor = RegtestHdWallet::recovery_owners(vault, bytes(pass),
            WalletPurpose::receive, 0, 1).front().owner;
        const auto record = root / (".cupid-submission-" + hex(anchor));
        const Bytes occupied{1, 2, 3};
        write_file_new(record, occupied);
        rejects("occupied submission file prevents submission", [&] { controller.submit(accepted); },
                "before sending the payment");
        require(read_file(record, occupied.size()) == occupied && controller.pending().entries.empty() &&
                !controller.submission_uncertain(), "failed publication preserves files and leaves node unchanged");
        std::filesystem::remove(record);
        drop_submit_ack = true;
        rejects("lost real submit acknowledgement", [&] { controller.submit(accepted); }, "unresolved");
        require(!drop_submit_ack && controller.has_review() && controller.submission_uncertain(),
                "successful server dispatch without reply retains exact uncertain draft");
        rejects("no automatic resubmission", [&] { controller.submit(accepted); }, "unresolved");
        rejects("no replacement preparation", [&] { controller.prepare(recipient, COIN, 1000, bytes(pass)); });
        controller.detach_node();
        controller.close_vault();
        require(std::filesystem::exists(record) && !controller.has_review(), "closing vault leaves disk record");
        controller.open_vault(vault, bytes(pass));
        require(controller.review() && controller.review()->txid == accepted && controller.submission_uncertain(),
                "reopening vault restores review while offline");
        controller.attach_rpc(directory);
        controller.export_payment(accepted, root / "unresolved.tx");
        copy = decode_transaction(read_file(root / "unresolved.tx", MAX_TX_BYTES));
        require(transaction_id(copy) == accepted && copy.outputs[1].owner == review.change.owner &&
                controller.submission_uncertain(), "exact signed copy preserves tracking");
        require(controller.check_submission(accepted).transaction.status == TransactionStatus::pending &&
                !controller.has_review() && !std::filesystem::exists(record),
                "exact pending ID reconciles and clears the saved submission");

        const auto second = controller.prepare(recipient, 10 * COIN, 3000, bytes(pass));
        require(controller.submit(second.txid) == second.txid && !controller.has_review(),
                "explicit RPC submission acknowledges exact second transaction");
        controller.close_vault();
        controller.open_watch_only(WatchOwners(std::array{alice.owner, bob.owner, third.owner}));
        require(controller.has_watch_only() && !controller.has_vault() &&
                controller.balance().confirmed == 150 * COIN &&
                controller.pending().entries.size() == 2,
                "watch-only queries require no private vault");
        rejects("watch-only cannot sign", [&] { controller.prepare(recipient, COIN, 1000, bytes(pass)); });
        controller.close_watch_only();
        controller.detach_node();
        server.stop();
    }
    {
        Node node(directory, params);
        require(node.pending().size() == 2 && std::any_of(node.pending().begin(), node.pending().end(),
            [&](const auto& tx) { return encode_transaction(tx) == encode_transaction(copy); }),
            "real server persisted exact signed bytes despite lost acknowledgement");
        node.mine(recipient, now + 3);
    }
    {
        Service server(directory);
        controller.attach_rpc(directory);
        controller.open_vault(vault, bytes(pass));
        require(controller.observe_fees().transactions == 2 &&
                controller.history(4, 1).entries.size() == 2, "RPC sees mined payments and historical fees");
        std::size_t spent_only = 0;
        const auto recovered = controller.scan_recovery({4, 0}, bytes(pass), [&](const HdRecoveryPage& page) {
            for (const auto& entry : page.addresses)
                if (entry.first_received_height && entry.confirmed == 0) ++spent_only;
        });
        require(spent_only == 3 && recovered.observed == HdWalletState{3, 0} && recovered.tip_height == 4,
                "RPC recovery includes spent-only receipts after the payments confirm");
        controller.close_vault();
        controller.detach_node();
        server.stop();
    }
}

void check_vault_mutation_binding(const std::filesystem::path& root) {
    const auto vault = root / "mutation-binding.hd";
    const auto foreign = root / "mutation-foreign.hd";
    const auto backup = root / "mutation-backup.hd";
    Controller controller(params);
    controller.create_vault(vault, bytes(pass));
    const auto old_bytes = read_file(vault, 4096);
    controller.receive(bytes(pass));
    const auto approved = TestHdWallet::snapshot(vault, bytes(pass));
    const auto approved_bytes = read_file(vault, 4096);
    TestHdWallet::create(foreign, bytes(pass));
    const auto foreign_bytes = read_file(foreign, 4096);

    for (const auto& substituted : {old_bytes, foreign_bytes}) {
        write_file_atomic(vault, substituted);
        rejects("backup refuses a substituted vault with the same passphrase", [&] {
            controller.backup(backup, bytes(pass), bytes(replacement));
        }, "Vault changed");
        require(!std::filesystem::exists(backup) && read_file(vault, 4096) == substituted,
                "stale open wallet did not publish or modify a vault");
    }
    // Model a replacement after the controller's initial authentication but
    // before the direct backend obtains its own source directory lock.
    Node node(root / "mutation-binding-node", params);
    const auto recipient = KeyPair::generate().owner();
    rejects("fixed-fee reservation rejects a stale envelope", [&] {
        (void)TestHdWallet::prepare_payment(vault, bytes(pass), node, recipient, COIN, 1000,
                                            REGTEST_NETWORK, approved.envelope);
    }, "Vault changed");
    rejects("rate reservation rejects a stale envelope", [&] {
        (void)TestHdWallet::prepare_payment_at_rate(vault, bytes(pass), node, recipient, COIN, 1000,
                                                    REGTEST_NETWORK, approved.envelope);
    }, "Vault changed");
    rejects("economical reservation rejects a stale envelope", [&] {
        (void)TestHdWallet::prepare_payment_economical(vault, bytes(pass), node, recipient, COIN,
            EconomicalPaymentPolicy{1000, 1000, 1000000}, REGTEST_NETWORK, approved.envelope);
    }, "Vault changed");
    require(read_file(vault, 4096) == foreign_bytes, "stale preparation did not consume foreign change");

    write_file_atomic(vault, approved_bytes);
    controller.backup(backup, bytes(pass), bytes(replacement));
    const auto copied = TestHdWallet::snapshot(backup, bytes(replacement));
    require(copied.anchor == approved.anchor && copied.state == approved.state &&
            read_file(vault, 4096) == approved_bytes, "bound backup preserves approved identity and counters");
}

void check_submission_binding(const std::filesystem::path& root) {
    check_vault_mutation_binding(root);
    const auto vault = root / "binding.hd";
    const auto directory = root / "binding-node";
    Controller controller(params);
    controller.create_vault(vault, bytes(pass));
    const auto owner = controller.receive(bytes(pass)).owner;
    const auto record = root / (".cupid-submission-" + hex(owner));
    const auto recipient = KeyPair::generate().owner();
    {
        Node node(directory, params);
        node.mine(owner, now);
    }
    require(::chmod(directory.c_str(), 0700) == 0, "private submission binding fixture directory");
    Service server(directory);
    controller.attach_rpc(directory);
    const auto first = controller.prepare(recipient, COIN, 1000, bytes(pass));
    // An independent wallet operation legitimately advances the encrypted
    // counters after the review was signed. The cached review is now stale.
    const auto issued = TestHdWallet::issue(vault, bytes(pass), WalletPurpose::receive);
    require(issued.index == 1, "independent issuer advanced the authenticated envelope");
    rejects("stale review cannot publish a submission", [&] { controller.submit(first.txid); }, "Vault changed");
    require(!std::filesystem::exists(record) && controller.pending().entries.empty() &&
            controller.has_review() && !controller.submission_uncertain() &&
            TestHdWallet::load(vault, bytes(pass)) == HdWalletState{2, 1},
            "stale submission leaves the node and newly issued counters intact");

    controller.close_vault();
    controller.open_vault(vault, bytes(pass));
    const auto older_envelope = read_file(vault, 4096);
    const auto second = controller.prepare(recipient, COIN, 1000, bytes(pass));
    require(controller.state() == HdWalletState{2, 2}, "new review includes the newer counters");
    drop_submit_ack = true;
    rejects("lose acknowledgement for bound submission", [&] { controller.submit(second.txid); }, "unresolved");
    const auto saved = read_file(record, MAX_TX_BYTES + 1024);
    require(controller.submission_uncertain() && !drop_submit_ack, "signed recovery record survives lost acknowledgement");

    // Simulate restoration of an older same-root encrypted backup while Qt
    // remains open. Neither a positive status nor explicit abandonment may
    // remove the only durable evidence of the missing change reservation.
    write_file_atomic(vault, older_envelope);
    rejects("positive status cannot clear a record using stale counters", [&] {
        (void)controller.check_submission(second.txid);
    }, "Vault changed");
    rejects("abandonment cannot clear a record using stale counters", [&] {
        controller.forget_uncertain();
    }, "Vault changed");
    require(controller.submission_uncertain() && read_file(record, saved.size()) == saved &&
            TestHdWallet::load(vault, bytes(pass)) == HdWalletState{2, 1},
            "stale cleanup preserves the exact signed record and restored vault");

    controller.close_vault();
    controller.open_vault(vault, bytes(pass));
    require(controller.minimum_recovery_counts() == HdWalletState{2, 2} &&
            controller.check_submission(second.txid).transaction.status == TransactionStatus::pending &&
            controller.submission_uncertain(), "reopened backup shows pending status and missing issuance bounds");
    controller.advance_recovery({2, 2}, bytes(pass));
    require(controller.check_submission(second.txid).transaction.status == TransactionStatus::pending &&
            !controller.has_review() && !std::filesystem::exists(record) &&
            TestHdWallet::load(vault, bytes(pass)) == HdWalletState{2, 2},
            "authenticated recovery refreshes the binding and permits exact record cleanup");
    controller.detach_node();
    server.stop();
}

void check_offline_controller(const std::filesystem::path& root) {
    const auto vault = root / "offline.hd";
    const auto directory = root / "offline-node";
    Controller controller;
    controller.create_vault(vault, bytes(pass));
    const auto alice = controller.receive(bytes(pass));
    const auto bob = controller.receive(bytes(pass));
    const auto change = controller.reserve_change(bytes(pass));
    const auto recipient = KeyPair::generate().owner();
    PaymentRequest request;
    {
        Node node(directory, params);
        node.mine(alice.owner, now);
        node.mine(bob.owner, now + 1);
        request = node.prepare_payment(WatchOwners(std::array{alice.owner, bob.owner, change.owner}),
            change.owner, recipient, 60 * COIN, 1000);
    }
    const auto id = inspect_payment_request(request).txid;
    auto wrong = id;
    wrong[0] ^= 1;
    rejects("offline ID substitution", [&] {
        controller.prepare_offline(request, wrong, change.index, recipient, 60 * COIN, 1000, bytes(pass));
    });
    auto forged = request;
    forged.parents[0].outputs[0].amount++;
    rejects("offline forged previous amount", [&] {
        controller.prepare_offline(forged, id, change.index, recipient, 60 * COIN, 1000, bytes(pass));
    });
    auto redirect = request;
    redirect.transaction.outputs[1].owner = recipient;
    const auto redirected_id = transaction_id(redirect.transaction);
    rejects("offline wrong change owner", [&] {
        controller.prepare_offline(redirect, redirected_id, change.index, recipient, 60 * COIN, 1000, bytes(pass));
    });
    const auto review = controller.prepare_offline(request, id, change.index, recipient, 60 * COIN, 1000, bytes(pass));
    require(review.offline && is_zero(review.tip) && review.change.owner == change.owner &&
            review.txid == id && controller.state().change_count == 1 && !controller.has_node(),
            "offline signing authenticates request and uses already issued change without opening Node");
    rejects("offline review cannot submit", [&] { controller.submit(id); }, "only be exported");
    rejects("offline review cannot switch to online", [&] { controller.attach_node(directory); });
    const auto file = root / "offline-signed.tx";
    controller.export_payment(id, file);
    require(!controller.has_review(), "export finishes offline review");
    Node node(directory, params);
    const auto signed_tx = decode_transaction(read_file(file, MAX_TX_BYTES));
    require(node.submit(signed_tx) == id, "independent node validates exact offline signed transaction");
}

void check_large_controller(const std::filesystem::path& root) {
    const auto vault = root / "large.hd", stale = root / "large-stale.hd";
    const auto directory = root / "large-node";
    Controller controller;
    controller.create_vault(vault, bytes(pass));
    const auto low = controller.receive(bytes(pass));
    controller.backup(stale, bytes(pass), bytes(pass));
    controller.advance_recovery({300, 2}, bytes(pass));
    require(controller.owner_count() == 302 && controller.owners().empty() &&
            !controller.has_public_view(), "large vault retains counts without caching its full owner set");
    const auto high = controller.recovery_owners(WalletPurpose::receive, 260, 1, bytes(pass)).front();
    const auto old_change = controller.recovery_owners(WalletPurpose::change, 1, 1, bytes(pass)).front();
    const auto recipient = KeyPair::generate().owner();
    {
        Node node(directory);
        node.mine(low.owner, now);
        node.mine(high.owner, now + 1);
        node.mine(old_change.owner, now + 2);
        for (std::uint64_t height = 4; height <= 102; ++height) node.mine(recipient, now + height);
    }
    controller.attach_node(directory);
    require(controller.can_prepare(), "large direct wallet can prepare before selecting a public page");
    rejects("large wallet never reports an implicit zero balance", [&] { controller.balance(); }, "select an issued");
    controller.select_issued_page(WalletPurpose::receive, 256, 44, bytes(pass));
    require(controller.view_owner_count() == 44 && controller.has_issued_page() &&
            controller.balance().confirmed == 50 * COIN && controller.utxos(1).entries.size() == 1,
            "selected page exposes only its actual funded owner");
    constexpr Amount fee = 1000;
    const auto review = controller.prepare(recipient, 110 * COIN, fee, bytes(pass));
    require(review.input_count == 3 && review.change.index == 2 &&
            review.change_amount == 40 * COIN - fee && controller.state() == HdWalletState{300, 3} &&
            !controller.has_issued_page(), "direct preparation uses all issued pages, not just the displayed page");
    auto wrong = review.txid;
    wrong[0] ^= 1;
    rejects("wrong large wallet review ID", [&] { controller.submit(wrong); }, "review");
    require(controller.submit(review.txid) == review.txid && !controller.has_review(),
            "large direct payment queues the exact reviewed transaction");
    rejects("reserved inputs unavailable", [&] {
        controller.prepare(recipient, 110 * COIN, fee, bytes(pass));
    }, "insufficient");
    require(controller.state() == HdWalletState{300, 4} &&
            RegtestHdWallet::load(vault, bytes(pass)) == controller.state(),
            "failed large-wallet preparation preserves consumed change index");
    controller.detach_node();
    {
        Node node(directory);
        require(node.pending().size() == 1 && transaction_id(node.pending().front()) == review.txid &&
                node.pending().front().outputs[1].owner == review.change.owner,
                "persisted multi-page payment matches the reviewed change");
        node.mine(recipient, now + 103);
    }
    controller.close_vault();
    controller.open_vault(stale, bytes(pass));
    controller.attach_node(directory);
    std::size_t scanned = 0, matches = 0, spent = 0;
    bool saw_high = false, saw_change = false;
    const auto recovered = controller.scan_recovery({300, 4}, bytes(pass), [&](const HdRecoveryPage& page) {
        require(page.addresses.size() <= MAX_HD_EXPORT_PAGE, "controller recovery callback is page bounded");
        for (const auto& item : page.addresses) {
            ++scanned;
            if (!item.first_received_height) continue;
            ++matches;
            if (item.confirmed == 0) ++spent;
            if (item.address.owner == high.owner)
                saw_high = item.first_received_height == 2 && item.confirmed == 0;
            if (item.address.owner == review.change.owner)
                saw_change = item.confirmed == review.change_amount && item.first_received_height == 103;
        }
    });
    require(scanned == 304 && matches == 4 && spent == 3 && saw_high && saw_change &&
            recovered.scanned == HdWalletState{300, 4} && recovered.observed == HdWalletState{261, 3} &&
            recovered.issued_at_start == HdWalletState{1, 0} && controller.state() == HdWalletState{1, 0},
            "recovery finds spent-only high-index addresses without advancing stale counters");
    controller.advance_recovery({300, 4}, bytes(pass));
    require(controller.owner_count() == 304 && !controller.has_public_view(),
            "explicit recovery advancement accepts independently established large bounds");
    controller.detach_node();
    controller.close_vault();
    controller.open_vault(vault, bytes(pass));
    const auto offline_change = controller.reserve_change(bytes(pass));
    require(offline_change.index == 4 && controller.owner_count() == 305, "large vault reserves fresh offline change");
    PaymentRequest request;
    {
        Node node(directory);
        request = node.prepare_payment(WatchOwners(std::array{review.change.owner, offline_change.owner}),
            offline_change.owner, recipient, COIN, fee);
    }
    const auto id = inspect_payment_request(request).txid;
    rejects("large offline signer rejects wrong issued change", [&] {
        controller.prepare_offline(request, id, 3, recipient, COIN, fee, bytes(pass));
    });
    const auto offline = controller.prepare_offline(request, id, offline_change.index, recipient, COIN, fee, bytes(pass));
    require(offline.offline && offline.change == offline_change &&
            offline.change_amount == review.change_amount - COIN - fee &&
            controller.state() == HdWalletState{300, 5}, "offline signing finds issued input beyond the finite owner cap");
    const auto signed_file = root / "large-offline.tx";
    controller.export_payment(id, signed_file);
    {
        Node node(directory);
        require(node.submit(decode_transaction(read_file(signed_file, MAX_TX_BYTES))) == id,
                "node independently accepts large-wallet offline signature");
    }
    require(::chmod(directory.c_str(), 0700) == 0, "private large RPC fixture directory");
    {
        Service server(directory, ConsensusParams{});
        controller.attach_rpc(directory);
        require(controller.uses_rpc() && controller.can_prepare(), "large vault can prepare through bounded manifest RPC");
        const auto prior = controller.state();
        const auto anchor = RegtestHdWallet::recovery_owners(vault, bytes(pass),
            WalletPurpose::receive, 0, 1).front().owner;
        const auto manifest = RegtestHdWallet::export_issued_manifest(vault, bytes(pass), prior, anchor);
        require(manifest.size() == 305 && manifest[260] == high &&
                manifest.back() == offline_change, "manifest includes every issued owner from one authenticated snapshot");
        rejects("manifest stale counts", [&] {
            (void)RegtestHdWallet::export_issued_manifest(vault, bytes(pass), {300, 4}, anchor);
        });
        rejects("manifest mismatched identity", [&] {
            (void)RegtestHdWallet::export_issued_manifest(vault, bytes(pass), prior, recipient);
        });
        rejects("RPC rejects reserved inputs", [&] {
            controller.prepare(recipient, COIN, fee, bytes(pass));
        }, "request rejected");
        require(controller.state() == HdWalletState{300, 6} &&
                RegtestHdWallet::load(vault, bytes(pass)) == controller.state(),
                "failed RPC selection keeps the consumed change index");
        controller.select_issued_page(WalletPurpose::change, 2, 1, bytes(pass));
        require(controller.balance().confirmed == review.change_amount &&
                controller.utxos(1).entries.front().reserved, "large vault can use finite RPC inspection pages");
        std::size_t rpc_scanned = 0, rpc_matches = 0, rpc_spent = 0;
        bool rpc_high = false, rpc_change = false;
        const auto rpc_recovered = controller.scan_recovery({300, 5}, bytes(pass), [&](const HdRecoveryPage& page) {
            require(page.addresses.size() <= MAX_HD_EXPORT_PAGE, "RPC recovery is page bounded");
            for (const auto& entry : page.addresses) {
                ++rpc_scanned;
                if (!entry.first_received_height) continue;
                ++rpc_matches;
                if (entry.confirmed == 0) ++rpc_spent;
                if (entry.address.owner == high.owner)
                    rpc_high = entry.first_received_height == 2 && entry.confirmed == 0;
                if (entry.address.owner == review.change.owner)
                    rpc_change = entry.first_received_height == 103 && entry.confirmed == review.change_amount;
            }
        });
        require(rpc_scanned == 305 && rpc_matches == 4 && rpc_spent == 3 && rpc_high && rpc_change &&
                rpc_recovered.tip == recovered.tip && rpc_recovered.observed == recovered.observed &&
                rpc_recovered.scanned == HdWalletState{300, 5} &&
                rpc_recovered.issued_at_start == HdWalletState{300, 6} && controller.state() == HdWalletState{300, 6},
                "RPC recovery covers multiple owner and block pages, including reserved and spent-only outputs");
        controller.detach_node();
        server.stop();
    }
    {
        Node node(directory);
        node.mine(recipient, now + 104);
    }
    {
        Service server(directory, ConsensusParams{});
        controller.attach_rpc(directory);
        controller.clear_issued_page();
        require(controller.can_prepare() && !controller.has_public_view(),
                "RPC payment needs no whole-wallet display");
        controller.select_issued_page(WalletPurpose::receive, 0, 1, bytes(pass));
        require(controller.balance().confirmed == 0, "displayed page has no available coins");
        const auto selected_tip = controller.info().tip;
        const EconomicalPaymentPolicy policy{1000, 2000, 100000, 0, 2, false};
        const auto online = controller.prepare_economical(recipient, COIN, policy, bytes(pass), [&](const PaymentReview& preview) {
            require(preview.fee == quote_fee(1, 2, 1000).fee && preview.rate_per_kb == 1000 &&
                    preview.tip == selected_tip && preview.policy == policy && preview.excess_fee == 0,
                    "large RPC returns a tip-bound economical quote");
            return true;
        });
        require(online && online->change.index == 6 && online->input_count == 1 &&
                online->change_amount == offline.change_amount - COIN - online->fee &&
                !controller.has_issued_page(), "large RPC preparation selects outside the displayed page");
        require(controller.submit(online->txid) == online->txid &&
                controller.state() == HdWalletState{300, 7},
                "independent RPC node accepts reviewed large-wallet signature");
        controller.close_vault();
        const auto over_cap = root / "over-cap.hd";
        controller.create_vault(over_cap, bytes(pass));
        controller.advance_recovery({1024, 0}, bytes(pass));
        require(!controller.can_prepare(), "RPC needs room for a fresh change owner");
        rejects("RPC rejects oversized wallet before reservation", [&] {
            controller.prepare(recipient, COIN, fee, bytes(pass));
        }, "1024 owners");
        require(RegtestHdWallet::load(over_cap, bytes(pass)) == HdWalletState{1024, 0},
                "oversized RPC request leaves counters unchanged");
        controller.close_vault();
        controller.detach_node();
        server.stop();
    }
}

template<class Widget>
Widget& widget(WalletWindow& window, const char* name) {
    auto* result = window.findChild<Widget*>(QString::fromLatin1(name));
    if (!result) throw Error(std::string("missing wallet widget: ") + name);
    return *result;
}

void password_click(WalletWindow& window, QPushButton& button, std::string_view value = pass) {
    bool answered = false;
    QTimer::singleShot(0, &window, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) return;
        auto* input = dialog->findChild<QLineEdit*>(QStringLiteral("passphrase"));
        if (!input || input->echoMode() != QLineEdit::Password) {
            dialog->reject();
            return;
        }
        input->setText(QString::fromLatin1(value.data(), static_cast<qsizetype>(value.size())));
        answered = true;
        dialog->accept();
    });
    button.click();
    require(answered, "wallet uses an obscured passphrase dialog");
}

void check_widgets(const std::filesystem::path& root) {
    WalletWindow window;
    window.show();
    QApplication::processEvents();
    auto& receive = widget<QPushButton>(window, "receiveNew");
    auto& prepare = widget<QPushButton>(window, "paymentPrepare");
    auto& submit = widget<QPushButton>(window, "paymentSubmit");
    auto& balance = widget<QLabel>(window, "balanceText");
    require(!receive.isEnabled() && !prepare.isEnabled() && !submit.isEnabled(),
            "private actions are disabled until required local state is open");
    widget<QLineEdit>(window, "vaultPath").setText(QString::fromStdString((root / "original.hd").string()));
    password_click(window, widget<QPushButton>(window, "vaultOpen"));
    require(receive.isEnabled() && !prepare.isEnabled(), "vault supports receiving without a node");
    password_click(window, receive);
    const auto received = widget<QLineEdit>(window, "receiveAddress").text().toStdString();
    require(!is_zero(parse_address(received, REGTEST_NETWORK)) &&
            RegtestHdWallet::load(root / "original.hd", bytes(pass)).receive_count == 4,
            "receive widget displays a persisted regtest address");
    widget<QLineEdit>(window, "nodePath").setText(QString::fromStdString((root / "node").string()));
    widget<QPushButton>(window, "nodeConnect").click();
    require(prepare.isEnabled() && !submit.isEnabled() && balance.text().contains(QStringLiteral("150.00000000")) &&
            widget<QTableWidget>(window, "utxoTable").rowCount() == 3,
            "node connection displays real wallet balance and UTXOs");
    const auto prior = RegtestHdWallet::load(root / "original.hd", bytes(pass));
    widget<QLineEdit>(window, "paymentRecipient").setText(QString::fromStdString(address(KeyPair::generate().owner())));
    widget<QLineEdit>(window, "paymentAmount").setText(QStringLiteral("1"));
    widget<QLineEdit>(window, "paymentFee").setText(QStringLiteral("0.00001000"));
    bool rejected = false;
    QTimer::singleShot(0, &window, [&] {
        auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        if (!dialog) return;
        rejected = dialog->defaultButton() == dialog->button(QMessageBox::No);
        dialog->done(QMessageBox::No);
    });
    prepare.click();
    require(rejected && !submit.isEnabled() && RegtestHdWallet::load(root / "original.hd", bytes(pass)) == prior,
            "default-No payment confirmation can be cancelled before signing or issuance");
    auto& prepare_rate = widget<QPushButton>(window, "paymentPrepareRate");
    require(prepare_rate.isEnabled(), "connected funded wallet exposes rate preparation");
    widget<QPushButton>(window, "nodeDisconnect").click();
    require(!prepare.isEnabled() && !prepare_rate.isEnabled() && receive.isEnabled(),
            "disconnect releases the node and disables online payment preparation");
    Node reopened(root / "node");
    require(reopened.pending().size() == 2, "GUI disconnect releases exclusive lock without changing pending state");

    auto& rotate = widget<QPushButton>(window, "vaultRotate");
    require(rotate.isEnabled(), "an unlocked vault supports offline passphrase rotation");
    const auto vault = root / "original.hd";
    const auto prior_rotation = RegtestHdWallet::snapshot(vault, bytes(pass));
    int steps = 0;
    QTimer rotation;
    QObject::connect(&rotation, &QTimer::timeout, &window, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) return;
        if (auto* message = qobject_cast<QMessageBox*>(dialog)) {
            const bool accept = steps == 0 && message->defaultButton() == message->button(QMessageBox::No);
            if (accept) ++steps;
            message->done(accept ? QMessageBox::Yes : QMessageBox::No);
            return;
        }
        auto* secret = dialog->findChild<QLineEdit*>("passphrase");
        auto* verification = dialog->findChild<QLineEdit*>("passphraseConfirm");
        if (!secret || !verification || secret->echoMode() != QLineEdit::Password ||
            (steps != 1 && steps != 2) || verification->isVisible() != (steps == 2)) {
            dialog->reject();
            return;
        }
        const auto value = steps == 1 ? pass : replacement;
        const auto input = QString::fromLatin1(value.data(), static_cast<qsizetype>(value.size()));
        secret->setText(input);
        if (steps == 2) verification->setText(input);
        ++steps;
        dialog->accept();
    });
    rotation.start(10);
    rotate.click();
    rotation.stop();
    const auto after_rotation = RegtestHdWallet::snapshot(vault, bytes(replacement));
    require(steps == 3 && prior_rotation.anchor == after_rotation.anchor &&
            prior_rotation.state == after_rotation.state && prior_rotation.envelope != after_rotation.envelope,
            "Qt rotation changes the encrypted envelope and preserves the open vault identity and counters");
    rejects("old passphrase cannot unlock the rotated vault",
            [&] { RegtestHdWallet::snapshot(vault, bytes(pass)); });
    rejects("stale open Qt envelope refuses an in-place change", [&] {
        RegtestHdWallet::rotate_passphrase(vault, bytes(replacement), bytes(pass), REGTEST_NETWORK,
                                           prior_rotation.envelope);
    }, "changed");
    require(RegtestHdWallet::snapshot(vault, bytes(replacement)) == after_rotation,
            "failed stale rotation leaves the current envelope intact");
    password_click(window, receive, replacement);
    require(RegtestHdWallet::load(vault, bytes(replacement)).receive_count == prior_rotation.state.receive_count + 1,
            "the same wallet window can still issue addresses after rotating its passphrase");
}

void check_rpc_widgets(const std::filesystem::path& root) {
    Service server(root / "rpc-node");
    WalletWindow window;
    window.show();
    QApplication::processEvents();
    widget<QLineEdit>(window, "nodePath").setText(QString::fromStdString((root / "rpc-node").string()));
    widget<QPushButton>(window, "rpcConnect").click();
    require(!widget<QPushButton>(window, "nodeConnect").isEnabled() &&
            widget<QPushButton>(window, "nodeDisconnect").isEnabled(),
            "RPC widget connects without direct node access");
    widget<QLineEdit>(window, "vaultPath").setText(QString::fromStdString((root / "rpc.hd").string()));
    password_click(window, widget<QPushButton>(window, "vaultOpen"));
    require(widget<QLabel>(window, "balanceText").text().contains(QStringLiteral("Selected height: 4")) &&
            widget<QPushButton>(window, "paymentPrepare").isEnabled() &&
            widget<QPushButton>(window, "recoveryScan").isEnabled(),
            "RPC GUI exposes the selected chain, payment preparation and recovery scan");
    auto& estimate_button = widget<QPushButton>(window, "feeEstimate");
    require(estimate_button.isEnabled(), "connected RPC wallet can query confirmation evidence");
    auto& rate_input = widget<QLineEdit>(window, "paymentRate");
    rate_input.setText(QStringLiteral("777"));
    QTimer::singleShot(0, &window, [&] {
        if (auto* dialog = qobject_cast<QInputDialog*>(QApplication::activeModalWidget())) {
            dialog->setIntValue(3);
            dialog->accept();
        }
    });
    estimate_button.click();
    const auto evidence = widget<QLabel>(window, "feeEvidence").text();
    require(evidence.contains(QStringLiteral("No estimate:")) && evidence.contains(QStringLiteral("Target: 3 blocks")) &&
            rate_input.text() == QStringLiteral("777"), "sparse RPC estimate does not overwrite an explicit rate");
    const auto prior_rate = RegtestHdWallet::load(root / "rpc.hd", bytes(pass));
    auto& prepare_rate = widget<QPushButton>(window, "paymentPrepareRate");
    require(prepare_rate.isEnabled(), "funded RPC wallet exposes rate preparation");
    widget<QLineEdit>(window, "paymentRecipient").setText(QString::fromStdString(address(KeyPair::generate().owner())));
    widget<QLineEdit>(window, "paymentAmount").setText(QStringLiteral("1"));
    widget<QLineEdit>(window, "paymentRate").setText(QStringLiteral("1000"));
    int rate_dialogs = 0;
    bool exact_declined = false;
    QTimer rate_answer;
    QObject::connect(&rate_answer, &QTimer::timeout, &window, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) return;
        if (auto* message = qobject_cast<QMessageBox*>(dialog)) {
            if (rate_dialogs == 0) { ++rate_dialogs; message->done(QMessageBox::Yes); return; }
            if (rate_dialogs == 2) {
                ++rate_dialogs;
                exact_declined = message->defaultButton() == message->button(QMessageBox::No) &&
                    message->text().contains(QStringLiteral("Fee:")) &&
                    message->text().contains(QStringLiteral("Transaction ID:")) &&
                    message->text().contains(QStringLiteral("Framed size:"));
                message->done(QMessageBox::No);
                return;
            }
        } else if (rate_dialogs == 1) {
            if (auto* input = dialog->findChild<QLineEdit*>(QStringLiteral("passphrase"))) {
                ++rate_dialogs;
                input->setText(QString::fromLatin1(pass.data(), static_cast<qsizetype>(pass.size())));
                dialog->accept();
                return;
            }
        }
        dialog->reject();
    });
    rate_answer.start(10);
    prepare_rate.click();
    rate_answer.stop();
    require(rate_dialogs == 3 && exact_declined && !widget<QPushButton>(window, "paymentSubmit").isEnabled() &&
            RegtestHdWallet::load(root / "rpc.hd", bytes(pass)).change_count == prior_rate.change_count + 1,
            "Qt asks for exact fee and ID approval before signing a rate quote; rejection consumes only change");
    auto& assess = widget<QPushButton>(window, "utxoAssess");
    require(assess.isEnabled(), "connected public UTXO view supports fee classification");
    int assessments = 0;
    QTimer assess_answer;
    QObject::connect(&assess_answer, &QTimer::timeout, &window, [&] {
        if (auto* dialog = qobject_cast<QInputDialog*>(QApplication::activeModalWidget())) {
            dialog->setTextValue(assessments++ == 0 ? QStringLiteral("1000") : QStringLiteral("2000"));
            dialog->accept();
        }
    });
    assess_answer.start(10);
    assess.click();
    assess_answer.stop();
    require(assessments == 2 && widget<QLabel>(window, "utxoFeeState").text().contains(QStringLiteral("0.00010766")) &&
            widget<QTableWidget>(window, "utxoTable").columnCount() == 11,
            "Qt UTXO assessment shows explicit ML-DSA economic thresholds");
    const auto prior_policy = RegtestHdWallet::load(root / "rpc.hd", bytes(pass));
    auto& economical = widget<QPushButton>(window, "paymentPrepareEconomical");
    require(economical.isEnabled(), "connected funded RPC wallet exposes economical preparation");
    int policy_dialogs = 0;
    bool policy_declined = false;
    QTimer policy_answer;
    QObject::connect(&policy_answer, &QTimer::timeout, &window, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) return;
        if (auto* future = dialog->findChild<QLineEdit*>(QStringLiteral("policyFutureRate"))) {
            if (policy_dialogs != 0) { dialog->reject(); return; }
            ++policy_dialogs;
            future->setText(QStringLiteral("2000"));
            dialog->findChild<QLineEdit*>(QStringLiteral("policyMaxFee"))->setText(QStringLiteral("0.001"));
            dialog->accept();
            return;
        }
        if (auto* input = dialog->findChild<QLineEdit*>(QStringLiteral("passphrase"))) {
            if (policy_dialogs != 1) { dialog->reject(); return; }
            ++policy_dialogs;
            input->setText(QString::fromLatin1(pass.data(), static_cast<qsizetype>(pass.size())));
            dialog->accept();
            return;
        }
        if (auto* message = qobject_cast<QMessageBox*>(dialog)) {
            ++policy_dialogs;
            policy_declined = message->defaultButton() == message->button(QMessageBox::No) &&
                message->text().contains(QStringLiteral("Extra no-change fee:")) &&
                message->text().contains(QStringLiteral("Fee cap:")) &&
                message->text().contains(QStringLiteral("Transaction ID:")) &&
                !message->detailedText().isEmpty();
            message->done(QMessageBox::No);
            return;
        }
        dialog->reject();
    });
    policy_answer.start(10);
    economical.click();
    policy_answer.stop();
    require(policy_dialogs == 3 && policy_declined && !widget<QPushButton>(window, "paymentSubmit").isEnabled() &&
            RegtestHdWallet::load(root / "rpc.hd", bytes(pass)).change_count == prior_policy.change_count + 1,
            "Qt policy review exposes exact fee, excess, limits and inputs before signing; decline only reserves change");
    widget<QPushButton>(window, "nodeDisconnect").click();
    require(!widget<QPushButton>(window, "paymentPrepare").isEnabled() && !estimate_button.isEnabled(),
            "RPC disconnect disables payment and confirmation evidence queries");
    server.stop();
}

void check_omitted_history_widgets(const std::filesystem::path& root) {
    const auto directory = root / "partial-rpc";
    const auto vault = root / "partial-rpc.chd";
    const ConsensusParams rules;
    RegtestHdWallet::create(vault, bytes(pass));
    const auto receiving = RegtestHdWallet::issue(vault, bytes(pass), WalletPurpose::receive);
    Block omitted;
    {
        Node node(directory, rules, ChainstateMode::persistent_branches);
        node.mine(receiving.owner, rules.genesis_timestamp + 1);
        omitted = node.mine(receiving.owner, rules.genesis_timestamp + 2);
        node.mine(receiving.owner, rules.genesis_timestamp + 3);
    }
    { Node node(directory, rules, ChainstateMode::block_metadata); }
    RestartAnchor anchor;
    { Node node(directory, rules, ChainstateMode::separate_bodies); anchor = node.restart_anchor(); }
    {
        Database db(directory);
        Bytes arrival;
        append_integer(arrival, 2, 8);
        const auto marker = tagged_hash_parts("CupidCoin/chainstate-body-omission/v1",
            {arrival, id(omitted), block_body_checksum(encode_block(omitted))});
        db.execute("UPDATE block_bodies SET body=NULL,omitted=" + blob(marker) + " WHERE arrival=2");
    }

    QProcess service;
    const auto core = QApplication::applicationDirPath() + QStringLiteral("/cupidcoin");
    const auto endpoint = runtime_test::free_endpoint("127.0.0.1");
    service.start(core, {"--network", "regtest", "--datadir", QString::fromStdString(directory.string()),
        "--restart-anchor", QString::fromStdString(std::to_string(anchor.blocks) + ':' + hex(anchor.digest)),
        "--allow-omitted-bodies", "run", "--listen", QString::fromStdString(endpoint.to_string()), "--local-rpc"});
    require(service.waitForStarted(5000) && service.waitForReadyRead(5000) &&
            service.readLine().startsWith("Running regtest"),
            "wallet fixture starts a real RPC node on its authenticated prefix");

    WalletWindow window;
    window.show();
    QApplication::processEvents();
    widget<QLineEdit>(window, "nodePath").setText(QString::fromStdString(directory.string()));
    widget<QPushButton>(window, "rpcConnect").click();
    widget<QLineEdit>(window, "vaultPath").setText(QString::fromStdString(vault.string()));
    password_click(window, widget<QPushButton>(window, "vaultOpen"));
    const auto missing_id = QString::fromStdString(hex(id(omitted)));
    const auto balance = widget<QLabel>(window, "balanceText").text();
    require(balance.contains(QStringLiteral("Selected height: 3")) &&
            widget<QTableWidget>(window, "utxoTable").rowCount() == 3,
            "wallet refresh keeps verified balance and UTXOs available");
    require(widget<QTableWidget>(window, "historyTable").rowCount() == 0 &&
            widget<QLabel>(window, "historyRange").text().contains(missing_id),
            "missing confirmed history displays the required block without a partial page");
    widget<QPushButton>(window, "historyLatest").click();
    require(widget<QLabel>(window, "historyRange").text().contains(missing_id),
            "refreshing history alone keeps its specific unavailability");
    widget<QPushButton>(window, "feeObserve").click();
    require(widget<QLabel>(window, "feeEvidence").text().contains(missing_id) &&
            widget<QLabel>(window, "balanceText").text() == balance &&
            widget<QTableWidget>(window, "utxoTable").rowCount() == 3,
            "fee observation reports the omission without clearing other wallet views");
    widget<QPushButton>(window, "nodeDisconnect").click();
    service.terminate();
    require(service.waitForFinished(5000) && service.exitStatus() == QProcess::NormalExit &&
            service.exitCode() == 0, "authenticated RPC node stops normally");
}

void submission_child(const std::filesystem::path& root) {
    require(std::cin.get() == 'g', "parent starts the disposable payment");
    Controller wallet;
    wallet.open_vault(root / "crash.hd", bytes(pass));
    wallet.attach_rpc(root / "crash-node");
    const auto review = wallet.prepare(Hash{0xa5}, COIN, 1000, bytes(pass));
    wallet.submit(review.txid);
    throw Error("submitter survived the test interruption");
}

QByteArray recovery_cli(const std::filesystem::path& directory, const QStringList& args,
        bool success = true, std::string_view secret = pass, const QString& network = QStringLiteral("regtest")) {
    QProcess child;
    const auto executable = std::filesystem::path(QApplication::applicationFilePath().toStdString())
                                .parent_path() / "cupidcoin";
    QStringList command{QStringLiteral("--network"), network, QStringLiteral("--datadir"),
                        QString::fromStdString(directory.string()), QStringLiteral("--passphrase-fd"), QStringLiteral("0")};
    command.append(args);
    child.start(QString::fromStdString(executable.string()), command);
    require(child.waitForStarted(5000), "started wallet CLI");
    const auto input = QByteArray(secret.data(), static_cast<qsizetype>(secret.size())) + '\n';
    require(child.write(input) == input.size(), "supplied disposable CLI passphrase");
    child.closeWriteChannel();
    require(child.waitForFinished(30000) && child.exitStatus() == QProcess::NormalExit &&
            (child.exitCode() == 0) == success,
            "wallet CLI returned unexpected status: " + child.readAllStandardError().toStdString());
    return child.readAllStandardOutput().trimmed();
}

void check_killed_submitter(const std::filesystem::path& root) {
    const auto vault = root / "crash.hd";
    const auto backup = root / "crash-backup.hd";
    const auto stale = root / "crash-restored.hd";
    const auto directory = root / "crash-node";
    {
        Controller wallet;
        wallet.create_vault(vault, bytes(pass));
        const auto address = wallet.receive(bytes(pass));
        wallet.backup(backup, bytes(pass), bytes(replacement));
        (void)wallet.receive(bytes(pass)); // Issued but never funded.
        (void)wallet.reserve_change(bytes(pass)); // Issued but never used.
        Node node(directory, params);
        node.mine(address.owner, now);
    }
    require(::chmod(directory.c_str(), 0700) == 0, "private crash fixture directory");
    {
        Service server(directory);
        QProcess child;
        child.start(QApplication::applicationFilePath(),
                    {QStringLiteral("--submission-child"), QString::fromStdString(root.string())});
        require(child.waitForStarted(5000) && child.processId() > 0, "started a separate wallet process");
        interrupt_submitter = static_cast<pid_t>(child.processId());
        require(child.write("g", 1) == 1, "child submission released after installing the interruption");
        child.closeWriteChannel();
        const auto stopped = child.waitForFinished(20000);
        const auto interrupted = interrupt_submitter.exchange(0);
        require(stopped && interrupted == 0 && child.exitStatus() == QProcess::CrashExit,
                "wallet process killed after node admission and before acknowledgement");
        server.stop();
    }

    const auto anchor = RegtestHdWallet::recovery_owners(vault, bytes(pass),
        WalletPurpose::receive, 0, 1).front().owner;
    const auto record_path = root / (".cupid-submission-" + hex(anchor));
    const auto record = read_file(record_path, MAX_TX_BYTES + 1024);
    const auto cli_directory = root / "offline-recovery-cli-node";
    const auto qvault = QString::fromStdString(vault.string());
    const auto qstale = QString::fromStdString(stale.string());
    auto damaged = record;
    damaged.back() ^= 1;
    write_file_atomic(record_path, damaged);
    Controller recovered;
    rejects("corrupt submission record is rejected", [&] { recovered.open_vault(vault, bytes(pass)); },
            "checksum mismatch");
    require(!recovered.has_vault() && read_file(record_path, damaged.size()) == damaged,
            "failed recovery preserves the record bytes");
    (void)recovery_cli(cli_directory, {"hd-address", qvault, "receive"}, false);
    require(read_file(record_path, damaged.size()) == damaged,
            "CLI issuance fails closed on a corrupt graphical recovery record");
    constexpr auto counts_offset = 8 + 4 * Hash{}.size() + sizeof(std::uint32_t) + sizeof(Amount);
    for (const auto offset : {counts_offset, counts_offset + sizeof(std::uint32_t)}) {
        auto invalid = record;
        // A valid checksum cannot excuse an out-of-range receive count or a
        // change count excluding the reservation.
        std::fill_n(invalid.begin() + offset, sizeof(std::uint32_t), offset == counts_offset ? 0xff : 0);
        invalid.resize(invalid.size() - Hash{}.size());
        const auto checksum = tagged_hash("CupidCoin/wallet-submission/v2", invalid);
        invalid.insert(invalid.end(), checksum.begin(), checksum.end());
        write_file_atomic(record_path, invalid);
        rejects("invalid recorded issuance bound", [&] { recovered.open_vault(vault, bytes(pass)); },
                "Invalid issuance bounds");
        require(!recovered.has_vault() && read_file(record_path, invalid.size()) == invalid,
                "invalid bounds leave the recovery record intact");
    }
    // Convert the actual saved transaction to the previous record format.
    // V1 retains the change reservation, but cannot establish receive bounds.
    auto legacy = record;
    require(legacy.at(6) == 2, "new submissions use record version two");
    legacy[6] = 1;
    legacy.erase(legacy.begin() + counts_offset,
                 legacy.begin() + counts_offset + 2 * sizeof(std::uint32_t));
    legacy.resize(legacy.size() - Hash{}.size());
    const auto legacy_checksum = tagged_hash("CupidCoin/wallet-submission/v1", legacy);
    legacy.insert(legacy.end(), legacy_checksum.begin(), legacy_checksum.end());
    write_file_atomic(record_path, legacy);
    {
        Controller older;
        older.restore(backup, bytes(replacement), stale, bytes(pass));
        require(older.submission_uncertain() && older.state() == HdWalletState{1, 0} &&
                older.minimum_recovery_counts() == HdWalletState{1, 2} &&
                older.review()->change.index == 1, "legacy record establishes only the saved change reservation");
        rejects("legacy record cannot be abandoned before recording change", [&] { older.forget_uncertain(); },
                "Advance recovery counts");
        older.export_payment(older.review()->txid, root / "legacy-crash-copy.tx");
    }
    const auto legacy_inspected = QJsonDocument::fromJson(
        recovery_cli(cli_directory, {"hd-submission", qstale})).object();
    require(legacy_inspected.value("minimum").toObject().value("receive_count").toInt() == 1 &&
            legacy_inspected.value("minimum").toObject().value("change_count").toInt() == 2,
            "CLI shares the legacy record's change-only recovery floor");
    write_file_atomic(record_path, record);
    {
        Controller older;
        older.open_vault(stale, bytes(pass));
        require(older.submission_uncertain() && older.state() == HdWalletState{1, 0} &&
                older.minimum_recovery_counts() == HdWalletState{2, 2} &&
                older.review()->change.index == 1, "stale backup recovers both saved issuance counters");
        rejects("cannot abandon the only record of issued change", [&] { older.forget_uncertain(); },
                "Advance recovery counts");
        rejects("cannot advance below the saved change reservation",
                [&] { older.advance_recovery({2, 1}, bytes(pass)); });
        rejects("cannot advance below the unfunded receive reservation",
                [&] { older.advance_recovery({1, 2}, bytes(pass)); });
        rejects("cannot issue while recovery is unresolved", [&] { older.reserve_change(bytes(pass)); });
        require(older.submission_uncertain() && read_file(record_path, record.size()) == record &&
                RegtestHdWallet::load(stale, bytes(pass)).change_count == 0,
                "rejected recovery preserves both encrypted counters and the exact signed record");
    }
    recovered.open_vault(vault, bytes(pass));
    require(recovered.submission_uncertain() && !recovered.has_node() && recovered.review()->amount == COIN,
            "a new offline wallet recovers the saved payment after process loss");
    const auto id = recovered.review()->txid;
    const auto qid = QString::fromStdString(hex(id));
    const auto saved = root / "crash-copy.tx";
    recovered.export_payment(id, saved);
    const auto inspected = QJsonDocument::fromJson(recovery_cli(cli_directory, {"hd-submission", qstale})).object();
    require(inspected.value("status").toString() == "unresolved" && inspected.value("txid").toString() == qid &&
            inspected.value("current").toObject().value("receive_count").toInt() == 1 &&
            inspected.value("minimum").toObject().value("receive_count").toInt() == 2 &&
            inspected.value("minimum").toObject().value("change_count").toInt() == 2,
            "CLI shows the exact graphical submission and both stale-backup recovery floors");
    const auto qexport = QString::fromStdString((root / "cli-crash-copy.tx").string());
    (void)recovery_cli(cli_directory, {"hd-export-submission", qstale, qid, qexport});
    require(read_file(root / "cli-crash-copy.tx", MAX_TX_BYTES) == read_file(saved, MAX_TX_BYTES),
            "CLI and Qt export identical signed bytes");
    (void)recovery_cli(cli_directory, {"hd-export-submission", qstale, qid, qexport}, false);
    const auto before = read_file(stale, 4096);
    (void)recovery_cli(cli_directory, {"hd-address", qstale, "receive"}, false);
    (void)recovery_cli(cli_directory, {"hd-address", qstale, "change"}, false);
    (void)recovery_cli(cli_directory, {"hd-advance-recovery", qstale, "1", "2"}, false);
    (void)recovery_cli(cli_directory, {"hd-abandon-submission", qstale, qid}, false);
    require(read_file(stale, 4096) == before && read_file(record_path, record.size()) == record &&
            !std::filesystem::exists(cli_directory), "failed offline CLI operations preserve both records without opening chainstate");
    const auto elsewhere = root / "elsewhere";
    std::filesystem::create_directory(elsewhere);
    rejects("cannot silently copy unresolved vault away from its record", [&] {
        TestHdWallet::backup(stale, bytes(pass), elsewhere / "stale.hd", bytes(pass));
    });
    require(!std::filesystem::exists(elsewhere / "stale.hd"), "cross-directory backup did not publish");
    require(read_file(saved, MAX_TX_BYTES) == read_file(root / "legacy-crash-copy.tx", MAX_TX_BYTES),
            "both submission record versions export identical signed bytes");
    const auto empty_node = root / "empty-crash-observer";
    std::filesystem::create_directory(empty_node);
    std::filesystem::permissions(empty_node, std::filesystem::perms::owner_all);
    recovered.attach_node(empty_node);
    const auto absent = recovered.check_submission(id);
    require(absent.transaction.status == TransactionStatus::unknown && absent.inputs == PaymentInputState::missing &&
            recovered.submission_uncertain() && read_file(record_path, record.size()) == record,
            "missing inputs preserve the exact recovery record");
    recovered.detach_node();
    recovered.close_vault();
    {
        Service observer(empty_node, ConsensusParams{});
        WalletWindow window;
        window.show();
        QApplication::processEvents();
        widget<QLineEdit>(window, "vaultPath").setText(QString::fromStdString(vault.string()));
        password_click(window, widget<QPushButton>(window, "vaultOpen"));
        widget<QLineEdit>(window, "nodePath").setText(QString::fromStdString(empty_node.string()));
        widget<QPushButton>(window, "rpcConnect").click();
        auto& check = widget<QPushButton>(window, "paymentCheck");
        check.click();
        require(check.isEnabled() && widget<QLabel>(window, "walletStatus").text().contains(
                    QStringLiteral("input is missing")) && read_file(record_path, record.size()) == record,
                "the graphical recovery action reports a missing input and retains the payment");
        observer.stop();
    }
    {
        Node node(directory, params);
        require(node.pending().size() == 1 &&
                read_file(saved, MAX_TX_BYTES) == encode_transaction(node.pending().front()),
                "recovered signed bytes exactly match the durable node submission");
        PaymentRequest unsigned_request{node.pending().front(),
            {node.block(node.chain().active_id(1)).transactions.front()}, PaymentRequestMode::multi_owner};
        for (auto& input : unsigned_request.transaction.inputs) {
            input.public_key.clear();
            input.signature.clear();
        }
        const auto intent = inspect_payment_request(unsigned_request);
        require(intent.txid == id, "unsigned request reproduces the saved payment ID");
        rejects("shared signing refuses unresolved submission even on current vault", [&] {
            (void)TestHdWallet::sign_payment(vault, bytes(pass), unsigned_request, 1, id,
                intent.intent.recipient, intent.intent.amount, intent.intent.fee);
        }, "unresolved submission");
        rejects("shared preparation refuses unresolved submission", [&] {
            (void)TestHdWallet::prepare_payment(vault, bytes(pass), node, Hash{0xa8}, COIN, 1000);
        }, "unresolved submission");
        rejects("legacy spend session refuses unresolved submission", [&] {
            (void)TestHdWallet::begin_spend(vault, bytes(pass));
        }, "unresolved submission");
        rejects("offline spend session refuses unresolved submission", [&] {
            (void)TestHdWallet::resume_spend(vault, bytes(pass), 1);
        }, "unresolved submission");
        node.mine(Hash{0xa6}, now + 1);
        for (std::uint64_t i = 0; i < MAX_HISTORY_BLOCKS; ++i) node.mine(Hash{0xa6}, now + 2 + i);
        require(node.transaction_status(id).status == TransactionStatus::confirmed &&
                node.chain().tip_header().height > MAX_HISTORY_BLOCKS + 1,
                "direct status sees the exact payment beyond the recent history window");
    }
    {
        Service server(directory);
        WalletWindow window;
        window.show();
        QApplication::processEvents();
        widget<QLineEdit>(window, "vaultPath").setText(QString::fromStdString(stale.string()));
        password_click(window, widget<QPushButton>(window, "vaultOpen"));
        require(widget<QPushButton>(window, "recoveryAdvance").isEnabled() &&
                !widget<QPushButton>(window, "paymentDiscard").isEnabled() &&
                !widget<QPushButton>(window, "receiveNew").isEnabled() &&
                widget<QPlainTextEdit>(window, "paymentReview").toPlainText().contains(
                    QStringLiteral("at least 2 receiving and 2 change addresses")),
                "Qt exposes the recorded bounds while blocking abandonment and issuance");
        widget<QLineEdit>(window, "nodePath").setText(QString::fromStdString(directory.string()));
        widget<QPushButton>(window, "rpcConnect").click();
        auto& check = widget<QPushButton>(window, "paymentCheck");
        check.click();
        require(check.isEnabled() && widget<QLabel>(window, "walletStatus").text().contains(
                    QStringLiteral("Advance recovery counts")) &&
                read_file(record_path, record.size()) == record,
                "Qt reports confirmation without deleting missing issuance evidence");
        server.stop();
    }
    {
        Controller older(params);
        older.open_vault(stale, bytes(pass));
        older.attach_node(directory);
        require(older.check_submission(id).transaction.status == TransactionStatus::confirmed &&
                older.submission_uncertain() &&
                read_file(record_path, record.size()) == record,
                "confirmed transaction does not erase the stale vault's later issuance evidence");
        const auto prior = read_file(stale, 4096);
        rejects("wrong passphrase cannot advance recovery", [&] { older.advance_recovery({2, 2}, bytes(replacement)); });
        require(read_file(stale, 4096) == prior && read_file(record_path, record.size()) == record,
                "failed authenticated advance preserves both files");
        older.advance_recovery({2, 2}, bytes(pass));
        require(older.submission_uncertain() && RegtestHdWallet::load(stale, bytes(pass)) == HdWalletState{2, 2} &&
                read_file(record_path, record.size()) == record,
                "recovery durably records the reserved index without removing the signed bytes");
    }
    {
        Service server(directory);
        WalletWindow window;
        window.show();
        QApplication::processEvents();
        widget<QLineEdit>(window, "vaultPath").setText(QString::fromStdString(stale.string()));
        password_click(window, widget<QPushButton>(window, "vaultOpen"));
        auto& check = widget<QPushButton>(window, "paymentCheck");
        require(!check.isEnabled() && widget<QPlainTextEdit>(window, "paymentReview").toPlainText()
                    .contains(QString::fromStdString(hex(id))), "reopened Qt vault shows the exact saved payment");
        widget<QLineEdit>(window, "nodePath").setText(QString::fromStdString(directory.string()));
        widget<QPushButton>(window, "rpcConnect").click();
        require(check.isEnabled() && !widget<QPushButton>(window, "paymentSubmit").isEnabled(),
                "reconnected Qt wallet can query the saved payment without resubmitting it");
        check.click();
        require(!check.isEnabled() && widget<QLabel>(window, "walletStatus").text()
                    .contains(QStringLiteral("confirmed")), "Qt resolves the older confirmation");
        server.stop();
    }
    recovered.open_vault(vault, bytes(pass));
    require(!recovered.has_review(), "confirmed reconciliation survives another vault open");
    recovered.close_vault();
    recovered.open_vault(stale, bytes(pass));
    require(!recovered.has_review() && recovered.reserve_change(bytes(pass)).index == 2 &&
            recovered.receive(bytes(pass)).index == 2,
            "reconciled stale backup cannot reissue either branch's saved indices");
    require(QJsonDocument::fromJson(recovery_cli(cli_directory, {"hd-submission", qstale})).object()
                .value("status").toString() == "none", "CLI observes record removal by Qt");
}

void check_suspended_submission_recovery(const std::filesystem::path& root) {
    const auto profile = testnet_v1_params();
    const auto vault = root / "suspended-submission.hd";
    const auto backup = root / "suspended-submission-backup.hd";
    const auto restored = root / "suspended-submission-restored.hd";
    const auto directory = root / "suspended-submission-node";
    Controller original(profile);
    original.create_vault(vault, bytes(pass));
    const auto funding = original.receive(bytes(pass));
    original.backup(backup, bytes(pass), bytes(replacement));
    (void)original.receive(bytes(pass));
    {
        Node miner(directory, profile);
        for (std::uint64_t i = 0; i <= profile.coinbase_maturity; ++i) miner.mine(funding.owner);
    }
    require(::chmod(directory.c_str(), 0700) == 0, "private suspended recovery fixture directory");
    Service server(directory, profile);
    original.attach_rpc(directory);
    const auto payment = original.prepare(Hash{0xa7}, COIN, 100'000, bytes(pass));
    drop_submit_ack = true;
    rejects("lost testnet submission acknowledgement", [&] { original.submit(payment.txid); }, "unresolved");
    require(!drop_submit_ack && original.submission_uncertain(), "testnet submission saved before acknowledgement");
    original.close_vault();
    original.detach_node();
    Controller recovered(profile);
    recovered.restore(backup, bytes(replacement), restored, bytes(pass));
    require(recovered.state() == HdWalletState{1, 0, true} &&
            recovered.minimum_recovery_counts() == HdWalletState{2, 1, true},
            "testnet restore preserves suspension and exposes saved bounds");
    rejects("cannot resume while tracking a submission",
            [&] { recovered.resume_issuance({2, 1}, bytes(pass)); });
    recovered.attach_rpc(directory);
    require(recovered.check_submission(payment.txid).transaction.status == TransactionStatus::pending &&
            recovered.submission_uncertain(), "positive pending status retains missing issuance bounds");
    recovered.advance_recovery({2, 1}, bytes(pass));
    require(recovered.state() == HdWalletState{2, 1, true} && recovered.submission_uncertain(),
            "recording recovered issuance bounds does not resume testnet issuance");
    const auto qrestored = QString::fromStdString(restored.string());
    const auto qid = QString::fromStdString(hex(payment.txid));
    const auto qnetwork = QStringLiteral("testnet-v1");
    (void)recovery_cli(root / "offline-testnet-cli", {"hd-advance-recovery", qrestored, "2", "1"}, true, pass, qnetwork);
    (void)recovery_cli(root / "offline-testnet-cli", {"hd-resume-issuance", qrestored, "2", "1"}, false, pass, qnetwork);
    (void)recovery_cli(root / "offline-testnet-cli", {"hd-abandon-submission", qrestored,
        QString::fromStdString(hex(Hash{0xff}))}, false, pass, qnetwork);
    (void)recovery_cli(root / "offline-testnet-cli", {"hd-abandon-submission", qrestored, qid}, false, replacement, qnetwork);
    (void)recovery_cli(root / "offline-testnet-cli", {"hd-abandon-submission", qrestored, qid}, true, pass, qnetwork);
    recovered.close_vault();
    recovered.open_vault(restored, bytes(pass));
    require(!recovered.has_review() && recovered.state() == HdWalletState{2, 1, true} &&
            !recovered.can_prepare(), "abandonment after recording bounds preserves suspension across reopen");
    rejects("suspended recovery remains unable to issue", [&] { recovered.receive(bytes(pass)); });
    recovered.resume_issuance({2, 1}, bytes(pass));
    require(recovered.receive(bytes(pass)).index == 2 && recovered.reserve_change(bytes(pass)).index == 1,
            "explicit resumption skips previously issued receive and change indices");
    server.stop();
}

void check_pending_replacement(const std::filesystem::path& root) {
    const auto profile = testnet_v1_params();
    const auto vault = root / "fee-bump.hd";
    const auto directory = root / "fee-bump-node";
    const Hash recipient{0xa7};
    constexpr Amount initial_fee = 100'000;
    constexpr Amount higher_fee = 200'000;
    constexpr Amount final_fee = 300'000;
    Controller wallet(profile);
    wallet.create_vault(vault, bytes(pass));
    const auto funding = wallet.receive(bytes(pass));
    {
        Node miner(directory, profile);
        for (std::uint64_t i = 0; i <= profile.coinbase_maturity; ++i) miner.mine(funding.owner);
    }
    require(::chmod(directory.c_str(), 0700) == 0, "private replacement fixture directory");
    Service server(directory, profile);
    wallet.attach_rpc(directory);
    const auto original = wallet.prepare(recipient, COIN, initial_fee, bytes(pass));
    require(wallet.submit(original.txid) == original.txid, "queued original payment");
    const auto issued = wallet.state();
    const auto inspect = [&](const PaymentReview& review) {
        require(review.replaced == ReplacedPayment{original.txid, initial_fee} && review.txid != original.txid &&
                review.change == original.change && review.change_amount + higher_fee == original.change_amount + initial_fee &&
                review.fee == higher_fee && review.recipient == recipient && review.amount == COIN,
                "replacement review preserves the recipient, amount and change address and shows both fees");
    };
    rejects("replacement refuses different intent", [&] {
        wallet.prepare_replacement(original.txid, original.change.index, Hash{0xa8}, COIN, higher_fee, bytes(pass),
            [](const auto&) { return true; });
    }, "differs");
    bool previewed = false;
    const auto declined = wallet.prepare_replacement(original.txid, original.change.index, recipient, COIN,
        higher_fee, bytes(pass), [&](const auto& review) { inspect(review); previewed = true; return false; });
    require(previewed && !declined && !wallet.has_review() && wallet.state() == issued &&
            LocalRpcClient(directory, profile).transaction_status(original.txid).status == TransactionStatus::pending,
            "declining leaves issuance and the pending payment intact");
    rejects("replacement cannot be signed after switching the attached node", [&] {
        wallet.prepare_replacement(original.txid, original.change.index, recipient, COIN, higher_fee, bytes(pass),
            [&](const auto&) { wallet.detach_node(); return true; });
    }, "changed");
    wallet.attach_rpc(directory);
    const auto bumped = wallet.prepare_replacement(original.txid, original.change.index, recipient, COIN,
        higher_fee, bytes(pass), [&](const auto& review) { inspect(review); return true; });
    require(bumped && wallet.has_review() && wallet.state() == issued, "signing reuses already issued change");
    drop_replacement_ack = true;
    rejects("lost RPC replacement acknowledgement", [&] { wallet.submit(bumped->txid); }, "unresolved");
    require(!drop_replacement_ack && wallet.submission_uncertain(), "replacement was durably tracked before sending");
    wallet.close_vault();
    wallet.detach_node();

    Controller recovered(profile);
    recovered.open_vault(vault, bytes(pass));
    require(recovered.review() && recovered.review()->txid == bumped->txid &&
            recovered.review()->replaced == bumped->replaced && recovered.state() == issued,
            "reopening recovers both IDs, the original fee and the same issuance state");
    const auto saved = TestHdWallet::submission_recovery(vault, bytes(pass), profile.network);
    require(saved && saved->replaced == bumped->replaced, "HD wallet API reads the replacement recovery record");
    const auto qoriginal = QString::fromStdString(hex(original.txid));
    const auto qbumped = QString::fromStdString(hex(bumped->txid));
    const auto inspected = QJsonDocument::fromJson(recovery_cli(root / "fee-bump-cli",
        {"hd-submission", QString::fromStdString(vault.string())}, true, pass, QStringLiteral("testnet-v1"))).object();
    require(inspected.value("txid") == qbumped && inspected.value("original_txid") == qoriginal &&
            inspected.value("original_fee") == QStringLiteral("0.00100000"),
            "CLI shows both IDs and the original fee from the Qt record");
    recovered.attach_rpc(directory);
    const auto before = recovered.observe_replaced_payment();
    require(before && before->status == TransactionStatus::unknown &&
            recovered.check_submission(bumped->txid).transaction.status == TransactionStatus::pending &&
            !recovered.has_review(), "reconcile the replacement through its exact new ID");
    recovered.close_vault();
    recovered.detach_node();
    server.stop();

    WalletWindow window(profile);
    window.show();
    widget<QLineEdit>(window, "nodePath").setText(QString::fromStdString(directory.string()));
    widget<QPushButton>(window, "nodeConnect").click();
    widget<QLineEdit>(window, "vaultPath").setText(QString::fromStdString(vault.string()));
    password_click(window, widget<QPushButton>(window, "vaultOpen"));
    auto& pending = widget<QTableWidget>(window, "pendingTable");
    auto& bump = widget<QPushButton>(window, "pendingFeeBump");
    require(pending.rowCount() == 1 && pending.item(0, 0)->text() == qbumped && !bump.isEnabled(),
            "activity requires an outgoing pending payment selection");
    pending.setCurrentCell(0, 0);
    require(bump.isEnabled(), "outgoing pending activity enables fee replacement");
    bool exact_review = false;
    int dialogs = 0;
    QTimer reply;
    QObject::connect(&reply, &QTimer::timeout, &window, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) return;
        if (auto* message = qobject_cast<QMessageBox*>(dialog)) {
            exact_review = dialogs == 2 && message->defaultButton() == message->button(QMessageBox::No) &&
                message->text().contains(qbumped) && message->text().contains(QStringLiteral("0.00300000"));
            ++dialogs;
            message->done(exact_review ? QMessageBox::Yes : QMessageBox::No);
        } else if (auto* amount = dialog->findChild<QLineEdit*>("bumpAmount")) {
            ++dialogs;
            dialog->findChild<QLineEdit*>("bumpRecipient")->setText(
                QString::fromStdString(address(recipient, profile.network, AddressFormat::bech32m)));
            amount->setText(QStringLiteral("1"));
            dialog->findChild<QSpinBox*>("bumpChangeIndex")->setValue(static_cast<int>(original.change.index));
            dialog->findChild<QLineEdit*>("bumpFee")->setText(QString::fromStdString(format_amount(final_fee)));
            dialog->accept();
        } else if (auto* secret = dialog->findChild<QLineEdit*>("passphrase")) {
            ++dialogs;
            secret->setText(QString::fromLatin1(pass.data(), static_cast<qsizetype>(pass.size())));
            dialog->accept();
        }
    });
    reply.start(10);
    bump.click();
    reply.stop();
    auto& submit = widget<QPushButton>(window, "paymentSubmit");
    require(dialogs == 3 && exact_review && submit.isEnabled() && !bump.isEnabled() &&
            widget<QPlainTextEdit>(window, "paymentReview").toPlainText().contains(qbumped),
            "widget requires exact approval before showing the signed review");
    bool confirmed = false;
    QTimer::singleShot(0, &window, [&] {
        if (auto* message = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
            confirmed = message->defaultButton() == message->button(QMessageBox::No) &&
                message->text().contains(qbumped) && message->text().contains(QStringLiteral("0.00300000"));
            message->done(confirmed ? QMessageBox::Yes : QMessageBox::No);
        }
    });
    submit.click();
    require(confirmed && !submit.isEnabled() && pending.rowCount() == 1 && pending.item(0, 0)->text() != qbumped,
            "widget submits a replacement only after separate confirmation");
    widget<QPushButton>(window, "nodeDisconnect").click();
    Node node(directory, profile);
    require(node.pending().size() == 1 && node.pending().front().outputs[0].owner == recipient &&
            node.pending().front().outputs[0].amount == COIN &&
            node.pending().front().outputs[1].amount + final_fee == original.change_amount + initial_fee,
            "direct replacement on disk preserves the original recipient and pays the exact final fee");
}

void check_testnet_wallet(const std::filesystem::path& root) {
    const auto profile = testnet_v1_params();
    const auto vault = root / "testnet.hd";
    const auto backup = root / "testnet-backup.hd";
    const auto restored = root / "testnet-restored.hd";
    const auto directory = root / "testnet-node";
    Controller controller(profile);
    controller.create_vault(vault, bytes(pass));
    const auto funding = controller.receive(bytes(pass));
    controller.backup(backup, bytes(pass), bytes(replacement));
    const auto unfunded = controller.receive(bytes(pass));
    Controller wrong_profile(private_test_params());
    rejects("private-test wallet rejects testnet-v1 vault", [&] { wrong_profile.open_vault(vault, bytes(pass)); });
    {
        Node node(directory, profile);
        for (std::uint64_t i = 0; i <= profile.coinbase_maturity; ++i) node.mine(funding.owner);
    }
    require(::chmod(directory.c_str(), 0700) == 0, "private testnet wallet directory");
    {
        Service server(directory, profile);
        rejects("private-test wallet rejects testnet-v1 RPC", [&] { wrong_profile.attach_rpc(directory); });
        require(!wrong_profile.has_node(), "profile rejection leaves wallet detached");
        controller.attach_rpc(directory);
        require(controller.info().tip_height == profile.coinbase_maturity + 1 &&
                controller.balance().mature_next_block >= COIN, "testnet wallet watches the selected funded tip");
        const auto recipient = KeyPair::generate().owner();
        const auto payment = controller.prepare(recipient, COIN, 100'000, bytes(pass));
        require(controller.submit(payment.txid) == payment.txid &&
                controller.pending().entries.size() == 1, "testnet RPC wallet signs and submits");
        controller.detach_node();
        const auto change = controller.reserve_change(bytes(pass));
        const LocalRpcClient rpc(directory, profile);
        const auto request = rpc.prepare_payment(WatchOwners(std::array{funding.owner, unfunded.owner, change.owner}),
            change.owner, recipient, 2 * COIN, 100'000);
        const auto id = transaction_id(request.transaction);
        const auto review = controller.prepare_offline(request, id, change.index, recipient,
                                                       2 * COIN, 100'000, bytes(pass));
        const auto signed_file = root / "testnet-signed.tx";
        controller.export_payment(review.txid, signed_file);
        const auto signed_tx = decode_transaction(read_file(signed_file, MAX_TX_BYTES));
        require(review.offline && signed_tx.network == profile.network &&
                rpc.submit(signed_tx, id) == id, "offline testnet signature exports for independent submission");
        controller.close_vault();
        server.stop();
    }
    controller.restore(backup, bytes(replacement), restored, bytes(pass));
    require(controller.state() == HdWalletState{1, 0, true}, "restored testnet wallet suspends issuance");
    rejects("restored testnet wallet cannot issue", [&] { controller.receive(bytes(pass)); }, "Resume issuance");
    controller.attach_node(directory);
    const auto recovery = controller.scan_recovery({2, 2}, bytes(pass));
    require(recovery.issued_at_start.issuance_suspended && !controller.can_prepare(),
            "testnet wallet can scan while signing remains suspended");
    controller.advance_recovery({2, 2}, bytes(pass));
    require(controller.state() == HdWalletState{2, 2, true} && controller.owners()[1] == unfunded,
            "counter advance preserves suspension and includes unfunded issued indices");
    rejects("resumption rejects lower counters", [&] { controller.resume_issuance({1, 2}, bytes(pass)); });
    controller.detach_node();
    controller.close_vault();

    Service server(directory, profile);
    WalletWindow window(profile);
    window.show();
    QApplication::processEvents();
    require(window.windowTitle().contains(QStringLiteral("testnet-v1")), "testnet profile visible in wallet title");
    widget<QLineEdit>(window, "vaultPath").setText(QString::fromStdString(restored.string()));
    password_click(window, widget<QPushButton>(window, "vaultOpen"));
    widget<QLineEdit>(window, "nodePath").setText(QString::fromStdString(directory.string()));
    widget<QPushButton>(window, "rpcConnect").click();
    auto& receive = widget<QPushButton>(window, "receiveNew");
    auto& resume = widget<QPushButton>(window, "resumeIssuance");
    auto& prepare = widget<QPushButton>(window, "paymentPrepare");
    require(resume.isVisible() && resume.isEnabled() && !receive.isEnabled() && !prepare.isEnabled() &&
            widget<QPushButton>(window, "nodeDisconnect").isEnabled(),
            "suspended wallet watches a running testnet node with signing and issuance disabled");
    int dialogs = 0;
    bool default_no = false;
    QTimer answer;
    QObject::connect(&answer, &QTimer::timeout, &window, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) return;
        if (dialogs < 2 && qobject_cast<QInputDialog*>(dialog)) {
            ++dialogs;
            dialog->accept();
            return;
        }
        if (auto* prompt = qobject_cast<QMessageBox*>(dialog); dialogs == 2 && prompt) {
            ++dialogs;
            default_no = prompt->defaultButton() == prompt->button(QMessageBox::No);
            prompt->done(QMessageBox::Yes);
            return;
        }
        if (auto* input = dialog->findChild<QLineEdit*>(QStringLiteral("passphrase")); dialogs == 3 && input) {
            ++dialogs;
            input->setText(QString::fromLatin1(pass.data(), static_cast<qsizetype>(pass.size())));
            dialog->accept();
            return;
        }
        dialog->reject();
    });
    answer.start(10);
    resume.click();
    answer.stop();
    require(dialogs == 4 && default_no && receive.isEnabled() && prepare.isEnabled() && !resume.isVisible(),
            "confirmed resumption enables issuance and signing without dropping the RPC connection");
    password_click(window, receive);
    const auto address_text = widget<QLineEdit>(window, "receiveAddress").text().toStdString();
    require(!is_zero(parse_address(address_text, profile.network)) &&
            TestHdWallet::load(restored, bytes(pass), profile.network) == HdWalletState{3, 2, false},
            "testnet widget issues the next index and displays a matching network address");
    server.stop();
}

void check_large_widgets(const std::filesystem::path& root) {
    WalletWindow window;
    window.show();
    QApplication::processEvents();
    widget<QLineEdit>(window, "vaultPath").setText(QString::fromStdString((root / "large.hd").string()));
    password_click(window, widget<QPushButton>(window, "vaultOpen"));
    require(widget<QPushButton>(window, "receiveNew").isEnabled() &&
            widget<QPushButton>(window, "offlineSign").isEnabled() &&
            widget<QPushButton>(window, "issuedPage").isEnabled(),
            "large vault keeps local issuance, offline signing and page inspection available");
    widget<QLineEdit>(window, "nodePath").setText(QString::fromStdString((root / "large-node").string()));
    widget<QPushButton>(window, "nodeConnect").click();
    require(widget<QPushButton>(window, "paymentPrepare").isEnabled() &&
            widget<QPushButton>(window, "recoveryScan").isEnabled() &&
            !widget<QPushButton>(window, "refreshViews").isEnabled() &&
            widget<QLabel>(window, "balanceText").text().contains(QStringLiteral("Whole-wallet balance")),
            "large direct GUI enables payments and recovery without implying a full balance");
    widget<QPushButton>(window, "nodeDisconnect").click();
}

struct TestGroup {
    std::string_view name;
    void (*run)(const std::filesystem::path&);
};

// Keep each widget test with the controller that builds its fixture.
// The other groups create all their own wallets and node directories.
constexpr TestGroup groups[] = {
    {"direct", [](const auto& root) {
        check_amounts();
        check_controller(root);
        check_widgets(root);
    }},
    {"rpc", [](const auto& root) {
        check_rpc_controller(root);
        check_rpc_widgets(root);
        check_omitted_history_widgets(root);
    }},
    {"interrupted_submission", check_killed_submitter},
    {"submission_binding", check_submission_binding},
    {"suspended_submission", check_suspended_submission_recovery},
    {"pending_replacement", check_pending_replacement},
    {"testnet", check_testnet_wallet},
    {"offline", check_offline_controller},
    {"large", [](const auto& root) {
        check_large_controller(root);
        check_large_widgets(root);
    }},
};

void run_group(const TestGroup& group, const std::filesystem::path& root) {
    std::cout << "Starting Qt wallet group: " << group.name << std::endl;
    const auto before = checks;
    group.run(root);
    std::cout << group.name << ": " << checks - before << " checks passed" << std::endl;
}
} // namespace

int main(int argc, char** argv) {
    QApplication application(argc, argv);
    try {
        if (argc == 3 && std::string_view(argv[1]) == "--submission-child") submission_child(argv[2]);
        if (argc != 1 && (argc != 3 || std::string_view(argv[1]) != "--group"))
            throw Error("Usage: qt_wallet_tests [--group NAME]");
        const TestGroup* selected = nullptr;
        if (argc == 3) {
            for (const auto& group : groups)
                if (group.name == argv[2]) selected = &group;
            if (!selected) throw Error("Unknown Qt wallet test group: " + std::string(argv[2]));
        }
        TemporaryDirectory temporary;
        for (const auto& group : groups)
            if (!selected || selected == &group) run_group(group, temporary.path);
        std::cout << checks << " Qt wallet checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
