// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include "cupid/hd_wallet.hpp"
#include <iostream>

namespace {
using namespace branch_test;
using Wallet = RegtestHdWallet;
constexpr auto receive = WalletPurpose::receive;
constexpr auto change = WalletPurpose::change;
constexpr std::string_view password = "scalable test passphrase";
constexpr std::uint32_t receive_count = 300;

std::span<const Byte> pass() {
    return {reinterpret_cast<const Byte*>(password.data()), password.size()};
}

HdWalletAddress address(const std::filesystem::path& file, WalletPurpose purpose, std::uint32_t index) {
    return Wallet::export_owners(file, pass(), purpose, index, 1).front();
}

void check_duplicate_pages(const Node& node, const Hash& owner, const Hash& recipient) {
    unsigned remaining = 2;
    rejects("repeated owner pages cannot spend one coin twice", [&] {
        node.prepare_payment_batches([&]() -> std::optional<WatchOwners> {
            if (remaining == 0) return std::nullopt;
            --remaining;
            return WatchOwners(std::span(&owner, 1));
        }, owner, recipient, 60 * COIN, 1000);
    }, "insufficient");
}

void check_large_wallet(const std::filesystem::path& directory) {
    const auto file = directory / "large.chd";
    const auto stale = directory / "stale.chd";
    std::array<Byte, REGTEST_WALLET_ROOT_BYTES> root{};
    root.front() = 42;
    Wallet::recover(file, pass(), root, {1, 0});
    Wallet::backup(file, pass(), stale, pass());
    Wallet::advance_recovery(file, pass(), {receive_count, 2});
    const auto low = address(file, receive, 0);
    const auto high = address(file, receive, 260);
    const auto old_change = address(file, change, 1);
    const auto alternative_owner = address(file, receive, 270);
    const auto never_used = address(file, receive, 299);
    const auto recipient = KeyPair::generate().owner();
    Node node(directory / "chain", params);
    const auto a1 = candidate(node.chain().tip_header(), low.owner, 1);
    node.accept_block(a1, now);
    check_duplicate_pages(node, low.owner, recipient);
    const auto a2 = candidate(a1.header, high.owner, 2);
    const auto a3 = candidate(a2.header, old_change.owner, 3);
    node.accept_block(a2, now);
    node.accept_block(a3, now);
    constexpr Amount amount = 110 * COIN;
    constexpr Amount fee = 1000;
    const auto prepared = Wallet::prepare_payment(file, pass(), node, recipient, amount, fee);
    const auto inspected = inspect_payment_request(prepared.request);
    require(prepared.change.index == 2 && prepared.change.purpose == change &&
            Wallet::load(file, pass()) == HdWalletState{receive_count, 3}, "new change was persisted");
    require(prepared.request.transaction.inputs.size() == 3 && prepared.input_owners.size() == 3 &&
            inspected.input_total == 150 * COIN && inspected.change == 40 * COIN - fee,
            "one selection combines owners in separate receive and change pages");
    const auto expected = node.prepare_payment(WatchOwners(std::array{low.owner, high.owner,
        old_change.owner, prepared.change.owner}), prepared.change.owner, recipient, amount, fee);
    require(encode_payment_request(prepared.request) == encode_payment_request(expected),
            "global candidate ranking matches a single page");
    require(node.pending().empty(), "preparation does not reserve inputs");
    auto bad_hints = prepared.input_owners;
    bad_hints.front().index = never_used.index;
    rejects("forged locator cannot authorize an input", [&] {
        Wallet::sign_payment(file, pass(), prepared.request, 2, inspected.txid, recipient, amount, fee, bad_hints);
    });
    bad_hints = prepared.input_owners;
    bad_hints.back() = bad_hints.front();
    rejects("duplicated locator cannot omit an input", [&] {
        Wallet::sign_payment(file, pass(), prepared.request, 2, inspected.txid, recipient, amount, fee, bad_hints);
    });
    rejects("different issued change index", [&] {
        Wallet::sign_payment(file, pass(), prepared.request, 1, inspected.txid, recipient, amount, fee);
    });
    rejects("unissued change index", [&] {
        Wallet::sign_payment(file, pass(), prepared.request, 3, inspected.txid, recipient, amount, fee);
    });
    auto foreign = prepared.request;
    foreign.transaction.outputs.back().owner = recipient;
    rejects("foreign change with newly reviewed ID", [&] {
        Wallet::sign_payment(file, pass(), foreign, 2, transaction_id(foreign.transaction), recipient, amount, fee);
    });
    auto tampered = prepared.request;
    ++tampered.parents.front().outputs.front().amount;
    rejects("parent hash authenticates exact previous output", [&] {
        Wallet::sign_payment(file, pass(), tampered, 2, inspected.txid, recipient, amount, fee);
    });
    rejects("stale backup cannot authorize unissued keys", [&] {
        Wallet::sign_payment(stale, pass(), prepared.request, 2, inspected.txid, recipient, amount, fee);
    });
    const auto signed_tx = Wallet::sign_payment(file, pass(), prepared.request, 2,
        inspected.txid, recipient, amount, fee, prepared.input_owners);
    const auto without_hints = Wallet::sign_payment(file, pass(), prepared.request, 2,
        inspected.txid, recipient, amount, fee);
    require(transaction_id(signed_tx) == inspected.txid && transaction_id(without_hints) == inspected.txid,
            "hinted and offline signing retain the reviewed transaction ID");
    node.submit(signed_tx);
    rejects("all selected coins reserved", [&] {
        Wallet::prepare_payment(file, pass(), node, recipient, amount, fee);
    }, "insufficient");
    require(Wallet::load(file, pass()) == HdWalletState{receive_count, 4},
            "failed preparation does not reuse published change");
    const auto a4 = candidate(a3.header, recipient, 4, {signed_tx}, fee);
    node.accept_block(a4, now);

    std::map<Hash, HdRecoveryAddress> matches;
    std::size_t visited = 0;
    const auto scan = Wallet::scan_recovery(stale, pass(), node, {receive_count, 4},
        [&](const HdRecoveryPage& page) {
            require(page.tip == id(a4) && page.addresses.size() <= MAX_HD_EXPORT_PAGE,
                    "recovery streams bounded pages at the selected tip");
            for (const auto& entry : page.addresses) {
                ++visited;
                if (entry.first_received_height) matches.emplace(entry.address.owner, entry);
            }
        });
    require(visited == receive_count + 4 && scan.scanned == HdWalletState{receive_count, 4} &&
            scan.issued_at_start == HdWalletState{1, 0} &&
            scan.observed == HdWalletState{261, 3}, "explicit coverage and observed counts remain separate");
    require(matches.size() == 4 && matches.at(low.owner).confirmed == 0 &&
            matches.at(high.owner).first_received_height == 2 &&
            matches.at(high.owner).confirmed == 0 && matches.at(old_change.owner).confirmed == 0 &&
            matches.at(prepared.change.owner).confirmed == 40 * COIN - fee &&
            !matches.contains(never_used.owner), "recovery includes spent-only and current change outputs");
    require(Wallet::load(stale, pass()) == HdWalletState{1, 0}, "scan never changes counters implicitly");

    auto fork = a1;
    for (unsigned i = 0; i < 4; ++i) {
        fork = candidate(fork.header, alternative_owner.owner, 30 + i);
        node.accept_block(fork, now);
    }
    require(node.chain().tip() == id(fork), "longer branch replaced selected payment");
    rejects("old recovery tip invalid after reorganization", [&] {
        Wallet::scan_recovery(stale, pass(), node, {receive_count, 4}, {}, scan.tip);
    }, "tip changed");
    const auto recovered = Wallet::scan_recovery(stale, pass(), node, {receive_count, 4});
    require(recovered.tip == id(fork) && recovered.observed == HdWalletState{271, 0},
            "fresh scan drops disconnected history and finds the winning branch");
    Wallet::advance_recovery(stale, pass(), {receive_count, 4});
    const auto fresh = Wallet::issue(stale, pass(), receive);
    require(fresh.index == receive_count && fresh.owner != never_used.owner,
            "explicit safe issuance bounds preserve never-funded addresses");

    // A missing indexed UTXO must not appear as a completed zero-balance scan.
    Database database(node.directory());
    database.execute("DELETE FROM coins WHERE outpoint=" + blob(stored_point(point(fork.transactions.front()))));
    rejects("incomplete owner index cannot complete recovery", [&] {
        Wallet::scan_recovery(stale, pass(), node, {receive_count, 4});
    });
}
} // namespace

int main() {
    try {
        TemporaryDirectory temporary;
        check_large_wallet(temporary.path);
        std::cout << checks << " scalable wallet checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
