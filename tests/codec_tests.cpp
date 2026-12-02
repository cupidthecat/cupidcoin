// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/codec.hpp"
#include "cupid/crypto.hpp"

#include <algorithm>
#include <iostream>
#include <string>
#include <utility>

using namespace cupid;

namespace {
std::size_t checks = 0;

void check(bool condition, const char* what) {
    ++checks;
    if (!condition) throw std::runtime_error(what);
}

template <typename Action> void rejects(Action&& action, const char* what) {
    bool failed = false;
    try { action(); } catch (const Error&) { failed = true; }
    check(failed, what);
}

Hash filled(Byte value) {
    Hash result{};
    result.fill(value);
    return result;
}

void put_u32(Bytes& bytes, std::size_t position, std::uint32_t value) {
    for (std::size_t i = 0; i < 4; ++i) {
        bytes.at(position + i) = static_cast<Byte>(value & 255U);
        value >>= 8U;
    }
}

Transaction coinbase_sample() {
    Transaction tx;
    tx.coinbase = true;
    tx.coinbase_height = 42;
    tx.coinbase_nonce = 0x0102030405060708ULL;
    tx.outputs.push_back({123456789, ML_DSA_65, filled(0xa5)});
    return tx;
}

Transaction payment_sample() {
    Transaction tx;
    TxInput input;
    input.previous = {filled(0x42), 7};
    input.public_key.assign(PUBLIC_KEY_BYTES, 0x12);
    input.signature.assign(SIGNATURE_BYTES, 0x34);
    tx.inputs.push_back(input);
    tx.outputs.push_back({2 * COIN, ML_DSA_65, filled(0xa5)});
    tx.outputs.push_back({3 * COIN, ML_DSA_65, filled(0xb6)});
    return tx;
}

void fixed_vectors() {
    const auto tx = coinbase_sample();
    // Constructed from the field specification. Digest values were checked with
    // Python hashlib.sha3_384 over this literal encoding, independently of codec.cpp.
    const std::string expected =
        "01000000525055430100000000000000002a00000000000000"
        "0807060504030201000000000100000015cd5b07000000000100"
        "a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5"
        "a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5";
    check(encode_transaction(tx).size() == 99, "coinbase vector byte length");
    check(hex(encode_transaction(tx)) == expected, "fixed transaction encoding");
    check(hex(transaction_id(tx)) ==
        "b61e8167767cc187985bd7a4fe07c45058c985679921a673d6abdb06da776090e7a6407e6e6d1bd6dc92b06d72598227",
        "independent transaction hash vector");
    check(hex(witness_id(tx)) ==
        "254380bbd654f489c8da24f3c6007a36de102ba43d0992e34216bbf31b77588335fbe8b4300ed8c77cf2ce507e2abb09",
        "independent witness hash vector");
    check(hex(merkle_root({})) ==
        "4b8bb91b6e2648644039b378a839ebc247f56da8c427f1908f3824de72f5a36aab5f265e206fa5be7c7fde65c72c8618",
        "independent empty Merkle root vector");
    const auto decoded = decode_transaction(unhex(expected));
    check(decoded.coinbase && decoded.coinbase_height == 42, "decoded coinbase identity");
    check(decoded.coinbase_nonce == 0x0102030405060708ULL, "decoded nonce endianness");
    check(decoded.outputs.at(0).amount == 123456789, "decoded amount endianness");
    BlockHeader header;
    header.previous = filled(0x12);
    header.merkle = filled(0x34);
    header.timestamp = 0x0102030405060708ULL;
    header.bits = 0x300fffffU;
    header.height = 0x1112131415161718ULL;
    header.nonce = 0x2122232425262728ULL;
    const auto bytes = encode_header(header);
    check(bytes.size() == 132, "header byte length");
    check(hex(std::span<const Byte>(bytes).subspan(104)) ==
        "0807060504030201ffff0f3018171615141312112827262524232221",
        "fixed header tail encoding");
    check(encode_header(decode_header(bytes)) == bytes, "standalone header round trip");
    for (std::size_t size = 0; size < bytes.size(); ++size)
        rejects([&] { decode_header(std::span<const Byte>(bytes).first(size)); },
                "truncated standalone header accepted");
    auto bad_header = bytes;
    bad_header.push_back(0);
    rejects([&] { decode_header(bad_header); }, "trailing standalone header byte accepted");
    bad_header = bytes;
    put_u32(bad_header, 0, 2);
    rejects([&] { decode_header(bad_header); }, "unknown standalone header version accepted");
    Block empty;
    empty.header = header;
    const auto block = decode_block(encode_block(empty));
    check(encode_header(block.header) == bytes && block.transactions.empty(), "empty block encoding");
}

void transaction_boundaries() {
    const auto tx = payment_sample();
    const auto bytes = encode_transaction(tx);
    check(bytes.size() == 5482, "one-input two-output ML-DSA payment byte size");
    check(encode_transaction(tx, false).size() == 213, "unsigned payment byte size");
    check(encode_transaction(decode_transaction(bytes)) == bytes, "full transaction round trip");
    for (std::size_t size = 0; size < bytes.size(); ++size)
        rejects([&] { decode_transaction(std::span<const Byte>(bytes).first(size)); }, "truncated transaction accepted");
    auto bad = bytes;
    bad.push_back(0);
    rejects([&] { decode_transaction(bad); }, "trailing transaction byte accepted");
    bad = bytes;
    bad[8] = 2;
    rejects([&] { decode_transaction(bad); }, "noncanonical bool accepted");
    bad = bytes;
    put_u32(bad, 0, 2);
    rejects([&] { decode_transaction(bad); }, "unknown transaction version accepted");
    bad = bytes;
    put_u32(bad, 33, 0xffffffffU);
    rejects([&] { decode_transaction(bad); }, "unbounded input count accepted");
    bad = bytes;
    put_u32(bad, 93, 0xffffffffU);
    rejects([&] { decode_transaction(bad); }, "unbounded output count accepted");
    bad = bytes;
    bad[105] = 2;
    rejects([&] { decode_transaction(bad); }, "unknown output scheme accepted");
    bad = bytes;
    put_u32(bad, 213, PUBLIC_KEY_BYTES + 1);
    rejects([&] { decode_transaction(bad); }, "oversized public key accepted");
    bad = bytes;
    put_u32(bad, 217 + PUBLIC_KEY_BYTES, SIGNATURE_BYTES + 1);
    rejects([&] { decode_transaction(bad); }, "oversized signature accepted");
    rejects([&] { decode_transaction(Bytes(MAX_TX_BYTES + 1)); }, "oversized transaction accepted");
    auto excessive = tx;
    excessive.inputs.resize(MAX_INPUTS + 1);
    rejects([&] { encode_transaction(excessive); }, "encoder accepted too many inputs");
    excessive = tx;
    excessive.outputs.resize(MAX_OUTPUTS + 1);
    rejects([&] { encode_transaction(excessive); }, "encoder accepted too many outputs");
    excessive = tx;
    excessive.inputs.front().public_key.resize(PUBLIC_KEY_BYTES + 1);
    rejects([&] { encode_transaction(excessive); }, "encoder accepted oversized public key");
    excessive = tx;
    excessive.inputs.front().signature.resize(SIGNATURE_BYTES + 1);
    rejects([&] { encode_transaction(excessive); }, "encoder accepted oversized signature");
    rejects([&] { decode_transaction(encode_transaction(tx, false)); }, "unsigned serialization accepted as a full payment");
}

void block_boundaries() {
    Block block;
    block.transactions = {coinbase_sample(), payment_sample()};
    block.header.merkle = merkle_root(block.transactions);
    const auto bytes = encode_block(block);
    check(bytes.size() == 132 + 4 + 4 + 99 + 4 + 5482, "block framing size");
    check(encode_block(decode_block(bytes)) == bytes, "block round trip");
    const std::size_t boundaries[] = {0, 1, 7, 103, 131, 132, 135, 136, 139, 140, 238, 239, 242, bytes.size() - 1};
    for (const auto size : boundaries)
        rejects([&] { decode_block(std::span<const Byte>(bytes).first(size)); }, "truncated block accepted");
    auto bad = bytes;
    bad.push_back(0);
    rejects([&] { decode_block(bad); }, "trailing block byte accepted");
    bad = bytes;
    put_u32(bad, 132, 0xffffffffU);
    rejects([&] { decode_block(bad); }, "unbounded block transaction count accepted");
    bad = bytes;
    put_u32(bad, 136, MAX_TX_BYTES + 1);
    rejects([&] { decode_block(bad); }, "unbounded block transaction length accepted");
    bad = bytes;
    put_u32(bad, 0, 2);
    rejects([&] { decode_block(bad); }, "unknown block version accepted");
    rejects([&] { decode_block(Bytes(MAX_BLOCK_BYTES + 1)); }, "oversized block accepted");
    block.transactions.resize(MAX_BLOCK_TXS + 1);
    rejects([&] { encode_block(block); }, "encoder accepted too many transactions");
    auto large = payment_sample();
    large.inputs.resize(MAX_INPUTS, large.inputs.front());
    block.transactions.assign(7, large);
    rejects([&] { encode_block(block); }, "encoder accepted excessive total block bytes");
}

void commitments_and_signing() {
    auto tx = payment_sample();
    const auto identity = transaction_id(tx);
    const auto witness = witness_id(tx);
    tx.inputs.front().signature.front() ^= 1;
    check(transaction_id(tx) == identity, "signature changed base transaction identity");
    check(witness_id(tx) != witness, "signature absent from witness commitment");
    tx.inputs.front().public_key.front() ^= 1;
    check(transaction_id(tx) == identity, "public key changed base transaction identity");
    const auto a = tx;
    auto b = a;
    b.outputs.front().amount += 1;
    auto c = a;
    c.outputs.front().amount += 2;
    check(merkle_root({a, b, c}) != merkle_root({a, b, c, c}), "odd-leaf duplication ambiguity");
    check(merkle_root({a, b}) != merkle_root({b, a}), "Merkle root does not commit order");
    check(merkle_root({a}) != merkle_root({a, a}), "Merkle root does not commit count");
    check(merkle_root({a}) != witness_id(a), "Merkle leaf/root domains not separated");
    tx = payment_sample();
    tx.inputs.push_back(tx.inputs.front());
    tx.inputs.back().previous.index += 1;
    std::vector<TxOutput> previous{{6 * COIN, ML_DSA_65, filled(0xa1)},
                                 {7 * COIN, ML_DSA_65, filled(0xb2)}};
    const auto message = signing_message(tx, 0, previous);
    check(message != signing_message(tx, 1, previous), "signing message omits input index");
    const auto assert_change = [&](Transaction changed) {
        check(message != signing_message(changed, 0, previous), "signing message omits changed transaction field");
    };
    auto changed = tx;
    ++changed.network;
    assert_change(changed);
    changed = tx;
    ++changed.lock_height;
    assert_change(changed);
    changed = tx;
    --changed.inputs.back().sequence;
    assert_change(changed);
    changed = tx;
    ++changed.inputs.back().previous.index;
    assert_change(changed);
    changed = tx;
    ++changed.outputs.back().amount;
    assert_change(changed);
    changed = tx;
    changed.outputs.back().owner.front() ^= 1;
    assert_change(changed);
    changed = tx;
    ++changed.outputs.back().scheme;
    assert_change(changed);
    changed = tx;
    changed.inputs.front().signature.front() ^= 1;
    changed.inputs.back().public_key.front() ^= 1;
    check(message == signing_message(changed, 0, previous), "signing message includes witnesses");
    auto previous_changed = previous;
    ++previous_changed.back().amount;
    check(message != signing_message(tx, 0, previous_changed), "signing message omits other input amount");
    previous_changed = previous;
    previous_changed.back().owner.front() ^= 1;
    check(message != signing_message(tx, 0, previous_changed), "signing message omits other input owner");
    previous_changed = previous;
    ++previous_changed.back().scheme;
    check(message != signing_message(tx, 0, previous_changed), "signing message omits previous scheme");
    rejects([&] { signing_message(tx, 2, previous); }, "out of range signing index accepted");
    previous.pop_back();
    rejects([&] { signing_message(tx, 0, previous); }, "incomplete signing prevouts accepted");
}

void multi_input_transcripts() {
    auto tx = payment_sample();
    tx.inputs.clear();
    std::vector<TxOutput> prevouts;
    for (std::uint32_t i = 0; i < MAX_INPUTS; ++i) {
        tx.inputs.push_back({{filled(static_cast<Byte>(i)), i}, 0xffffffffU - i, {}, {}});
        prevouts.push_back({0x1020304050607ULL + i, ML_DSA_65, filled(static_cast<Byte>(255 - i))});
    }
    // Build the v1 envelope independently of the signing encoder. The base
    // encoding has its own fixed vectors. Every prior amount and owner differs.
    auto append = [](Bytes& bytes, std::uint64_t v, std::size_t width) {
        for (std::size_t i = 0; i < width; ++i) {
            bytes.push_back(static_cast<Byte>(v));
            v >>= 8;
        }
    };
    const std::string tag = "CupidCoin/sighash/v1";
    const auto base = encode_transaction(tx, false);
    Bytes expected(tag.begin(), tag.end());
    append(expected, base.size(), 4);
    expected.insert(expected.end(), base.begin(), base.end());
    const auto position = expected.size();
    append(expected, 0, 4);
    append(expected, prevouts.size(), 4);
    for (const auto& prev : prevouts) {
        append(expected, prev.amount, 8);
        append(expected, prev.scheme, 2);
        expected.insert(expected.end(), prev.owner.begin(), prev.owner.end());
    }
    std::size_t seen = 0;
    for_each_signing_message(tx, prevouts, [&](std::size_t i, std::span<const Byte> message) {
        check(i == seen++, "input visitation order");
        put_u32(expected, position, static_cast<std::uint32_t>(i));
        check(std::ranges::equal(message, expected), "shared signing transcript differs from specification");
        check(signing_message(tx, i, prevouts) == expected, "standalone signing transcript differs");
        tx.inputs[i].signature.assign(SIGNATURE_BYTES, static_cast<Byte>(i));
    });
    check(seen == MAX_INPUTS, "every valid input position was visited");
    auto unexpected = [](std::size_t, std::span<const Byte>) { throw std::logic_error("unexpected callback"); };
    prevouts.pop_back();
    rejects([&] { for_each_signing_message(tx, prevouts, unexpected); }, "missing prevout reached visitor");
    rejects([&] { for_each_signing_message(Transaction{}, {}, unexpected); }, "empty inputs reached visitor");
}

void addresses_and_hex() {
    const auto owner = filled(0xa5);
    const auto encoded = address(owner);
    check(encoded == "cpr1" + hex(owner) + "9cf2eeb1d4d8", "independent address checksum vector");
    check(encoded.size() == 112 && parse_address(encoded) == owner, "address round trip");
    auto bad = encoded;
    bad.back() = bad.back() == '0' ? '1' : '0';
    rejects([&] { parse_address(bad); }, "bad address checksum accepted");
    bad = encoded;
    bad[4] = 'A';
    rejects([&] { parse_address(bad); }, "uppercase address accepted");
    bad = encoded;
    bad[2] = 'm';
    rejects([&] { parse_address(bad); }, "wrong address network accepted");
    rejects([&] { parse_address(encoded + "0"); }, "long address accepted");
    rejects([&] { parse_address(encoded.substr(1)); }, "short address accepted");
    rejects([&] { address(Hash{}); }, "zero commitment address accepted");
    check(hex(unhex("00aAFF10")) == "00aaff10", "hexadecimal conversion");
    check(unhex("").empty(), "empty hexadecimal conversion");
    rejects([&] { unhex("0"); }, "odd hexadecimal length accepted");
    rejects([&] { unhex("zz"); }, "invalid hexadecimal character accepted");
    rejects([&] { hash_from_hex("00"); }, "short hash accepted");
    check(hash_from_hex(hex(owner)) == owner, "hash text round trip");
    check(is_zero(Hash{}) && !is_zero(owner), "zero hash detection");
    check(unix_time() > 0, "Unix clock unavailable");
}
} // namespace

int main() {
    try {
        fixed_vectors();
        transaction_boundaries();
        block_boundaries();
        commitments_and_signing();
        multi_input_transcripts();
        addresses_and_hex();
        std::cout << "codec checks passed: " << checks << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "codec test failure: " << error.what() << '\n';
        return 1;
    }
}
