// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/node.hpp"
#include "cupid/crypto.hpp"
#include "cupid/local_rpc.hpp"
#include "cupid/network.hpp"

#include <iostream>

using namespace cupid;

namespace {
void require(bool ok, const char* message) {
    if (!ok) throw Error(message);
}

template<class Action> void rejects(Action action) {
    try { action(); } catch (const Error&) { return; }
    throw Error("accepted an incompatible network object");
}

/** Generate disposable signing keys in memory, never in a wallet file.
 * Exercise the shared payment validator without assigning a private-test wallet format.
 */
void prepare(const std::filesystem::path& root, const ConsensusParams& params,
             std::string_view name) {
    const auto payer = KeyPair::generate();
    const auto recipient = KeyPair::generate();
    Node node(root / name, params);
    require(node.chain().tip_header().height == 0, "fixture must begin at genesis");
    if (params.network == PRIVATE_TEST_NETWORK) {
        const auto rejected = root / "unsupported-rpc";
        rejects([&] { LocalRpcServer rpc(rejected, params); });
        require(!std::filesystem::exists(rejected), "private RPC created a directory");
        RunOptions options;
        options.listen.push_back(PeerEndpoint::loopback(18451));
        options.local_rpc = true;
        RunControl control;
        control.request_stop();
        rejects([&] { run_peers(node, options, control); });
    }
    for (std::uint64_t i = 0; i < params.coinbase_maturity; ++i) node.mine(payer.owner());
    const auto tx = node.payment(payer, recipient.owner(), COIN, 1000);
    require(tx.network == params.network, "payment was not bound to the selected network");
    require(tx.inputs.size() == 1, "fixture requires a single mature input");
    const auto& input = tx.inputs.front();
    const auto coin = node.chain().ledger().coins.at(input.previous);
    const std::vector<TxOutput> prevouts{coin.output};
    require(verify_signature(payer.public_key(), input.signature, signing_message(tx, 0, prevouts)),
            "fixture signature failed on its own network");
    auto rebound = tx;
    rebound.network = params.network == REGTEST_NETWORK ? PRIVATE_TEST_NETWORK : REGTEST_NETWORK;
    require(!verify_signature(payer.public_key(), input.signature, signing_message(rebound, 0, prevouts)),
            "changing only the network preserved signature validity");
    rejects([&] { node.submit(rebound); });
    write_file_new(root / (std::string(name) + ".tx"), encode_transaction(tx));
    if (params.network == PRIVATE_TEST_NETWORK) {
        // A second independently signed payment spends a different reward.
        // It becomes eligible after the later private partition extends the
        // common chain; do not change this fixture's original height or pool.
        const auto reward = node.block(node.chain().active_id(2)).transactions.front();
        const auto& output = reward.outputs.front();
        Transaction second;
        second.network = params.network;
        second.inputs = {{{transaction_id(reward), 0}, 0xffffffffU, {}, {}}};
        second.outputs = {{2 * COIN, ML_DSA_65, recipient.owner()},
                          {output.amount - 2 * COIN - 2000, ML_DSA_65, payer.owner()}};
        const auto signed_second = sign_selected_payment(second, {output}, payer);
        rejects([&] { node.submit(signed_second); });
        write_file_new(root / "private-second.tx", encode_transaction(signed_second));
        write_file_new(root / "private-second.id", transaction_id(signed_second));
    }
    write_file_new(root / (std::string(name) + ".block"),
                   encode_block(node.block(node.chain().active_id(1))));
    std::cout << address(payer.owner(), params.network, AddressFormat::bech32m) << ' '
              << address(recipient.owner(), params.network, AddressFormat::bech32m) << ' '
              << hex(transaction_id(tx)) << '\n';
}
}

int main(int argc, char** argv) {
    try {
        require(argc == 2, "usage: private_test_fixture DIRECTORY");
        require_crypto();
        const auto root = std::filesystem::path(argv[1]);
        const auto params = private_test_params();
        require(params.network != REGTEST_NETWORK, "test network identifiers collide");
        require(block_id(genesis_block(params).header) != block_id(genesis_block({}).header),
                "test genesis identifiers collide");
        prepare(root, params, "private");
        prepare(root, {}, "regtest");
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
